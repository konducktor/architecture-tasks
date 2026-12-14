// Сервер-диспетчер шлюзовой системы. Хранит состояние модели, выбирает группы
// и пересылает сообщения между камерами, воротами и судами, проверяя инварианты.
// Один процесс и один UDP-сокет на всех: клиент узнаётся по адресу отправителя датаграммы.
// Соединений нет, поэтому уход клиента – это M_BYE или тишина дольше LINK_TIMEOUT_MS.
// Сервер выводит только то, что сам получил (<-), отправил (->) или решил (диспетчер:).
// Каждое изменение модели сервер также рассылает подключённым мониторам (M_EV_*).
// Запуск: server <ip> <порт> [<файл_параметров>|-] [<лог>]
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common.h"
#include "model.h"

#define ROLE_UNKNOWN -1
#define MAX_CLIENTS (MAX_SHIPS + 3 * MAX_CHAMBERS + 100) // суда, камеры, ворота и мониторы

// почему клиент удаляется из таблицы; KEEP – клиент остаётся
enum { KEEP, DROP_REJECTED, DROP_PROTOCOL, DROP_BYE, DROP_SILENT };

typedef struct {
    int in_use;
    int drop_reason; // не KEEP – клиент будет удалён после обработки текущих датаграмм
    int role, id, side; // id – номер камеры (для ворот тоже) или номер судна
    struct sockaddr_in address; // по нему сервер узнаёт клиента и отвечает ему
    long last_heard_ms; // когда от клиента пришла последняя датаграмма
} Client;

static Client clients[MAX_CLIENTS];
static int server_sock;
static int highest_slot = -1;
static long last_ping_ms;
static int signal_pipe[2]; // self-pipe: обработчик сигнала пишет байт, select просыпается

static volatile sig_atomic_t stop_signal, want_dump, want_toggle;

// отправка:

static void send_to(int slot, int type, int arg1, int arg2, int arg3) {
    if (slot < 0 || !clients[slot].in_use || clients[slot].drop_reason) return;
    send_msg(server_sock, &clients[slot].address, type, arg1, arg2, arg3, time_now());
}

// мониторы получают копию каждого изменения модели; в журнал сервера эти рассылки не пишутся
static void notify_monitors(int type, int arg1, int arg2, int arg3) {
    for (int slot = 0; slot <= highest_slot; slot++)
        if (clients[slot].in_use && clients[slot].role == ROLE_MONITOR) send_to(slot, type, arg1, arg2, arg3);
}

static void report_violation(int code) {
    violation(code);
    notify_monitors(M_EV_VIOLATION, code, 0, 0);
}

static void reject(int slot, int reason) {
    event_sent("новый клиент: отказ (%s)", reject_reason(reason));
    notify_monitors(M_EV_CLIENT_REJECTED, reason, 0, 0);
    send_to(slot, M_REJECT, reason, 0, 0);
    clients[slot].drop_reason = DROP_REJECTED;
}

static void request_stop(int reason) {
    if (world.stop_reason != RUNNING) return;

    world.stop_reason = reason;
    if (world.end_time < 0) world.end_time = time_now();
}

static void stop_on_failure(const char *note) {
    snprintf(world.failure_note, sizeof(world.failure_note), "%s", note);
    request_stop(FAILURE);
}

static const char *gate_role(const Chamber *chamber, int side) {
    return side == chamber->entry_side ? "входа" : "выхода";
}

// диспетчер, назначение групп:

static void dispatch_groups(void) {
    if (!world.locking_started || world.stop_reason != RUNNING) return;

    for (int chamber_id = 0; chamber_id < world.chambers_count; chamber_id++) {
        Chamber *chamber = &world.chambers[chamber_id];
        if (chamber->busy) continue;

        int side = choose_side(chamber_id);
        if (side < 0) continue;

        chamber->busy = 1, chamber->entry_side = side;
        world.groups++;

        if (side != chamber->last_dir) {
            event_decision("камера %d, направление работы -> %s", chamber_id, dir_name(side));
            chamber->last_dir = side;
        }

        notify_monitors(M_EV_GROUP_STARTED, chamber_id, side, 0);
        event_sent("камера %d: пропустить группу (%s), в очереди с этой стороны: %d", chamber_id, dir_name(side),
                   queue_len(chamber_id, side));
        send_to(chamber->chamber_client, M_START, side, chamber->water, 0);
    }
}

