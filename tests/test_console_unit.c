/* Exercise the bridge with real socket pairs, without binding network ports. */
#define main console_program_main
#include "../src/console_client.c"
#undef main
#include <assert.h>
static int remote;
static void reset_queue(void) { qcount = qstart = 0; }
static void run(const char *type, const char *body) {
    char command_buf[RECORD];
    snprintf(command_buf, sizeof(command_buf), "UX1 7 0 0 %s\n%s", type, body);
    command(command_buf);
    sodium_memzero(command_buf, sizeof(command_buf));
}
static int has(const char *text) {
    for (unsigned i = 0; i < qcount; ++i)
        if (strstr(queue[(qstart + i) % QUEUE].data, text)) return 1;
    return 0;
}
static struct utxt_packet receive_sent(void) {
    uint8_t bytes[UTXT_MAX_PACKET];
    ssize_t n = recv(remote, bytes, sizeof(bytes), MSG_DONTWAIT);
    struct utxt_packet p; char err[100];
    assert(n > 0);
    assert(!utxt_parse_packet(bytes, (size_t)n, &p, err, sizeof(err)));
    return p;
}
static void incoming(struct utxt_packet *p) {
    uint8_t bytes[UTXT_MAX_PACKET]; size_t len;
    assert(!utxt_build_packet(bytes, sizeof(bytes), p, &len));
    assert(send(remote, bytes, len, 0) == (ssize_t)len);
    receive_network();
}
int main(void) {
    assert(!utxt_crypto_init());
    int pair[2], ui[2];
    assert(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair));
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, ui));
    net = pair[0]; remote = pair[1]; peer = ui[0];
    room = "test"; name = "alice"; epoch = 123; session = 456;
    run("RESUME", ""); assert(subscribed && has("STATE")); reset_queue();
    run("SEND", "offline"); assert(has("ERROR")); reset_queue();
    last_rx = now();
    run("SEND", "Hello äöå");
    assert(has("OK") && has("submitted"));
    struct utxt_packet p = receive_sent();
    assert(p.type == UTXT_PKT_ROOM_MSG && !strcmp(p.body, "Hello äöå"));
    reset_queue();
    run("DIRECT", "bob\nhello"); p = receive_sent();
    assert(p.type == UTXT_PKT_DIRECT_MSG && !strcmp(p.target, "bob"));
    reset_queue();
    char oversized[902]; memset(oversized, 'x', 901); oversized[901] = 0;
    run("SEND", oversized); assert(has("ERROR")); reset_queue();
    run("SEND", "\xc0\x80"); assert(has("ERROR")); reset_queue();
    run("SECRET", "correct horse battery staple"); assert(has("OK")); reset_queue();
    run("SEND", "secret äöå"); p = receive_sent();
    assert(p.flags & UTXT_FLAG_ENCRYPTED);
    char plain[901]; assert(!utxt_crypto_decrypt_packet(&p, plain, sizeof(plain)));
    assert(!strcmp(plain, "secret äöå")); reset_queue();
    oversized[900] = 0; run("SEND", oversized); assert(has("ERROR")); reset_queue();
    char err[100];
    utxt_packet_init(&p, UTXT_PKT_ROOM_MSG, 88, 987, room, "bob", "", "encrypted reply");
    assert(!utxt_crypto_encrypt_packet(&p, "encrypted reply", err, sizeof(err)));
    incoming(&p); assert(has("[encrypted] bob: encrypted reply")); reset_queue();
    utxt_crypto_clear(); incoming(&p); assert(has("unable to decrypt")); reset_queue();
    utxt_packet_init(&p, UTXT_PKT_DIRECT_MSG, 89, 987, room, "bob", "someone_else", "ignore");
    incoming(&p); assert(!qcount);
    utxt_packet_init(&p, UTXT_PKT_WHO_REPLY, 90, session, room, "server", name, "alice bob");
    incoming(&p); assert(has("PEERS\nalice bob")); reset_queue();
    utxt_packet_init(&p, UTXT_PKT_ERROR, 91, session, room, "server", name, "target not found");
    incoming(&p); assert(has("NOTICE") && has("target not found")); reset_queue();
    for (unsigned i = 0; i < 105; ++i) {
        char text[32]; snprintf(text, sizeof(text), "backlog %u", i);
        run("SEND", text); receive_sent(); reset_queue();
    }
    subscribed = 0;
    char resume[100]; snprintf(resume, sizeof(resume), "UX1 0 123 1 RESUME\n");
    command(resume);
    assert(qcount == 1 && has("STATE") && !has("backlog") && !has("GAP"));
    assert(!has("correct horse battery staple")); reset_queue(); subscribed = 0;
    snprintf(resume, sizeof(resume), "UX1 0 123 %llu RESUME\n", (unsigned long long)event_id);
    command(resume); assert(qcount == 1); reset_queue();
    subscribed = 0;
    emit("CHAT", 0, "while disconnected", 1);
    assert(!qcount);
    run("RESUME", "");
    assert(qcount == 1 && has("STATE") && !has("while disconnected"));
    char bad[] = "UX1 invalid\n"; command(bad); assert(peer == -1);
    close(ui[1]); close(net); close(remote); utxt_crypto_clear();
    puts("Console protocol, UTF-8 limits, encryption, routing, offline rejection and ephemeral delivery passed");
    return 0;
}
