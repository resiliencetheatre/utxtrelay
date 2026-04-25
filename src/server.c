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

#ifndef NI_MAXHOST
#define NI_MAXHOST 1025
#endif
#ifndef NI_MAXSERV
#define NI_MAXSERV 32
#endif

struct peer {
    int used;
    char room[UTXT_MAX_ROOM + 1];
    char name[UTXT_MAX_NAME + 1];
    uint64_t session;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    time_t last_seen;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "Usage: %s [-l addr] [-p port] [-t timeout] [-m max_peers] [-v]\n"
        "  -l addr       listen address, default 0.0.0.0\n"
        "  -p port       UDP port, default %s\n"
        "  -t seconds    peer timeout, default %d\n"
        "  -m count      max peers, default %d\n"
        "  -v            verbose\n",
        argv0, UTXT_DEFAULT_PORT, UTXT_DEFAULT_TIMEOUT_SEC, UTXT_DEFAULT_MAX_PEERS);
}

static void addr_to_string(const struct sockaddr_storage *addr, socklen_t addrlen, char *out, size_t outlen) {
    char host[NI_MAXHOST], serv[NI_MAXSERV];
    int rc = getnameinfo((const struct sockaddr *)addr, addrlen, host, sizeof(host), serv, sizeof(serv),
                         NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc == 0) snprintf(out, outlen, "%s:%s", host, serv);
    else snprintf(out, outlen, "?");
}