static void check_finish(void) {
    if (all_ships_handled() && all_chambers_idle()) request_stop(ALL_DONE);
}

// суда:

static void put_in_queue(Ship *ship) {
    ship->state = SHIP_QUEUED;
    ship->queued_at = time_now();
    ship->chamber = ship->dir == DIR_FORWARD ? ship->pos : ship->pos - 1;

    event_sent("судно %d: в очереди к камере %d", ship->id, ship->chamber);
    notify_monitors(M_EV_SHIP_QUEUED, ship->id, ship->chamber, ship->pos);
    send_to(ship->client, M_QUEUED, ship->chamber, ship->pos, 0);
}

static void finish_entering(Ship *ship) {
    Chamber *chamber = &world.chambers[ship->chamber];
    int waited = time_now() - ship->queued_at;

    world.entries++, world.wait_sum += waited;
    if (waited > world.wait_max) world.wait_max = waited;

    if (chamber->gate[ship->dir] != GATE_IS_OPEN || chamber->water != ship->dir)
        report_violation(VIOLATION_ENTER_UNSAFE);
    if (chamber->load > world.capacity) report_violation(VIOLATION_CAPACITY);

    ship->state = SHIP_INSIDE;
    if (ship->client < 0)
        event_decision("судно %d без связи, вход в камеру %d засчитан (занято %d/%d)", ship->id, ship->chamber,
                       chamber->load, world.capacity);
    else
        event_received("судно %d: вошло в камеру %d (занято %d/%d)", ship->id, ship->chamber, chamber->load,
                       world.capacity);

    notify_monitors(M_EV_SHIP_ENTERED, ship->id, ship->chamber, 0);
    event_sent("камера %d: судно %d вошло", ship->chamber, ship->id);
    send_to(chamber->chamber_client, M_SHIP_DONE, ship->id, 0, 0);
}

static void finish_exiting(Ship *ship) {
    int chamber_id = ship->chamber;
    Chamber *chamber = &world.chambers[chamber_id];

    if (chamber->gate[1 - ship->dir] != GATE_IS_OPEN || chamber->water != 1 - ship->dir)
        report_violation(VIOLATION_EXIT_UNSAFE);

    chamber->load -= ship->size;
    ship->pos = ship->dir == DIR_FORWARD ? chamber_id + 1 : chamber_id;
    notify_monitors(M_EV_SHIP_EXITED, ship->id, chamber_id, ship->pos);

    if (ship->client < 0) {
        ship->state = SHIP_LEFT;
        world.left++;
        event_decision("судно %d без связи выведено из камеры %d на участок %d и покинуло систему", ship->id,
                       chamber_id, ship->pos);
        notify_monitors(M_EV_SHIP_LEFT, ship->id, LEFT_UNLOADED_WITHOUT_LINK, 0);
    } else {
        event_received("судно %d: вышло из камеры %d на участок %d", ship->id, chamber_id, ship->pos);

        if (is_last_section(ship)) {
            ship->state = SHIP_PASSED;
            world.passed++;
            event_sent("судно %d: прошло всю систему", ship->id);
            notify_monitors(M_EV_SHIP_PASSED, ship->id, 0, 0);
            send_to(ship->client, M_PASSED, ship->pos, 0, 0);
        } else {
            put_in_queue(ship);
        }
    }

    event_sent("камера %d: судно %d вышло", chamber_id, ship->id);
    send_to(chamber->chamber_client, M_SHIP_DONE, ship->id, 0, 0);
    dispatch_groups();
}

static void handle_ship_arrived(Ship *ship, int slot, const Msg *msg) {
    if (ship->state != SHIP_CONNECTING) return;

    if (msg->arg1 < 1 || msg->arg1 > world.capacity || (msg->arg2 != DIR_FORWARD && msg->arg2 != DIR_BACKWARD) ||
        (msg->arg3 != 0 && msg->arg3 != 1)) {
        ship->state = SHIP_LEFT;
        world.left++;
        event_received("судно %d: прибыло с неверными параметрами", ship->id);
        notify_monitors(M_EV_SHIP_LEFT, ship->id, LEFT_REJECTED, 0);
        reject(slot, REJECT_BAD_SHIP);
        return;
    }

    ship->size = msg->arg1, ship->dir = msg->arg2, ship->prio = msg->arg3;
    ship->pos = ship->dir == DIR_FORWARD ? 0 : world.chambers_count;

    event_received("судно %d: прибыло (размер %d, %s%s) на участок %d", ship->id, ship->size, dir_name(ship->dir),
                   ship->prio ? ", приоритетное" : "", ship->pos);
    if (ship->prio) notify_monitors(M_EV_SHIP_PRIORITY, ship->id, 0, 0);
    notify_monitors(M_EV_SHIP_ARRIVED, ship->id, ship->size, ship->dir);
    put_in_queue(ship);
    dispatch_groups();
}

