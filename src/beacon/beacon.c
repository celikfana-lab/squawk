/*
 * squawk beacon: plaintext discovery + X25519/HKDF session handshake.
 *
 * Control frame (SQ_BEACON_FRAME_LEN = 68 bytes; multi-byte integers BE):
 *
 *   off  len  field
 *     0    2  magic "BK"
 *     2    1  version (1)
 *     3    1  type: 1 = BEACON, 2 = HELLO, 3 = CONFIRM
 *     4    8  peer_id      identity of the sender
 *    12   32  pub          BEACON/HELLO: sender's ephemeral X25519 public key
 *                          CONFIRM: 16-byte AES-GCM tag then 16 zero bytes
 *    44    8  nonce        BEACON/HELLO: sender's 8-byte handshake nonce
 *                          CONFIRM: zero
 *    52    2  baud         BEACON/HELLO: sender's max data baud
 *                          CONFIRM: negotiated data baud
 *    54   12  name         NUL-padded sender name; CONFIRM: all zero
 *    66    2  crc16        CRC-16/CCITT-FALSE over bytes 0..65
 *
 * Handshake:
 *   initiator: BEACON (retransmitted ~1 s) -> receives HELLO -> derives key,
 *              emits CONFIRM and is ESTABLISHED. If CONFIRM is lost, a
 *              retransmitted byte-identical HELLO re-queues it (~1/s).
 *   responder: hears BEACON -> HELLO (retransmitted ~1 s), WAIT_CONFIRM ->
 *              verifies the CONFIRM tag over the exact transcript -> ESTABLISHED.
 *
 *   session key = HKDF-SHA256(salt = nonce_i || nonce_r,
 *                             ikm   = X25519(shared secret),
 *                             info  = "squawk-v1-session", 16 bytes)
 *   transcript  = exact BEACON frame bytes || exact HELLO frame bytes
 *   CONFIRM tag = AES-128-GCM seal of empty plaintext, AAD = transcript,
 *                 12-byte all-zero nonce, 16-byte tag.
 *   session id  = first 4 bytes of SHA-256(transcript), big endian.
 *
 * The create() peer_id argument is this endpoint's own identity: it is written
 * into every outgoing frame. sq_beacon_peer_id() reports the remote identity
 * learned from the peer's first valid frame.
 */
#include "crypto.h" /* SQ_PUB_LEN etc. before beacon.h uses them */
#include "beacon.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/crypto.h> /* OPENSSL_cleanse for handshake key material */

#define SQ_BC_MAGIC0      0x42 /* 'B' */
#define SQ_BC_MAGIC1      0x4B /* 'K' */
#define SQ_BC_VER         1

#define SQ_BC_TYPE_BEACON  1
#define SQ_BC_TYPE_HELLO   2
#define SQ_BC_TYPE_CONFIRM 3

#define SQ_BC_RETRY_MS    1000
/* CONFIRM resend floor (~1 s; slightly under to tolerate audio-path jitter). */
#define SQ_BC_CONFIRM_RESEND_MS 900
#define SQ_BC_BAUD_MIN    300
#define SQ_BC_BAUD_MAX    12000
#define SQ_BC_INFO        "squawk-v1-session"

#define SQ_BC_FRAME       SQ_BEACON_FRAME_LEN
#define SQ_BC_TRANSCRIPT  (2 * SQ_BC_FRAME)

/* Frame field offsets (see layout above). */
enum {
    OFF_MAGIC  = 0,
    OFF_VER    = 2,
    OFF_TYPE   = 3,
    OFF_PEER   = 4,
    OFF_PUB    = 12,
    OFF_NONCE  = 44,
    OFF_BAUD   = 52,
    OFF_NAME   = 54,
    OFF_CRC    = 66
};

struct sq_beacon {
    bool     initiator;
    uint8_t  self_id[SQ_BEACON_PEER_LEN];
    uint8_t  name[SQ_BEACON_NAME_LEN];
    int      max_baud;

