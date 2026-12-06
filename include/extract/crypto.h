/* crypto.h - the primitives PDF's standard security handler needs:
 * MD5, RC4, AES (128/192/256, ECB block and CBC), SHA-256/384/512.
 * Decryption of documents only; none of this is meant for secrecy. */
#ifndef EXTRACT_CRYPTO_H
#define EXTRACT_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void ux_md5(const uint8_t *data, size_t len, uint8_t out[16]);

typedef struct {
    uint8_t s[256];
    uint8_t i, j;
} ux_rc4;
void ux_rc4_init(ux_rc4 *r, const uint8_t *key, size_t keylen);
void ux_rc4_crypt(ux_rc4 *r, uint8_t *buf, size_t n); /* in place */

typedef struct {
    uint32_t rk[60]; /* expanded key */
    int      rounds; /* 10, 12 or 14 */
} ux_aes;
/* keylen 16, 24 or 32; returns 0, -1 on a bad length */
int  ux_aes_init(ux_aes *a, const uint8_t *key, size_t keylen);
void ux_aes_encrypt_block(const ux_aes *a, const uint8_t in[16], uint8_t out[16]);
void ux_aes_decrypt_block(const ux_aes *a, const uint8_t in[16], uint8_t out[16]);
/* CBC over whole blocks (n multiple of 16), in place; iv is updated */
void ux_aes_cbc_encrypt(const ux_aes *a, uint8_t iv[16], uint8_t *buf, size_t n);
void ux_aes_cbc_decrypt(const ux_aes *a, uint8_t iv[16], uint8_t *buf, size_t n);

void ux_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void ux_sha384(const uint8_t *data, size_t len, uint8_t out[48]);
void ux_sha512(const uint8_t *data, size_t len, uint8_t out[64]);

#ifdef __cplusplus
}
#endif
#endif