static void handle_ship_message(int slot, const Msg *msg) {
    Ship *ship = &world.ships[clients[slot].id - 1];

    if (msg->type == M_ARRIVED) {
        handle_ship_arrived(ship, slot, msg);
    } else if (msg->type == M_MOVED && msg->arg1 == MOVE_ENTER && ship->state == SHIP_ENTERING) {
        finish_entering(ship);
    } else if (msg->type == M_MOVED && msg->arg1 == MOVE_EXIT && ship->state == SHIP_EXITING) {
        finish_exiting(ship);
    } else {
        event_received("судно %d: неожиданное сообщение %d, клиент отключён", ship->id, msg->type);
        clients[slot].drop_reason = DROP_PROTOCOL;
    }
}

// камеры:

static int gates_closed(const Chamber *chamber) {
    return chamber->gate[0] == GATE_CLOSED && chamber->gate[1] == GATE_CLOSED;
}

static void handle_level(int chamber_id, const Msg *msg) {
    Chamber *chamber = &world.chambers[chamber_id];
    int to_side = msg->arg1 == SIDE_LOWER ? SIDE_LOWER : SIDE_UPPER;

    if (!gates_closed(chamber)) {
        report_violation(VIOLATION_LEVEL_WITH_OPEN_GATES);
        stop_on_failure("камера пыталась менять уровень при открытых воротах");
        return;
    }

    if (msg->type == M_LEVEL_BEGIN) {
        chamber->level_changing = 1;
        event_received("камера %d: начинает менять уровень воды под сторону %s", chamber_id,
                       to_side == chamber->entry_side ? "входа" : "выхода");
        notify_monitors(M_EV_LEVEL_BEGIN, chamber_id, to_side, 0);
        return;
    }

    chamber->level_changing = 0;
    chamber->water = to_side;
    world.level_changes++;
    event_received("камера %d: уровень воды изменён до %d", chamber_id, level(chamber_id + to_side));
    notify_monitors(M_EV_LEVEL_END, chamber_id, to_side, 0);
}

static void handle_gate_command(int chamber_id, const Msg *msg) {
    Chamber *chamber = &world.chambers[chamber_id];
    int side = msg->arg1 == SIDE_LOWER ? SIDE_LOWER : SIDE_UPPER;
    const char *action = msg->arg2 == GATE_OPEN ? "открыть" : "закрыть";

    event_received("камера %d: %s ворота %s (%s)", chamber_id, action, gate_role(chamber, side), side_name(side));

    if (msg->arg2 == GATE_OPEN) {
        if (chamber->gate[1 - side] != GATE_CLOSED || chamber->level_changing || chamber->water != side) {
            report_violation(VIOLATION_GATE_OPEN_UNSAFE);
            stop_on_failure("камера пыталась открыть ворота с нарушением инварианта");
            return;
        }
        chamber->gate[side] = GATE_OPENING;
    } else {
        chamber->gate[side] = GATE_CLOSING;
    }

    notify_monitors(M_EV_GATE_STATE, chamber_id, side, chamber->gate[side]);
    event_sent("ворота %d (%s): %s", chamber_id, side_name(side), action);
    send_to(chamber->gate_client[side], M_GATE_CMD, side, msg->arg2, 0);
}

