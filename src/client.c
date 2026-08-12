#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#ifndef _XOPEN_SOURCE_EXTENDED
#define _XOPEN_SOURCE_EXTENDED 1
#endif

#include "protocol.h"
#include "crypto.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <netdb.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <stdarg.h>
#include <locale.h>
#include <limits.h>
#include <sodium.h>

#ifdef __linux__
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#endif

#ifdef HAVE_NCURSES
#include <wchar.h>
#include <wctype.h>
#if defined(__has_include)
#  if __has_include(<ncursesw/curses.h>)
#    include <ncursesw/curses.h>
#  else
#    include <curses.h>
#  endif
#else
#  include <curses.h>
#endif
#endif

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "Usage:\n"
        "  Relay mode:     %s -s server [-p port] -n name -r room [-i heartbeat] [-C]\n"
        "  Multicast LAN:  %s -L [-I iface] [-g group] [-p port] -n name -r room [-i heartbeat] [-C]\n"
        "  Black fiber:    %s -B -I iface -n name -r room [-i heartbeat] [-C]\n"
        "\n"
        "Options:\n"
        "  -s host       VPS relay server hostname or IP\n"
        "  -L            serverless IPv4 multicast LAN mode\n"
        "  -B            black fiber/raw Ethernet mode, Linux only, no IP required\n"
        "  -I iface      network interface for multicast or black fiber mode, e.g. eth0\n"
        "  -g group      multicast group, default 239.192.42.42\n"
        "  -p port       UDP port, default %s; ignored in black fiber mode\n"
        "  -n name       local nickname, max %d bytes\n"
        "  -r room       room name, max %d bytes\n"
        "  -i seconds    heartbeat interval, default %d\n"
        "  -C            ncurses full-screen UI, if built with ncurses\n"
        "  --curses      same as -C\n"
        "\n"
        "Interactive commands:\n"
        "  text              send room message\n"
        "  /msg NAME text    send direct message; in serverless modes this is UI-filtered, not private\n"
        "  /who              list visible names; server query in relay mode, local cache in serverless modes\n"
        "  /secret STRING    enable shared-secret encryption for messages\n"
        "  /secret off       disable encryption and erase the local key\n"
        "  /quit             exit\n",
        argv0, argv0, argv0, UTXT_DEFAULT_PORT, UTXT_MAX_NAME, UTXT_MAX_ROOM, UTXT_DEFAULT_HEARTBEAT_SEC);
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

#define UTXT_DEFAULT_MCAST_GROUP "239.192.42.42"

struct client_transport {
    int fd;
    int multicast;
    int blackfiber;
    struct sockaddr_storage dst;
    socklen_t dst_len;
    struct ip_mreq multicast_mreq;
};

static struct client_transport g_transport;
static int g_multicast_mode = 0;
static int g_blackfiber_mode = 0;
static uint64_t g_local_session = 0;
static const char *g_local_name = NULL;
static const char *g_local_room = NULL;
static char g_send_error[96];
static time_t g_last_peer_rx = 0;
static time_t g_last_mcast_rejoin = 0;


#define UTXT_ETHERTYPE 0x88B5

static int create_blackfiber_eth(const char *ifname, struct client_transport *tr) {
#ifndef __linux__
    (void)ifname;
    (void)tr;
    fprintf(stderr, "black fiber mode is supported only on Linux AF_PACKET sockets\n");
    return -1;
#else
    if (!ifname || !*ifname || !tr) return -1;

    int fd = socket(AF_PACKET, SOCK_DGRAM, htons(UTXT_ETHERTYPE));
    if (fd < 0) {
        perror("socket AF_PACKET");
        return -1;
    }

    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        perror("if_nametoindex");
        close(fd);
        return -1;
    }

    struct sockaddr_ll bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sll_family = AF_PACKET;
    bind_addr.sll_protocol = htons(UTXT_ETHERTYPE);
    bind_addr.sll_ifindex = (int)ifindex;

    if (bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        perror("bind AF_PACKET");
        close(fd);
        return -1;
    }

    struct sockaddr_ll dst;
    memset(&dst, 0, sizeof(dst));
    dst.sll_family = AF_PACKET;
    dst.sll_protocol = htons(UTXT_ETHERTYPE);
    dst.sll_ifindex = (int)ifindex;
    dst.sll_halen = ETH_ALEN;
    memset(dst.sll_addr, 0xff, ETH_ALEN);

    memset(tr, 0, sizeof(*tr));
    tr->fd = fd;
    tr->blackfiber = 1;
    memcpy(&tr->dst, &dst, sizeof(dst));
    tr->dst_len = sizeof(dst);
    return 0;
#endif
}

static int interface_ipv4_address(const char *ifname, struct in_addr *addr) {
    struct ifaddrs *ifas = NULL;
    if (!ifname || !*ifname || !addr) return -1;
    if (if_nametoindex(ifname) == 0 || getifaddrs(&ifas) != 0) return -1;

    int found = -1;
    for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET || strcmp(ifa->ifa_name, ifname) != 0)
            continue;
        *addr = ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
        found = 0;
        break;
    }
    freeifaddrs(ifas);
    return found;
}

static int create_multicast_udp(const char *group, const char *port, const char *ifname,
                                struct client_transport *tr) {
    if (!group || !port || !tr) return -1;

    struct in_addr group_addr;
    if (inet_pton(AF_INET, group, &group_addr) != 1) {
        fprintf(stderr, "invalid IPv4 multicast group: %s\n", group);
        return -1;
    }
    if (!IN_MULTICAST(ntohl(group_addr.s_addr))) {
        fprintf(stderr, "%s is not an IPv4 multicast address\n", group);
        return -1;
    }

    long port_l = strtol(port, NULL, 10);
    if (port_l <= 0 || port_l > 65535) {
        fprintf(stderr, "invalid UDP port: %s\n", port);
        return -1;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) != 0) {
        perror("setsockopt SO_REUSEADDR");
        close(fd);
        return -1;
    }