    uint8_t  priv[SQ_PUB_LEN];
    uint8_t  pub[SQ_PUB_LEN];
    uint8_t  nonce[8];

    sq_beacon_state state;

    /* Outgoing control frame and its retransmit deadline. */
    uint8_t  tx_frame[SQ_BC_FRAME];
    uint64_t next_emit_ms;

    /* CONFIRM: queued on establishment, re-queued on duplicate HELLO. */
    bool     tx_confirm_pending;
    uint8_t  confirm_frame[SQ_BC_FRAME];

    /* Handshake material learned from the peer. */
    bool     have_peer;
    uint8_t  peer_id[SQ_BEACON_PEER_LEN];
    uint8_t  peer_pub[SQ_PUB_LEN];
    uint8_t  peer_nonce[8];
    int      peer_baud;
    uint8_t  rx_beacon[SQ_BC_FRAME]; /* exact bytes received, for transcript */

    /*
     * Initiator only: the HELLO accepted at establishment and the deadline for
     * resending CONFIRM. A lost CONFIRM is recovered when the responder's
     * HELLO retransmit arrives -- byte-identical only, at most ~1/s.
     */
    bool     have_rx_hello;
    uint8_t  rx_hello[SQ_BC_FRAME];
    uint64_t next_confirm_ms;

    /* Established session. */
    uint8_t  key[SQ_KEY_LEN];
    uint32_t session_id;
    int      baud;

    /* Byte-stream scanner scratch (always < SQ_BC_FRAME after a scan). */
    uint8_t *rx;
    size_t   rx_len;
};

/* ---- small helpers ------------------------------------------------------ */

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int clamp_baud(int baud)
{
    if (baud < SQ_BC_BAUD_MIN)
        return SQ_BC_BAUD_MIN;
    if (baud > SQ_BC_BAUD_MAX)
        return SQ_BC_BAUD_MAX;
    return baud;
}

/* ---- frame encode / validate -------------------------------------------- */

static void build_frame(uint8_t out[SQ_BC_FRAME], uint8_t type,
                        const uint8_t peer_id[SQ_BEACON_PEER_LEN],
                        const uint8_t field32[32], const uint8_t nonce8[8],
                        uint16_t baud, const uint8_t name[SQ_BEACON_NAME_LEN])
{
    uint16_t crc;

    out[OFF_MAGIC] = SQ_BC_MAGIC0;
    out[OFF_MAGIC + 1] = SQ_BC_MAGIC1;
    out[OFF_VER] = SQ_BC_VER;
    out[OFF_TYPE] = type;
    memcpy(out + OFF_PEER, peer_id, SQ_BEACON_PEER_LEN);
    memcpy(out + OFF_PUB, field32, 32);
    memcpy(out + OFF_NONCE, nonce8, 8);
    put_be16(out + OFF_BAUD, baud);
    memcpy(out + OFF_NAME, name, SQ_BEACON_NAME_LEN);
    crc = sq_crc16(out, OFF_CRC);
    put_be16(out + OFF_CRC, crc);
}

