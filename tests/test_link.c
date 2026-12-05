/*
 * squawk link/crypto unit test.
 *
 * Covers: HKDF-SHA256 (RFC 5869), X25519 agreement, AES-128-GCM AEAD and
 * tamper rejection, frame encode/decode roundtrips, byte-at-a-time streaming,
 * mid-stream corruption resync, and replay protection.
 *
 * Build:
 *   cc -O2 -g -Wall -Wextra -Iinclude -I/tmp/dsh-deps/prefix/usr/include \
 *      -D_GNU_SOURCE tests/test_link.c src/link/link.c src/crypto/crypto.c \
 *      src/common.c -lcrypto -lm -o /tmp/test_link
 */
#include "crypto.h"
#include "link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (!ok)
        failures++;
}

/* ---- callback harness --------------------------------------------------- */

#define CB_MAX 8

typedef struct {
    int count;
    int overflow;
    uint8_t types[CB_MAX];
    size_t lens[CB_MAX];
    uint8_t pts[CB_MAX][512];
} cb_ctx;

static void frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len)
{
    cb_ctx *c = ctx;

    if (c->count >= CB_MAX || len > sizeof c->pts[0]) {
        c->overflow = 1;
        return;
    }
    c->types[c->count] = type;
    c->lens[c->count] = len;
    memcpy(c->pts[c->count], pt, len);
    c->count++;
}

static sq_result feed_bytewise(sq_link *l, sq_frame_cb cb, void *ctx,
                               const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        sq_result r = sq_link_feed(l, cb, ctx, p + i, 1);
        if (r != SQ_OK)
            return r;
    }
    return SQ_OK;
}

/* ---- crypto tests ------------------------------------------------------- */

static void test_crypto(void)
{
    static const char sha_abc_hex[] =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    static const char hkdf_case1_hex[] =
        "3cb25f25faacd57a90434f64d0362f2a"
        "2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
        "34007208d5b887185865";
    static const char hkdf_case3_hex[] =
        "8da4e775a563c18f715f802a063c5a31"
        "b8a11f5c5ee1879ec3454e5f3c738d2d"
        "9d201395faa4b61a96c8";

    uint8_t r1[16], r2[16];
    uint8_t digest[32], want[42];

    /* CSPRNG */
    check("sq_random fills buffers with differing bytes",
          sq_random(r1, sizeof r1) == 0 && sq_random(r2, sizeof r2) == 0 &&
          memcmp(r1, r2, sizeof r1) != 0);

    /* SHA-256("abc") */
    sq_hex_decode(sha_abc_hex, want, sizeof want);
    check("SHA-256 known vector (\"abc\")",
          sq_sha256("abc", 3, digest) == 0 && memcmp(digest, want, 32) == 0);

    /* HKDF-SHA256 RFC 5869 Test Case 1 (SHA-256) */
    {
        uint8_t ikm[22], salt[13], info[10], okm[42];

        memset(ikm, 0x0b, sizeof ikm);
        for (size_t i = 0; i < sizeof salt; i++)
            salt[i] = (uint8_t)i;
        for (size_t i = 0; i < sizeof info; i++)
            info[i] = (uint8_t)(0xf0 + i);
        sq_hex_decode(hkdf_case1_hex, want, sizeof want);
        check("HKDF-SHA256 RFC 5869 test case 1",
              sq_hkdf_sha256(salt, sizeof salt, ikm, sizeof ikm,
                             info, sizeof info, okm, sizeof okm) == 0 &&
              memcmp(okm, want, sizeof okm) == 0);
    }

    /* HKDF-SHA256 RFC 5869 Test Case 3 (empty salt and info) */
    {
        uint8_t ikm[22], okm[42];

        memset(ikm, 0x0b, sizeof ikm);
        sq_hex_decode(hkdf_case3_hex, want, sizeof want);
        check("HKDF-SHA256 RFC 5869 test case 3 (empty salt/info)",
              sq_hkdf_sha256(NULL, 0, ikm, sizeof ikm, NULL, 0,
                             okm, sizeof okm) == 0 &&
              memcmp(okm, want, sizeof okm) == 0);
    }

    /* X25519 */
    {
        uint8_t apriv[32], apub[32], bpriv[32], bpub[32];
        uint8_t s1[32], s2[32];
        int keys_ok = sq_x25519_keypair(apriv, apub) == 0 &&
                      sq_x25519_keypair(bpriv, bpub) == 0;

        check("X25519 keypair generation", keys_ok);
        check("X25519 public keys differ", memcmp(apub, bpub, 32) != 0);
        check("X25519 shared secret agrees (both directions)",
              sq_x25519(s1, apriv, bpub) == 0 &&
              sq_x25519(s2, bpriv, apub) == 0 &&
              memcmp(s1, s2, 32) == 0);
    }

    /* AES-128-GCM */
    {
        uint8_t key[SQ_KEY_LEN], key2[SQ_KEY_LEN], nonce[SQ_NONCE_LEN];
        uint8_t aad[6] = { 'S', 'Q', '-', 'A', 'A', 'D' };
        uint8_t pt[64], ct[64], tag[SQ_TAG_LEN], out[64];
        uint8_t ct2[64], tag2[SQ_TAG_LEN], aad2[sizeof aad], out2[64];

        for (size_t i = 0; i < SQ_KEY_LEN; i++)
            key[i] = (uint8_t)(0x10 + i);
        for (size_t i = 0; i < SQ_NONCE_LEN; i++)
            nonce[i] = (uint8_t)(0x40 + i);
        for (size_t i = 0; i < sizeof pt; i++)
            pt[i] = (uint8_t)(i * 13 + 1);

        check("AEAD AES-128-GCM seal/open roundtrip",
              sq_aead_seal(key, nonce, aad, sizeof aad, pt, sizeof pt,
                           ct, tag) == 0 &&
              sq_aead_open(key, nonce, aad, sizeof aad, ct, sizeof ct,
                           tag, out) == 0 &&
              memcmp(out, pt, sizeof pt) == 0);

        check("AEAD empty-plaintext roundtrip",
              sq_aead_seal(key, nonce, NULL, 0, NULL, 0, NULL, tag2) == 0 &&
              sq_aead_open(key, nonce, NULL, 0, NULL, 0, tag2, NULL) == 0);

        memcpy(ct2, ct, sizeof ct);
        memcpy(tag2, tag, sizeof tag);
        ct2[3] ^= 0x01;
        check("AEAD rejects flipped ciphertext byte",
              sq_aead_open(key, nonce, aad, sizeof aad, ct2, sizeof ct,
                           tag2, out2) != 0);

        memcpy(ct2, ct, sizeof ct);
        memcpy(tag2, tag, sizeof tag);
        tag2[5] ^= 0x80;
        check("AEAD rejects flipped tag byte",
              sq_aead_open(key, nonce, aad, sizeof aad, ct2, sizeof ct,
                           tag2, out2) != 0);

        memcpy(aad2, aad, sizeof aad);
        aad2[0] ^= 0x20;
        check("AEAD rejects modified AAD",
              sq_aead_open(key, nonce, aad2, sizeof aad, ct, sizeof ct,
                           tag, out2) != 0);

        memcpy(key2, key, sizeof key);
        key2[0] ^= 0xff;
        check("AEAD rejects wrong key",
              sq_aead_open(key2, nonce, aad, sizeof aad, ct, sizeof ct,
                           tag, out2) != 0);
    }
}