#ifdef SO_REUSEPORT
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons((uint16_t)port_l);

    if (bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        perror("bind multicast port");
        close(fd);
        return -1;
    }

    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr = group_addr;
    if (ifname) {
        if (interface_ipv4_address(ifname, &mreq.imr_interface) != 0) {
            fprintf(stderr, "interface %s has no usable IPv4 address\n", ifname);
            close(fd);
            return -1;
        }
    } else {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    }
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
        perror("setsockopt IP_ADD_MEMBERSHIP");
        close(fd);
        return -1;
    }

    unsigned char ttl = 1;
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) != 0) {
        perror("setsockopt IP_MULTICAST_TTL");
        close(fd);
        return -1;
    }

    if (ifname && setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
                             &mreq.imr_interface, sizeof(mreq.imr_interface)) != 0) {
        perror("setsockopt IP_MULTICAST_IF");
        close(fd);
        return -1;
    }

    /*
     * Keep loopback enabled. This makes same-host testing work; received
     * packets with our own session id are ignored by the client receive path.
     */
    unsigned char loop = 1;
    (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr = group_addr;
    dst.sin_port = htons((uint16_t)port_l);

    memset(tr, 0, sizeof(*tr));
    tr->fd = fd;
    tr->multicast = 1;
    tr->blackfiber = 0;
    tr->multicast_mreq = mreq;
    memcpy(&tr->dst, &dst, sizeof(dst));
    tr->dst_len = sizeof(dst);
    return 0;
}

static int multicast_rejoin(struct client_transport *tr) {
    if (!tr || !tr->multicast) return -1;
    /* Rate-limit retries even when the kernel rejects the refresh. */
    g_last_mcast_rejoin = time(NULL);
    (void)setsockopt(tr->fd, IPPROTO_IP, IP_DROP_MEMBERSHIP,
                     &tr->multicast_mreq, sizeof(tr->multicast_mreq));
    if (setsockopt(tr->fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                   &tr->multicast_mreq, sizeof(tr->multicast_mreq)) != 0 && errno != EADDRINUSE)
        return -1;
    return 0;
}

static int multicast_membership_unhealthy(time_t now, int heartbeat) {
    int threshold = heartbeat * 4;
    if (threshold < 60) threshold = 60;
    time_t reference = g_last_peer_rx > g_last_mcast_rejoin ? g_last_peer_rx : g_last_mcast_rejoin;
    return g_multicast_mode && now - reference >= threshold;
}

static int create_relay_udp(const char *host, const char *port, struct client_transport *tr) {
    int fd = connect_udp(host, port);
    if (fd < 0) return -1;
    memset(tr, 0, sizeof(*tr));
    tr->fd = fd;
    tr->multicast = 0;
    tr->blackfiber = 0;
    tr->dst_len = 0;
    return 0;
}

static int transport_send(struct client_transport *tr, const uint8_t *buf, size_t len) {
    ssize_t n;
    if (tr->multicast || tr->blackfiber) {
        n = sendto(tr->fd, buf, len, 0, (struct sockaddr *)&tr->dst, tr->dst_len);
    } else {
        n = send(tr->fd, buf, len, 0);
    }
    return n == (ssize_t)len ? 0 : -1;
}


static int send_packet(int fd, uint8_t type, uint32_t *seq, uint64_t session,
                       const char *room, const char *name, const char *target, const char *body) {
    (void)fd;
    struct utxt_packet pkt;
    utxt_packet_init(&pkt, type, (*seq)++, session, room, name, target ? target : "", body ? body : "");
    g_send_error[0] = '\0';
    if ((type == UTXT_PKT_ROOM_MSG || type == UTXT_PKT_DIRECT_MSG) && utxt_crypto_enabled()) {
        if (utxt_crypto_encrypt_packet(&pkt, body ? body : "", g_send_error, sizeof(g_send_error)) != 0) {
            errno = EMSGSIZE;
            return -1;
        }
    }
    uint8_t buf[UTXT_MAX_PACKET];
    size_t len = 0;
    if (utxt_build_packet(buf, sizeof(buf), &pkt, &len) != 0) return -1;
    return transport_send(&g_transport, buf, len);
}

static void trim_newline(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static int parse_command_and_send(int fd, uint32_t *seq, uint64_t session,
                                  const char *room, const char *name,
                                  const char *line, char *errmsg, size_t errmsg_len) {
    if (errmsg && errmsg_len) errmsg[0] = '\0';
    if (!line || line[0] == '\0') return 0;

    if (strcmp(line, "/secret") == 0) {
        if (errmsg) snprintf(errmsg, errmsg_len, "encryption is %s (encrypted message maximum: %zu bytes)",
                            utxt_crypto_enabled() ? "enabled" : "disabled",
                            utxt_crypto_max_plaintext());
        return 3;
    }
    if (strncmp(line, "/secret ", 8) == 0) {
        const char *value = line + 8;
        while (*value == ' ') value++;
        if (strcmp(value, "off") == 0) {
            utxt_crypto_clear();
            if (errmsg) snprintf(errmsg, errmsg_len, "encryption disabled; key erased");
            return 3;
        }
        if (!*value) {
            if (errmsg) snprintf(errmsg, errmsg_len, "usage: /secret STRING or /secret off");
            return -1;
        }
        if (utxt_crypto_set_secret(value, room, errmsg, errmsg_len) != 0) return -1;
        if (errmsg) snprintf(errmsg, errmsg_len, "encryption enabled (maximum message: %zu bytes)",
                            utxt_crypto_max_plaintext());
        return 3;
    }

    if (strcmp(line, "/quit") == 0) {
        send_packet(fd, UTXT_PKT_BYE, seq, session, room, name, "", "");
        g_stop = 1;
        return 0;
    }
    if (strcmp(line, "/who") == 0) {
        if (send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "") != 0) {
            if (errmsg) snprintf(errmsg, errmsg_len, "send /who failed: %s", strerror(errno));
            return -1;
        }
        return 0;
    }
    if (strncmp(line, "/msg ", 5) == 0) {
        char tmp[UTXT_MAX_BODY + 128];
        snprintf(tmp, sizeof(tmp), "%s", line);
        char *target = tmp + 5;
        while (*target == ' ') target++;
        char *body = strchr(target, ' ');
        if (!body) {
            if (errmsg) snprintf(errmsg, errmsg_len, "usage: /msg NAME text");
            return -1;
        }
        *body++ = '\0';
        while (*body == ' ') body++;
        if (!*target || !*body) {
            if (errmsg) snprintf(errmsg, errmsg_len, "usage: /msg NAME text");
            return -1;
        }
        if (send_packet(fd, UTXT_PKT_DIRECT_MSG, seq, session, room, name, target, body) != 0) {
            if (errmsg) snprintf(errmsg, errmsg_len, "%s", g_send_error[0] ? g_send_error : "send direct failed");
            return -1;
        }
        return 1;
    }

    if (send_packet(fd, UTXT_PKT_ROOM_MSG, seq, session, room, name, "", line) != 0) {
        if (errmsg) snprintf(errmsg, errmsg_len, "%s", g_send_error[0] ? g_send_error : "send room failed");
        return -1;
    }
    return 2;
}

