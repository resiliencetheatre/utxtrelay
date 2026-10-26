/* Local console bridge. IPC v1 is documented in CONSOLE-IPC.md. */
#include "protocol.h"
#include "crypto.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RECORD 2048
#define HISTORY 100
#define QUEUE 128
static volatile sig_atomic_t stopping;
static int peer = -1, net = -1, subscribed;
static const char *room, *name;
static uint64_t epoch, event_id, session;
static uint32_t sequence = 1;
static double last_rx;
struct record { size_t len; char data[RECORD]; };
static struct record history[HISTORY], queue[QUEUE];
static unsigned hstart, hcount, qstart, qcount;
static void stop(int sig) { (void)sig; stopping = 1; }
static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void disconnect_ui(void) {
    if (peer >= 0) close(peer);
    peer = -1; subscribed = 0; qstart = qcount = 0;
}
static void enqueue(const struct record *r) {
    if (peer < 0) return;
    if (qcount == QUEUE) { disconnect_ui(); return; }
    queue[(qstart + qcount++) % QUEUE] = *r;
}
static void emit(const char *type, unsigned request, const char *body, int retain) {
    struct record r = {0};
    int n = snprintf(r.data, sizeof(r.data), "UX1 %u %llu %llu %s\n%s", request,
                     (unsigned long long)epoch,
                     (unsigned long long)(retain ? ++event_id : 0), type, body);
    if (n < 0 || n >= RECORD) return;
    r.len = (size_t)n;
    if (retain) {
        unsigned i;
        if (hcount < HISTORY) i = (hstart + hcount++) % HISTORY;
        else { i = hstart; hstart = (hstart + 1) % HISTORY; }
        history[i] = r;
    }
    if (!retain || subscribed) enqueue(&r);
}
static int online(void) { return net >= 0 && last_rx > 0 && now() - last_rx < 60; }
static void state(unsigned request) {
    char text[320];
    snprintf(text, sizeof(text), "%s @ %s | relay %s | %s | max %zu bytes", name, room,
             online() ? "responding" : "unconfirmed/offline",
             utxt_crypto_enabled() ? "encrypted" : "clear",
             utxt_crypto_enabled() ? utxt_crypto_max_plaintext() : (size_t)UTXT_MAX_BODY);
    emit("STATE", request, text, 0);
}
static int send_packet(uint8_t type, const char *target, const char *body, uint32_t *sent_seq) {
    if (net < 0) return -1;
    struct utxt_packet p;
    uint8_t wire[UTXT_MAX_PACKET]; size_t len;
    char error[160];
    utxt_packet_init(&p, type, sequence++, session, room, name, target, body);
    if (sent_seq) *sent_seq = p.seq;
    if ((type == UTXT_PKT_ROOM_MSG || type == UTXT_PKT_DIRECT_MSG) &&
        utxt_crypto_encrypt_packet(&p, body, error, sizeof(error))) return -1;
    if (utxt_build_packet(wire, sizeof(wire), &p, &len)) return -1;
    return send(net, wire, len, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}
static int connect_relay(const char *host, const char *port) {
    struct addrinfo hints = {0}, *list, *p;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &list)) return -1;
    int fd = -1;
    for (p = list; p; p = p->ai_next) {
        fd = socket(p->ai_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        if (!connect(fd, p->ai_addr, p->ai_addrlen)) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(list);
    return fd;
}
static int identity_valid(const char *s, size_t max) {
    size_t n = strlen(s);
    if (!n || n > max) return 0;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)s[i] <= 32 || (unsigned char)s[i] == 127) return 0;
    return 1;
}
/* Reject malformed UTF-8 and control characters (except body newlines/tabs). */
static int text_valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++, n, minimum;
        if (c < 128) { if (c < 32 && c != '\n' && c != '\t') return 0; if (c == 127) return 0; continue; }
        if (c >= 0xc2 && c <= 0xdf) { n = 1; minimum = 0x80; c &= 31; }
        else if (c >= 0xe0 && c <= 0xef) { n = 2; minimum = 0x800; c &= 15; }
        else if (c >= 0xf0 && c <= 0xf4) { n = 3; minimum = 0x10000; c &= 7; }
        else return 0;
        while (n--) { if ((*p & 0xc0) != 0x80) return 0; c = (c << 6) | (*p++ & 63); }
        if (c < minimum || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return 0;
    }
    return 1;
}
/* Parse bounded decimal fields without scanf overflow or sign acceptance. */
static int parse_header(const char *header, unsigned *request,
                        unsigned long long *epoch_out, unsigned long long *event_out,
                        char type[16]) {
    if (strncmp(header, "UX1 ", 4)) return -1;
    const char *p = header + 4;
    unsigned long long fields[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (*p < '0' || *p > '9') return -1;
        char *end;
        errno = 0;
        fields[i] = strtoull(p, &end, 10);
        if (errno || *end != ' ') return -1;
        p = end + 1;
    }
    size_t len = strlen(p);
    if (fields[0] > UINT32_MAX || !len || len > 15) return -1;
    for (size_t i = 0; i < len; ++i) if (p[i] < 'A' || p[i] > 'Z') return -1;
    *request = (unsigned)fields[0]; *epoch_out = fields[1]; *event_out = fields[2];
    memcpy(type, p, len + 1);
    return 0;
}
static void command(char *buf) {
    unsigned request; unsigned long long previous_epoch, previous_event;
    char type[16];
    char *newline = strchr(buf, '\n');
    if (!newline) { disconnect_ui(); return; }
    *newline = 0;
    if (parse_header(buf, &request, &previous_epoch, &previous_event, type)) {
        disconnect_ui(); return;
    }
    char *body = newline + 1;
    if (!strcmp(type, "RESUME")) {
        if (*body || subscribed) { disconnect_ui(); return; }
        subscribed = 1;
        state(request);
        if (previous_epoch == epoch && previous_event > event_id) previous_event = 0;
        uint64_t oldest = event_id - hcount + 1;
        if (previous_epoch == epoch && previous_event + 1 < oldest)
            emit("GAP", 0, "Some chat history expired while the UI was disconnected", 0);
        for (unsigned i = 0; i < hcount; ++i) {
            if (previous_epoch != epoch || oldest + i > previous_event)
                enqueue(&history[(hstart + i) % HISTORY]);
        }
        return;
    }
    if (!subscribed || !request || previous_epoch || previous_event) {
        emit("ERROR", request, "RESUME required; commands require a nonzero request ID and zero cursors", 0); return;
    }
    if (!strcmp(type, "STATE") && !*body) { state(request); return; }
    if (!strcmp(type, "SECRET")) {
        char error[160] = "Unable to derive encryption key";
        if (!*body) utxt_crypto_clear();
        else if (strlen(body) > 1024 || !text_valid(body) || utxt_crypto_set_secret(body, room, error, sizeof(error))) {
            emit("ERROR", request, error, 0); return;
        }
        emit("OK", request, "Encryption setting updated", 0); state(0); return;
    }
    if (!strcmp(type, "WHO") && !*body) {
        if (send_packet(UTXT_PKT_WHO, "", "", NULL)) emit("ERROR", request, "Unable to query relay", 0);
        else emit("OK", request, "Participant query submitted", 0);
        return;
    }
    const char *target = "";
    uint8_t pkt_type = UTXT_PKT_ROOM_MSG;
    if (!strcmp(type, "DIRECT")) {
        char *sep = strchr(body, '\n');
        if (!sep) { emit("ERROR", request, "DIRECT requires target and body", 0); return; }
        *sep = 0; target = body; body = sep + 1; pkt_type = UTXT_PKT_DIRECT_MSG;
        if (!identity_valid(target, UTXT_MAX_TARGET) || !text_valid(target)) {
            emit("ERROR", request, "Invalid direct-message target", 0); return;
        }
    } else if (strcmp(type, "SEND")) {
        emit("ERROR", request, "Unknown command", 0); return;
    }
    size_t limit = utxt_crypto_enabled() ? utxt_crypto_max_plaintext() : UTXT_MAX_BODY;
    if (!*body || strlen(body) > limit || !text_valid(body)) {
        emit("ERROR", request, "Invalid UTF-8, empty message, or message exceeds byte limit", 0); return;
    }
    if (!online()) { emit("ERROR", request, "Relay is unconfirmed/offline; message was not sent", 0); return; }
    uint32_t seq;
    if (send_packet(pkt_type, target, body, &seq)) {
        emit("ERROR", request, "Network submission failed; delivery unknown", 0); return;
    }
    char text[1400];
    snprintf(text, sizeof(text), "[%s; submitted #%u] %s%s%s: %s",
             utxt_crypto_enabled() ? "encrypted" : "clear", seq, name,
             *target ? " -> " : "", target, body);
    emit("CHAT", request, text, 1);
    emit("OK", request, "Submitted to network (delivery is not acknowledged)", 0);
}
static void receive_network(void) {
    uint8_t wire[UTXT_MAX_PACKET];
    ssize_t n = recv(net, wire, sizeof(wire), MSG_DONTWAIT | MSG_TRUNC);
    if (n < 0) return;
    struct utxt_packet p; char error[160];
    if (n > (ssize_t)sizeof(wire) || utxt_parse_packet(wire, (size_t)n, &p, error, sizeof(error))) return;
    if (strcmp(p.room, room) || !identity_valid(p.name, UTXT_MAX_NAME) || !text_valid(p.name) ||
        strlen(p.body) != p.body_len || strlen(p.name) != p.name_len || strlen(p.room) != p.room_len ||
        strlen(p.target) != p.target_len || !text_valid(p.target)) return;
    if ((p.type == UTXT_PKT_DIRECT_MSG || p.type == UTXT_PKT_WHO_REPLY || p.type == UTXT_PKT_ERROR) && strcmp(p.target, name)) return;
    if (p.type != UTXT_PKT_ROOM_MSG && p.type != UTXT_PKT_DIRECT_MSG && p.type != UTXT_PKT_WHO_REPLY && p.type != UTXT_PKT_ERROR) return;
    last_rx = now();
    if (p.type == UTXT_PKT_WHO_REPLY) {
        if (text_valid(p.body)) emit("PEERS", 0, p.body, 0);
        state(0); return;
    }
    if (p.type == UTXT_PKT_ERROR) {
        char text[1100];
        snprintf(text, sizeof(text), "Relay error for packet #%u: %s", p.seq, p.body);
        if (text_valid(text)) emit("NOTICE", 0, text, 1);
        return;
    }
    /* A direct message to ourselves is already represented by the local submission. */
    if (p.session == session) return;
    char plain[UTXT_MAX_BODY + 1]; const char *body = p.body;
    if (p.flags & UTXT_FLAG_ENCRYPTED) {
        if (utxt_crypto_decrypt_packet(&p, plain, sizeof(plain))) body = "<unable to decrypt: missing/wrong secret or damaged message>";
        else body = plain;
    }
    if (!text_valid(body)) body = "<invalid UTF-8 message>";
    char text[1400];
    snprintf(text, sizeof(text), "[%s%s] %s: %s", p.flags & UTXT_FLAG_ENCRYPTED ? "encrypted" : "clear",
             p.type == UTXT_PKT_DIRECT_MSG ? "; direct" : "", p.name, body);
    emit("CHAT", 0, text, 1);
    sodium_memzero(plain, sizeof(plain));
}
static int notify_ready(void) {
    const char *path = getenv("NOTIFY_SOCKET");
    if (!path) return 0;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    strcpy(addr.sun_path, path);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
    if (*path == '@') { addr.sun_path[0] = 0; --len; }
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int ok = sendto(fd, "READY=1", 7, MSG_NOSIGNAL, (struct sockaddr *)&addr, len) == 7;
    close(fd); return ok ? 0 : -1;
}
int main(int argc, char **argv) {
    const char *host = NULL, *port = "5555", *path = "/run/utxtrelay/console.sock";
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help")) {
            puts("utxtrelay-console-client -s HOST -p PORT -n NAME -r ROOM [--socket PATH]"); return 0;
        }
        if (i + 1 == argc) { fprintf(stderr, "Missing option value\n"); return 1; }
        const char *opt = argv[i], *value = argv[++i];
        if (!strcmp(opt, "-s")) host = value;
        else if (!strcmp(opt, "-p")) port = value;
        else if (!strcmp(opt, "-n")) name = value;
        else if (!strcmp(opt, "-r")) room = value;
        else if (!strcmp(opt, "--socket")) path = value;
        else { fprintf(stderr, "Unknown option: %s\n", opt); return 1; }
    }
    if (!host || !*host || !name || !room || !identity_valid(name, UTXT_MAX_NAME) ||
        !identity_valid(room, UTXT_MAX_ROOM) || !text_valid(name) || !text_valid(room) || utxt_crypto_init()) {
        fprintf(stderr, "Supply -s HOST -n NAME -r ROOM (names/rooms must be nonempty, without whitespace)\n"); return 1;
    }
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path) || *path != '/') return 1;
    strcpy(addr.sun_path, path);
    char lockpath[160]; snprintf(lockpath, sizeof(lockpath), "%s.lock", path);
    int lock = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) { perror("socket lock"); return 1; }
    struct stat st;
    if (!lstat(path, &st)) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) { fprintf(stderr, "Refusing to replace socket path\n"); return 1; }
        if (unlink(path)) return 1;
    } else if (errno != ENOENT) return 1;
    umask(0077);
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) || listen(listener, 4)) { perror("listen"); return 1; }
    signal(SIGTERM, stop); signal(SIGINT, stop);
    epoch = utxt_random_u64(); if (!epoch) epoch = 1;
    session = epoch;
    if (notify_ready()) { fprintf(stderr, "Unable to notify service manager\n"); unlink(path); return 1; }
    double retry = 0, heartbeat = 0, status_due = 0, accepted_at = 0, connected_at = 0;
    while (!stopping) {
        double t = now();
        if (net < 0 && t >= retry) {
            net = connect_relay(host, port); retry = now() + 5;
            if (net >= 0) { connected_at = now(); send_packet(UTXT_PKT_HELLO, "", "", NULL); heartbeat = 0; }
        }
        if (net >= 0 && t >= heartbeat) {
            send_packet(UTXT_PKT_HEARTBEAT, "", "", NULL);
            send_packet(UTXT_PKT_WHO, "", "", NULL); heartbeat = t + 20;
        }
        if (net >= 0 && !online() && t >= retry) {
            /* Resolve DNS again after prolonged silence (including address changes). */
            if (t - (last_rx > 0 ? last_rx : connected_at) >= 60) { close(net); net = -1; last_rx = 0; }
            retry = t + 5;
        }
        if (t >= status_due) { if (subscribed) state(0); status_due = t + 5; }
        if (peer >= 0 && !subscribed && t - accepted_at > 5) disconnect_ui();
        struct pollfd fds[3] = {{listener, POLLIN, 0}, {net, POLLIN, 0}, {peer, POLLIN | (qcount ? POLLOUT : 0), 0}};
        int rc = poll(fds, 3, 100);
        if (rc < 0) { if (errno == EINTR) continue; break; }
        if (fds[0].revents & POLLIN) {
            int fd = accept(listener, NULL, NULL);
            if (fd >= 0) {
                if (peer >= 0) close(fd);
                else { peer = fd; fcntl(fd, F_SETFL, O_NONBLOCK); fcntl(fd, F_SETFD, FD_CLOEXEC); accepted_at = now(); }
            }
        }
        if (fds[1].revents & POLLIN) receive_network();
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            close(net); net = -1; last_rx = 0; retry = now() + 5;
        }
        if (peer >= 0 && fds[2].fd == peer && (fds[2].revents & POLLIN)) {
            char buf[RECORD + 1];
            ssize_t n = recv(peer, buf, RECORD, MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) { /* retry */ }
            else if (n <= 0 || n > RECORD || memchr(buf, 0, (size_t)n)) disconnect_ui();
            else { buf[n] = 0; command(buf); }
            sodium_memzero(buf, sizeof(buf));
        }
        if (peer >= 0 && fds[2].fd == peer && (fds[2].revents & (POLLERR | POLLHUP | POLLNVAL))) disconnect_ui();
        for (unsigned i = 0; peer >= 0 && qcount && i < 16; ++i) {
            struct record *r = &queue[qstart];
            ssize_t n = send(peer, r->data, r->len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            if (n != (ssize_t)r->len) { disconnect_ui(); break; }
            qstart = (qstart + 1) % QUEUE; --qcount;
        }
    }
    send_packet(UTXT_PKT_BYE, "", "", NULL);
    disconnect_ui(); if (net >= 0) close(net);
    close(listener); unlink(path); close(lock); utxt_crypto_clear();
    sodium_memzero(history, sizeof(history)); sodium_memzero(queue, sizeof(queue));
    return 0;
}