/* ---- link tests --------------------------------------------------------- */

#define PT_MAX 3

static uint8_t g_key[SQ_KEY_LEN];
static const uint32_t g_sid = 0x11223344u;
static const uint8_t g_types[PT_MAX] = {
    SQ_FRAME_DATA, SQ_FRAME_BEACON, SQ_FRAME_HELLO
};
static const size_t g_lens[PT_MAX] = { 5, 100, 400 };
static uint8_t g_pt[PT_MAX][400];
static uint8_t g_frames[PT_MAX][SQ_LINK_MAX];
static int g_flen[PT_MAX];

static void link_setup_keys(void)
{
    for (size_t i = 0; i < SQ_KEY_LEN; i++)
        g_key[i] = (uint8_t)(0xa0 + i);
    for (int i = 0; i < PT_MAX; i++)
        for (size_t j = 0; j < g_lens[i]; j++)
            g_pt[i][j] = (uint8_t)(i * 31 + (int)j * 7 + 1);
}

static int encode_three(sq_link *tx, uint8_t frames[PT_MAX][SQ_LINK_MAX],
                        int flen[PT_MAX])
{
    for (int i = 0; i < PT_MAX; i++) {
        flen[i] = sq_link_encode(tx, g_types[i], g_pt[i], g_lens[i],
                                 frames[i], SQ_LINK_MAX);
        if (flen[i] != (int)(SQ_LINK_OVERHEAD + g_lens[i]))
            return 0;
        /* header sanity: magic, type, seq == i+1, len */
        if (frames[i][0] != SQ_LINK_MAGIC0 || frames[i][1] != SQ_LINK_MAGIC1 ||
            frames[i][2] != g_types[i] ||
            frames[i][3] != 0 || frames[i][4] != 0 || frames[i][5] != 0 ||
            frames[i][6] != (uint8_t)(i + 1) ||
            frames[i][7] != (uint8_t)(g_lens[i] >> 8) ||
            frames[i][8] != (uint8_t)g_lens[i])
            return 0;
    }
    return 1;
}