static int recv_packet(int fd, struct utxt_packet *pkt, char *err, size_t errlen) {
    uint8_t buf[UTXT_MAX_PACKET];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return -1;
    int rc = utxt_parse_packet(buf, (size_t)n, pkt, err, errlen);
    if (rc == 0 && g_multicast_mode && pkt->session != g_local_session &&
        (!g_local_room || !pkt->room[0] || strcmp(pkt->room, g_local_room) == 0))
        g_last_peer_rx = time(NULL);
    return rc;
}

static int packet_is_for_local_client(const struct utxt_packet *pkt) {
    if (!g_multicast_mode && !g_blackfiber_mode) return 1;

    if (pkt->session == g_local_session) return 0;
    if (g_local_room && pkt->room[0] && strcmp(pkt->room, g_local_room) != 0) return 0;

    if (pkt->type == UTXT_PKT_DIRECT_MSG) {
        if (!g_local_name || strcmp(pkt->target, g_local_name) != 0) return 0;
    }

    return 1;
}

static const char *message_body(const struct utxt_packet *pkt, char *out, size_t outlen,
                                const char **marker) {
    if (!(pkt->flags & UTXT_FLAG_ENCRYPTED)) {
        *marker = "[clear] ";
        return pkt->body;
    }
    int rc = utxt_crypto_decrypt_packet(pkt, out, outlen);
    *marker = "[encrypted] ";
    if (rc == 0) return out;
    return rc == -1 ? "<unable to decrypt: no secret configured>"
                    : "<unable to decrypt: incorrect secret or damaged message>";
}


static void plain_handle_rx(int fd) {
    struct utxt_packet pkt;
    char err[128];
    if (recv_packet(fd, &pkt, err, sizeof(err)) != 0) {
        fprintf(stderr, "received invalid packet: %s\n", err);
        return;
    }
    if (!packet_is_for_local_client(&pkt)) return;

    char plaintext[UTXT_MAX_BODY + 1];
    const char *marker = "";
    const char *body = (pkt.type == UTXT_PKT_ROOM_MSG || pkt.type == UTXT_PKT_DIRECT_MSG)
        ? message_body(&pkt, plaintext, sizeof(plaintext), &marker) : pkt.body;
    switch (pkt.type) {
    case UTXT_PKT_ROOM_MSG:
        printf("%s[%s] %s: %s\n", marker, pkt.room, pkt.name, body);
        break;
    case UTXT_PKT_DIRECT_MSG:
        printf("%s[dm] %s: %s\n", marker, pkt.name, body);
        break;
    case UTXT_PKT_WHO_REPLY:
        printf("[who %s] %s\n", pkt.room, pkt.body_len ? pkt.body : "no peers visible");
        break;
    case UTXT_PKT_HELLO:
        if (g_multicast_mode || g_blackfiber_mode) printf("[join] %s\n", pkt.name);
        break;
    case UTXT_PKT_BYE:
        if (g_multicast_mode || g_blackfiber_mode) printf("[leave] %s\n", pkt.name);
        break;
    case UTXT_PKT_HEARTBEAT:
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

static void plain_handle_stdin(int fd, uint32_t *seq, uint64_t session, const char *room, const char *name) {
    char line[UTXT_MAX_BODY + 128];
    if (!fgets(line, sizeof(line), stdin)) {
        g_stop = 1;
        return;
    }
    trim_newline(line);
    char errmsg[128];
    int rc = parse_command_and_send(fd, seq, session, room, name, line, errmsg, sizeof(errmsg));
    if (rc < 0) {
        fprintf(stderr, "%s\n", errmsg[0] ? errmsg : "command failed");
    } else if (rc == 3) {
        fprintf(stderr, "%s\n", errmsg);
        sodium_memzero(line, sizeof(line));
    } else if ((g_multicast_mode || g_blackfiber_mode) && rc == 1) {
        char *target = line + 5;
        while (*target == ' ') target++;
        char *body = strchr(target, ' ');
        if (body) {
            *body++ = '\0';
            while (*body == ' ') body++;
            printf("%s[dm -> %s] %s: %s\n", utxt_crypto_enabled() ? "[encrypted] " : "[clear] ", target, name, body);
            fflush(stdout);
        }
    } else if ((g_multicast_mode || g_blackfiber_mode) && rc == 2) {
        printf("%s[%s] %s: %s\n", utxt_crypto_enabled() ? "[encrypted] " : "[clear] ", room, name, line);
        fflush(stdout);
    }
}

static int run_plain_client(int fd, uint32_t *seq, uint64_t session,
                            const char *host, const char *port,
                            const char *room, const char *name, int heartbeat) {
    fprintf(stderr, "connected to %s:%s as %s in room %s, session=%016llx\n",
            host, port, name, room, (unsigned long long)session);
    fprintf(stderr, "type text, /msg NAME text, /secret STRING, /who, or /quit\n");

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
            return 1;
        }
        now = time(NULL);
        if (now >= next_hb) {
            if (send_packet(fd, UTXT_PKT_HEARTBEAT, seq, session, room, name, "", "") != 0) perror("send heartbeat");
            next_hb = now + heartbeat;
        }
        if (multicast_membership_unhealthy(now, heartbeat)) {
            if (multicast_rejoin(&g_transport) != 0) perror("rejoin multicast group");
            else {
                fprintf(stderr, "multicast peer traffic timed out; rejoined group\n");
                if (send_packet(fd, UTXT_PKT_HELLO, seq, session, room, name, "", "") != 0)
                    perror("send hello after multicast rejoin");
            }
        }
        if (pr == 0) continue;
        if (pfds[0].revents & POLLIN) plain_handle_rx(fd);
        if (pfds[1].revents & POLLIN) plain_handle_stdin(fd, seq, session, room, name);
    }
    return 0;
}

