#ifndef UTXT_PROTOCOL_H
#define UTXT_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#define UTXT_MAGIC "UTXT"
#define UTXT_MAGIC_LEN 4
#define UTXT_VERSION 1
#define UTXT_MAX_PACKET 1200
#define UTXT_MAX_ROOM 64
#define UTXT_MAX_NAME 32
#define UTXT_MAX_TARGET 32
#define UTXT_MAX_BODY 900

#define UTXT_DEFAULT_PORT "5555"
#define UTXT_DEFAULT_HEARTBEAT_SEC 20
#define UTXT_DEFAULT_TIMEOUT_SEC 90
#define UTXT_DEFAULT_MAX_PEERS 1024

#define UTXT_FLAG_TOKEN_PRESENT 0x0001
#define UTXT_FLAG_ENCRYPTED 0x0002

enum utxt_packet_type {
    UTXT_PKT_HELLO = 1,
    UTXT_PKT_HEARTBEAT = 2,
    UTXT_PKT_ROOM_MSG = 3,
    UTXT_PKT_DIRECT_MSG = 4,
    UTXT_PKT_BYE = 5,
    UTXT_PKT_WHO = 6,
    UTXT_PKT_WHO_REPLY = 7,
    UTXT_PKT_ERROR = 8
};

struct utxt_packet {
    uint8_t version;
    uint8_t type;
    uint16_t flags;
    uint32_t seq;
    uint64_t session;
    char room[UTXT_MAX_ROOM + 1];
    char name[UTXT_MAX_NAME + 1];
    char target[UTXT_MAX_TARGET + 1];
    char body[UTXT_MAX_BODY + 1];
    uint8_t room_len;
    uint8_t name_len;
    uint8_t target_len;
    uint16_t body_len;
};

int utxt_parse_packet(const uint8_t *buf, size_t len, struct utxt_packet *pkt, char *err, size_t errlen);
int utxt_build_packet(uint8_t *buf, size_t buflen, const struct utxt_packet *pkt, size_t *out_len);
uint64_t utxt_random_u64(void);
void utxt_packet_init(struct utxt_packet *pkt, uint8_t type, uint32_t seq, uint64_t session,
                      const char *room, const char *name, const char *target, const char *body);

#endif
