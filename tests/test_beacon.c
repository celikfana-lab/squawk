/*
 * squawk beacon/handshake tests.
 *
 * Build/run (from the squawk directory):
 *   cc -O2 -g -Wall -Wextra -Iinclude -I/tmp/dsh-deps/prefix/usr/include \
 *      -D_GNU_SOURCE tests/test_beacon.c src/beacon/beacon.c \
 *      src/crypto/crypto.c src/common.c -lcrypto -lm -o /tmp/test_beacon
 *   /tmp/test_beacon
 *
 * Prints one PASS/FAIL line per assertion and exits non-zero on any failure.
 */
#include "crypto.h" /* must precede beacon.h: SQ_PUB_LEN is used there */
#include "beacon.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---- frame offsets (mirror of the wire format in beacon.c) -------------- */
enum {
    F_MAGIC  = 0,
    F_VER    = 2,
    F_TYPE   = 3,
    F_PEER   = 4,
    F_PUB    = 12,
    F_NONCE  = 44,
    F_BAUD   = 52,
    F_NAME   = 54,
    F_CRC    = 66
};

#define FRAME SQ_BEACON_FRAME_LEN
#define TRANSCRIPT (2 * FRAME)

static const uint8_t ID_A[SQ_BEACON_PEER_LEN] = { 0xA0, 0xA1, 0xA2, 0xA3,
                                                  0xA4, 0xA5, 0xA6, 0xA7 };
static const uint8_t ID_B[SQ_BEACON_PEER_LEN] = { 0xB0, 0xB1, 0xB2, 0xB3,
                                                  0xB4, 0xB5, 0xB6, 0xB7 };

static int g_checks;
static int g_fails;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (cond) {                                                            \
            printf("PASS: ");                                                  \
        } else {                                                               \
            g_fails++;                                                         \
            printf("FAIL: ");                                                  \
        }                                                                      \
        printf(__VA_ARGS__);                                                   \
        printf("\n");                                                          \
        fflush(stdout);                                                        \
    } while (0)

/* ---- helpers ----------------------------------------------------------- */

static int be16(const uint8_t *p)
{
    return ((int)p[0] << 8) | p[1];
}

static int frame_crc_ok(const uint8_t frame[FRAME])
{
    return be16(frame + F_CRC) == (int)sq_crc16(frame, F_CRC);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void refix_crc(uint8_t frame[FRAME])
{
    put_be16(frame + F_CRC, sq_crc16(frame, F_CRC));
}

static int all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return 0;
    return 1;
}

typedef struct {
    int iterations;
    uint8_t beacon[FRAME];
    uint8_t hello[FRAME];
    uint8_t confirm[FRAME];
    int beacon_len, hello_len, confirm_len;
    int other;
} hs_trace;

static void trace_capture(hs_trace *t, const uint8_t *frame, int len)
{
    switch (frame[F_TYPE]) {
    case 1:
        if (!t->beacon_len) { memcpy(t->beacon, frame, FRAME); t->beacon_len = len; }
        break;
    case 2:
        if (!t->hello_len) { memcpy(t->hello, frame, FRAME); t->hello_len = len; }
        break;
    case 3:
        if (!t->confirm_len) { memcpy(t->confirm, frame, FRAME); t->confirm_len = len; }
        break;
    default:
        t->other++;
        break;
    }
}

/* Full-frame relay: poll A -> feed B, poll B -> feed A, until established. */
static int pump_frames(sq_beacon *a, sq_beacon *b, hs_trace *t, int max_iters)
{
    int it;

    for (it = 0; it < max_iters; it++) {
        uint8_t frame[FRAME];
        int n;

        n = sq_beacon_poll(a, frame, sizeof frame);
        if (n > 0) {
            if (n != FRAME)
                return -1;
            trace_capture(t, frame, n);
            if (sq_beacon_feed(b, frame, (size_t)n) != SQ_OK)
                return -1;
        }
        n = sq_beacon_poll(b, frame, sizeof frame);
        if (n > 0) {
            if (n != FRAME)
                return -1;
            trace_capture(t, frame, n);
            if (sq_beacon_feed(a, frame, (size_t)n) != SQ_OK)
                return -1;
        }
        t->iterations = it + 1;
        if (sq_beacon_established(a) && sq_beacon_established(b))
            return it;
    }
    return -1;
}