#ifdef HAVE_NCURSES
#define CHAT_HISTORY 512
#define CHAT_TEXT_MAX 1024
#define USERS_MAX 256
#define USER_NAME_MAX 48
#define INPUT_MAX UTXT_MAX_BODY
#define WHO_INTERVAL_SEC 30

struct chat_line {
    time_t ts;
    int is_system;
    int is_direct;
    char text[CHAT_TEXT_MAX];
};

struct tui_state {
    WINDOW *chat_win;
    WINDOW *users_win;
    WINDOW *input_win;
    int rows, cols;
    int chat_h, chat_w, users_w, input_h;
    int color;
    struct chat_line chat[CHAT_HISTORY];
    int chat_start;
    int chat_count;
    char users[USERS_MAX][USER_NAME_MAX];
    time_t user_seen[USERS_MAX];
    int user_count;
    wchar_t input_w[INPUT_MAX + 1];
    size_t input_len;      /* number of wide characters */
    size_t cursor_pos;     /* cursor position in wide characters */
    const char *room;
    const char *name;
};

static void tui_add_line(struct tui_state *t, int is_system, int is_direct, const char *fmt, ...) {
    int idx;
    if (t->chat_count < CHAT_HISTORY) {
        idx = (t->chat_start + t->chat_count) % CHAT_HISTORY;
        t->chat_count++;
    } else {
        idx = t->chat_start;
        t->chat_start = (t->chat_start + 1) % CHAT_HISTORY;
    }
    t->chat[idx].ts = time(NULL);
    t->chat[idx].is_system = is_system;
    t->chat[idx].is_direct = is_direct;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t->chat[idx].text, sizeof(t->chat[idx].text), fmt, ap);
    va_end(ap);
}

static int tui_find_user(struct tui_state *t, const char *name) {
    if (!name || !*name) return -1;
    for (int i = 0; i < t->user_count; i++) {
        if (strcmp(t->users[i], name) == 0) return i;
    }
    return -1;
}

static void tui_add_or_touch_user(struct tui_state *t, const char *name) {
    if (!name || !*name) return;
    int idx = tui_find_user(t, name);
    if (idx < 0) {
        if (t->user_count >= USERS_MAX) return;
        idx = t->user_count++;
        snprintf(t->users[idx], sizeof(t->users[idx]), "%s", name);
    }
    t->user_seen[idx] = time(NULL);
}

static void tui_remove_user(struct tui_state *t, const char *name) {
    int idx = tui_find_user(t, name);
    if (idx < 0) return;
    for (int i = idx; i + 1 < t->user_count; i++) {
        snprintf(t->users[i], sizeof(t->users[i]), "%s", t->users[i + 1]);
        t->user_seen[i] = t->user_seen[i + 1];
    }
    t->user_count--;
}

static void tui_expire_users(struct tui_state *t, int heartbeat) {
    if (!g_multicast_mode && !g_blackfiber_mode) return;
    time_t now = time(NULL);
    int timeout = heartbeat * 4;
    if (timeout < 60) timeout = 60;
    for (int i = 0; i < t->user_count; ) {
        if (strcmp(t->users[i], t->name) != 0 && t->user_seen[i] > 0 && now - t->user_seen[i] > timeout) {
            tui_remove_user(t, t->users[i]);
        } else {
            i++;
        }
    }
}


static void tui_destroy_windows(struct tui_state *t) {
    if (t->chat_win) { delwin(t->chat_win); t->chat_win = NULL; }
    if (t->users_win) { delwin(t->users_win); t->users_win = NULL; }
    if (t->input_win) { delwin(t->input_win); t->input_win = NULL; }
}

static int tui_layout(struct tui_state *t) {
    getmaxyx(stdscr, t->rows, t->cols);
    if (t->rows < 12 || t->cols < 50) return -1;

    tui_destroy_windows(t);
    t->input_h = 3;
    t->users_w = t->cols >= 90 ? 26 : 20;
    if (t->users_w > t->cols / 2) t->users_w = t->cols / 3;
    t->chat_h = t->rows - t->input_h;
    t->chat_w = t->cols - t->users_w;

    t->chat_win = newwin(t->chat_h, t->chat_w, 0, 0);
    t->users_win = newwin(t->chat_h, t->users_w, 0, t->chat_w);
    t->input_win = newwin(t->input_h, t->cols, t->chat_h, 0);
    if (!t->chat_win || !t->users_win || !t->input_win) return -1;

    scrollok(t->chat_win, FALSE);
    keypad(stdscr, TRUE);
    keypad(t->input_win, TRUE);
    return 0;
}

