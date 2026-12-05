/*
 * squawk crypto primitives: CSPRNG, SHA-256, HKDF-SHA256 (RFC 5869),
 * X25519 (RFC 7748) and AES-128-GCM AEAD, all on OpenSSL 3 EVP.
 */
#include "crypto.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#define SQ_SHA256_LEN 32

/* ---- randomness --------------------------------------------------------- */

int sq_random(void *buf, size_t len)
{
    if (len == 0)
        return 0;
    if (!buf || len > (size_t)INT_MAX)
        return -1;
    return RAND_bytes((unsigned char *)buf, (int)len) == 1 ? 0 : -1;
}

/* ---- hashing / KDF ------------------------------------------------------ */

int sq_sha256(const void *data, size_t len, uint8_t out[32])
{
    unsigned int mdlen = 0;

    if (!out)
        return -1;
    if (!data && len != 0)
        return -1;
    if (EVP_Digest(data, len, out, &mdlen, EVP_sha256(), NULL) != 1)
        return -1;
    return mdlen == SQ_SHA256_LEN ? 0 : -1;
}

/*
 * RFC 5869:
 *   PRK = HMAC-SHA256(salt, IKM)          (salt defaults to 32 zero bytes)
 *   T(i) = HMAC-SHA256(PRK, T(i-1) | info | i)
 *   OKM  = first L bytes of T(1) | T(2) | ...
 */
int sq_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                   const uint8_t *ikm, size_t ikm_len,
                   const uint8_t *info, size_t info_len,
                   uint8_t *out, size_t out_len)
{
    uint8_t zero_salt[SQ_SHA256_LEN] = { 0 };
    uint8_t prk[SQ_SHA256_LEN];
    uint8_t t[SQ_SHA256_LEN];
    uint8_t empty = 0;
    uint8_t *msg = NULL;
    unsigned int mdlen = 0;
    size_t done = 0;
    unsigned counter;
    int rc = -1;

    if (!out && out_len != 0)
        return -1;
    if (out_len == 0)
        return 0;
    /* RFC 5869 caps expansion at 255 * HashLen. */
    if (out_len > 255 * SQ_SHA256_LEN)
        return -1;
    if (!ikm && ikm_len != 0)
        return -1;
    if (!info && info_len != 0)
        return -1;
    if (salt_len > (size_t)INT_MAX)
        return -1;

    if (!salt || salt_len == 0) {
        salt = zero_salt;
        salt_len = SQ_SHA256_LEN;
    }

    /* Extract. */
    if (!HMAC(EVP_sha256(), salt, (int)salt_len,
              ikm ? ikm : &empty, ikm_len, prk, &mdlen) ||
        mdlen != SQ_SHA256_LEN)
        return -1;

    /* Expand. Reused scratch: [T(i-1)] | info | counter. */
    if (info_len > SIZE_MAX - (SQ_SHA256_LEN + 1))
        goto cleanup;
    msg = malloc(SQ_SHA256_LEN + info_len + 1);
    if (!msg)
        goto cleanup;

    for (counter = 1; done < out_len; counter++) {
        size_t off = 0;
        size_t take;

        if (counter > 1) {
            memcpy(msg, t, SQ_SHA256_LEN);
            off = SQ_SHA256_LEN;
        }
        if (info_len != 0)
            memcpy(msg + off, info, info_len);
        msg[off + info_len] = (uint8_t)counter;

        if (!HMAC(EVP_sha256(), prk, (int)sizeof prk,
                  msg, off + info_len + 1, t, &mdlen) ||
            mdlen != SQ_SHA256_LEN)
            goto cleanup;

        take = out_len - done;
        if (take > SQ_SHA256_LEN)
            take = SQ_SHA256_LEN;
        memcpy(out + done, t, take);
        done += take;
    }
    rc = 0;

cleanup:
    OPENSSL_cleanse(prk, sizeof prk);
    OPENSSL_cleanse(t, sizeof t);
    free(msg);
    return rc;
}

/* ---- X25519 ------------------------------------------------------------- */

int sq_x25519_keypair(uint8_t priv[32], uint8_t pub[32])
{
    EVP_PKEY_CTX *ctx = NULL;
    EVP_PKEY *pkey = NULL;
    size_t len;
    int rc = -1;

    if (!priv || !pub)
        return -1;

    ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, NULL);
    if (!ctx)
        return -1;
    if (EVP_PKEY_keygen_init(ctx) != 1)
        goto out;
    if (EVP_PKEY_keygen(ctx, &pkey) != 1)
        goto out;

    len = SQ_PUB_LEN;
    if (EVP_PKEY_get_raw_private_key(pkey, priv, &len) != 1 || len != SQ_PUB_LEN)
        goto out;
    len = SQ_PUB_LEN;
    if (EVP_PKEY_get_raw_public_key(pkey, pub, &len) != 1 || len != SQ_PUB_LEN)
        goto out;

    rc = 0;
out:
    EVP_PKEY_free(pkey);
    EVP_PKEY_CTX_free(ctx);
    return rc;
}