static void test_link_frames(void)
{
    sq_link *tx = sq_link_create(g_key, g_sid);
    sq_link *rx = sq_link_create(g_key, g_sid);
    uint64_t ok = 0, bad = 0, last = 0;
    char label[96];

    if (!tx || !rx) {
        check("link create", 0);
        sq_link_destroy(tx);
        sq_link_destroy(rx);
        return;
    }
    check("link create", 1);

    check("link encode 3 frames (size/header/seq)", encode_three(tx, g_frames, g_flen));

    for (int i = 0; i < PT_MAX; i++) {
        uint8_t type = 0;
        uint8_t out[512];
        size_t outlen = 0;

        snprintf(label, sizeof label, "link decode frame %d roundtrip", i);
        check(label,
              sq_link_decode(rx, g_frames[i], (size_t)g_flen[i], &type,
                             out, sizeof out, &outlen) == SQ_OK &&
              type == g_types[i] && outlen == g_lens[i] &&
              memcmp(out, g_pt[i], g_lens[i]) == 0);
    }

    sq_link_stats(rx, &ok, &bad, &last);
    check("link stats after 3 decodes", ok == 3 && bad == 0 && last == 3);

    sq_link_destroy(tx);
    sq_link_destroy(rx);
}

static void test_link_streaming(void)
{
    sq_link *tx = sq_link_create(g_key, g_sid);
    sq_link *rx = sq_link_create(g_key, g_sid);
    static uint8_t stream[PT_MAX * SQ_LINK_MAX];
    static uint8_t frames[PT_MAX][SQ_LINK_MAX];
    int flen[PT_MAX];
    size_t stream_len = 0;
    cb_ctx cb;
    uint64_t ok = 0, bad = 0, last = 0;
    int payloads_ok = 1;

    memset(&cb, 0, sizeof cb);
    if (!tx || !rx || !encode_three(tx, frames, flen)) {
        check("streaming setup", 0);
        sq_link_destroy(tx);
        sq_link_destroy(rx);
        return;
    }
    for (int i = 0; i < PT_MAX; i++) {
        memcpy(stream + stream_len, frames[i], (size_t)flen[i]);
        stream_len += (size_t)flen[i];
    }

    check("streaming feed accepts bytes one at a time",
          feed_bytewise(rx, frame_cb, &cb, stream, stream_len) == SQ_OK);

    check("streaming callback sees all 3 frames (types)",
          cb.count == 3 && cb.overflow == 0 &&
          cb.types[0] == g_types[0] && cb.types[1] == g_types[1] &&
          cb.types[2] == g_types[2]);

    for (int i = 0; i < cb.count && i < PT_MAX; i++) {
        if (cb.lens[i] != g_lens[i] ||
            memcmp(cb.pts[i], g_pt[i], g_lens[i]) != 0)
            payloads_ok = 0;
    }
    check("streaming callback sees all 3 payloads", payloads_ok);

    sq_link_stats(rx, &ok, &bad, &last);
    check("streaming stats after clean stream", ok == 3 && bad == 0 && last == 3);

    sq_link_destroy(tx);
    sq_link_destroy(rx);
}

static void test_link_corruption(void)
{
    sq_link *tx = sq_link_create(g_key, g_sid);
    sq_link *rx = sq_link_create(g_key, g_sid);
    static uint8_t stream[PT_MAX * SQ_LINK_MAX];
    static uint8_t frames[PT_MAX][SQ_LINK_MAX];
    int flen[PT_MAX];
    size_t stream_len = 0;
    cb_ctx cb;
    uint64_t ok = 0, bad = 0, last = 0;
    sq_result r;

    memset(&cb, 0, sizeof cb);
    if (!tx || !rx || !encode_three(tx, frames, flen)) {
        check("corruption setup", 0);
        sq_link_destroy(tx);
        sq_link_destroy(rx);
        return;
    }
    for (int i = 0; i < PT_MAX; i++) {
        memcpy(stream + stream_len, frames[i], (size_t)flen[i]);
        stream_len += (size_t)flen[i];
    }
    /* Corrupt one payload byte inside the middle frame's ciphertext. */
    stream[(size_t)flen[0] + SQ_LINK_HDR + 2] ^= 0xff;

    r = sq_link_feed(rx, frame_cb, &cb, stream, stream_len);
    check("corrupted middle frame dropped, following frame decoded",
          r == SQ_OK && cb.count == 2 && cb.overflow == 0 &&
          cb.types[0] == g_types[0] && cb.types[1] == g_types[2] &&
          cb.lens[0] == g_lens[0] && cb.lens[1] == g_lens[2] &&
          memcmp(cb.pts[0], g_pt[0], g_lens[0]) == 0 &&
          memcmp(cb.pts[1], g_pt[2], g_lens[2]) == 0);

    sq_link_stats(rx, &ok, &bad, &last);
    check("corruption stats (2 good, >=1 bad)",
          ok == 2 && bad >= 1 && last == 3);

    sq_link_destroy(tx);
    sq_link_destroy(rx);
}