static bool frame_valid(const uint8_t frame[SQ_BC_FRAME])
{
    if (frame[OFF_MAGIC] != SQ_BC_MAGIC0 ||
        frame[OFF_MAGIC + 1] != SQ_BC_MAGIC1)
        return false;
    if (frame[OFF_VER] != SQ_BC_VER)
        return false;
    return get_be16(frame + OFF_CRC) == sq_crc16(frame, OFF_CRC);
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/* ---- key agreement ------------------------------------------------------ */

/*
 * session key from X25519 + HKDF-SHA256. salt is nonce_i || nonce_r, so the
 * initiator supplies its own nonce first and the responder the peer's first.
 */
static int derive_key(const sq_beacon *b, const uint8_t peer_pub[SQ_PUB_LEN],
                      const uint8_t peer_nonce[8], bool initiator,
                      uint8_t out_key[SQ_KEY_LEN])
{
    uint8_t shared[SQ_PUB_LEN];
    uint8_t salt[16];
    int rc;

    if (initiator) {
        memcpy(salt, b->nonce, 8);
        memcpy(salt + 8, peer_nonce, 8);
    } else {
        memcpy(salt, peer_nonce, 8);
        memcpy(salt + 8, b->nonce, 8);
    }

    if (sq_x25519(shared, b->priv, peer_pub) != 0)
        return -1;

    rc = sq_hkdf_sha256(salt, sizeof salt, shared, sizeof shared,
                        (const uint8_t *)SQ_BC_INFO,
                        sizeof(SQ_BC_INFO) - 1, out_key, SQ_KEY_LEN);
    OPENSSL_cleanse(shared, sizeof shared); /* crypto.h does not export it */
    return rc;
}

static uint32_t transcript_session_id(const uint8_t *transcript)
{
    uint8_t hash[32];
    uint32_t id;

    if (sq_sha256(transcript, SQ_BC_TRANSCRIPT, hash) != 0)
        return 0;
    id = ((uint32_t)hash[0] << 24) | ((uint32_t)hash[1] << 16) |
         ((uint32_t)hash[2] << 8) | (uint32_t)hash[3];
    OPENSSL_cleanse(hash, sizeof hash);
    return id;
}

static int negotiated_baud(const sq_beacon *b)
{
    int peer = b->peer_baud;

    if (peer < b->max_baud)
        return clamp_baud(peer);
    return clamp_baud(b->max_baud);
}

/* ---- inbound frame handling --------------------------------------------- */

static void make_confirm(sq_beacon *b, const uint8_t *transcript)
{
    uint8_t zeros[32];
    uint8_t tag[SQ_TAG_LEN];
    uint8_t zeros_nonce[8];
    uint8_t zeros_name[SQ_BEACON_NAME_LEN];
    static const uint8_t gcm_nonce[SQ_NONCE_LEN] = { 0 };

    memset(zeros, 0, sizeof zeros);
    memset(zeros_nonce, 0, sizeof zeros_nonce);
    memset(zeros_name, 0, sizeof zeros_name);

    if (sq_aead_seal(b->key, gcm_nonce, transcript, SQ_BC_TRANSCRIPT,
                     NULL, 0, NULL, tag) != 0) {
        b->state = SQ_BEACON_FAILED;
        return;
    }
    memcpy(zeros, tag, SQ_TAG_LEN);
    build_frame(b->confirm_frame, SQ_BC_TYPE_CONFIRM, b->self_id, zeros,
                zeros_nonce, (uint16_t)b->baud, zeros_name);
    b->tx_confirm_pending = true;
    b->next_confirm_ms = now_ms() + SQ_BC_CONFIRM_RESEND_MS;
}

static sq_result initiator_on_hello(sq_beacon *b, const uint8_t frame[SQ_BC_FRAME])
{
    uint8_t transcript[SQ_BC_TRANSCRIPT];
    uint8_t key[SQ_KEY_LEN];

    /* Out of phase / duplicate HELLO. */
    if (b->state != SQ_BEACON_IDLE && b->state != SQ_BEACON_WAIT_HELLO)
        return SQ_OK;
    if (b->tx_confirm_pending)
        return SQ_OK;
    if (memcmp(frame + OFF_PEER, b->self_id, SQ_BEACON_PEER_LEN) == 0)
        return SQ_OK; /* our own frame looped back */

    if (derive_key(b, frame + OFF_PUB, frame + OFF_NONCE, true, key) != 0)
        return SQ_OK; /* bad peer key: ignore, keep beaconing */

    memcpy(b->peer_id, frame + OFF_PEER, SQ_BEACON_PEER_LEN);
    memcpy(b->peer_pub, frame + OFF_PUB, SQ_PUB_LEN);
    memcpy(b->peer_nonce, frame + OFF_NONCE, 8);
    b->peer_baud = get_be16(frame + OFF_BAUD);
    b->have_peer = true;

    /* our BEACON as transmitted || HELLO as received */
    memcpy(transcript, b->tx_frame, SQ_BC_FRAME);
    memcpy(transcript + SQ_BC_FRAME, frame, SQ_BC_FRAME);

    memcpy(b->key, key, SQ_KEY_LEN);
    OPENSSL_cleanse(key, sizeof key);
    b->baud = negotiated_baud(b);
    b->session_id = transcript_session_id(transcript);
    memcpy(b->rx_hello, frame, SQ_BC_FRAME);
    b->have_rx_hello = true;

    make_confirm(b, transcript);
    return SQ_OK;
}

/*
 * An ESTABLISHED initiator keeps its BEACON/CONFIRM transcript. If the
 * responder did not receive CONFIRM it retransmits HELLO (~1 s); seeing the
 * same HELLO again means the CONFIRM was lost, so queue it once more.
 *
 * Only byte-identical HELLOs are honoured: keys are never re-derived and a
 * HELLO with different bytes is ignored. Re-queues are rate limited to roughly
 * one per second so a burst of duplicate HELLOs cannot spam the channel.
 */
static void initiator_on_duplicate_hello(sq_beacon *b,
                                         const uint8_t frame[SQ_BC_FRAME])
{
    uint64_t now;

    if (!b->have_rx_hello || memcmp(frame, b->rx_hello, SQ_BC_FRAME) != 0)
        return; /* different transcript: leave the session alone */
    if (b->tx_confirm_pending)
        return; /* one is already queued */
    now = now_ms();
    if (now < b->next_confirm_ms)
        return; /* rate limited */
    b->tx_confirm_pending = true;
    b->next_confirm_ms = now + SQ_BC_CONFIRM_RESEND_MS;
}

static sq_result responder_on_beacon(sq_beacon *b, const uint8_t frame[SQ_BC_FRAME])
{
    if (b->state != SQ_BEACON_IDLE)
        return SQ_OK; /* already answering / established: duplicate BEACON */
    if (memcmp(frame + OFF_PEER, b->self_id, SQ_BEACON_PEER_LEN) == 0)
        return SQ_OK;

    memcpy(b->peer_id, frame + OFF_PEER, SQ_BEACON_PEER_LEN);
    memcpy(b->peer_pub, frame + OFF_PUB, SQ_PUB_LEN);
    memcpy(b->peer_nonce, frame + OFF_NONCE, 8);
    b->peer_baud = get_be16(frame + OFF_BAUD);
    b->have_peer = true;
    memcpy(b->rx_beacon, frame, SQ_BC_FRAME);

    build_frame(b->tx_frame, SQ_BC_TYPE_HELLO, b->self_id, b->pub, b->nonce,
                (uint16_t)clamp_baud(b->max_baud), b->name);

    b->state = SQ_BEACON_WAIT_CONFIRM;
    b->next_emit_ms = 0; /* HELLO is due immediately */
    return SQ_OK;
}

static sq_result responder_on_confirm(sq_beacon *b, const uint8_t frame[SQ_BC_FRAME])
{
    uint8_t transcript[SQ_BC_TRANSCRIPT];
    uint8_t key[SQ_KEY_LEN];
    int baud;
    uint32_t sid;

    if (b->state != SQ_BEACON_WAIT_CONFIRM)
        return SQ_OK; /* duplicate/out of phase, including after ESTABLISHED */
    if (memcmp(frame + OFF_PEER, b->peer_id, SQ_BEACON_PEER_LEN) != 0)
        return SQ_OK;
    /* CONFIRM-specific layout checks. */
    if (!all_zero(frame + OFF_NONCE, 8))
        return SQ_OK;
    if (!all_zero(frame + OFF_PUB + SQ_TAG_LEN, 16))
        return SQ_OK;
    if (!all_zero(frame + OFF_NAME, SQ_BEACON_NAME_LEN))
        return SQ_OK;

    baud = clamp_baud(get_be16(frame + OFF_BAUD));
    if (baud != negotiated_baud(b))
        return SQ_OK;

    if (derive_key(b, b->peer_pub, b->peer_nonce, false, key) != 0)
        return SQ_OK;

    memcpy(transcript, b->rx_beacon, SQ_BC_FRAME);
    memcpy(transcript + SQ_BC_FRAME, b->tx_frame, SQ_BC_FRAME);
    sid = transcript_session_id(transcript);

    if (sq_aead_open(key, (const uint8_t[12]){ 0 }, transcript, SQ_BC_TRANSCRIPT,
                     NULL, 0, frame + OFF_PUB, NULL) != 0) {
        OPENSSL_cleanse(key, sizeof key);
        return SQ_OK; /* tag mismatch: stay in WAIT_CONFIRM */
    }

    memcpy(b->key, key, SQ_KEY_LEN);
    OPENSSL_cleanse(key, sizeof key);
    b->baud = baud;
    b->session_id = sid;
    b->state = SQ_BEACON_ESTABLISHED;
    return SQ_OK;
}

static sq_result handle_frame(sq_beacon *b, const uint8_t frame[SQ_BC_FRAME])
{
    uint8_t type = frame[OFF_TYPE];

    if (b->state == SQ_BEACON_FAILED)
        return SQ_OK;

    if (b->initiator) {
        if (type != SQ_BC_TYPE_HELLO)
            return SQ_OK; /* BEACON/CONFIRM are not ours to consume */
        if (b->state == SQ_BEACON_ESTABLISHED) {
            /* Lost CONFIRM: the responder keeps repeating the same HELLO. */
            initiator_on_duplicate_hello(b, frame);
            return SQ_OK;
        }
        return initiator_on_hello(b, frame);
    }

    if (b->state == SQ_BEACON_ESTABLISHED)
        return SQ_OK; /* duplicate CONFIRM/BEACON: ignore */
    if (type == SQ_BC_TYPE_BEACON)
        return responder_on_beacon(b, frame);
    if (type == SQ_BC_TYPE_CONFIRM)
        return responder_on_confirm(b, frame);
    return SQ_OK;
}

/*
 * Scan the buffered inbound byte stream. Complete, CRC-valid frames are
 * consumed and handled; on a bad CRC one byte is dropped so the scanner
 * resynchronises on the next "BK".
 */
static sq_result rx_scan(sq_beacon *b)
{
    while (b->rx_len >= 2) {
        if (!(b->rx[0] == SQ_BC_MAGIC0 && b->rx[1] == SQ_BC_MAGIC1)) {
            memmove(b->rx, b->rx + 1, b->rx_len - 1);
            b->rx_len--;
            continue;
        }
        if (b->rx_len < SQ_BC_FRAME)
            break; /* partial frame: wait for more bytes */
        if (!frame_valid(b->rx)) {
            memmove(b->rx, b->rx + 1, b->rx_len - 1);
            b->rx_len--;
            continue;
        }
        {
            uint8_t frame[SQ_BC_FRAME];
            sq_result rc;

            memcpy(frame, b->rx, SQ_BC_FRAME);
            memmove(b->rx, b->rx + SQ_BC_FRAME, b->rx_len - SQ_BC_FRAME);
            b->rx_len -= SQ_BC_FRAME;
            rc = handle_frame(b, frame);
            if (rc != SQ_OK)
                return rc;
            if (b->state == SQ_BEACON_FAILED)
                return SQ_OK;
        }
    }
    return SQ_OK;
}

/* ---- public API --------------------------------------------------------- */

sq_beacon *sq_beacon_create(bool initiator,
                            const uint8_t peer_id[SQ_BEACON_PEER_LEN],
                            const char *name, int max_baud)
{
    sq_beacon *b;

    if (!peer_id)
        return NULL;

    b = calloc(1, sizeof *b);
    if (!b)
        return NULL;

    b->initiator = initiator;
    memcpy(b->self_id, peer_id, SQ_BEACON_PEER_LEN);
    b->max_baud = clamp_baud(max_baud);
    b->state = SQ_BEACON_IDLE;
    if (name) {
        size_t n = strlen(name);
        if (n > SQ_BEACON_NAME_LEN)
            n = SQ_BEACON_NAME_LEN;
        memcpy(b->name, name, n);
    }

    if (sq_x25519_keypair(b->priv, b->pub) != 0 ||
        sq_random(b->nonce, sizeof b->nonce) != 0) {
        OPENSSL_cleanse(b->priv, sizeof b->priv);
        free(b);
        return NULL;
    }

    if (initiator) {
        build_frame(b->tx_frame, SQ_BC_TYPE_BEACON, b->self_id, b->pub,
                    b->nonce, (uint16_t)b->max_baud, b->name);
        b->next_emit_ms = 0; /* BEACON is due on the first poll() */
    }
    return b;
}

void sq_beacon_destroy(sq_beacon *b)
{
    if (!b)
        return;
    OPENSSL_cleanse(b->priv, sizeof b->priv);
    OPENSSL_cleanse(b->key, sizeof b->key);
    free(b->rx);
    free(b);
}

int sq_beacon_poll(sq_beacon *b, uint8_t *out, size_t cap)
{
    uint64_t now;

    if (!b || !out || cap < SQ_BC_FRAME || b->state == SQ_BEACON_FAILED)
        return 0;

    if (b->tx_confirm_pending) {
        memcpy(out, b->confirm_frame, SQ_BC_FRAME);
        b->tx_confirm_pending = false;
        b->state = SQ_BEACON_ESTABLISHED;
        return SQ_BC_FRAME;
    }
    if (b->state == SQ_BEACON_ESTABLISHED)
        return 0;

    now = now_ms();
    if (now < b->next_emit_ms)
        return 0;

    if (b->initiator) {
        if (b->state != SQ_BEACON_IDLE && b->state != SQ_BEACON_WAIT_HELLO)
            return 0;
        memcpy(out, b->tx_frame, SQ_BC_FRAME);
        b->state = SQ_BEACON_WAIT_HELLO;
    } else {
        if (b->state != SQ_BEACON_WAIT_CONFIRM)
            return 0;
        memcpy(out, b->tx_frame, SQ_BC_FRAME);
    }
    b->next_emit_ms = now + SQ_BC_RETRY_MS;
    return SQ_BC_FRAME;
}

sq_result sq_beacon_feed(sq_beacon *b, const uint8_t *bytes, size_t len)
{
    uint8_t *p;

    if (!b)
        return SQ_ERR;
    if (len == 0)
        return SQ_OK;
    if (!bytes || len > SIZE_MAX - b->rx_len)
        return SQ_ERR;

    p = realloc(b->rx, b->rx_len + len);
    if (!p)
        return SQ_ERR;
    b->rx = p;
    memcpy(b->rx + b->rx_len, bytes, len);
    b->rx_len += len;
    return rx_scan(b);
}

sq_beacon_state sq_beacon_get_state(const sq_beacon *b)
{
    return b ? b->state : SQ_BEACON_FAILED;
}

bool sq_beacon_established(const sq_beacon *b)
{
    return b && b->state == SQ_BEACON_ESTABLISHED;
}

const uint8_t *sq_beacon_key(const sq_beacon *b)
{
    return (b && b->state == SQ_BEACON_ESTABLISHED) ? b->key : NULL;
}

uint32_t sq_beacon_session_id(const sq_beacon *b)
{
    return (b && b->state == SQ_BEACON_ESTABLISHED) ? b->session_id : 0;
}

int sq_beacon_baud(const sq_beacon *b)
{
    return (b && b->state == SQ_BEACON_ESTABLISHED) ? b->baud : 0;
}

const uint8_t *sq_beacon_peer_id(const sq_beacon *b)
{
    return (b && b->have_peer) ? b->peer_id : NULL;
}
