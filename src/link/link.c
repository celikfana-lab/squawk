/*
 * squawk wire link: authenticated, replay-protected frames over the FSK PHY.
 *
 * Frame layout (all integers big endian):
 *   magic 'S','Q' | type(1) | seq(4) | len(2) | ciphertext(len+16) | crc16(2)
 * AES-128-GCM nonce = session_id(4) || seq(8, zero-extended to 64 bit);
 * AAD = the 9-byte header. CRC-16/CCITT-FALSE covers magic..ciphertext.
 */
/* crypto.h first: link.h's prototypes use SQ_KEY_LEN, which is defined there. */
#include "crypto.h"
#include "link.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define SQ_LINK_PT_MAX SQ_MAX_BLOCK

struct sq_link {
    uint8_t key[SQ_KEY_LEN];
    uint32_t session_id;
    uint32_t tx_seq;    /* next sequence number to emit; starts at 1 */
    uint32_t last_seq;  /* highest sequence number accepted from peer */
    uint8_t buf[SQ_LINK_MAX * 2];
    size_t buf_len;
    uint64_t frames_ok;
    uint64_t frames_bad;
};

/* Internal parse status: distinguishes "frame boundary untrusted" (resync one
 * byte) from "structurally valid frame that was rejected" (skip whole frame). */
typedef enum {
    FRAME_OK = 0,
    FRAME_CRC,    /* CRC mismatch -> candidate boundary is unreliable */
    FRAME_FORMAT, /* impossible length / bad magic -> unreliable */
    FRAME_AUTH,   /* GCM tag mismatch -> frame boundary was valid */
    FRAME_REPLAY  /* seq <= last_seq -> frame boundary was valid */
} frame_status;

/* ---- big-endian helpers ------------------------------------------------- */

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void make_nonce(uint32_t session_id, uint32_t seq,
                       uint8_t nonce[SQ_NONCE_LEN])
{
    memset(nonce, 0, SQ_NONCE_LEN);
    put_be32(nonce, session_id);        /* session_id(4 BE) */
    put_be32(nonce + 8, seq);           /* seq(8 BE), zero extended */
}

/* ---- lifecycle ---------------------------------------------------------- */

sq_link *sq_link_create(const uint8_t key[SQ_KEY_LEN], uint32_t session_id)
{
    sq_link *l;

    if (!key)
        return NULL;
    l = calloc(1, sizeof *l);
    if (!l)
        return NULL;
    memcpy(l->key, key, SQ_KEY_LEN);
    l->session_id = session_id;
    l->tx_seq = 1;
    l->last_seq = 0;
    return l;
}

void sq_link_destroy(sq_link *l)
{
    if (!l)
        return;
    memset(l, 0, sizeof *l); /* no key material left behind */
    free(l);
}

/* ---- encode ------------------------------------------------------------- */

int sq_link_encode(sq_link *l, uint8_t type, const uint8_t *pt, size_t len,
                   uint8_t *out, size_t cap)
{
    uint8_t nonce[SQ_NONCE_LEN];
    size_t total;
    uint16_t crc;

    if (!l || !out || (!pt && len != 0))
        return -1;
    if (len > SQ_LINK_PT_MAX || len > 0xFFFFu)
        return -1;
    total = SQ_LINK_OVERHEAD + len;
    if (cap < total || total > (size_t)INT_MAX)
        return -1;

    out[0] = SQ_LINK_MAGIC0;
    out[1] = SQ_LINK_MAGIC1;
    out[2] = type;
    put_be32(out + 3, l->tx_seq);
    put_be16(out + 7, (uint16_t)len);

    make_nonce(l->session_id, l->tx_seq, nonce);
    if (sq_aead_seal(l->key, nonce, out, SQ_LINK_HDR, pt, len,
                     out + SQ_LINK_HDR, out + SQ_LINK_HDR + len) != 0)
        return -1;

    crc = sq_crc16(out, SQ_LINK_HDR + len + SQ_LINK_TAG);
    put_be16(out + total - 2, crc);

    l->tx_seq++; /* next frame uses the next sequence number */
    return (int)total;
}

/* ---- decode ------------------------------------------------------------- */

/* Parse one candidate frame of exactly flen bytes. Stats are updated here so
 * both the one-shot decoder and the streaming scanner stay consistent. */