static void call_next_ship(int chamber_id, int slot, int move) {
    Chamber *chamber = &world.chambers[chamber_id];
    Ship *ship = move == MOVE_ENTER ? find_ship_to_enter(chamber_id, chamber->entry_side, world.capacity - chamber->load)
                                    : find_ship_to_exit(chamber_id);

    if (!ship) {
        event_sent("камера %d: больше звать некого (%s)", chamber_id, move == MOVE_ENTER ? "вход" : "выход");
        send_to(slot, M_NO_SHIP, 0, 0, 0);
        return;
    }

    // судно без связи не может ответить: сервер выводит его сам
    if (move == MOVE_EXIT && ship->client < 0) {
        finish_exiting(ship);
        return;
    }

    if (move == MOVE_ENTER) {
        ship->state = SHIP_ENTERING;
        chamber->load += ship->size; // вместимость занимается сразу, до фактического входа
        event_sent("судно %d: войти в камеру %d", ship->id, chamber_id);
    } else {
        ship->state = SHIP_EXITING;
        event_sent("судно %d: выйти из камеры %d", ship->id, chamber_id);
    }

    notify_monitors(M_EV_SHIP_CALLED, ship->id, chamber_id, move);
    send_to(ship->client, M_GO, chamber_id, move, 0);
}

static void handle_chamber_message(int slot, const Msg *msg) {
    int chamber_id = clients[slot].id;
    Chamber *chamber = &world.chambers[chamber_id];

    switch (msg->type) {
    case M_LEVEL_BEGIN:
    case M_LEVEL_END:
        handle_level(chamber_id, msg);
        break;
    case M_GATE_CMD:
        handle_gate_command(chamber_id, msg);
        break;
    case M_NEXT_SHIP:
        call_next_ship(chamber_id, slot, msg->arg1);
        break;
    case M_FREE:
        chamber->busy = 0;
        event_received("камера %d: свободна", chamber_id);
        notify_monitors(M_EV_CHAMBER_FREE, chamber_id, 0, 0);
        dispatch_groups();
        break;
    default:
        event_received("камера %d: неожиданное сообщение %d", chamber_id, msg->type);
        stop_on_failure("протокол камеры нарушен");
    }
}

// ворота:

static void handle_gate_message(int slot, const Msg *msg) {
    int chamber_id = clients[slot].id, side = clients[slot].side;
    Chamber *chamber = &world.chambers[chamber_id];

    if (msg->type != M_GATE_DONE) {
        event_received("ворота %d (%s): неожиданное сообщение %d", chamber_id, side_name(side), msg->type);
        stop_on_failure("протокол ворот нарушен");
        return;
    }

    const char *result = msg->arg2 == GATE_OPEN ? "открыты" : "закрыты";
    event_received("ворота %d (%s): %s", chamber_id, side_name(side), result);

    if (msg->arg2 == GATE_OPEN) {
        chamber->gate[side] = GATE_IS_OPEN;
        if (chamber->gate[1 - side] != GATE_CLOSED) report_violation(VIOLATION_OPPOSITE_GATES_OPEN);
    } else {
        chamber->gate[side] = GATE_CLOSED;
    }

    notify_monitors(M_EV_GATE_STATE, chamber_id, side, chamber->gate[side]);
    event_sent("камера %d: ворота %s (%s) %s", chamber_id, gate_role(chamber, side), side_name(side), result);
    send_to(chamber->chamber_client, M_GATE_DONE, side, msg->arg2, 0);
}

// подключение участников:

// ответ на M_HELLO; повторяется, если клиент не дождался его и прислал M_HELLO ещё раз
static void send_welcome(int slot) {
    Client *client = &clients[slot];

    if (client->role == ROLE_CHAMBER) send_to(slot, M_WELCOME, world.level_time, 0, world.tick);
    else if (client->role == ROLE_GATE) send_to(slot, M_WELCOME, world.gate_time, 0, world.tick);
    else if (client->role == ROLE_SHIP) send_to(slot, M_WELCOME, client->id, world.capacity, world.tick);
    else if (client->role == ROLE_MONITOR) send_to(slot, M_WELCOME, 0, 0, world.tick);
}

static void start_locking_if_ready(void) {
    if (world.locking_started) return;

    for (int chamber_id = 0; chamber_id < world.chambers_count; chamber_id++) {
        Chamber *chamber = &world.chambers[chamber_id];
        if (chamber->chamber_client < 0 || chamber->gate_client[0] < 0 || chamber->gate_client[1] < 0) return;
    }

    world.locking_started = 1;
    event_decision("все камеры и ворота подключены, шлюзование начинается");
    notify_monitors(M_EV_LOCKING_STARTED, 0, 0, 0);
    dispatch_groups();
}