/* Full handshake with assertions shared by several cases. */
static void run_handshake(int a_max_baud, int b_max_baud, int expect_baud,
                          const char *tag)
{
    sq_beacon *a = sq_beacon_create(true, ID_A, "alice", a_max_baud);
    sq_beacon *b = sq_beacon_create(false, ID_B, "bob", b_max_baud);
    hs_trace t;
    uint8_t transcript[TRANSCRIPT];
    static const uint8_t zero_nonce[SQ_NONCE_LEN] = { 0 };
    uint8_t hash[32];
    uint32_t sid;

    memset(&t, 0, sizeof t);
    CHECK(a && b, "%s: create initiator and responder", tag);
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }

    CHECK(pump_frames(a, b, &t, 500) >= 0,
          "%s: both endpoints ESTABLISHED (bounded poll loop)", tag);
    CHECK(sq_beacon_established(a) && sq_beacon_established(b),
          "%s: sq_beacon_established() true on both sides", tag);
    CHECK(sq_beacon_get_state(a) == SQ_BEACON_ESTABLISHED &&
          sq_beacon_get_state(b) == SQ_BEACON_ESTABLISHED,
          "%s: state machine reports ESTABLISHED on both sides", tag);

    CHECK(sq_beacon_key(a) && sq_beacon_key(b) &&
          memcmp(sq_beacon_key(a), sq_beacon_key(b), SQ_KEY_LEN) == 0,
          "%s: derived session keys are equal", tag);
    CHECK(sq_beacon_session_id(a) == sq_beacon_session_id(b) &&
          sq_beacon_session_id(a) != 0,
          "%s: session ids are equal and non-zero", tag);
    CHECK(sq_beacon_baud(a) == expect_baud && sq_beacon_baud(b) == expect_baud,
          "%s: negotiated baud == %d (A=%d, B=%d)", tag, expect_baud,
          sq_beacon_baud(a), sq_beacon_baud(b));
    CHECK(sq_beacon_peer_id(a) &&
          memcmp(sq_beacon_peer_id(a), ID_B, SQ_BEACON_PEER_LEN) == 0,
          "%s: initiator learned the responder peer id", tag);
    CHECK(sq_beacon_peer_id(b) &&
          memcmp(sq_beacon_peer_id(b), ID_A, SQ_BEACON_PEER_LEN) == 0,
          "%s: responder learned the initiator peer id", tag);

    CHECK(t.beacon_len == FRAME && t.hello_len == FRAME && t.confirm_len == FRAME,
          "%s: captured BEACON/HELLO/CONFIRM frames", tag);
    if (t.beacon_len == FRAME && t.hello_len == FRAME &&
        t.confirm_len == FRAME) {
        CHECK(t.beacon[F_TYPE] == 1 && t.hello[F_TYPE] == 2 &&
              t.confirm[F_TYPE] == 3,
              "%s: frame type bytes are 1/2/3", tag);
        CHECK(frame_crc_ok(t.beacon) && frame_crc_ok(t.hello) &&
              frame_crc_ok(t.confirm),
              "%s: all captured frames carry a valid CRC-16", tag);
        CHECK(all_zero(t.confirm + F_NONCE, 8) &&
              all_zero(t.confirm + F_PUB + SQ_TAG_LEN, 16) &&
              all_zero(t.confirm + F_NAME, SQ_BEACON_NAME_LEN) &&
              be16(t.confirm + F_BAUD) == expect_baud,
              "%s: CONFIRM layout (tag|zeros, nonce=0, name=0, baud=neg)", tag);

        /* Independent re-derivation from the wire bytes. */
        memcpy(transcript, t.beacon, FRAME);
        memcpy(transcript + FRAME, t.hello, FRAME);
        CHECK(sq_sha256(transcript, TRANSCRIPT, hash) == 0,
              "%s: independent SHA-256 over transcript", tag);
        sid = ((uint32_t)hash[0] << 24) | ((uint32_t)hash[1] << 16) |
              ((uint32_t)hash[2] << 8) | (uint32_t)hash[3];
        CHECK(sid == sq_beacon_session_id(a),
              "%s: session id == first 4 bytes of SHA-256(transcript)", tag);
        CHECK(sq_aead_open(sq_beacon_key(a), zero_nonce, transcript,
                           TRANSCRIPT, NULL, 0, t.confirm + F_PUB, NULL) == 0,
              "%s: CONFIRM tag verifies over the exact transcript", tag);
    }

    CHECK(sq_beacon_poll(a, t.beacon, FRAME) == 0,
          "%s: established initiator poll() returns 0", tag);
    CHECK(sq_beacon_poll(b, t.hello, FRAME) == 0,
          "%s: established responder poll() returns 0", tag);

    sq_beacon_destroy(a);
    sq_beacon_destroy(b);
}