static frame_status link_parse(sq_link *l, const uint8_t *frame, size_t flen,
                               uint8_t *type, uint8_t *pt, size_t ptcap,
                               size_t *ptlen)
{
    uint8_t nonce[SQ_NONCE_LEN];
    uint32_t seq;
    uint16_t plen;
    uint16_t crc_rx;
    uint16_t crc_calc;

    *ptlen = 0;

    if (!l || !frame || !type || !pt)
        return FRAME_FORMAT;
    if (flen < SQ_LINK_OVERHEAD)
        return FRAME_FORMAT;
    if (frame[0] != SQ_LINK_MAGIC0 || frame[1] != SQ_LINK_MAGIC1)
        return FRAME_FORMAT;

    plen = get_be16(frame + 7);
    if (plen > SQ_LINK_PT_MAX || (size_t)plen + SQ_LINK_OVERHEAD != flen)
        return FRAME_FORMAT;

    crc_rx = get_be16(frame + flen - 2);
    crc_calc = sq_crc16(frame, flen - 2);
    if (crc_rx != crc_calc) {
        l->frames_bad++;
        return FRAME_CRC;
    }
    if (ptcap < (size_t)plen) {
        l->frames_bad++;
        return FRAME_FORMAT;
    }

    seq = get_be32(frame + 3);
    make_nonce(l->session_id, seq, nonce);
    if (sq_aead_open(l->key, nonce, frame, SQ_LINK_HDR,
                     frame + SQ_LINK_HDR, plen,
                     frame + SQ_LINK_HDR + plen, pt) != 0) {
        l->frames_bad++;
        return FRAME_AUTH;
    }
    if (seq <= l->last_seq) {
        l->frames_bad++;
        return FRAME_REPLAY;
    }

    l->last_seq = seq;
    l->frames_ok++;
    *type = frame[2];
    *ptlen = plen;
    return FRAME_OK;
}

sq_result sq_link_decode(sq_link *l, const uint8_t *frame, size_t flen,
                         uint8_t *type, uint8_t *pt, size_t ptcap,
                         size_t *ptlen)
{
    size_t n = 0;

    if (!l || !frame || !type || !pt || !ptlen)
        return SQ_DROP;
    if (link_parse(l, frame, flen, type, pt, ptcap, &n) != FRAME_OK)
        return SQ_DROP;
    *ptlen = n;
    return SQ_OK;
}

/* ---- streaming scanner -------------------------------------------------- */

/* Consume as many complete frames as possible from l->buf, then compact. */
static void link_scan(sq_link *l, sq_frame_cb cb, void *ctx)
{
    uint8_t pt[SQ_LINK_PT_MAX];
    size_t pos = 0;

    while (l->buf_len - pos >= 2) {
        uint8_t type = 0;
        size_t ptlen = 0;
        size_t plen;
        size_t total;

        if (l->buf[pos] != SQ_LINK_MAGIC0 || l->buf[pos + 1] != SQ_LINK_MAGIC1) {
            pos++;
            continue;
        }
        if (l->buf_len - pos < SQ_LINK_HDR)
            break; /* need the rest of the header */
        plen = get_be16(l->buf + pos + 7);
        if (plen > SQ_LINK_PT_MAX) {
            pos++; /* bogus length: this magic was payload noise */
            continue;
        }
        total = SQ_LINK_OVERHEAD + plen;
        if (l->buf_len - pos < total)
            break; /* need the rest of the frame */

        switch (link_parse(l, l->buf + pos, total, &type, pt, sizeof pt, &ptlen)) {
        case FRAME_OK:
            pos += total;
            if (cb)
                cb(ctx, type, pt, ptlen);
            break;
        case FRAME_CRC:
        case FRAME_FORMAT:
            /* Never trust the length field of a frame that failed its checksum;
             * step over the magic and resync inside the damaged bytes. */
            pos++;
            break;
        case FRAME_AUTH:
        case FRAME_REPLAY:
            /* Intact frame, rejected on authentication/replay grounds. */
            pos += total;
            break;
        }
    }

    if (pos > 0) {
        memmove(l->buf, l->buf + pos, l->buf_len - pos);
        l->buf_len -= pos;
    }
}

sq_result sq_link_feed(sq_link *l, sq_frame_cb cb, void *ctx,
                       const uint8_t *bytes, size_t len)
{
    size_t off = 0;

    if (!l || (!bytes && len != 0))
        return SQ_ERR;

    while (off < len) {
        size_t space = sizeof l->buf - l->buf_len;
        size_t take = len - off;

        if (take > space)
            take = space;
        memcpy(l->buf + l->buf_len, bytes + off, take);
        l->buf_len += take;
        off += take;

        link_scan(l, cb, ctx);

        if (take == 0 && l->buf_len == sizeof l->buf)
            break; /* unreachable safety valve: guarantee forward progress */
    }
    return SQ_OK;
}

/* ---- stats -------------------------------------------------------------- */

void sq_link_stats(const sq_link *l, uint64_t *frames_ok, uint64_t *frames_bad,
                   uint64_t *seq_last)
{
    if (frames_ok)
        *frames_ok = l ? l->frames_ok : 0;
    if (frames_bad)
        *frames_bad = l ? l->frames_bad : 0;
    if (seq_last)
        *seq_last = l ? (uint64_t)l->last_seq : 0;
}