static int tui_mb_to_wc(const char *s, wchar_t *out, size_t outcap) {
    if (!s || !out || outcap == 0) return -1;

    mbstate_t st;
    memset(&st, 0, sizeof(st));
    const char *p = s;
    size_t n = mbsrtowcs(out, &p, outcap - 1, &st);
    if (n == (size_t)-1) {
        /* Fallback: keep byte-for-byte display for malformed input. */
        size_t i = 0;
        while (s[i] && i + 1 < outcap) {
            unsigned char c = (unsigned char)s[i];
            out[i] = (c >= 32 && c < 127) ? (wchar_t)c : L'?';
            i++;
        }
        out[i] = L'\0';
        return (int)i;
    }
    out[n] = L'\0';
    return (int)n;
}

static int tui_wc_cell_width(wchar_t wc) {
    int w = wcwidth(wc);
    return w > 0 ? w : 1;
}

static int tui_wrap_wide_line(const wchar_t *ws, size_t wlen, int max_cols,
                              size_t *starts, size_t *lens, int max_lines) {
    if (!ws || !starts || !lens || max_cols <= 0 || max_lines <= 0) return 0;
    if (wlen == 0) {
        starts[0] = 0;
        lens[0] = 0;
        return 1;
    }

    int count = 0;
    size_t pos = 0;
    while (pos < wlen && count < max_lines) {
        size_t start = pos;
        size_t last_space = (size_t)-1;
        int cols = 0;

        while (pos < wlen) {
            wchar_t wc = ws[pos];
            if (wc == L'\n' || wc == L'\r') break;
            int cw = tui_wc_cell_width(wc);
            if (cols > 0 && cols + cw > max_cols) break;
            if (iswspace(wc)) last_space = pos;
            cols += cw;
            pos++;
            if (cols >= max_cols) break;
        }

        size_t end = pos;
        if (end < wlen && ws[end] != L'\n' && ws[end] != L'\r' && last_space != (size_t)-1 && last_space >= start) {
            end = last_space;
            pos = last_space + 1;
            while (pos < wlen && iswspace(ws[pos]) && ws[pos] != L'\n' && ws[pos] != L'\r') pos++;
        }
        if (end == start && pos == start) {
            /* One very wide/unprintable character or max_cols too small. */
            pos++;
            end = pos;
        }
        starts[count] = start;
        lens[count] = end > start ? end - start : 0;
        count++;

        while (pos < wlen && (ws[pos] == L'\n' || ws[pos] == L'\r')) pos++;
    }
    return count;
}

static void tui_draw_chat_segment(WINDOW *win, int y, int x, const wchar_t *ws, size_t len, int max_cols) {
    int col = 0;
    wmove(win, y, x);
    for (size_t i = 0; i < len && col < max_cols; i++) {
        int cw = tui_wc_cell_width(ws[i]);
        if (col > 0 && col + cw > max_cols) break;
        waddnwstr(win, &ws[i], 1);
        col += cw;
    }
}

static void tui_draw_chat(struct tui_state *t) {
    werase(t->chat_win);
    box(t->chat_win, 0, 0);
    mvwprintw(t->chat_win, 0, 2, " room: %s ", t->room);

    int inner_h = t->chat_h - 2;
    int text_cols = t->chat_w - 10;
    if (text_cols < 4) text_cols = 4;

    struct render_line {
        int chat_idx;
        size_t start;
        size_t len;
        int first_segment;
    } lines[512];
    int line_count = 0;

    for (int c = 0; c < t->chat_count; c++) {
        int idx = (t->chat_start + c) % CHAT_HISTORY;
        wchar_t wtext[CHAT_TEXT_MAX + 1];
        int wlen_i = tui_mb_to_wc(t->chat[idx].text, wtext, sizeof(wtext) / sizeof(wtext[0]));
        if (wlen_i < 0) continue;
        size_t wlen = (size_t)wlen_i;

        size_t starts[128];
        size_t lens[128];
        int wrapped = tui_wrap_wide_line(wtext, wlen, text_cols, starts, lens, 128);
        for (int j = 0; j < wrapped; j++) {
            if (line_count >= (int)(sizeof(lines) / sizeof(lines[0]))) {
                memmove(lines, lines + 1, (sizeof(lines) - sizeof(lines[0])));
                line_count--;
            }
            lines[line_count].chat_idx = idx;
            lines[line_count].start = starts[j];
            lines[line_count].len = lens[j];
            lines[line_count].first_segment = (j == 0);
            line_count++;
        }
    }

    int first = 0;
    if (line_count > inner_h) first = line_count - inner_h;

    for (int row = 0; row < inner_h && first + row < line_count; row++) {
        struct render_line *rl = &lines[first + row];
        int idx = rl->chat_idx;
        char ts[16];
        struct tm tmv;
        localtime_r(&t->chat[idx].ts, &tmv);
        strftime(ts, sizeof(ts), "%H:%M", &tmv);

        if (t->color) {
            if (t->chat[idx].is_system) wattron(t->chat_win, COLOR_PAIR(2));
            else if (t->chat[idx].is_direct) wattron(t->chat_win, COLOR_PAIR(3));
        }

        if (rl->first_segment) mvwprintw(t->chat_win, row + 1, 1, "[%s] ", ts);
        else mvwprintw(t->chat_win, row + 1, 1, "       ");

        wchar_t wtext[CHAT_TEXT_MAX + 1];
        int wlen_i = tui_mb_to_wc(t->chat[idx].text, wtext, sizeof(wtext) / sizeof(wtext[0]));
        if (wlen_i >= 0) tui_draw_chat_segment(t->chat_win, row + 1, 8, wtext + rl->start, rl->len, text_cols);

        if (t->color) {
            if (t->chat[idx].is_system) wattroff(t->chat_win, COLOR_PAIR(2));
            else if (t->chat[idx].is_direct) wattroff(t->chat_win, COLOR_PAIR(3));
        }
    }
    wnoutrefresh(t->chat_win);
}