/* Chunked relay: bytes are queued and delivered in the given chunk pattern. */
static int pump_chunked(sq_beacon *a, sq_beacon *b, int max_iters,
                        const int *pattern, int patlen)
{
    uint8_t qa[512], qb[512]; /* bytes waiting to be fed to A / to B */
    size_t la = 0, lb = 0;
    int it, k = 0;

    for (it = 0; it < max_iters; it++) {
        uint8_t frame[FRAME];
        int n;

        n = sq_beacon_poll(a, frame, sizeof frame);
        if (n > 0) {
            if (n != FRAME || lb + (size_t)n > sizeof qb)
                return -1;
            memcpy(qb + lb, frame, (size_t)n);
            lb += (size_t)n;
        }
        n = sq_beacon_poll(b, frame, sizeof frame);
        if (n > 0) {
            if (n != FRAME || la + (size_t)n > sizeof qa)
                return -1;
            memcpy(qa + la, frame, (size_t)n);
            la += (size_t)n;
        }

        if (la > 0) {
            size_t take = (size_t)pattern[k++ % patlen];
            if (take > la)
                take = la;
            if (sq_beacon_feed(a, qa, take) != SQ_OK)
                return -1;
            memmove(qa, qa + take, la - take);
            la -= take;
        }
        if (lb > 0) {
            size_t take = (size_t)pattern[k++ % patlen];
            if (take > lb)
                take = lb;
            if (sq_beacon_feed(b, qb, take) != SQ_OK)
                return -1;
            memmove(qb, qb + take, lb - take);
            lb -= take;
        }

        if (sq_beacon_established(a) && sq_beacon_established(b))
            return it;
    }
    return -1;
}

static void run_chunked_handshake(const char *tag, const int *pattern,
                                  int patlen)
{
    sq_beacon *a = sq_beacon_create(true, ID_A, "alice", 4800);
    sq_beacon *b = sq_beacon_create(false, ID_B, "bob", 9600);

    CHECK(a && b, "%s: create endpoints", tag);
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }
    CHECK(pump_chunked(a, b, 20000, pattern, patlen) >= 0,
          "%s: handshake completes with byte-stream re-chunking", tag);
    CHECK(sq_beacon_established(a) && sq_beacon_established(b),
          "%s: both established", tag);
    CHECK(sq_beacon_key(a) && sq_beacon_key(b) &&
          memcmp(sq_beacon_key(a), sq_beacon_key(b), SQ_KEY_LEN) == 0,
          "%s: equal session keys", tag);
    CHECK(sq_beacon_session_id(a) == sq_beacon_session_id(b),
          "%s: equal session ids", tag);
    CHECK(sq_beacon_baud(a) == 4800 && sq_beacon_baud(b) == 4800,
          "%s: negotiated baud == min(4800, 9600)", tag);
    CHECK(sq_beacon_peer_id(a) &&
          memcmp(sq_beacon_peer_id(a), ID_B, SQ_BEACON_PEER_LEN) == 0 &&
          sq_beacon_peer_id(b) &&
          memcmp(sq_beacon_peer_id(b), ID_A, SQ_BEACON_PEER_LEN) == 0,
          "%s: peer ids exchanged", tag);
    sq_beacon_destroy(a);
    sq_beacon_destroy(b);
}

/* ---- test 1: nominal exchange + rate negotiation/clamping -------------- */

static void test_nominal_exchange(void)
{
    run_handshake(12000, 2400, 2400, "t1 min(12000,2400)");
    run_handshake(2400, 12000, 2400, "t1 min(2400,12000)");
    run_handshake(100, 2400, 300, "t1 clamp low");
    run_handshake(50000, 50000, 12000, "t1 clamp high");
    run_handshake(9600, 9600, 9600, "t1 equal rates");
}

/* ---- test 2: byte-by-byte and irregular chunking ----------------------- */

static void test_chunked_delivery(void)
{
    static const int one[] = { 1 };
    static const int irregular[] = { 1, 3, 2, 7, 5, 1, 4, 6, 2, 8, 1, 3 };

    run_chunked_handshake("t2 byte-at-a-time", one, 1);
    run_chunked_handshake("t2 irregular chunks", irregular,
                          (int)(sizeof irregular / sizeof irregular[0]));
}

