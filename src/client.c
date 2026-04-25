#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "Usage: %s -s server [-p port] -n name -r room [-i heartbeat]\n"
        "  -s host       server hostname or IP\n"
        "  -p port       UDP port, default %s\n"
        "  -n name       local nickname, max %d bytes\n"
        "  -r room       room name, max %d bytes\n"
        "  -i seconds    heartbeat interval, default %d\n"
        "\n"
        "Interactive commands:\n"
        "  text              send room message\n"
        "  /msg NAME text    send direct message\n"
        "  /who              ask server for visible names in room\n"
        "  /quit             exit\n",
        argv0, UTXT_DEFAULT_PORT, UTXT_MAX_NAME, UTXT_MAX_ROOM, UTXT_DEFAULT_HEARTBEAT_SEC);
}

static int connect_udp(const char *host, const char *port) {
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_packet(int fd, uint8_t type, uint32_t *seq, uint64_t session,
                       const char *room, const char *name, const char *target, const char *body) {
    struct utxt_packet pkt;
    utxt_packet_init(&pkt, type, (*seq)++, session, room, name, target ? target : "", body ? body : "");
    uint8_t buf[UTXT_MAX_PACKET];
    size_t len = 0;
    if (utxt_build_packet(buf, sizeof(buf), &pkt, &len) != 0) return -1;
    ssize_t n = send(fd, buf, len, 0);
    return n == (ssize_t)len ? 0 : -1;
}

static void trim_newline(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static void handle_rx(int fd) {
    uint8_t buf[UTXT_MAX_PACKET];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return;
    struct utxt_packet pkt;
    char err[128];
    if (utxt_parse_packet(buf, (size_t)n, &pkt, err, sizeof(err)) != 0) {
        fprintf(stderr, "received invalid packet: %s\n", err);
        return;
    }

    switch (pkt.type) {
    case UTXT_PKT_ROOM_MSG:
        printf("[%s] %s: %s\n", pkt.room, pkt.name, pkt.body);
        break;
    case UTXT_PKT_DIRECT_MSG:
        printf("[dm] %s: %s\n", pkt.name, pkt.body);
        break;
    case UTXT_PKT_WHO_REPLY:
        printf("[who %s] %s\n", pkt.room, pkt.body_len ? pkt.body : "no peers visible");
        break;
    case UTXT_PKT_ERROR:
        fprintf(stderr, "[server error] %s\n", pkt.body);
        break;
    default:
        printf("[packet type %u] %s: %s\n", pkt.type, pkt.name, pkt.body);
        break;
    }
    fflush(stdout);
}

static void handle_stdin(int fd, uint32_t *seq, uint64_t session, const char *room, const char *name) {
    char line[UTXT_MAX_BODY + 128];
    if (!fgets(line, sizeof(line), stdin)) {
        g_stop = 1;
        return;
    }
    trim_newline(line);
    if (line[0] == '\0') return;

    if (strcmp(line, "/quit") == 0) {
        send_packet(fd, UTXT_PKT_BYE, seq, session, room, name, "", "");
        g_stop = 1;
        return;
    }
    if (strcmp(line, "/who") == 0) {
        if (send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "") != 0) perror("send");
        return;
    }
    if (strncmp(line, "/msg ", 5) == 0) {
        char *target = line + 5;
        while (*target == ' ') target++;
        char *body = strchr(target, ' ');
        if (!body) {
            fprintf(stderr, "usage: /msg NAME text\n");
            return;
        }
        *body++ = '\0';
        while (*body == ' ') body++;
        if (!*target || !*body) {
            fprintf(stderr, "usage: /msg NAME text\n");
            return;
        }
        if (send_packet(fd, UTXT_PKT_DIRECT_MSG, seq, session, room, name, target, body) != 0) perror("send");
        return;
    }

    if (send_packet(fd, UTXT_PKT_ROOM_MSG, seq, session, room, name, "", line) != 0) perror("send");
}

int main(int argc, char **argv) {
    const char *host = NULL;
    const char *port = UTXT_DEFAULT_PORT;
    const char *name = NULL;
    const char *room = NULL;
    int heartbeat = UTXT_DEFAULT_HEARTBEAT_SEC;

    int opt;
    while ((opt = getopt(argc, argv, "s:p:n:r:i:h")) != -1) {
        switch (opt) {
        case 's': host = optarg; break;
        case 'p': port = optarg; break;
        case 'n': name = optarg; break;
        case 'r': room = optarg; break;
        case 'i': heartbeat = atoi(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 1;
        }
    }

    if (!host || !name || !room || heartbeat <= 0 || strlen(name) > UTXT_MAX_NAME || strlen(room) > UTXT_MAX_ROOM) {
        usage(argv[0]);
        return 1;
    }

    int fd = connect_udp(host, port);
    if (fd < 0) { perror("connect_udp"); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    uint64_t session = utxt_random_u64();
    uint32_t seq = 1;

    if (send_packet(fd, UTXT_PKT_HELLO, &seq, session, room, name, "", "") != 0) {
        perror("send hello");
        close(fd);
        return 1;
    }

    fprintf(stderr, "connected to %s:%s as %s in room %s, session=%016llx\n",
            host, port, name, room, (unsigned long long)session);
    fprintf(stderr, "type text, /msg NAME text, /who, or /quit\n");

    struct pollfd pfds[2];
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = STDIN_FILENO;
    pfds[1].events = POLLIN;

    time_t next_hb = time(NULL) + heartbeat;
    while (!g_stop) {
        time_t now = time(NULL);
        int timeout_ms = (int)((next_hb > now ? next_hb - now : 0) * 1000);
        int pr = poll(pfds, 2, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        now = time(NULL);
        if (now >= next_hb) {
            if (send_packet(fd, UTXT_PKT_HEARTBEAT, &seq, session, room, name, "", "") != 0) perror("send heartbeat");
            next_hb = now + heartbeat;
        }
        if (pr == 0) continue;
        if (pfds[0].revents & POLLIN) handle_rx(fd);
        if (pfds[1].revents & POLLIN) handle_stdin(fd, &seq, session, room, name);
    }

    close(fd);
    return 0;
}
