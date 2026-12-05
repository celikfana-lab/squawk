#include "raw.h"
#include "fec.h"
#include "squawk.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RAW_SR       48000
#define RAW_PRE_BITS 32
#define RAW_SYNC     0x1ACFFC1Du
#define RAW_HDR_BITS (RAW_PRE_BITS + 32 + 16)

struct sq_raw {
    int    baud;
    float  mark, space;
    int    fec34;
    float  amp;
    int    n;              /* samples per symbol, rounded */
    double phase;          /* TX continuous phase */

    float *buf;            /* RX sample buffer */
    size_t n_buf, cap;
};

/* ------------------------------------------------------------------ CRC16 */
static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)p[i] << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
    }
    return crc;
}

/* ------------------------------------------------------------------ bits */
static void put_bit(uint8_t *bits, size_t *pos, int b) { bits[(*pos)++] = (uint8_t)(b & 1); }
static void put_byte_bits(uint8_t *bits, size_t *pos, uint8_t v)
{
    for (int k = 7; k >= 0; k--) put_bit(bits, pos, (v >> k) & 1);
}
static void put_u32_bits(uint8_t *bits, size_t *pos, uint32_t v)
{
    for (int k = 31; k >= 0; k--) put_bit(bits, pos, (v >> k) & 1);
}
static uint8_t get_byte_bits(const uint8_t *bits, size_t pos)
{
    uint8_t v = 0;
    for (int k = 0; k < 8; k++) v = (uint8_t)((v << 1) | bits[pos + k]);
    return v;
}

/* ------------------------------------------------------------- TX synth */
static void emit_bit(sq_raw *r, sq_raw_pcm_sink sink, void *ctx, int bit)
{
    float f = bit ? r->mark : r->space;
    float seg[64];
    int n = r->n;
    for (int k = 0; k < n; k++) {
        seg[k] = r->amp * (float)sin(r->phase);
        r->phase += 2.0 * M_PI * f / RAW_SR;
        if (r->phase > 2.0 * M_PI) r->phase -= 2.0 * M_PI;
    }
    sink(ctx, seg, (size_t)n);
}

int sq_raw_tx_frame(sq_raw *r, sq_raw_pcm_sink sink, void *ctx,
                    const uint8_t *payload, size_t len)
{
    if (len > SQ_RAW_MAX_PAYLOAD) return -1;

    size_t info_bits = (len + 2) * 8;
    size_t coded_bits = r->fec34 ? sq_fec_coded_bits(info_bits, SQ_FEC_3_4)
                                 : info_bits;
    size_t total = RAW_HDR_BITS + coded_bits;
    uint8_t *bits = malloc(total);
    uint8_t *info = malloc(info_bits);
    uint8_t *coded = malloc(coded_bits);
    if (!bits || !info || !coded) { free(bits); free(info); free(coded); return -1; }

    size_t p = 0;
    for (int i = 0; i < RAW_PRE_BITS; i++) put_bit(bits, &p, i & 1);
    put_u32_bits(bits, &p, RAW_SYNC);
    for (int k = 15; k >= 0; k--) put_bit(bits, &p, (int)((len >> k) & 1));

    size_t q = 0;
    for (size_t i = 0; i < len; i++) put_byte_bits(info, &q, payload[i]);
    uint16_t crc = crc16(payload, len);
    put_byte_bits(info, &q, (uint8_t)(crc >> 8));
    put_byte_bits(info, &q, (uint8_t)crc);

    if (r->fec34)
        sq_fec_encode(info, info_bits, SQ_FEC_3_4, coded);
    else
        memcpy(coded, info, info_bits);

    for (size_t i = 0; i < coded_bits; i++) put_bit(bits, &p, coded[i]);

    for (size_t i = 0; i < total; i++) emit_bit(r, sink, ctx, bits[i]);

    free(bits); free(info); free(coded);
    return (int)(total * (size_t)r->n);
}

/* ------------------------------------------------------------- RX demod */
static float energy_at(const sq_raw *r, const float *x, float f)
{
    double re = 0, im = 0;
    for (int k = 0; k < r->n; k++) {
        double a = 2.0 * M_PI * f * k / RAW_SR;
        re += x[k] * cos(a);
        im += x[k] * sin(a);
    }
    return (float)(re * re + im * im);
}

/* soft > 0 means bit 1 (mark) */
static float soft_symbol(const sq_raw *r, const float *x)
{
    float a = energy_at(r, x, r->mark);
    float b = energy_at(r, x, r->space);
    return (a - b) / (a + b + 1e-9f);
}

static int sync_ok(const uint8_t *bits)
{
    uint32_t v = 0;
    for (int i = 0; i < 32; i++) v = (v << 1) | bits[RAW_PRE_BITS + i];
    uint32_t d = v ^ RAW_SYNC;
    int ham = 0;
    while (d) { ham += (int)(d & 1u); d >>= 1; }
    return ham <= 2;
}