/* ---- test 3: tampering, CRC rejection, bad CONFIRM tag ----------------- */

static void test_tamper(void)
{
    sq_beacon *a = sq_beacon_create(true, ID_A, "alice", 2400);
    sq_beacon *b = sq_beacon_create(false, ID_B, "bob", 2400);
    uint8_t beacon[FRAME], hello[FRAME], confirm[FRAME], bad[FRAME];
    int n;

    CHECK(a && b, "t3: create tamper endpoints");
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }

    n = sq_beacon_poll(a, beacon, FRAME);
    CHECK(n == FRAME && beacon[F_TYPE] == 1, "t3: initiator emits BEACON");
    sq_beacon_feed(b, beacon, (size_t)n);
    n = sq_beacon_poll(b, hello, FRAME);
    CHECK(n == FRAME && hello[F_TYPE] == 2, "t3: responder emits HELLO");

    /* (a) Tampered HELLO byte with stale CRC: the initiator must reject it. */
    memcpy(bad, hello, FRAME);
    bad[F_NAME] ^= 0x01;
    CHECK(!frame_crc_ok(bad), "t3a: tampered HELLO fails the CRC check");
    CHECK(sq_beacon_feed(a, bad, FRAME) == SQ_OK,
          "t3a: feed() tolerates a corrupted frame");
    CHECK(!sq_beacon_established(a) &&
          sq_beacon_get_state(a) == SQ_BEACON_WAIT_HELLO,
          "t3a: initiator does not establish from a CRC-corrupt HELLO");

    /* Recovery: the scanner resynchronises on the next intact HELLO. */
    CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK,
          "t3a: feed() resynchronises after garbage");
    n = sq_beacon_poll(a, confirm, FRAME);
    CHECK(n == FRAME && confirm[F_TYPE] == 3 && frame_crc_ok(confirm),
          "t3a: valid HELLO yields a well-formed CONFIRM");
    CHECK(sq_beacon_established(a), "t3a: initiator establishes after resync");
    sq_beacon_feed(b, confirm, (size_t)n);
    CHECK(sq_beacon_established(b),
          "t3a: responder establishes from the valid CONFIRM");
    CHECK(sq_beacon_key(a) && sq_beacon_key(b) &&
          memcmp(sq_beacon_key(a), sq_beacon_key(b), SQ_KEY_LEN) == 0,
          "t3a: recovered handshake agrees on the session key");
    sq_beacon_destroy(a);
    sq_beacon_destroy(b);

    /* (b) Relay tamper with a fixed-up CRC: responder must reject CONFIRM. */
    a = sq_beacon_create(true, ID_A, "alice", 2400);
    b = sq_beacon_create(false, ID_B, "bob", 2400);
    CHECK(a && b, "t3b: create relay-tamper endpoints");
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }
    n = sq_beacon_poll(a, beacon, FRAME); /* BEACON */
    sq_beacon_feed(b, beacon, (size_t)n);
    n = sq_beacon_poll(b, hello, FRAME); /* HELLO */
    CHECK(n == FRAME && hello[F_TYPE] == 2, "t3b: responder HELLO captured");

    memcpy(bad, hello, FRAME);
    bad[F_NAME] ^= 0x80; /* relayed corruption the CRC cannot catch */
    refix_crc(bad);
    CHECK(frame_crc_ok(bad), "t3b: tampered HELLO has a recomputed valid CRC");
    CHECK(sq_beacon_feed(a, bad, FRAME) == SQ_OK,
          "t3b: initiator accepts the CRC-valid tampered HELLO");
    n = sq_beacon_poll(a, confirm, FRAME);
    CHECK(n == FRAME && confirm[F_TYPE] == 3 && sq_beacon_established(a),
          "t3b: initiator is ESTABLISHED on its corrupted transcript");
    sq_beacon_feed(b, confirm, (size_t)n);
    CHECK(!sq_beacon_established(b) &&
          sq_beacon_get_state(b) == SQ_BEACON_WAIT_CONFIRM,
          "t3b: responder stays unestablished (transcript/tag mismatch)");
    sq_beacon_destroy(a);
    sq_beacon_destroy(b);

    /* (c) Explicit bad CONFIRM tag + replay of a valid CONFIRM. */
    a = sq_beacon_create(true, ID_A, "alice", 2400);
    b = sq_beacon_create(false, ID_B, "bob", 2400);
    CHECK(a && b, "t3c: create CONFIRM-tamper endpoints");
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }
    n = sq_beacon_poll(a, beacon, FRAME);
    sq_beacon_feed(b, beacon, (size_t)n);
    n = sq_beacon_poll(b, hello, FRAME);
    sq_beacon_feed(a, hello, (size_t)n);
    n = sq_beacon_poll(a, confirm, FRAME);
    CHECK(n == FRAME && confirm[F_TYPE] == 3 && sq_beacon_established(a),
          "t3c: initiator produced CONFIRM and is established");
    CHECK(!sq_beacon_established(b), "t3c: responder not yet established");

    memcpy(bad, confirm, FRAME);
    bad[F_PUB] ^= 0x01; /* corrupt the GCM tag */
    CHECK(!frame_crc_ok(bad), "t3c: tag corruption breaks the CRC");
    CHECK(sq_beacon_feed(b, bad, FRAME) == SQ_OK &&
          !sq_beacon_established(b),
          "t3c: CRC-corrupt CONFIRM does not establish the responder");

    refix_crc(bad); /* now structurally valid, only the tag is wrong */
    CHECK(frame_crc_ok(bad), "t3c: tampered CONFIRM with fixed CRC");
    CHECK(sq_beacon_feed(b, bad, FRAME) == SQ_OK &&
          !sq_beacon_established(b) &&
          sq_beacon_get_state(b) == SQ_BEACON_WAIT_CONFIRM,
          "t3c: wrong GCM tag keeps the responder unestablished");

    /* The genuine CONFIRM still works. */
    CHECK(sq_beacon_feed(b, confirm, FRAME) == SQ_OK &&
          sq_beacon_established(b),
          "t3c: genuine CONFIRM establishes the responder");
    {
        uint8_t key_copy[SQ_KEY_LEN];
        uint32_t sid = sq_beacon_session_id(b);
        int baud = sq_beacon_baud(b);
        const uint8_t *pid = sq_beacon_peer_id(b);

        memcpy(key_copy, sq_beacon_key(b), SQ_KEY_LEN);
        CHECK(sq_beacon_feed(b, confirm, FRAME) == SQ_OK &&
              sq_beacon_feed(b, confirm, FRAME) == SQ_OK,
              "t3c: replayed CONFIRMs are accepted harmlessly");
        CHECK(sq_beacon_established(b) &&
              memcmp(sq_beacon_key(b), key_copy, SQ_KEY_LEN) == 0 &&
              sq_beacon_session_id(b) == sid && sq_beacon_baud(b) == baud &&
              sq_beacon_peer_id(b) == pid,
              "t4: replay does not change state, key, session id or baud");
        CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK &&
              sq_beacon_established(a) &&
              memcmp(sq_beacon_key(a), key_copy, SQ_KEY_LEN) == 0,
              "t4: replaying HELLO does not disturb the initiator");
    }
    sq_beacon_destroy(a);
    sq_beacon_destroy(b);
}