static void tui_draw_users(struct tui_state *t) {
    werase(t->users_win);
    box(t->users_win, 0, 0);
    mvwprintw(t->users_win, 0, 2, " participants ");
    int max_rows = t->chat_h - 2;
    for (int i = 0; i < t->user_count && i < max_rows; i++) {
        if (strcmp(t->users[i], t->name) == 0) {
            if (t->color) wattron(t->users_win, COLOR_PAIR(4));
            mvwprintw(t->users_win, i + 1, 1, "%.*s (you)", t->users_w - 8, t->users[i]);
            if (t->color) wattroff(t->users_win, COLOR_PAIR(4));
        } else {
            mvwprintw(t->users_win, i + 1, 1, "%.*s", t->users_w - 3, t->users[i]);
        }
    }
    if (t->user_count > max_rows) mvwprintw(t->users_win, t->chat_h - 1, 2, "+%d more", t->user_count - max_rows);
    wnoutrefresh(t->users_win);
}

static void tui_draw_input(struct tui_state *t) {
    werase(t->input_win);
    box(t->input_win, 0, 0);
    mvwprintw(t->input_win, 0, 2, " message [%s] ", utxt_crypto_enabled() ? "encrypted" : "clear");

    int avail = t->cols - 5;
    if (avail < 1) avail = 1;

    /* The editable line is stored as wchar_t, not UTF-8 bytes. */
    size_t start = 0;
    if ((int)t->cursor_pos >= avail) start = t->cursor_pos - (size_t)avail + 1;

    wchar_t visible[INPUT_MAX + 1];
    size_t vis_len = 0;
    int secret_input = t->input_len >= 8 && wcsncmp(t->input_w, L"/secret ", 8) == 0;
    while (start + vis_len < t->input_len && (int)vis_len < avail) {
        size_t input_pos = start + vis_len;
        visible[vis_len] = (secret_input && input_pos >= 8) ? L'*' : t->input_w[input_pos];
        vis_len++;
    }
    visible[vis_len] = L'\0';

    mvwaddstr(t->input_win, 1, 1, "> ");
    waddwstr(t->input_win, visible);
    wmove(t->input_win, 1, 3 + (int)(t->cursor_pos - start));
    wnoutrefresh(t->input_win);
}

static void tui_redraw(struct tui_state *t) {
    erase();
    if (tui_layout(t) != 0) {
        erase();
        mvprintw(0, 0, "Terminal too small: need at least 50x12");
        refresh();
        return;
    }
    tui_draw_chat(t);
    tui_draw_users(t);
    tui_draw_input(t);
    doupdate();
}

static void tui_update_users_from_body(struct tui_state *t, const char *body) {
    t->user_count = 0;
    char tmp[UTXT_MAX_BODY + 1];
    snprintf(tmp, sizeof(tmp), "%s", body ? body : "");
    char *save = NULL;
    for (char *tok = strtok_r(tmp, " \t\r\n", &save); tok && t->user_count < USERS_MAX; tok = strtok_r(NULL, " \t\r\n", &save)) {
        snprintf(t->users[t->user_count], sizeof(t->users[t->user_count]), "%s", tok);
        t->user_seen[t->user_count] = time(NULL);
        t->user_count++;
    }
}

static void tui_handle_rx(struct tui_state *t, int fd) {
    struct utxt_packet pkt;
    char err[128];
    if (recv_packet(fd, &pkt, err, sizeof(err)) != 0) {
        tui_add_line(t, 1, 0, "* invalid packet: %s", err);
        return;
    }
    if (!packet_is_for_local_client(&pkt)) return;

    char plaintext[UTXT_MAX_BODY + 1];
    const char *marker = "";
    const char *body = (pkt.type == UTXT_PKT_ROOM_MSG || pkt.type == UTXT_PKT_DIRECT_MSG)
        ? message_body(&pkt, plaintext, sizeof(plaintext), &marker) : pkt.body;
    switch (pkt.type) {
    case UTXT_PKT_ROOM_MSG:
        tui_add_line(t, 0, 0, "%s%s: %s", marker, pkt.name, body);
        break;
    case UTXT_PKT_DIRECT_MSG:
        tui_add_line(t, 0, 1, "%s[dm] %s: %s", marker, pkt.name, body);
        break;
    case UTXT_PKT_WHO_REPLY:
        tui_update_users_from_body(t, pkt.body);
        break;
    case UTXT_PKT_HELLO:
        if (g_multicast_mode || g_blackfiber_mode) {
            tui_add_or_touch_user(t, pkt.name);
            tui_add_line(t, 1, 0, "* %s joined", pkt.name);
        }
        break;
    case UTXT_PKT_HEARTBEAT:
        if (g_multicast_mode || g_blackfiber_mode) tui_add_or_touch_user(t, pkt.name);
        break;
    case UTXT_PKT_BYE:
        if (g_multicast_mode || g_blackfiber_mode) {
            tui_remove_user(t, pkt.name);
            tui_add_line(t, 1, 0, "* %s left", pkt.name);
        }
        break;
    case UTXT_PKT_WHO:
        if (g_multicast_mode || g_blackfiber_mode) tui_add_or_touch_user(t, pkt.name);
        break;
    case UTXT_PKT_ERROR:
        tui_add_line(t, 1, 0, "* server error: %s", pkt.body);
        break;
    default:
        tui_add_line(t, 1, 0, "* packet type %u from %s", pkt.type, pkt.name);
        break;
    }
}

static int tui_input_to_utf8(struct tui_state *t, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    out[0] = '\0';

    mbstate_t st;
    memset(&st, 0, sizeof(st));
    size_t pos = 0;

    for (size_t i = 0; i < t->input_len; i++) {
        char mb[MB_LEN_MAX];
        size_t n = wcrtomb(mb, t->input_w[i], &st);
        if (n == (size_t)-1 || n == 0 || n > sizeof(mb)) return -1;
        if (pos + n >= outsz) return -2;
        memcpy(out + pos, mb, n);
        pos += n;
    }
    out[pos] = '\0';
    return 0;
}

static void tui_clear_input(struct tui_state *t) {
    sodium_memzero(t->input_w, sizeof(t->input_w));
    t->input_len = 0;
    t->cursor_pos = 0;
}