static void register_chamber(int slot, int chamber_id) {
    event_received("новый клиент: камера %d", chamber_id);

    if (chamber_id < 0 || chamber_id >= world.chambers_count) {
        reject(slot, REJECT_BAD_ID);
        return;
    }
    if (world.chambers[chamber_id].chamber_client >= 0) {
        reject(slot, REJECT_DUPLICATE);
        return;
    }

    clients[slot].role = ROLE_CHAMBER, clients[slot].id = chamber_id;
    world.chambers[chamber_id].chamber_client = slot;
    send_welcome(slot);
    notify_monitors(M_EV_CHAMBER_CONNECTED, chamber_id, 0, 0);
    start_locking_if_ready();
}

static void register_gate(int slot, int chamber_id, int side) {
    event_received("новый клиент: ворота %d (%s)", chamber_id, side == SIDE_LOWER ? "нижние" : "верхние");

    if (chamber_id < 0 || chamber_id >= world.chambers_count || (side != SIDE_UPPER && side != SIDE_LOWER)) {
        reject(slot, REJECT_BAD_ID);
        return;
    }
    if (world.chambers[chamber_id].gate_client[side] >= 0) {
        reject(slot, REJECT_DUPLICATE);
        return;
    }

    clients[slot].role = ROLE_GATE, clients[slot].id = chamber_id, clients[slot].side = side;
    world.chambers[chamber_id].gate_client[side] = slot;
    send_welcome(slot);
    notify_monitors(M_EV_GATE_CONNECTED, chamber_id, side, 0);
    start_locking_if_ready();
}

static void register_ship(int slot) {
    event_received("новый клиент: судно");

    int limit = world.ships_expected ? world.ships_expected : MAX_SHIPS;
    if (world.ships_registered >= limit) {
        reject(slot, REJECT_TOO_MANY_SHIPS);
        return;
    }

    Ship *ship = &world.ships[world.ships_registered];
    world.ships_registered++;

    memset(ship, 0, sizeof(*ship));
    ship->id = world.ships_registered;
    ship->state = SHIP_CONNECTING;
    ship->client = slot;

    clients[slot].role = ROLE_SHIP, clients[slot].id = ship->id;
    event_sent("новое судно: выдан номер %d", ship->id);
    send_welcome(slot);
    notify_monitors(M_EV_SHIP_CONNECTED, ship->id, 0, 0);
}

// мониторы:

static void send_ship_snapshot(int slot, const Ship *ship) {
    if (ship->state == SHIP_PASSED || ship->state == SHIP_LEFT) return;

    send_to(slot, M_EV_SHIP_CONNECTED, ship->id, 0, 0);
    if (ship->state != SHIP_CONNECTING) {
        if (ship->prio) send_to(slot, M_EV_SHIP_PRIORITY, ship->id, 0, 0);
        send_to(slot, M_EV_SHIP_ARRIVED, ship->id, ship->size, ship->dir);
        send_to(slot, M_EV_SHIP_STATE, ship->id, ship->state, ship->pos);
    }
    if (ship->client < 0) send_to(slot, M_EV_SHIP_LOST, ship->id, 0, 0);
}

static void send_chamber_snapshot(int slot, int chamber_id) {
    const Chamber *chamber = &world.chambers[chamber_id];

    if (chamber->chamber_client >= 0) send_to(slot, M_EV_CHAMBER_CONNECTED, chamber_id, 0, 0);
    for (int side = 0; side < 2; side++) {
        if (chamber->gate_client[side] >= 0) send_to(slot, M_EV_GATE_CONNECTED, chamber_id, side, 0);
        if (chamber->gate[side] != GATE_CLOSED) send_to(slot, M_EV_GATE_STATE, chamber_id, side, chamber->gate[side]);
    }

    send_to(slot, M_EV_LEVEL_END, chamber_id, chamber->water, 0);
    if (chamber->busy) send_to(slot, M_EV_GROUP_STARTED, chamber_id, chamber->entry_side, 0);
    if (chamber->level_changing) send_to(slot, M_EV_LEVEL_BEGIN, chamber_id, 1 - chamber->water, 0);
}

