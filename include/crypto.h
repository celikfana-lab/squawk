#ifndef SQ_CRYPTO_H
#define SQ_CRYPTO_H

#include "squawk.h"

#define SQ_KEY_LEN   16   /* AES-128 */
#define SQ_TAG_LEN   16
#define SQ_NONCE_LEN 12
#define SQ_PUB_LEN   32   /* X25519 public key */

int sq_random(void *buf, size_t len);
int sq_sha256(const void *data, size_t len, uint8_t out[32]);

/* HKDF-SHA256 (RFC 5869) extract+expand in one call. salt may be NULL/0. */
int sq_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                   const uint8_t *ikm, size_t ikm_len,
                   const uint8_t *info, size_t info_len,
                   uint8_t *out, size_t out_len);

/* X25519 (Curve25519 ECDH). Returns 0 on success. */
int sq_x25519_keypair(uint8_t priv[32], uint8_t pub[32]);
int sq_x25519(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer_pub[32]);

/* AES-128-GCM. nonce is 12 bytes; aad may be NULL/0.
 * seal: ct must have room for pt_len bytes; tag is 16 bytes.
 * open: pt must have room for ct_len bytes. Returns 0 on success. */
int sq_aead_seal(const uint8_t key[SQ_KEY_LEN], const uint8_t nonce[SQ_NONCE_LEN],
                 const uint8_t *aad, size_t aad_len,
                 const uint8_t *pt, size_t pt_len,
                 uint8_t *ct, uint8_t tag[SQ_TAG_LEN]);

int sq_aead_open(const uint8_t key[SQ_KEY_LEN], const uint8_t nonce[SQ_NONCE_LEN],
                 const uint8_t *aad, size_t aad_len,
                 const uint8_t *ct, size_t ct_len,
                 const uint8_t tag[SQ_TAG_LEN], uint8_t *pt);

#endif /* SQ_CRYPTO_H */
