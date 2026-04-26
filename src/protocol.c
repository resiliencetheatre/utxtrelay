#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t htonll_u(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(v & 0xffffffffULL)) << 32) | htonl((uint32_t)(v >> 32));
#else
    return v;
#endif
}

static uint64_t ntohll_u(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)ntohl((uint32_t)(v & 0xffffffffULL)) << 32) | ntohl((uint32_t)(v >> 32));
#else
    return v;
#endif
}

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen) {
        snprintf(err, errlen, "%s", msg);
    }
}

static size_t bounded_len(const char *s, size_t max) {
    if (!s) return 0;
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

void utxt_packet_init(struct utxt_packet *pkt, uint8_t type, uint32_t seq, uint64_t session,
                      const char *room, const char *name, const char *target, const char *body) {
    memset(pkt, 0, sizeof(*pkt));
    pkt->version = UTXT_VERSION;
    pkt->type = type;
    pkt->seq = seq;
    pkt->session = session;

    pkt->room_len = (uint8_t)bounded_len(room, UTXT_MAX_ROOM);
    pkt->name_len = (uint8_t)bounded_len(name, UTXT_MAX_NAME);
    pkt->target_len = (uint8_t)bounded_len(target, UTXT_MAX_TARGET);
    pkt->body_len = (uint16_t)bounded_len(body, UTXT_MAX_BODY);

    if (pkt->room_len) memcpy(pkt->room, room, pkt->room_len);
    if (pkt->name_len) memcpy(pkt->name, name, pkt->name_len);
    if (pkt->target_len) memcpy(pkt->target, target, pkt->target_len);
    if (pkt->body_len) memcpy(pkt->body, body, pkt->body_len);
}

int utxt_build_packet(uint8_t *buf, size_t buflen, const struct utxt_packet *pkt, size_t *out_len) {
    const size_t hdr_len = 4 + 1 + 1 + 2 + 4 + 8 + 1 + 1 + 1 + 2;
    size_t total = hdr_len + pkt->room_len + pkt->name_len + pkt->target_len + pkt->body_len;
    if (!buf || !pkt || !out_len || buflen < total || total > UTXT_MAX_PACKET) return -1;
    if (pkt->room_len > UTXT_MAX_ROOM || pkt->name_len > UTXT_MAX_NAME ||
        pkt->target_len > UTXT_MAX_TARGET || pkt->body_len > UTXT_MAX_BODY) return -1;

    uint8_t *p = buf;
    memcpy(p, UTXT_MAGIC, 4); p += 4;
    *p++ = pkt->version ? pkt->version : UTXT_VERSION;
    *p++ = pkt->type;

    uint16_t flags = htons(pkt->flags);
    memcpy(p, &flags, 2); p += 2;

    uint32_t seq = htonl(pkt->seq);
    memcpy(p, &seq, 4); p += 4;

    uint64_t session = htonll_u(pkt->session);
    memcpy(p, &session, 8); p += 8;

    *p++ = pkt->room_len;
    *p++ = pkt->name_len;
    *p++ = pkt->target_len;

    uint16_t body_len = htons(pkt->body_len);
    memcpy(p, &body_len, 2); p += 2;

    if (pkt->room_len) { memcpy(p, pkt->room, pkt->room_len); p += pkt->room_len; }
    if (pkt->name_len) { memcpy(p, pkt->name, pkt->name_len); p += pkt->name_len; }
    if (pkt->target_len) { memcpy(p, pkt->target, pkt->target_len); p += pkt->target_len; }
    if (pkt->body_len) { memcpy(p, pkt->body, pkt->body_len); p += pkt->body_len; }

    *out_len = (size_t)(p - buf);
    return 0;
}

int utxt_parse_packet(const uint8_t *buf, size_t len, struct utxt_packet *pkt, char *err, size_t errlen) {
    const size_t hdr_len = 4 + 1 + 1 + 2 + 4 + 8 + 1 + 1 + 1 + 2;
    if (!buf || !pkt) { set_err(err, errlen, "invalid argument"); return -1; }
    if (len < hdr_len) { set_err(err, errlen, "packet too short"); return -1; }
    if (len > UTXT_MAX_PACKET) { set_err(err, errlen, "packet too large"); return -1; }
    if (memcmp(buf, UTXT_MAGIC, 4) != 0) { set_err(err, errlen, "bad magic"); return -1; }

    memset(pkt, 0, sizeof(*pkt));
    const uint8_t *p = buf + 4;
    pkt->version = *p++;
    pkt->type = *p++;
    if (pkt->version != UTXT_VERSION) { set_err(err, errlen, "unsupported version"); return -1; }

    uint16_t flags;
    memcpy(&flags, p, 2); p += 2;
    pkt->flags = ntohs(flags);

    uint32_t seq;
    memcpy(&seq, p, 4); p += 4;
    pkt->seq = ntohl(seq);

    uint64_t session;
    memcpy(&session, p, 8); p += 8;
    pkt->session = ntohll_u(session);

    pkt->room_len = *p++;
    pkt->name_len = *p++;
    pkt->target_len = *p++;

    uint16_t body_len;
    memcpy(&body_len, p, 2); p += 2;
    pkt->body_len = ntohs(body_len);

    if (pkt->room_len > UTXT_MAX_ROOM || pkt->name_len > UTXT_MAX_NAME ||
        pkt->target_len > UTXT_MAX_TARGET || pkt->body_len > UTXT_MAX_BODY) {
        set_err(err, errlen, "field too long");
        return -1;
    }

    size_t expected = hdr_len + pkt->room_len + pkt->name_len + pkt->target_len + pkt->body_len;
    if (len < expected) {
        set_err(err, errlen, "length mismatch");
        return -1;
    }

    /*
     * UDP delivers exactly the bytes sent, but raw Ethernet may expose the
     * zero padding used to reach the Ethernet minimum frame size. Accept
     * extra trailing NUL bytes, but reject any non-zero trailing data.
     */
    if (len > expected) {
        for (size_t i = expected; i < len; i++) {
            if (buf[i] != 0) {
                set_err(err, errlen, "length mismatch");
                return -1;
            }
        }
    }

    if (pkt->room_len) { memcpy(pkt->room, p, pkt->room_len); p += pkt->room_len; }
    if (pkt->name_len) { memcpy(pkt->name, p, pkt->name_len); p += pkt->name_len; }
    if (pkt->target_len) { memcpy(pkt->target, p, pkt->target_len); p += pkt->target_len; }
    if (pkt->body_len) { memcpy(pkt->body, p, pkt->body_len); p += pkt->body_len; }

    pkt->room[pkt->room_len] = '\0';
    pkt->name[pkt->name_len] = '\0';
    pkt->target[pkt->target_len] = '\0';
    pkt->body[pkt->body_len] = '\0';
    return 0;
}

uint64_t utxt_random_u64(void) {
    uint64_t x = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t r = read(fd, &x, sizeof(x));
        close(fd);
        if (r == (ssize_t)sizeof(x) && x != 0) return x;
    }
    srand((unsigned)(time(NULL) ^ getpid()));
    x = ((uint64_t)rand() << 32) ^ (uint64_t)rand() ^ ((uint64_t)getpid() << 16);
    return x ? x : 1;
}