int sq_x25519(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer_pub[32])
{
    EVP_PKEY *self = NULL;
    EVP_PKEY *peer = NULL;
    EVP_PKEY_CTX *ctx = NULL;
    uint8_t acc = 0;
    size_t len = SQ_PUB_LEN;
    int rc = -1;

    if (!shared || !priv || !peer_pub)
        return -1;

    self = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, SQ_PUB_LEN);
    peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, peer_pub, SQ_PUB_LEN);
    if (!self || !peer)
        goto out;

    ctx = EVP_PKEY_CTX_new(self, NULL);
    if (!ctx)
        goto out;
    if (EVP_PKEY_derive_init(ctx) != 1)
        goto out;
    if (EVP_PKEY_derive_set_peer(ctx, peer) != 1)
        goto out;
    if (EVP_PKEY_derive(ctx, shared, &len) != 1 || len != SQ_PUB_LEN)
        goto out;

    /* RFC 7748: reject low-order peer keys yielding an all-zero secret. */
    for (size_t i = 0; i < SQ_PUB_LEN; i++)
        acc |= shared[i];
    if (acc == 0) {
        OPENSSL_cleanse(shared, SQ_PUB_LEN);
        goto out;
    }

    rc = 0;
out:
    EVP_PKEY_free(self);
    EVP_PKEY_free(peer);
    EVP_PKEY_CTX_free(ctx);
    return rc;
}

/* ---- AES-128-GCM -------------------------------------------------------- */

static int aead_setup(EVP_CIPHER_CTX *ctx, const uint8_t key[SQ_KEY_LEN],
                      const uint8_t nonce[SQ_NONCE_LEN], int enc)
{
    if (EVP_CipherInit_ex(ctx, EVP_aes_128_gcm(), NULL, NULL, NULL, enc) != 1)
        return -1;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, SQ_NONCE_LEN, NULL) != 1)
        return -1;
    if (EVP_CipherInit_ex(ctx, NULL, NULL, key, nonce, enc) != 1)
        return -1;
    return 0;
}

int sq_aead_seal(const uint8_t key[SQ_KEY_LEN], const uint8_t nonce[SQ_NONCE_LEN],
                 const uint8_t *aad, size_t aad_len,
                 const uint8_t *pt, size_t pt_len,
                 uint8_t *ct, uint8_t tag[SQ_TAG_LEN])
{
    EVP_CIPHER_CTX *ctx = NULL;
    uint8_t finalbuf[SQ_TAG_LEN];
    int outl = 0;
    int rc = -1;

    if (!key || !nonce || !tag)
        return -1;
    if ((!pt && pt_len != 0) || (!ct && pt_len != 0))
        return -1;
    if ((!aad && aad_len != 0) || aad_len > (size_t)INT_MAX ||
        pt_len > (size_t)INT_MAX)
        return -1;

    ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return -1;

    if (aead_setup(ctx, key, nonce, 1) != 0)
        goto out;

    if (aad_len != 0) {
        if (EVP_EncryptUpdate(ctx, NULL, &outl, aad, (int)aad_len) != 1)
            goto out;
    }
    if (pt_len != 0) {
        if (EVP_EncryptUpdate(ctx, ct, &outl, pt, (int)pt_len) != 1 ||
            (size_t)outl != pt_len)
            goto out;
    }
    if (EVP_EncryptFinal_ex(ctx, finalbuf, &outl) != 1 || outl != 0)
        goto out;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, SQ_TAG_LEN, tag) != 1)
        goto out;

    rc = 0;
out:
    EVP_CIPHER_CTX_free(ctx);
    return rc;
}

int sq_aead_open(const uint8_t key[SQ_KEY_LEN], const uint8_t nonce[SQ_NONCE_LEN],
                 const uint8_t *aad, size_t aad_len,
                 const uint8_t *ct, size_t ct_len,
                 const uint8_t tag[SQ_TAG_LEN], uint8_t *pt)
{
    EVP_CIPHER_CTX *ctx = NULL;
    uint8_t finalbuf[SQ_TAG_LEN];
    int outl = 0;
    int rc = -1;

    if (!key || !nonce || !tag)
        return -1;
    if ((!ct && ct_len != 0) || (!pt && ct_len != 0))
        return -1;
    if ((!aad && aad_len != 0) || aad_len > (size_t)INT_MAX ||
        ct_len > (size_t)INT_MAX)
        return -1;

    ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return -1;

    if (aead_setup(ctx, key, nonce, 0) != 0)
        goto out;

    if (aad_len != 0) {
        if (EVP_DecryptUpdate(ctx, NULL, &outl, aad, (int)aad_len) != 1)
            goto out;
    }
    if (ct_len != 0) {
        if (EVP_DecryptUpdate(ctx, pt, &outl, ct, (int)ct_len) != 1 ||
            (size_t)outl != ct_len)
            goto out;
    }
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, SQ_TAG_LEN,
                            (void *)(uintptr_t)tag) != 1)
        goto out;
    if (EVP_DecryptFinal_ex(ctx, finalbuf, &outl) != 1 || outl != 0)
        goto out;

    rc = 0;
out:
    EVP_CIPHER_CTX_free(ctx);
    return rc;
}
