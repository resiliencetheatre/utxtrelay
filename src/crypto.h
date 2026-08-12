#ifndef UTXT_CRYPTO_H
#define UTXT_CRYPTO_H

#include "protocol.h"

#include <stddef.h>

int utxt_crypto_init(void);
int utxt_crypto_set_secret(const char *secret, const char *room, char *err, size_t errlen);
void utxt_crypto_clear(void);
int utxt_crypto_enabled(void);
size_t utxt_crypto_max_plaintext(void);

int utxt_crypto_encrypt_packet(struct utxt_packet *pkt, const char *plaintext,
                               char *err, size_t errlen);
/* Returns 0 on success, -1 when no key is configured, and -2 for invalid data/authentication failure. */
int utxt_crypto_decrypt_packet(const struct utxt_packet *pkt, char *plaintext,
                               size_t plaintext_len);

#endif
