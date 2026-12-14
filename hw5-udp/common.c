#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

void die(const char *what) {
    perror(what);
    exit(1);
}

void fail(const char *what) {
    fprintf(stderr, "%s\n", what);
    exit(1);
}

long now_ms(void) {
    struct timespec moment;

    clock_gettime(CLOCK_MONOTONIC, &moment);
    return moment.tv_sec * 1000 + moment.tv_nsec / 1000000;
}

void msleep(long ms) {
    struct timespec pause = {ms / 1000, (ms % 1000) * 1000000};

    while (nanosleep(&pause, &pause) < 0 && errno == EINTR) {
    }
}

int parse_int(const char *text, int min, int max, const char *what) {
    char *end;
    long value = strtol(text, &end, 10);

    if (*text == '\0' || *end != '\0' || value < min || value > max) {
        fprintf(stderr, "Неверное значение '%s' для параметра '%s' (допустимо %d..%d)\n", text, what, min, max);
        exit(1);
    }

    return (int)value;
}

int parse_port(const char *text) {
    return parse_int(text, 1, 65535, "порт");
}

int create_server_socket(const char *ip, int port) {
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &address.sin_addr) != 1) {
        fprintf(stderr, "Неверный IP-адрес '%s' (пример: 192.168.1.10 или 0.0.0.0 – все интерфейсы)\n", ip);
        exit(1);
    }

    int server_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (server_sock < 0) die("socket");

    if (bind(server_sock, (struct sockaddr *)&address, sizeof(address)) < 0) {
        fprintf(stderr, "Не удалось занять адрес %s:%d: %s\n", ip, port, strerror(errno));
        if (errno == EADDRINUSE) fprintf(stderr, "Порт занят другой программой, укажите другой\n");
        if (errno == EADDRNOTAVAIL) fprintf(stderr, "У этой машины нет такого адреса, укажите свой IP или 0.0.0.0\n");
        exit(1);
    }

    // сервер вычитывает все пришедшие датаграммы за раз, пока recv не скажет "больше нет"
    fcntl(server_sock, F_SETFL, O_NONBLOCK);
    return server_sock;
}

int open_client_socket(const char *host, int port) {
    char port_text[16];
    struct addrinfo hints = {0}, *found;

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(port_text, sizeof(port_text), "%d", port);

    int error = getaddrinfo(host, port_text, &hints, &found);
    if (error != 0) {
        fprintf(stderr, "Не удалось найти адрес %s: %s\n", host, gai_strerror(error));
        exit(1);
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) die("socket");

    // для UDP connect только запоминает адрес сервера: дальше send/recv без адреса,
    // а датаграммы с чужих адресов ядро отбрасывает
    if (connect(sock, found->ai_addr, found->ai_addrlen) < 0) die("connect");

    freeaddrinfo(found);
    return sock;
}

int send_msg(int sock, const struct sockaddr_in *to, int type, int arg1, int arg2, int arg3, int time) {
    int32_t wire[5] = {htonl(type), htonl(arg1), htonl(arg2), htonl(arg3), htonl(time)};
    socklen_t to_size = to ? sizeof(*to) : 0;
    ssize_t sent;

    do {
        sent = sendto(sock, wire, WIRE_MSG_SIZE, 0, (const struct sockaddr *)to, to_size);
    } while (sent < 0 && errno == EINTR);

    return sent == (ssize_t)WIRE_MSG_SIZE ? 0 : -1;
}

int recv_msg(int sock, Msg *msg, struct sockaddr_in *from) {
    int32_t wire[5];
    socklen_t from_size = sizeof(*from);
    ssize_t got;

    do {
        got = recvfrom(sock, wire, sizeof(wire), 0, (struct sockaddr *)from, from ? &from_size : NULL);
    } while (got < 0 && errno == EINTR);

    if (got < 0) return -1;
    if (got != (ssize_t)WIRE_MSG_SIZE) return 0;

    msg->type = (int32_t)ntohl(wire[0]);
    msg->arg1 = (int32_t)ntohl(wire[1]);
    msg->arg2 = (int32_t)ntohl(wire[2]);
    msg->arg3 = (int32_t)ntohl(wire[3]);
    msg->time = (int32_t)ntohl(wire[4]);
    return 1;
}

const char *dir_name(int dir) {
    return dir == DIR_FORWARD ? "вперёд" : "назад";
}

const char *side_name(int side) {
    return side == SIDE_UPPER ? "верхние" : "нижние";
}

const char *reject_reason(int reason) {
    switch (reason) {
    case REJECT_BAD_ID: return "такого участника нет в модели";
    case REJECT_DUPLICATE: return "такой участник уже подключён";
    case REJECT_TOO_MANY_SHIPS: return "все суда модели уже сформированы";
    case REJECT_BAD_SHIP: return "неверные параметры судна";
    case REJECT_STOPPING: return "модель останавливается";
    default: return "неизвестная причина";
    }
}

const char *stop_reason(int reason) {
    switch (reason) {
    case ALL_DONE: return "все суда обработаны";
    case TIME_OUT: return "время моделирования вышло";
    case INTERRUPT: return "прервано пользователем";
    case FAILURE: return "аварийная остановка";
    default: return "неизвестная причина";
    }
}

const char *violation_text(int code) {
    switch (code) {
    case VIOLATION_ENTER_UNSAFE: return "судно входит при несовпадающем уровне или закрытых воротах";
    case VIOLATION_CAPACITY: return "вместимость камеры превышена";
    case VIOLATION_EXIT_UNSAFE: return "судно выходит при несовпадающем уровне или закрытых воротах";
    case VIOLATION_LEVEL_WITH_OPEN_GATES: return "уровень воды меняется при открытых воротах";
    case VIOLATION_GATE_OPEN_UNSAFE: return "ворота открываются при открытых противоположных или несовпадающем уровне";
    case VIOLATION_OPPOSITE_GATES_OPEN: return "противоположные ворота открыты одновременно";
    default: return "неизвестное нарушение";
    }
}