static void tui_insert_wchar(struct tui_state *t, wint_t wch) {
    if (wch < 32 && wch != L'\t') return;
    if (t->input_len >= INPUT_MAX) return;

    memmove(t->input_w + t->cursor_pos + 1,
            t->input_w + t->cursor_pos,
            (t->input_len - t->cursor_pos + 1) * sizeof(t->input_w[0]));
    t->input_w[t->cursor_pos] = (wchar_t)wch;
    t->input_len++;
    t->cursor_pos++;
}

static void tui_backspace(struct tui_state *t) {
    if (t->cursor_pos == 0) return;
    memmove(t->input_w + t->cursor_pos - 1,
            t->input_w + t->cursor_pos,
            (t->input_len - t->cursor_pos + 1) * sizeof(t->input_w[0]));
    t->cursor_pos--;
    t->input_len--;
}

static void tui_delete(struct tui_state *t) {
    if (t->cursor_pos >= t->input_len) return;
    memmove(t->input_w + t->cursor_pos,
            t->input_w + t->cursor_pos + 1,
            (t->input_len - t->cursor_pos) * sizeof(t->input_w[0]));
    t->input_len--;
}

static void tui_submit(struct tui_state *t, int fd, uint32_t *seq, uint64_t session) {
    if (t->input_len == 0) return;

    char line[INPUT_MAX + 1];
    int conv = tui_input_to_utf8(t, line, sizeof(line));
    if (conv == -2) {
        tui_add_line(t, 1, 0, "* message is too long after UTF-8 encoding; shorten it");
        return;
    }
    if (conv != 0) {
        tui_add_line(t, 1, 0, "* could not convert input to UTF-8/local encoding");
        return;
    }

    tui_clear_input(t);

    char errmsg[160];
    int rc = parse_command_and_send(fd, seq, session, t->room, t->name, line, errmsg, sizeof(errmsg));
    if (rc < 0) {
        tui_add_line(t, 1, 0, "* %s", errmsg[0] ? errmsg : "command failed");
    } else if (rc == 3) {
        tui_add_line(t, 1, 0, "* %s", errmsg);
        sodium_memzero(line, sizeof(line));
    } else if (rc == 1) {
        const char *target = line + 5;
        while (*target == ' ') target++;
        const char *body = strchr(target, ' ');
        if (body) {
            char target_copy[UTXT_MAX_TARGET + 1];
            size_t n = (size_t)(body - target);
            if (n > UTXT_MAX_TARGET) n = UTXT_MAX_TARGET;
            memcpy(target_copy, target, n);
            target_copy[n] = '\0';
            while (*body == ' ') body++;
            tui_add_line(t, 0, 1, "%s[dm -> %s] %s: %s",
                         utxt_crypto_enabled() ? "[encrypted] " : "[clear] ", target_copy, t->name, body);
        }
    } else if (rc == 2) {
        tui_add_line(t, 0, 0, "%s%s: %s", utxt_crypto_enabled() ? "[encrypted] " : "[clear] ", t->name, line);
    }
}

static void tui_handle_wch(struct tui_state *t, wint_t wch, int is_keycode,
                           int fd, uint32_t *seq, uint64_t session) {
    if (is_keycode) {
        switch ((int)wch) {
        case KEY_ENTER:
            tui_submit(t, fd, seq, session);
            break;
        case KEY_LEFT:
            if (t->cursor_pos > 0) t->cursor_pos--;
            break;
        case KEY_RIGHT:
            if (t->cursor_pos < t->input_len) t->cursor_pos++;
            break;
        case KEY_HOME:
            t->cursor_pos = 0;
            break;
        case KEY_END:
            t->cursor_pos = t->input_len;
            break;
        case KEY_BACKSPACE:
            tui_backspace(t);
            break;
        case KEY_DC:
            tui_delete(t);
            break;
        case KEY_RESIZE:
            tui_redraw(t);
            break;
        case KEY_F(5):
            if (g_multicast_mode || g_blackfiber_mode) {
                tui_expire_users(t, UTXT_DEFAULT_HEARTBEAT_SEC);
            } else if (send_packet(fd, UTXT_PKT_WHO, seq, session, t->room, t->name, "", "") != 0) {
                tui_add_line(t, 1, 0, "* send /who failed: %s", strerror(errno));
            }
            break;
        default:
            break;
        }
        return;
    }

    switch (wch) {
    case L'\n':
    case L'\r':
        tui_submit(t, fd, seq, session);
        break;
    case 27: /* Esc */
        g_stop = 1;
        break;
    case 1: /* Ctrl-A */
        t->cursor_pos = 0;
        break;
    case 5: /* Ctrl-E */
        t->cursor_pos = t->input_len;
        break;
    case 8:
    case 127:
        tui_backspace(t);
        break;
    case 21: /* Ctrl-U */
        tui_clear_input(t);
        break;
    default:
        tui_insert_wchar(t, wch);
        break;
    }
}