static void buf_consume(sq_raw *r, size_t n)
{
    if (n >= r->n_buf) { r->n_buf = 0; return; }
    memmove(r->buf, r->buf + n, (r->n_buf - n) * sizeof(float));
    r->n_buf -= n;
}

static size_t try_decode(sq_raw *r, sq_raw_byte_cb cb, void *ctx)
{
    size_t n = (size_t)r->n;
    if (r->n_buf < (RAW_HDR_BITS + 8) * n) return 0;

    size_t max_off = 2048; /* tolerate ctrl-tail / inter-frame gaps */
    for (size_t off = 0; off < max_off; off++) {
        uint8_t hdr[RAW_HDR_BITS];
        if ((off + RAW_HDR_BITS) * n > r->n_buf) return 0;
        for (int i = 0; i < RAW_HDR_BITS; i++)
            hdr[i] = soft_symbol(r, r->buf + (off + (size_t)i) * n) > 0;

        if (!sync_ok(hdr)) continue;

        size_t len = 0;
        for (int k = 0; k < 16; k++)
            len = (len << 1) | hdr[RAW_PRE_BITS + 32 + (size_t)k];
        if (len == 0 || len > SQ_RAW_MAX_PAYLOAD) continue;

        size_t info_bits = (len + 2) * 8;
        size_t coded_bits = r->fec34 ? sq_fec_coded_bits(info_bits, SQ_FEC_3_4)
                                     : info_bits;
        size_t total = RAW_HDR_BITS + coded_bits;
        if ((off + total) * n > r->n_buf) return -1;  /* saw sync, need more */

        float *soft = malloc(coded_bits * sizeof *soft);
        uint8_t *info = malloc(info_bits);
        if (!soft || !info) { free(soft); free(info); return 0; }
        for (size_t i = 0; i < coded_bits; i++)
            soft[i] = soft_symbol(r, r->buf + (off + RAW_HDR_BITS + i) * n);

        if (r->fec34)
            sq_fec_decode(soft, coded_bits, info_bits, SQ_FEC_3_4, info);
        else
            for (size_t i = 0; i < info_bits; i++) info[i] = soft[i] > 0;

        uint8_t *payload = malloc(len);
        if (!payload) { free(soft); free(info); return 0; }
        for (size_t i = 0; i < len; i++) payload[i] = get_byte_bits(info, i * 8);
        uint16_t rx_crc = (uint16_t)((get_byte_bits(info, len * 8) << 8) |
                                     get_byte_bits(info, len * 8 + 8));
        int ok = (rx_crc == crc16(payload, len));
        free(soft); free(info);
        if (ok) {
            cb(ctx, payload, len);
            free(payload);
            buf_consume(r, (off + total) * n);
            return 1;
        }
        free(payload);
        /* false sync: try a little further */
    }
    return 0;
}

void sq_raw_rx_push(sq_raw *r, const float *pcm, size_t n,
                    sq_raw_byte_cb cb, void *ctx)
{
    if (r->n_buf + n > r->cap) {
        size_t cap = r->cap ? r->cap : 4096;
        while (cap < r->n_buf + n) cap *= 2;
        r->buf = realloc(r->buf, cap * sizeof *r->buf);
        r->cap = cap;
    }
    memcpy(r->buf + r->n_buf, pcm, n * sizeof *pcm);
    r->n_buf += n;

    /* silence fast-path: don't brute-force scan long silent stretches */
    if (r->n_buf > 8192) {
        float peak = 0;
        size_t start = r->n_buf > 4096 ? r->n_buf - 4096 : 0;
        for (size_t i = start; i < r->n_buf; i++) {
            float a = fabsf(r->buf[i]);
            if (a > peak) peak = a;
        }
        if (peak < 0.005f) {
            r->n_buf = 0;
            return;
        }
    }

    int rc;
    while ((rc = try_decode(r, cb, ctx)) == 1) { }
    if (rc == 0 && r->n_buf > 8192)
        buf_consume(r, 2048);   /* slide a scan window past silence/garbage */
    if (r->n_buf > 200000) buf_consume(r, r->n_buf - 100000);
}

sq_raw *sq_raw_create(int baud, float mark, float space, int fec34, float amp)
{
    sq_raw *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->baud = baud;
    r->mark = mark;
    r->space = space;
    r->fec34 = fec34;
    r->amp = amp;
    r->n = (int)lround((double)RAW_SR / baud);
    if (r->n < 2) r->n = 2;
    return r;
}

void sq_raw_destroy(sq_raw *r)
{
    if (!r) return;
    free(r->buf);
    free(r);
}