// монитор, подключившийся в любой момент, сначала получает параметры и текущее состояние
static void send_snapshot(int slot) {
    send_to(slot, M_INFO, INFO_CHAMBERS, world.chambers_count, 0);
    send_to(slot, M_INFO, INFO_CAPACITY, world.capacity, 0);
    send_to(slot, M_INFO, INFO_STEP, world.step, 0);
    send_to(slot, M_INFO, INFO_SHIPS_EXPECTED, world.ships_expected, 0);
    send_to(slot, M_INFO, INFO_TIME_LIMIT, world.end_at, 0);
    send_to(slot, M_INFO, INFO_STRATEGY, world.strategy, 0);
    send_to(slot, M_INFO, INFO_MAX_WAIT, world.max_wait, 0);

    send_to(slot, M_SNAPSHOT_BEGIN, 0, 0, 0);
    for (int chamber_id = 0; chamber_id < world.chambers_count; chamber_id++) send_chamber_snapshot(slot, chamber_id);
    if (world.locking_started) send_to(slot, M_EV_LOCKING_STARTED, 0, 0, 0);
    for (int i = 0; i < world.ships_registered; i++) send_ship_snapshot(slot, &world.ships[i]);
    send_to(slot, M_COUNTS, world.passed, world.left, world.ships_registered);
    send_to(slot, M_SNAPSHOT_END, 0, 0, 0);
}

static void register_monitor(int slot) {
    event_received("новый клиент: монитор");

    clients[slot].role = ROLE_MONITOR;
    send_welcome(slot);
    send_snapshot(slot);
}

static void handle_hello(int slot, const Msg *msg) {
    if (msg->type != M_HELLO) {
        clients[slot].drop_reason = DROP_PROTOCOL;
        return;
    }

    if (msg->arg1 == ROLE_CHAMBER) register_chamber(slot, msg->arg2);
    else if (msg->arg1 == ROLE_GATE) register_gate(slot, msg->arg2, msg->arg3);
    else if (msg->arg1 == ROLE_SHIP) register_ship(slot);
    else if (msg->arg1 == ROLE_MONITOR) register_monitor(slot);
    else clients[slot].drop_reason = DROP_PROTOCOL;
}

static void handle_message(int slot, const Msg *msg) {
    switch (clients[slot].role) {
    case ROLE_UNKNOWN: handle_hello(slot, msg); break;
    case ROLE_CHAMBER: handle_chamber_message(slot, msg); break;
    case ROLE_GATE: handle_gate_message(slot, msg); break;
    case ROLE_SHIP: handle_ship_message(slot, msg); break;
    case ROLE_MONITOR:
        event_received("монитор: неожиданное сообщение %d, клиент отключён", msg->type);
        clients[slot].drop_reason = DROP_PROTOCOL;
        break;
    }
}

// отключение участников:

static void forget_ship(Ship *ship, const char *why) {
    if (ship->state == SHIP_PASSED || ship->state == SHIP_LEFT) return;

    event_received("судно %d: связь прервана (%s)", ship->id, why);
    notify_monitors(M_EV_SHIP_LOST, ship->id, 0, 0);

    switch (ship->state) {
    case SHIP_CONNECTING:
    case SHIP_QUEUED:
        ship->state = SHIP_LEFT;
        world.left++;
        event_decision("судно %d покинуло систему с участка %d", ship->id, ship->pos);
        notify_monitors(M_EV_SHIP_LEFT, ship->id, LEFT_DISCONNECTED, 0);
        break;
    case SHIP_ENTERING:
        finish_entering(ship);
        break;
    case SHIP_INSIDE:
        event_decision("судно %d без связи остаётся в камере %d до выгрузки", ship->id, ship->chamber);
        break;
    case SHIP_EXITING:
        finish_exiting(ship);
        break;
    }
}

static void forget_infrastructure(int slot, const char *why) {
    Client *client = &clients[slot];
    Chamber *chamber = &world.chambers[client->id];
    char participant[64];

    if (client->role == ROLE_CHAMBER) {
        chamber->chamber_client = -1;
        snprintf(participant, sizeof(participant), "камера %d", client->id);
    } else {
        chamber->gate_client[client->side] = -1;
        snprintf(participant, sizeof(participant), "ворота %d (%s)", client->id, side_name(client->side));
    }

    event_received("%s: связь прервана (%s)", participant, why);
    notify_monitors(M_EV_PARTICIPANT_LOST, client->role, client->id, client->side);

    // до начала шлюзования участник может просто переподключиться
    if (!world.locking_started) return;

    char note[128];
    snprintf(note, sizeof(note), "отключился участник '%s'", participant);
    event_decision("%s, работа шлюза невозможна", note);
    stop_on_failure(note);
}