static int create_udp_socket(const char *listen_addr, const char *port) {
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;

    int rc = getaddrinfo(listen_addr, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        if (bind(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int find_peer(struct peer *peers, int max_peers, const char *room, const char *name, uint64_t session) {
    for (int i = 0; i < max_peers; i++) {
        if (peers[i].used && peers[i].session == session &&
            strcmp(peers[i].room, room) == 0 && strcmp(peers[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_peer_by_name(struct peer *peers, int max_peers, const char *room, const char *name) {
    for (int i = 0; i < max_peers; i++) {
        if (peers[i].used && strcmp(peers[i].room, room) == 0 && strcmp(peers[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int upsert_peer(struct peer *peers, int max_peers, const struct utxt_packet *pkt,
                       const struct sockaddr_storage *addr, socklen_t addrlen, time_t now) {
    int idx = find_peer(peers, max_peers, pkt->room, pkt->name, pkt->session);
    if (idx < 0) {
        for (int i = 0; i < max_peers; i++) {
            if (!peers[i].used) { idx = i; break; }
        }
    }
    if (idx < 0) return -1;

    peers[idx].used = 1;
    snprintf(peers[idx].room, sizeof(peers[idx].room), "%s", pkt->room);
    snprintf(peers[idx].name, sizeof(peers[idx].name), "%s", pkt->name);
    peers[idx].session = pkt->session;
    memcpy(&peers[idx].addr, addr, addrlen);
    peers[idx].addrlen = addrlen;
    peers[idx].last_seen = now;
    return idx;
}

static void expire_peers(struct peer *peers, int max_peers, time_t now, int timeout, int verbose) {
    for (int i = 0; i < max_peers; i++) {
        if (peers[i].used && now - peers[i].last_seen > timeout) {
            if (verbose) fprintf(stderr, "expired %s/%s\n", peers[i].room, peers[i].name);
            memset(&peers[i], 0, sizeof(peers[i]));
        }
    }
}

static void send_error(int fd, const struct sockaddr_storage *addr, socklen_t addrlen,
                       const struct utxt_packet *req, const char *msg) {
    struct utxt_packet out;
    utxt_packet_init(&out, UTXT_PKT_ERROR, req ? req->seq : 0, req ? req->session : 0,
                     req ? req->room : "", "server", req ? req->name : "", msg);
    uint8_t buf[UTXT_MAX_PACKET];
    size_t len = 0;
    if (utxt_build_packet(buf, sizeof(buf), &out, &len) == 0) {
        sendto(fd, buf, len, 0, (const struct sockaddr *)addr, addrlen);
    }
}

static void forward_packet(int fd, const struct utxt_packet *pkt, const struct peer *to) {
    uint8_t buf[UTXT_MAX_PACKET];
    size_t len = 0;
    if (utxt_build_packet(buf, sizeof(buf), pkt, &len) == 0) {
        sendto(fd, buf, len, 0, (const struct sockaddr *)&to->addr, to->addrlen);
    }
}

static void send_who_reply(int fd, struct peer *peers, int max_peers, int requester_idx, const struct utxt_packet *req) {
    char body[UTXT_MAX_BODY + 1];
    body[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < max_peers; i++) {
        if (!peers[i].used || strcmp(peers[i].room, req->room) != 0) continue;
        int n = snprintf(body + used, sizeof(body) - used, "%s%s", used ? " " : "", peers[i].name);
        if (n < 0 || (size_t)n >= sizeof(body) - used) break;
        used += (size_t)n;
    }
    struct utxt_packet out;
    utxt_packet_init(&out, UTXT_PKT_WHO_REPLY, req->seq, req->session, req->room, "server", req->name, body);
    forward_packet(fd, &out, &peers[requester_idx]);
}

int main(int argc, char **argv) {
    const char *listen_addr = "0.0.0.0";
    const char *port = UTXT_DEFAULT_PORT;
    int timeout = UTXT_DEFAULT_TIMEOUT_SEC;
    int max_peers = UTXT_DEFAULT_MAX_PEERS;
    int verbose = 0;

    int opt;
    while ((opt = getopt(argc, argv, "l:p:t:m:vh")) != -1) {
        switch (opt) {
        case 'l': listen_addr = optarg; break;
        case 'p': port = optarg; break;
        case 't': timeout = atoi(optarg); break;
        case 'm': max_peers = atoi(optarg); break;
        case 'v': verbose++; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 1;
        }
    }
    if (max_peers <= 0 || timeout <= 0) {
        fprintf(stderr, "invalid max_peers or timeout\n");
        return 1;
    }

    struct peer *peers = calloc((size_t)max_peers, sizeof(*peers));
    if (!peers) { perror("calloc"); return 1; }

    int fd = create_udp_socket(listen_addr, port);
    if (fd < 0) { perror("bind"); free(peers); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    fprintf(stderr, "utxtrelay-server listening on %s:%s\n", listen_addr, port);

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (!g_stop) {
        int pr = poll(&pfd, 1, 1000);
        time_t now = time(NULL);
        expire_peers(peers, max_peers, now, timeout, verbose);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (pr == 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        uint8_t buf[UTXT_MAX_PACKET];
        struct sockaddr_storage src;
        socklen_t srclen = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &srclen);
        if (n <= 0) continue;

        struct utxt_packet pkt;
        char err[128];
        if (utxt_parse_packet(buf, (size_t)n, &pkt, err, sizeof(err)) != 0) {
            if (verbose) fprintf(stderr, "drop packet: %s\n", err);
            continue;
        }
        if (pkt.room_len == 0 || pkt.name_len == 0 || pkt.session == 0) {
            send_error(fd, &src, srclen, &pkt, "missing room, name, or session");
            continue;
        }

        int idx = upsert_peer(peers, max_peers, &pkt, &src, srclen, now);
        if (idx < 0) {
            send_error(fd, &src, srclen, &pkt, "server peer table full");
            continue;
        }

        if (verbose >= 2) {
            char a[1100]; addr_to_string(&src, srclen, a, sizeof(a));
            fprintf(stderr, "rx type=%u room=%s name=%s from=%s\n", pkt.type, pkt.room, pkt.name, a);
        }

        if (pkt.type == UTXT_PKT_HELLO || pkt.type == UTXT_PKT_HEARTBEAT) {
            continue;
        } else if (pkt.type == UTXT_PKT_BYE) {
            memset(&peers[idx], 0, sizeof(peers[idx]));
            continue;
        } else if (pkt.type == UTXT_PKT_WHO) {
            send_who_reply(fd, peers, max_peers, idx, &pkt);
            continue;
        } else if (pkt.type == UTXT_PKT_ROOM_MSG) {
            for (int i = 0; i < max_peers; i++) {
                if (!peers[i].used) continue;
                if (i == idx) continue;
                if (strcmp(peers[i].room, pkt.room) != 0) continue;
                forward_packet(fd, &pkt, &peers[i]);
            }
        } else if (pkt.type == UTXT_PKT_DIRECT_MSG) {
            if (pkt.target_len == 0) {
                send_error(fd, &src, srclen, &pkt, "missing target");
                continue;
            }
            int to = find_peer_by_name(peers, max_peers, pkt.room, pkt.target);
            if (to < 0) {
                send_error(fd, &src, srclen, &pkt, "target not found");
                continue;
            }
            forward_packet(fd, &pkt, &peers[to]);
        } else {
            send_error(fd, &src, srclen, &pkt, "unknown packet type");
        }
    }

    close(fd);
    free(peers);
    return 0;
}