/* ---- test 5: frame shape, CRC, quiet poll ------------------------------ */

static void test_frame_and_poll(void)
{
    sq_beacon *a = sq_beacon_create(true, ID_A, "alice", 2400);
    sq_beacon *b = sq_beacon_create(false, ID_B, "bob", 2400);
    uint8_t frame[FRAME];
    uint8_t beacon[FRAME];
    uint8_t small[8];
    int n;

    CHECK(FRAME == 68 && SQ_BEACON_FRAME_LEN == 68,
          "t5: SQ_BEACON_FRAME_LEN == 68");
    CHECK(a && b, "t5: create endpoints");
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }

    CHECK(sq_beacon_poll(a, small, sizeof small) == 0,
          "t5: poll() ignores an undersized output buffer");
    n = sq_beacon_poll(a, beacon, FRAME);
    CHECK(n == FRAME, "t5: initiator emits a frame on the first poll()");
    CHECK(beacon[F_MAGIC] == 'B' && beacon[F_MAGIC + 1] == 'K' &&
          beacon[F_VER] == 1 && beacon[F_TYPE] == 1,
          "t5: BEACON magic/version/type are correct");
    CHECK(frame_crc_ok(beacon), "t5: BEACON CRC-16 is valid");
    CHECK(be16(beacon + F_BAUD) == 2400, "t5: BEACON advertises our max baud");
    CHECK(sq_beacon_poll(a, frame, FRAME) == 0,
          "t5: poll() returns 0 when the retransmit timer is not due");
    CHECK(sq_beacon_poll(b, frame, FRAME) == 0,
          "t5: idle responder poll() returns 0");

    {
        static const uint8_t junk[] = { 'x', 'B', 'z', 0, 0xFF, 'K', 'B' };
        CHECK(sq_beacon_feed(b, junk, sizeof junk) == SQ_OK &&
              !sq_beacon_established(b) &&
              sq_beacon_get_state(b) == SQ_BEACON_IDLE,
              "t5: garbage bytes are ignored, responder stays IDLE");
    }

    /* Partial frame must be buffered until complete. */
    CHECK(sq_beacon_feed(b, beacon, 10) == SQ_OK,
          "t5: first 10 BEACON bytes buffered");
    CHECK(sq_beacon_get_state(b) == SQ_BEACON_IDLE,
          "t5: partial BEACON does not move the state machine");
    CHECK(sq_beacon_feed(b, beacon + 10, FRAME - 10) == SQ_OK,
          "t5: remaining BEACON bytes complete the frame");
    CHECK(sq_beacon_get_state(b) == SQ_BEACON_WAIT_CONFIRM,
          "t5: responder answers the reassembled BEACON");
    n = sq_beacon_poll(b, frame, FRAME);
    CHECK(n == FRAME && frame[F_TYPE] == 2 && frame_crc_ok(frame),
          "t5: responder emits a valid HELLO");

    sq_beacon_destroy(a);
    sq_beacon_destroy(b);
}