static const char *drop_reason_text(int reason) {
    static char silent_text[64];

    switch (reason) {
    case DROP_BYE: return "клиент завершился";
    case DROP_SILENT:
        snprintf(silent_text, sizeof(silent_text), "нет датаграмм дольше %d мс", LINK_TIMEOUT_MS);
        return silent_text;
    default: return "отключён сервером";
    }
}

static void drop_client(int slot) {
    Client *client = &clients[slot];
    const char *why = drop_reason_text(client->drop_reason);

    client->in_use = 0; // сначала, чтобы ответы при обработке отключения ему уже не отправлялись
    if (client->drop_reason == DROP_REJECTED) return; // отказ уже напечатан

    if (client->role == ROLE_SHIP) {
        Ship *ship = &world.ships[client->id - 1];
        ship->client = -1;
        forget_ship(ship, why);
    } else if (client->role == ROLE_CHAMBER || client->role == ROLE_GATE) {
        forget_infrastructure(slot, why);
    } else if (client->role == ROLE_MONITOR) {
        event_received("монитор: связь прервана (%s)", why);
    }
}

// удаление клиента может вызвать отправки другим, а неудачная отправка помечает следующего
static void drop_closing_clients(void) {
    int dropped_any = 1;

    while (dropped_any) {
        dropped_any = 0;
        for (int slot = 0; slot <= highest_slot; slot++) {
            if (clients[slot].in_use && clients[slot].drop_reason) {
                drop_client(slot);
                dropped_any = 1;
            }
        }
    }
}

// сеть:

static int same_address(const struct sockaddr_in *first, const struct sockaddr_in *second) {
    return first->sin_addr.s_addr == second->sin_addr.s_addr && first->sin_port == second->sin_port;
}

static int find_client(const struct sockaddr_in *address) {
    for (int slot = 0; slot <= highest_slot; slot++)
        if (clients[slot].in_use && same_address(&clients[slot].address, address)) return slot;

    return -1;
}

static int add_client(const struct sockaddr_in *address) {
    for (int slot = 0; slot < MAX_CLIENTS; slot++) {
        if (clients[slot].in_use) continue;

        memset(&clients[slot], 0, sizeof(Client));
        clients[slot].in_use = 1;
        clients[slot].role = ROLE_UNKNOWN;
        clients[slot].address = *address;
        if (slot > highest_slot) highest_slot = slot;
        return slot;
    }

    return -1;
}

static void handle_datagram(const Msg *msg, const struct sockaddr_in *from) {
    int slot = find_client(from);

    // с незнакомого адреса принимается только M_HELLO; остальное – опоздавшие датаграммы ушедших клиентов
    if (slot < 0) {
        if (msg->type != M_HELLO) return;
        slot = add_client(from);
        if (slot < 0) return; // таблица заполнена: клиент не дождётся ответа и сообщит, что сервер не отвечает
    }

    Client *client = &clients[slot];
    if (client->drop_reason) return;
    client->last_heard_ms = now_ms();

    if (msg->type == M_PING) return;
    if (msg->type == M_BYE) client->drop_reason = DROP_BYE;
    else if (msg->type == M_HELLO && client->role != ROLE_UNKNOWN) send_welcome(slot);
    else handle_message(slot, msg);
}

static void read_datagrams(void) {
    struct sockaddr_in from;
    Msg msg;
    int result;

    while (world.stop_reason == RUNNING && (result = recv_msg(server_sock, &msg, &from)) >= 0)
        if (result == 1) handle_datagram(&msg, &from);
}

// раз в HEARTBEAT_MS сервер шлёт всем "я жив" и забывает тех, кто молчит дольше LINK_TIMEOUT_MS
static void check_heartbeats(void) {
    long now = now_ms();

    for (int slot = 0; slot <= highest_slot; slot++) {
        Client *client = &clients[slot];
        if (client->in_use && !client->drop_reason && now - client->last_heard_ms > LINK_TIMEOUT_MS)
            client->drop_reason = DROP_SILENT;
    }

    if (now - last_ping_ms < HEARTBEAT_MS) return;

    last_ping_ms = now;
    for (int slot = 0; slot <= highest_slot; slot++) send_to(slot, M_PING, 0, 0, 0);
}