static void test_link_replay_and_resync(void)
{
    sq_link *tx = sq_link_create(g_key, g_sid);
    sq_link *rx = sq_link_create(g_key, g_sid);
    static uint8_t frame[SQ_LINK_MAX];
    uint8_t type = 0;
    uint8_t out[512];
    size_t outlen = 0;
    int flen;
    cb_ctx cb;
    uint64_t ok = 0, bad = 0, last = 0;

    if (!tx || !rx) {
        check("replay setup", 0);
        sq_link_destroy(tx);
        sq_link_destroy(rx);
        return;
    }
    flen = sq_link_encode(tx, SQ_FRAME_CONFIRM, g_pt[0], g_lens[0],
                          frame, SQ_LINK_MAX);
    if (flen < 0) {
        check("replay setup", 0);
        sq_link_destroy(tx);
        sq_link_destroy(rx);
        return;
    }

    /* Replay via one-shot decode. */
    check("replay of accepted frame is dropped (decode)",
          sq_link_decode(rx, frame, (size_t)flen, &type, out, sizeof out,
                         &outlen) == SQ_OK &&
          sq_link_decode(rx, frame, (size_t)flen, &type, out, sizeof out,
                         &outlen) == SQ_DROP);

    /* Replay via the streaming scanner. */
    memset(&cb, 0, sizeof cb);
    {
        sq_link *rx2 = sq_link_create(g_key, g_sid);

        sq_link_feed(rx2, frame_cb, &cb, frame, (size_t)flen);
        sq_link_feed(rx2, frame_cb, &cb, frame, (size_t)flen);
        sq_link_stats(rx2, &ok, &bad, &last);
        check("replay of accepted frame is dropped (feed)",
              cb.count == 1 && ok == 1 && bad == 1);
        sq_link_destroy(rx2);
    }

    /* Garbage before a valid frame must not prevent resync. */
    {
        sq_link *rx3 = sq_link_create(g_key, g_sid);
        static const uint8_t garbage[] = { 0x00, 'S', 0x13, 'Q', 0xff, 0x53, 0x00 };
        static uint8_t stream[sizeof garbage + SQ_LINK_MAX];

        memset(&cb, 0, sizeof cb);
        memcpy(stream, garbage, sizeof garbage);
        memcpy(stream + sizeof garbage, frame, (size_t)flen);
        check("streaming resyncs after leading garbage",
              sq_link_feed(rx3, frame_cb, &cb, stream,
                           sizeof garbage + (size_t)flen) == SQ_OK &&
              cb.count == 1 && cb.types[0] == SQ_FRAME_CONFIRM &&
              cb.lens[0] == g_lens[0] &&
              memcmp(cb.pts[0], g_pt[0], g_lens[0]) == 0);
        sq_link_destroy(rx3);
    }

    /* Direct decode must reject a frame with a broken CRC. */
    {
        static uint8_t broken[SQ_LINK_MAX];

        memcpy(broken, frame, (size_t)flen);
        broken[SQ_LINK_HDR + 1] ^= 0x01;
        check("decode rejects corrupted frame (bad CRC)",
              sq_link_decode(rx, broken, (size_t)flen, &type, out, sizeof out,
                             &outlen) == SQ_DROP);
    }

    /* A frame sealed under another session id must fail auth. */
    {
        sq_link *other = sq_link_create(g_key, g_sid ^ 0xabcdef01u);

        check("decode rejects wrong session id",
              other && sq_link_decode(other, frame, (size_t)flen, &type, out,
                                      sizeof out, &outlen) == SQ_DROP);
        sq_link_destroy(other);
    }

    /* Encoder argument validation. */
    {
        static uint8_t big[SQ_MAX_BLOCK + 1];
        static uint8_t bigframe[SQ_LINK_MAX + SQ_MAX_BLOCK];
        uint8_t tiny[8];

        memset(big, 0, sizeof big);
        check("encode rejects small output buffer and oversized plaintext",
              sq_link_encode(tx, SQ_FRAME_DATA, g_pt[0], g_lens[0], tiny,
                             sizeof tiny) < 0 &&
              sq_link_encode(tx, SQ_FRAME_DATA, big, sizeof big, bigframe,
                             sizeof bigframe) < 0);
    }

    sq_link_destroy(tx);
    sq_link_destroy(rx);
}

int main(void)
{
    link_setup_keys();

    test_crypto();
    test_link_frames();
    test_link_streaming();
    test_link_corruption();
    test_link_replay_and_resync();

    if (failures == 0) {
        printf("RESULT: PASS (all checks)\n");
        return 0;
    }
    printf("RESULT: FAIL (%d check(s) failed)\n", failures);
    return 1;
}