/* ---- test 6: independent X25519 agreement ------------------------------ */

static void test_x25519(void)
{
    uint8_t a_priv[SQ_PUB_LEN], a_pub[SQ_PUB_LEN];
    uint8_t b_priv[SQ_PUB_LEN], b_pub[SQ_PUB_LEN];
    uint8_t ab[SQ_PUB_LEN], ba[SQ_PUB_LEN];

    CHECK(sq_x25519_keypair(a_priv, a_pub) == 0 &&
          sq_x25519_keypair(b_priv, b_pub) == 0,
          "t6: independent X25519 keypairs generated");
    CHECK(sq_x25519(ab, a_priv, b_pub) == 0 &&
          sq_x25519(ba, b_priv, a_pub) == 0,
          "t6: both sides derive a shared secret");
    CHECK(memcmp(ab, ba, SQ_PUB_LEN) == 0,
          "t6: X25519 shared secrets agree in both directions");
}

/* ---- test 7: lost-CONFIRM recovery + resend rate limiting --------------- */

static void sleep_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void test_confirm_recovery(void)
{
    sq_beacon *a = sq_beacon_create(true, ID_A, "alice", 2400);
    sq_beacon *b = sq_beacon_create(false, ID_B, "bob", 2400);
    uint8_t beacon[FRAME], hello[FRAME];
    uint8_t confirm1[FRAME], confirm2[FRAME], other[FRAME];
    uint8_t key_a[SQ_KEY_LEN];
    int n;

    CHECK(a && b, "t7: create endpoints");
    if (!a || !b) {
        sq_beacon_destroy(a);
        sq_beacon_destroy(b);
        return;
    }

    /* Drive the exchange up to the initiator emitting its first CONFIRM. */
    n = sq_beacon_poll(a, beacon, FRAME);
    CHECK(n == FRAME && beacon[F_TYPE] == 1, "t7: BEACON emitted");
    sq_beacon_feed(b, beacon, (size_t)n);
    n = sq_beacon_poll(b, hello, FRAME);
    CHECK(n == FRAME && hello[F_TYPE] == 2 && frame_crc_ok(hello),
          "t7: HELLO emitted");
    sq_beacon_feed(a, hello, (size_t)n);
    n = sq_beacon_poll(a, confirm1, FRAME);
    CHECK(n == FRAME && confirm1[F_TYPE] == 3 && frame_crc_ok(confirm1),
          "t7: first CONFIRM emitted");
    CHECK(sq_beacon_established(a),
          "t7: initiator is ESTABLISHED after emitting CONFIRM");
    CHECK(!sq_beacon_established(b) &&
          sq_beacon_get_state(b) == SQ_BEACON_WAIT_CONFIRM,
          "t7: responder stays WAIT_CONFIRM (first CONFIRM 'lost')");
    memcpy(key_a, sq_beacon_key(a), SQ_KEY_LEN);

    /* A duplicate HELLO right away must not cause a CONFIRM burst. */
    CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK,
          "t7: duplicate HELLO accepted while ESTABLISHED");
    CHECK(sq_beacon_poll(a, other, FRAME) == 0,
          "t7: CONFIRM resend is rate limited just after the first send");

    /*
     * The responder retransmits HELLO ~1 s later (its CONFIRM never arrived).
     * The initiator must re-emit the identical CONFIRM so it can complete.
     */
    sleep_ms(1100);
    n = sq_beacon_poll(b, beacon, FRAME);
    CHECK(n == FRAME && beacon[F_TYPE] == 2 &&
          memcmp(beacon, hello, FRAME) == 0,
          "t7: responder retransmits the identical HELLO");
    CHECK(sq_beacon_feed(a, beacon, (size_t)n) == SQ_OK,
          "t7: HELLO retransmit accepted");
    n = sq_beacon_poll(a, confirm2, FRAME);
    CHECK(n == FRAME && confirm2[F_TYPE] == 3 && frame_crc_ok(confirm2),
          "t7: initiator re-emits CONFIRM for the duplicate HELLO");
    CHECK(n == FRAME && memcmp(confirm1, confirm2, FRAME) == 0,
          "t7: resent CONFIRM is byte-identical (same transcript/tag)");
    CHECK(sq_beacon_established(a) &&
          memcmp(sq_beacon_key(a), key_a, SQ_KEY_LEN) == 0,
          "t7: resend does not re-derive or change the initiator key");
    sq_beacon_feed(b, confirm2, (size_t)n);
    CHECK(sq_beacon_established(b),
          "t7: responder establishes from the resent CONFIRM");
    CHECK(memcmp(sq_beacon_key(a), sq_beacon_key(b), SQ_KEY_LEN) == 0 &&
          sq_beacon_session_id(a) == sq_beacon_session_id(b),
          "t7: recovered session agrees on key and session id");

    /* A HELLO with different bytes must be ignored even once the limit lapses. */
    memcpy(other, hello, FRAME);
    other[F_NAME] ^= 0x01;
    refix_crc(other);
    CHECK(frame_crc_ok(other), "t7: differing HELLO has a valid CRC");
    sleep_ms(1100);
    CHECK(sq_beacon_feed(a, other, FRAME) == SQ_OK,
          "t7: differing HELLO is accepted as bytes");
    CHECK(sq_beacon_poll(a, confirm2, FRAME) == 0,
          "t7: differing HELLO bytes are ignored (no CONFIRM)");
    CHECK(sq_beacon_established(a) &&
          memcmp(sq_beacon_key(a), key_a, SQ_KEY_LEN) == 0,
          "t7: differing HELLO does not re-derive the key");

    /* Burst of identical duplicate HELLOs -> exactly one CONFIRM. */
    CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK &&
          sq_beacon_feed(a, hello, FRAME) == SQ_OK &&
          sq_beacon_feed(a, hello, FRAME) == SQ_OK,
          "t7: burst of three duplicate HELLOs accepted");
    n = sq_beacon_poll(a, confirm2, FRAME);
    CHECK(n == FRAME && confirm2[F_TYPE] == 3,
          "t7: burst yields exactly one CONFIRM");
    CHECK(sq_beacon_poll(a, confirm2, FRAME) == 0 &&
          sq_beacon_poll(a, confirm2, FRAME) == 0,
          "t7: poll() returns 0 in between (no CONFIRM spam)");
    CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK &&
          sq_beacon_poll(a, confirm2, FRAME) == 0,
          "t7: duplicate HELLOs inside the same second stay quiet");
    sleep_ms(1100);
    CHECK(sq_beacon_feed(a, hello, FRAME) == SQ_OK &&
          sq_beacon_poll(a, confirm2, FRAME) == FRAME,
          "t7: after ~1 s a duplicate HELLO re-queues CONFIRM again");

    sq_beacon_destroy(a);
    sq_beacon_destroy(b);
}

int main(void)
{
    printf("== squawk beacon/handshake tests ==\n");
    test_nominal_exchange();
    test_chunked_delivery();
    test_tamper();
    test_frame_and_poll();
    test_x25519();
    test_confirm_recovery();
    printf("== %d checks, %d failed ==\n", g_checks, g_fails);
    if (g_fails != 0) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