// сигналы:

static void on_signal(int sig) {
    int saved_errno = errno;

    if (sig == SIGUSR1) want_dump = 1;
    else if (sig == SIGUSR2) want_toggle = 1;
    else stop_signal = sig;

    ssize_t written = write(signal_pipe[1], "s", 1);
    (void)written;
    errno = saved_errno;
}

static void setup_signals(void) {
    if (pipe(signal_pipe) < 0) die("pipe");
    fcntl(signal_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(signal_pipe[1], F_SETFL, O_NONBLOCK);

    struct sigaction action = {0};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGUSR2, &action, NULL);
}

static void toggle_time_limit(void) {
    world.end_at = world.end_at ? 0 : time_now() + (world.limit ? world.limit : 1000);

    if (world.end_at) event_decision("время моделирования ограничено, остановка при t=%d", world.end_at);
    else event_decision("время моделирования не ограничено");
    notify_monitors(M_EV_TIME_LIMIT, world.end_at, 0, 0);
}

static void handle_signals(void) {
    char drained[64];
    while (read(signal_pipe[0], drained, sizeof(drained)) > 0) {
    }

    if (stop_signal) {
        world.stop_signal = stop_signal;
        request_stop(INTERRUPT);
    }

    if (want_dump) {
        want_dump = 0;
        print_state();
    }

    if (want_toggle) {
        want_toggle = 0;
        toggle_time_limit();
    }
}

// главный цикл:

static void serve_one_round(void) {
    fd_set watched;
    int max_fd = server_sock > signal_pipe[0] ? server_sock : signal_pipe[0];
    int wait_ms = world.tick < HEARTBEAT_MS ? world.tick : HEARTBEAT_MS;
    struct timeval timeout = {wait_ms / 1000, (wait_ms % 1000) * 1000};

    FD_ZERO(&watched);
    FD_SET(server_sock, &watched);
    FD_SET(signal_pipe[0], &watched);

    if (select(max_fd + 1, &watched, NULL, NULL, &timeout) < 0) {
        if (errno == EINTR) return;
        die("select");
    }

    if (FD_ISSET(signal_pipe[0], &watched)) handle_signals();
    if (FD_ISSET(server_sock, &watched)) read_datagrams();

    check_heartbeats();
    drop_closing_clients();

    if (world.end_at && time_now() >= world.end_at) request_stop(TIME_OUT);
    check_finish();
}

static void send_final_stats_to_monitors(void) {
    int end_time = world.end_time >= 0 ? world.end_time : time_now();
    int average_wait = world.entries ? world.wait_sum / world.entries : 0;

    notify_monitors(M_EV_FINAL_COUNTS, world.passed, world.left, world.groups);
    notify_monitors(M_EV_FINAL_TIMES, end_time, average_wait, world.wait_max);
    notify_monitors(M_EV_FINAL_OTHER, world.level_changes, world.violations, world.stop_signal);
}

static void shut_down(void) {
    send_final_stats_to_monitors();
    event_sent("все клиенты: модель остановлена (%s)", stop_reason(world.stop_reason));

    for (int slot = 0; slot <= highest_slot; slot++) send_to(slot, M_STOP, world.stop_reason, 0, 0);

    close(server_sock);
    print_final_report();
    model_close_log();
}

int main(int argc, char **argv) {
    if (argc < 3) fail("Использование: server <ip> <порт> [<файл_параметров>|-] [<лог>] (ip 0.0.0.0 – все интерфейсы)");

    const char *ip = argv[1];
    int port = parse_port(argv[2]);
    const char *params_path = argc > 3 ? argv[3] : "-";
    const char *log_path = argc > 4 ? argv[4] : "locks.log";

    // адрес занимается первым: если он занят, лог прошлого запуска не затирается
    server_sock = create_server_socket(ip, port);
    setup_signals();
    model_init(params_path, log_path);
    out("Сервер ждёт датаграммы на %s:%d (UDP), ждёт %d камер и %d ворот\n", ip, port, world.chambers_count, 2 * world.chambers_count);

    while (world.stop_reason == RUNNING) serve_one_round();

    shut_down();
    return world.stop_reason == FAILURE;
}