static int run_curses_client(int fd, uint32_t *seq, uint64_t session,
                             const char *host, const char *port,
                             const char *room, const char *name, int heartbeat) {
    (void)host;
    (void)port;
    setlocale(LC_ALL, "");
    struct tui_state t;
    memset(&t, 0, sizeof(t));
    t.room = room;
    t.name = name;

    initscr();
    cbreak();
    noecho();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(1);

    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(2, COLOR_CYAN, -1);   /* system */
        init_pair(3, COLOR_YELLOW, -1); /* direct */
        init_pair(4, COLOR_GREEN, -1);  /* self */
        t.color = 1;
    }

    snprintf(t.users[0], sizeof(t.users[0]), "%s", name);
    t.user_seen[0] = time(NULL);
    t.user_count = 1;
    tui_add_line(&t, 1, 0, g_blackfiber_mode ? "* black fiber mode as %s in room %s" : (g_multicast_mode ? "* multicast LAN mode as %s in room %s" : "* connected as %s in room %s"), name, room);
    tui_add_line(&t, 1, 0, "* commands: /msg NAME text, /secret STRING, /secret off, /who, /quit.");
    tui_redraw(&t);

    if (!g_multicast_mode && !g_blackfiber_mode) send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "");
    time_t now = time(NULL);
    time_t next_hb = now + heartbeat;
    time_t next_who = now + WHO_INTERVAL_SEC;

    while (!g_stop) {
        now = time(NULL);
        int next_sec = heartbeat;
        if (next_hb <= now || next_who <= now) next_sec = 0;
        else {
            time_t min_next = next_hb < next_who ? next_hb : next_who;
            next_sec = (int)(min_next - now);
        }
        int timeout_ms = next_sec > 0 ? next_sec * 1000 : 100;
        if (timeout_ms > 250) timeout_ms = 250;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            tui_add_line(&t, 1, 0, "* poll failed: %s", strerror(errno));
            break;
        }
        if (pr > 0 && (pfd.revents & POLLIN)) tui_handle_rx(&t, fd);

        wint_t wch;
        int gr;
        while ((gr = get_wch(&wch)) != ERR) {
            tui_handle_wch(&t, wch, gr == KEY_CODE_YES, fd, seq, session);
        }

        now = time(NULL);
        if (now >= next_hb) {
            if (send_packet(fd, UTXT_PKT_HEARTBEAT, seq, session, room, name, "", "") != 0)
                tui_add_line(&t, 1, 0, "* heartbeat failed: %s", strerror(errno));
            next_hb = now + heartbeat;
        }
        if (multicast_membership_unhealthy(now, heartbeat)) {
            if (multicast_rejoin(&g_transport) != 0)
                tui_add_line(&t, 1, 0, "* multicast rejoin failed: %s", strerror(errno));
            else {
                tui_add_line(&t, 1, 0, "* multicast peer traffic timed out; rejoined group");
                if (send_packet(fd, UTXT_PKT_HELLO, seq, session, room, name, "", "") != 0)
                    tui_add_line(&t, 1, 0, "* hello after multicast rejoin failed: %s", strerror(errno));
            }
        }
        if (now >= next_who) {
            if (g_multicast_mode || g_blackfiber_mode) {
                tui_expire_users(&t, heartbeat);
            } else if (send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "") != 0) {
                tui_add_line(&t, 1, 0, "* who refresh failed: %s", strerror(errno));
            }
            next_who = now + WHO_INTERVAL_SEC;
        }

        tui_draw_chat(&t);
        tui_draw_users(&t);
        tui_draw_input(&t);
        doupdate();
    }

    send_packet(fd, UTXT_PKT_BYE, seq, session, room, name, "", "");
    tui_destroy_windows(&t);
    endwin();
    return 0;
}
#else
static int run_curses_client(int fd, uint32_t *seq, uint64_t session,
                             const char *host, const char *port,
                             const char *room, const char *name, int heartbeat) {
    (void)fd; (void)seq; (void)session; (void)host; (void)port; (void)room; (void)name; (void)heartbeat;
    fprintf(stderr, "This binary was built without ncurses support. Rebuild with: make WITH_CURSES=1\n");
    return 1;
}
#endif

int main(int argc, char **argv) {
    const char *host = NULL;
    const char *group = UTXT_DEFAULT_MCAST_GROUP;
    const char *iface = NULL;
    const char *port = UTXT_DEFAULT_PORT;
    const char *name = NULL;
    const char *room = NULL;
    int heartbeat = UTXT_DEFAULT_HEARTBEAT_SEC;
    int use_curses = 0;
    int use_multicast = 0;
    int use_blackfiber = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--curses") == 0 || strcmp(argv[i], "-C") == 0) {
            use_curses = 1;
        } else if (strcmp(argv[i], "-L") == 0 || strcmp(argv[i], "--multicast") == 0) {
            use_multicast = 1;
        } else if (strcmp(argv[i], "-B") == 0 || strcmp(argv[i], "--blackfiber") == 0) {
            use_blackfiber = 1;
        } else if ((strcmp(argv[i], "-I") == 0 || strcmp(argv[i], "--interface") == 0) && i + 1 < argc) {
            iface = argv[++i];
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) {
            group = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = argv[++i];
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            room = argv[++i];
        } else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            heartbeat = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    if ((use_multicast && use_blackfiber) ||
        (!use_multicast && !use_blackfiber && !host) ||
        ((use_multicast || use_blackfiber) && host) ||
        (use_blackfiber && !iface) ||
        !name || !room || heartbeat <= 0 ||
        strlen(name) > UTXT_MAX_NAME || strlen(room) > UTXT_MAX_ROOM) {
        usage(argv[0]);
        return 1;
    }

    if (utxt_crypto_init() != 0) {
        fprintf(stderr, "failed to initialize libsodium\n");
        return 1;
    }

    if (use_blackfiber) {
        if (create_blackfiber_eth(iface, &g_transport) != 0) return 1;
    } else if (use_multicast) {
        if (create_multicast_udp(group, port, iface, &g_transport) != 0) return 1;
    } else {
        if (create_relay_udp(host, port, &g_transport) != 0) { perror("connect_udp"); return 1; }
    }
    int fd = g_transport.fd;
    g_multicast_mode = use_multicast;
    g_blackfiber_mode = use_blackfiber;
    g_local_name = name;
    g_local_room = room;
    g_last_mcast_rejoin = time(NULL);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    uint64_t session = utxt_random_u64();
    g_local_session = session;
    uint32_t seq = 1;

    if (send_packet(fd, UTXT_PKT_HELLO, &seq, session, room, name, "", "") != 0) {
        perror("send hello");
        close(fd);
        return 1;
    }

    int rc;
    if (use_curses)
        rc = run_curses_client(fd, &seq, session, use_blackfiber ? iface : (use_multicast ? group : host), use_blackfiber ? "eth" : port, room, name, heartbeat);
    else
        rc = run_plain_client(fd, &seq, session, use_blackfiber ? iface : (use_multicast ? group : host), use_blackfiber ? "eth" : port, room, name, heartbeat);

    utxt_crypto_clear();
    close(fd);
    return rc;
}
