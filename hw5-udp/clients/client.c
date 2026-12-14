#include "client.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define JOIN_ATTEMPTS 25
#define JOIN_WAIT_MS 200 // столько ждём ответа на M_HELLO, потом отправляем его снова

static int server_sock = -1;
static volatile sig_atomic_t joined; // сервер принял клиента: при завершении нужно отправить M_BYE
static int tick_ms = 1;
static char client_name[64] = "клиент";
static void (*stop_handler)(int reason);

// модельное время: последнее время от сервера плюс прошедшее с тех пор локально
static int synced_time;
static long synced_at_ms;

static void sync_time(int server_time) {
    synced_time = server_time;
    synced_at_ms = now_ms();
}

int client_time_now(void) {
    return synced_time + (int)((now_ms() - synced_at_ms) / tick_ms);
}

void client_set_name(const char *format, ...) {
    va_list args;

    va_start(args, format);
    vsnprintf(client_name, sizeof(client_name), format, args);
    va_end(args);
}

void client_on_stop(void (*handler)(int reason)) {
    stop_handler = handler;
}

void client_say(const char *format, ...) {
    va_list args;

    printf("[t=%4d] %s: ", client_time_now(), client_name);
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

// уход клиента:

static void say_goodbye(void) {
    if (joined) send_msg(server_sock, NULL, M_BYE, 0, 0, 0, 0);
}

// без M_BYE сервер заметил бы уход клиента только через LINK_TIMEOUT_MS тишины
static void on_terminate_signal(int sig) {
    say_goodbye();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void catch_terminate_signal(int sig) {
    struct sigaction previous;

    // запущенный скриптом в фоне клиент игнорирует Ctrl+C – так и оставляем
    sigaction(sig, NULL, &previous);
    if (previous.sa_handler == SIG_IGN) return;

    struct sigaction action = {0};
    action.sa_handler = on_terminate_signal;
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, NULL);
}

static void lose_server(const char *why) __attribute__((noreturn));
static void lose_server(const char *why) {
    joined = 0;
    client_say("связь с сервером потеряна: %s", why);
    exit(1);
}

// "я жив": отдельный поток, потому что основной может долго спать (ворота открываются, судно входит)
static void *send_heartbeats(void *unused) {
    (void)unused;

    while (1) {
        msleep(HEARTBEAT_MS);
        send_msg(server_sock, NULL, M_PING, 0, 0, 0, 0);
    }

    return NULL;
}

static void start_heartbeats(void) {
    pthread_t heartbeat_thread;

    if (pthread_create(&heartbeat_thread, NULL, send_heartbeats, NULL) != 0) fail("Не удалось запустить поток M_PING");
    pthread_detach(heartbeat_thread);
}

// подключение:

// 1 – на сокете есть что читать (датаграмма или ошибка), 0 – за timeout_ms ничего не пришло
static int wait_readable(int timeout_ms) {
    struct pollfd watched = {server_sock, POLLIN, 0};
    int ready;

    do {
        ready = poll(&watched, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);

    return ready > 0;
}

static Msg accept_welcome(const Msg *reply) {
    if (reply->type == M_REJECT) {
        fprintf(stderr, "%s: сервер отказал в подключении: %s\n", client_name, reject_reason(reply->arg1));
        exit(1);
    }

    tick_ms = reply->arg3 > 0 ? reply->arg3 : 1;
    sync_time(reply->time);

    joined = 1;
    atexit(say_goodbye);
    catch_terminate_signal(SIGINT);
    catch_terminate_signal(SIGTERM);
    catch_terminate_signal(SIGHUP);
    start_heartbeats();
    return *reply;
}

// Соединения в UDP нет: клиент шлёт M_HELLO, пока не получит ответ.
// Сервер мог ещё не запуститься – тогда ответа нет или recv вернёт ошибку (ECONNREFUSED).
Msg client_join(const char *host, int port, int role, int arg2, int arg3) {
    server_sock = open_client_socket(host, port);

    for (int attempt = 0; attempt < JOIN_ATTEMPTS; attempt++) {
        long sent_at = now_ms();
        Msg reply;

        send_msg(server_sock, NULL, M_HELLO, role, arg2, arg3, 0);

        if (wait_readable(JOIN_WAIT_MS) && recv_msg(server_sock, &reply, NULL) == 1 &&
            (reply.type == M_WELCOME || reply.type == M_REJECT))
            return accept_welcome(&reply);

        long left_ms = JOIN_WAIT_MS - (now_ms() - sent_at);
        if (left_ms > 0) msleep(left_ms);
    }

    fprintf(stderr, "Сервер %s:%d не отвечает\n", host, port);
    exit(1);
}

// обмен сообщениями:

void client_send(int type, int arg1, int arg2, int arg3) {
    if (send_msg(server_sock, NULL, type, arg1, arg2, arg3, client_time_now()) < 0) lose_server("ошибка отправки");
}

Msg client_receive(void) {
    Msg msg;

    while (1) {
        if (!wait_readable(LINK_TIMEOUT_MS)) lose_server("сервер молчит слишком долго");

        int result = recv_msg(server_sock, &msg, NULL);
        if (result < 0) lose_server("сервер недоступен");
        if (result == 0) continue;

        sync_time(msg.time);

        // M_PING – сервер жив; повторный M_WELCOME – ответ на M_HELLO, отправленный ещё раз
        if (msg.type != M_PING && msg.type != M_WELCOME) break;
    }

    if (msg.type == M_STOP) {
        joined = 0; // сервер уже завершается, прощаться не нужно
        if (stop_handler) stop_handler(msg.arg1);
        else client_say("модель остановлена: %s", stop_reason(msg.arg1));
        close(server_sock);
        exit(0);
    }

    return msg;
}

Msg client_expect(int type) {
    Msg msg = client_receive();

    if (msg.type != type) {
        fprintf(stderr, "%s: неожиданное сообщение %d (ждали %d)\n", client_name, msg.type, type);
        exit(1);
    }

    return msg;
}

void client_sleep_ticks(int count) {
    msleep((long)count * tick_ms);
}
