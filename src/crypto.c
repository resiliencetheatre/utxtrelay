#include "crypto.h"

#include <arpa/inet.h>
#include <sodium.h>
#include <stdio.h>
#include <string.h>

#define UTXT_ENVELOPE_PREFIX "E1:"
#define UTXT_ENVELOPE_VERSION 1

static unsigned char g_key[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
static int g_key_set = 0;

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen) snprintf(err, errlen, "%s", msg);
}

static void put_u32(unsigned char **p, uint32_t value) {
    value = htonl(value);
    memcpy(*p, &value, sizeof(value));
    *p += sizeof(value);
}

static void put_u64(unsigned char **p, uint64_t value) {
    for (int i = 7; i >= 0; i--) *(*p)++ = (unsigned char)(value >> (i * 8));
}

static size_t make_aad(const struct utxt_packet *pkt, unsigned char *aad) {
    unsigned char *p = aad;
    *p++ = pkt->version;
    *p++ = pkt->type;
    *p++ = (unsigned char)(pkt->flags >> 8);
    *p++ = (unsigned char)pkt->flags;
    put_u32(&p, pkt->seq);
    put_u64(&p, pkt->session);
    *p++ = pkt->room_len;
    *p++ = pkt->name_len;
    *p++ = pkt->target_len;
    memcpy(p, pkt->room, pkt->room_len); p += pkt->room_len;
    memcpy(p, pkt->name, pkt->name_len); p += pkt->name_len;
    memcpy(p, pkt->target, pkt->target_len); p += pkt->target_len;
    return (size_t)(p - aad);
}

int utxt_crypto_init(void) {
    return sodium_init() < 0 ? -1 : 0;
}

int utxt_crypto_set_secret(const char *secret, const char *room, char *err, size_t errlen) {
    unsigned char salt[crypto_pwhash_SALTBYTES];
    crypto_generichash_state hash;
    static const unsigned char domain[] = "utxtrelay psk v1";

    if (!secret || !*secret) {
        set_err(err, errlen, "secret must not be empty");
        return -1;
    }
    if (crypto_generichash_init(&hash, NULL, 0, sizeof(salt)) != 0) return -1;
    crypto_generichash_update(&hash, domain, sizeof(domain) - 1);
    crypto_generichash_update(&hash, (const unsigned char *)room, strlen(room));
    crypto_generichash_final(&hash, salt, sizeof(salt));

    unsigned char new_key[sizeof(g_key)];
    if (crypto_pwhash(new_key, sizeof(new_key), secret, strlen(secret), salt,
                      crypto_pwhash_OPSLIMIT_INTERACTIVE,
                      crypto_pwhash_MEMLIMIT_INTERACTIVE,
                      crypto_pwhash_ALG_ARGON2ID13) != 0) {
        sodium_memzero(new_key, sizeof(new_key));
        set_err(err, errlen, "not enough memory to derive encryption key");
        return -1;
    }
    sodium_memzero(g_key, sizeof(g_key));
    memcpy(g_key, new_key, sizeof(g_key));
    sodium_memzero(new_key, sizeof(new_key));
    g_key_set = 1;
    return 0;
}

void utxt_crypto_clear(void) {
    sodium_memzero(g_key, sizeof(g_key));
    g_key_set = 0;
}

int utxt_crypto_enabled(void) { return g_key_set; }

size_t utxt_crypto_max_plaintext(void) {
    size_t prefix = strlen(UTXT_ENVELOPE_PREFIX);
    size_t best = 0;
    for (size_t n = 0; n <= UTXT_MAX_BODY; n++) {
        size_t binary = 1 + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES +
                        n + crypto_aead_xchacha20poly1305_ietf_ABYTES;
        if (prefix + sodium_base64_encoded_len(binary, sodium_base64_VARIANT_ORIGINAL) - 1 <= UTXT_MAX_BODY)
            best = n;
        else
            break;
    }
    return best;
}

int utxt_crypto_encrypt_packet(struct utxt_packet *pkt, const char *plaintext,
                               char *err, size_t errlen) {
    unsigned char envelope[UTXT_MAX_BODY + 1];
    unsigned char aad[32 + UTXT_MAX_ROOM + UTXT_MAX_NAME + UTXT_MAX_TARGET];
    unsigned char *nonce = envelope + 1;
    unsigned char *ciphertext = nonce + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
    unsigned long long ciphertext_len = 0;
    size_t plain_len = strlen(plaintext);

    if (!g_key_set) return 0;
    if (plain_len > utxt_crypto_max_plaintext()) {
        char msg[96];
        snprintf(msg, sizeof(msg), "encrypted message is too long (maximum %zu bytes)",
                 utxt_crypto_max_plaintext());
        set_err(err, errlen, msg);
        return -1;
    }

    pkt->flags |= UTXT_FLAG_ENCRYPTED;
    envelope[0] = UTXT_ENVELOPE_VERSION;
    randombytes_buf(nonce, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES);
    size_t aad_len = make_aad(pkt, aad);
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            ciphertext, &ciphertext_len,
            (const unsigned char *)plaintext, plain_len,
            aad, aad_len, NULL, nonce, g_key) != 0) {
        set_err(err, errlen, "message encryption failed");
        return -1;
    }

    memcpy(pkt->body, UTXT_ENVELOPE_PREFIX, strlen(UTXT_ENVELOPE_PREFIX));
    sodium_bin2base64(pkt->body + strlen(UTXT_ENVELOPE_PREFIX),
                      sizeof(pkt->body) - strlen(UTXT_ENVELOPE_PREFIX),
                      envelope, 1 + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES + ciphertext_len,
                      sodium_base64_VARIANT_ORIGINAL);
    pkt->body_len = (uint16_t)strlen(pkt->body);
    return 0;
}

int utxt_crypto_decrypt_packet(const struct utxt_packet *pkt, char *plaintext,
                               size_t plaintext_len) {
    unsigned char envelope[UTXT_MAX_BODY + 1];
    unsigned char aad[32 + UTXT_MAX_ROOM + UTXT_MAX_NAME + UTXT_MAX_TARGET];
    size_t envelope_len = 0;
    const size_t prefix_len = strlen(UTXT_ENVELOPE_PREFIX);
    unsigned long long decrypted_len = 0;

    if (!g_key_set) return -1;
    if (!(pkt->flags & UTXT_FLAG_ENCRYPTED) || pkt->body_len <= prefix_len ||
        strncmp(pkt->body, UTXT_ENVELOPE_PREFIX, prefix_len) != 0) return -2;
    if (sodium_base642bin(envelope, sizeof(envelope), pkt->body + prefix_len,
                          pkt->body_len - prefix_len, NULL, &envelope_len, NULL,
                          sodium_base64_VARIANT_ORIGINAL) != 0) return -2;
    if (envelope_len < 1 + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES +
                       crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        envelope[0] != UTXT_ENVELOPE_VERSION) return -2;

    size_t aad_len = make_aad(pkt, aad);
    const unsigned char *nonce = envelope + 1;
    const unsigned char *ciphertext = nonce + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
    size_t ciphertext_len = envelope_len - 1 - crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
    if (plaintext_len <= ciphertext_len - crypto_aead_xchacha20poly1305_ietf_ABYTES) return -2;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(
            (unsigned char *)plaintext, &decrypted_len, NULL,
            ciphertext, ciphertext_len, aad, aad_len, nonce, g_key) != 0) return -2;
    plaintext[decrypted_len] = '\0';
    return 0;
}
