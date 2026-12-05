/*
 * squawk PHY + tone unit tests.
 *
 * Checks:
 *   1. 1000 random bytes round-trip byte-exact (after alignment) at
 *      1200 baud Bell202, 2400 baud, and 300 baud V.21 (980/1180 Hz),
 *      with and without a dial-up handshake prefix, fed in arbitrary chunks.
 *   2. Outer voice-codec path: TX -> in-memory libopus 64 kbps VOIP/CBR/DTX-off
 *      20 ms frames -> RX, 500 random bytes byte-exact at 1200 and 2400 baud,
 *      with and without the dial-up handshake (+300 ms mark leader that
 *      main.c emits before the burst).
 *   3. sq_phy_tx_drain(): a small frame is fully delivered without adding
 *      trailing silence, and the peer RX decodes every byte from exactly
 *      frame+leader samples.
 *   4. sq_phy_rx_reset() + leader re-arm across two bursts.
 *   5. Tone spectra: DTMF 941+1336, pure tone, ANSam 2100 Hz with 15 Hz
 *      sidebands and a 180 deg phase reversal at 450 ms, and silence.
 *
 * Headless: no audio devices, no files, deterministic PRNG.
 * Exits 0 on success, 1 on any failure.
 */
#include "phy.h"
#include "tones.h"

#include <math.h>
#include <stdarg.h>

#include <opus/opus.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR SQ_SR
#define TWO_PI_F 6.28318530717958647692f

static int failures;

static void check(int cond, const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("  %-66s %s\n", buf, cond ? "PASS" : "FAIL");
    if (!cond)
        failures++;
}

/* ------------------------------------------------------------------------- */
/* collectors                                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    float *v;
    size_t n, cap;
} fbuf;

static void fbuf_free(fbuf *b)
{
    free(b->v);
    b->v = NULL;
    b->n = b->cap = 0;
}

static void fbuf_push(fbuf *b, const float *v, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n)
            cap *= 2;
        b->v = realloc(b->v, cap * sizeof(float));
        if (!b->v) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        b->cap = cap;
    }
    memcpy(b->v + b->n, v, n * sizeof(float));
    b->n += n;
}

static void pcm_collect(void *ctx, const float *samples, size_t n)
{
    fbuf_push((fbuf *)ctx, samples, n);
}

typedef struct {
    uint8_t *v;
    size_t n, cap;
    size_t mark;    /* used by the reset test */
} bbuf;

static void bbuf_free(bbuf *b)
{
    free(b->v);
    b->v = NULL;
    b->n = b->cap = 0;
    b->mark = 0;
}

static void bbuf_push(bbuf *b, const uint8_t *v, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n)
            cap *= 2;
        b->v = realloc(b->v, cap);
        if (!b->v) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        b->cap = cap;
    }
    memcpy(b->v + b->n, v, n);
    b->n += n;
}

static void byte_collect(void *ctx, const uint8_t *bytes, size_t n)
{
    bbuf_push((bbuf *)ctx, bytes, n);
}

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t rng_state = 0x12345678u;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static void fill_random(uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        p[i] = (uint8_t)(rng_next() >> 7);
}

/* Goertzel magnitude estimator: |X(f)| / n (so a sine of amplitude A -> A/2). */
static double goertzel(const float *x, size_t n, double hz)
{
    double w = 2.0 * M_PI * hz / (double)SR;
    double coeff = 2.0 * cos(w);
    double s1 = 0.0, s2 = 0.0;
    size_t i;

    if (n == 0)
        return 0.0;
    for (i = 0; i < n; i++) {
        double s0 = (double)x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    {
        double p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        if (p < 0.0)
            p = 0.0;
        return sqrt(p) / (double)n;
    }
}

/* Coherent correlation with sin(2*pi*hz*t) over x[n0 .. n0+n). */
static double correlate_sin(const float *x, size_t n0, size_t n, double hz)
{
    double sum = 0.0;
    size_t i;
    for (i = 0; i < n; i++) {
        double t = (double)(n0 + i) / (double)SR;
        sum += (double)x[n0 + i] * sin(2.0 * M_PI * hz * t);
    }
    return sum;
}

static long find_sub(const uint8_t *hay, size_t hn, const uint8_t *needle,
                     size_t nn)
{
    size_t i;
    if (nn == 0 || hn < nn)
        return -1;
    for (i = 0; i + nn <= hn; i++) {
        if (memcmp(hay + i, needle, nn) == 0)
            return (long)i;
    }
    return -1;
}

/* Arbitrary chunk sizes (main feeds 960; the API must take anything). */
static const size_t chunk_cycle[] = {
    960, 137, 4096, 1, 733, 960, 2500, 31, 65536, 480, 17, 960
};
#define N_CHUNKS (sizeof(chunk_cycle) / sizeof(chunk_cycle[0]))

/* Emit the same handshake main() builds: silence, DTMF '0', answer tone,
 * ANSam, silence. */
static void emit_handshake(fbuf *pcm)
{
    sq_tone_silence(pcm_collect, pcm, 50);
    sq_tone_dtmf(pcm_collect, pcm, '0', 250);
    sq_tone_silence(pcm_collect, pcm, 100);
    sq_tone_pure(pcm_collect, pcm, 2100.0f, 500, 0.5f);
    sq_tone_ansam(pcm_collect, pcm, 900);
    sq_tone_silence(pcm_collect, pcm, 100);
}

/* Preamble matching the final main.c pipeline: DTMF '9' (away from the
 * V.21 tone pair), answer tone, ANSam, then ~300 ms of mark before the FSK
 * burst (a clean acquisition edge for the receiver). */
static void emit_handshake_v2(fbuf *pcm, float mark_hz)
{
    sq_tone_silence(pcm_collect, pcm, 50);
    sq_tone_dtmf(pcm_collect, pcm, '9', 250);
    sq_tone_silence(pcm_collect, pcm, 100);
    sq_tone_pure(pcm_collect, pcm, 2100.0f, 500, 0.5f);
    sq_tone_ansam(pcm_collect, pcm, 900);
    sq_tone_silence(pcm_collect, pcm, 100);
    sq_tone_pure(pcm_collect, pcm, mark_hz, 300, 0.9f);
}

/* Transmit + receive `msg`, return decoded bytes via *dec. */
static int phy_roundtrip(int baud, float mark, float space, int handshake,
                         int vary_chunks, const uint8_t *msg, size_t msglen,
                         bbuf *dec, size_t *pcm_n, long *offset)
{
    sq_phy *p;
    fbuf pcm = { 0 };
    size_t i = 0, ci = 0;
    int ok = 1;

    p = sq_phy_create(baud, mark, space, 0.9f);
    if (!p) {
        check(0, "sq_phy_create(baud=%d)", baud);
        return 0;
    }
    if (sq_phy_tx_set_sink(p, pcm_collect, &pcm) != SQ_OK) {
        check(0, "sq_phy_tx_set_sink(baud=%d)", baud);
        sq_phy_destroy(p);
        return 0;
    }
    if (handshake)
        emit_handshake(&pcm);
    if (sq_phy_tx_bytes(p, msg, msglen) != SQ_OK) {
        check(0, "sq_phy_tx_bytes(baud=%d)", baud);
        sq_phy_destroy(p);
        fbuf_free(&pcm);
        return 0;
    }
    if (sq_phy_tx_flush(p) != SQ_OK) {
        check(0, "sq_phy_tx_flush(baud=%d)", baud);
        sq_phy_destroy(p);
        fbuf_free(&pcm);
        return 0;
    }

    if (sq_phy_rx_set_sink(p, byte_collect, dec) != SQ_OK)
        ok = 0;

    /* Feed the whole TX waveform in arbitrary chunk sizes. */
    while (ok && i < pcm.n) {
        size_t n = vary_chunks ? chunk_cycle[ci++ % N_CHUNKS] : (size_t)SQ_FRAME;
        if (n > pcm.n - i)
            n = pcm.n - i;
        if (sq_phy_rx_push(p, pcm.v + i, n) != SQ_OK)
            ok = 0;
        i += n;
    }

    *offset = find_sub(dec->v, dec->n, msg, msglen);
    *pcm_n = pcm.n;

    sq_phy_destroy(p);
    fbuf_free(&pcm);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

static void test_roundtrip(const char *name, int baud, float mark, float space,
                           int handshake, int vary_chunks)
{
    const size_t N = 1000;
    uint8_t *msg = malloc(N);
    bbuf dec = { 0 };
    size_t pcm_n = 0;
    long off = -1;
    int ok;

    printf("-- round-trip %s%s%s\n", name,
           handshake ? " + handshake" : "", vary_chunks ? " + mixed chunks" : "");
    if (!msg) {
        check(0, "%s: malloc", name);
        return;
    }
    rng_state = 0xC0FFEEu + (uint32_t)baud;
    fill_random(msg, N);

    ok = phy_roundtrip(baud, mark, space, handshake, vary_chunks, msg, N,
                       &dec, &pcm_n, &off);
    check(ok, "%s: tx/rx calls all returned SQ_OK", name);
    check(dec.n > 0, "%s: receiver produced output (%zu bytes)", name, dec.n);
    check(off >= 0, "%s: payload found in decoded stream (decoded=%zu, offset=%ld)",
          name, dec.n, off);
    if (off >= 0) {
        size_t lead = (size_t)off;
        size_t tail = dec.n - lead - N;
        check(memcmp(dec.v + off, msg, N) == 0,
              "%s: %zu decoded bytes byte-exact after alignment", name, N);
        printf("     %s: leading garbage=%zu bytes, trailing garbage=%zu bytes"
               " (allowed; link layer resyncs on magic)\n",
               name, lead, tail);
    }
    printf("     (%s: %zu PCM samples, %.3f s, %zu decoded bytes)\n",
           name, pcm_n, (double)pcm_n / SR, dec.n);

    bbuf_free(&dec);
    free(msg);
}

/* TX -> libopus (in-memory, 48 kHz mono, 20 ms, VOIP, CBR 64 kbps, DTX off)
 * -> RX.  This is the real channel that breaks phase-restarting TX waveforms:
 * the codec turns per-bit phase discontinuities into noise. */
static void test_opus_roundtrip(const char *name, int baud, float mark,
                                float space, int handshake)
{
    const size_t N = 500;
    uint8_t *msg;
    sq_phy *p;
    fbuf pcm = { 0 }, loop = { 0 };
    bbuf dec = { 0 };
    OpusEncoder *enc = NULL;
    OpusDecoder *decoder = NULL;
    int err = 0;
    int ok = 1;
    size_t nframes, f;
    long off = -1;

    printf("-- outer-codec round-trip %s%s (in-memory libopus 64 kbps)\n", name,
           handshake ? " + handshake + 300ms mark leader" : "");
    msg = malloc(N);
    if (!msg) {
        check(0, "opus %s: malloc", name);
        return;
    }
    rng_state = 0x0B05u + (uint32_t)baud;
    fill_random(msg, N);

    p = sq_phy_create(baud, mark, space, 0.9f);
    check(p != NULL, "opus %s: sq_phy_create", name);
    if (!p) {
        free(msg);
        return;
    }
    if (sq_phy_tx_set_sink(p, pcm_collect, &pcm) != SQ_OK) {
        check(0, "opus %s: TX sink", name);
        ok = 0;
    }
    if (ok && handshake)
        emit_handshake_v2(&pcm, mark);
    if (ok && (sq_phy_tx_bytes(p, msg, N) != SQ_OK ||
        sq_phy_tx_flush(p) != SQ_OK)) {
        check(0, "opus %s: TX", name);
        ok = 0;
    }

    if (ok) {
        enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
        check(enc != NULL && err == OPUS_OK,
              "opus %s: encoder_create (48k mono VOIP)", name);
        if (!enc || err != OPUS_OK) {
            ok = 0;
        } else {
            (void)opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
            (void)opus_encoder_ctl(enc, OPUS_SET_VBR(0));       /* CBR */
            (void)opus_encoder_ctl(enc, OPUS_SET_DTX(0));       /* no DTX */
            (void)opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(
                                          OPUS_BANDWIDTH_FULLBAND));
        }
    }
    if (ok) {
        decoder = opus_decoder_create(SR, 1, &err);
        check(decoder != NULL && err == OPUS_OK,
              "opus %s: decoder_create", name);
        if (!decoder || err != OPUS_OK)
            ok = 0;
    }

    nframes = (pcm.n + SQ_FRAME - 1) / SQ_FRAME;
    for (f = 0; ok && f < nframes; f++) {
        float in[SQ_FRAME] = { 0 }, out[SQ_FRAME];
        unsigned char pkt[4000];
        size_t pos = f * SQ_FRAME;
        size_t n = pcm.n - pos;
        int len, got;

        if (n > SQ_FRAME)
            n = SQ_FRAME;
        memcpy(in, pcm.v + pos, n * sizeof(float));

        len = opus_encode_float(enc, in, SQ_FRAME, pkt, (opus_int32)sizeof pkt);
        if (len < 0) {
            check(0, "opus %s: encode failed (%s)", name, opus_strerror(len));
            ok = 0;
            break;
        }
        got = opus_decode_float(decoder, pkt, len, out, SQ_FRAME, 0);
        if (got < 0) {
            check(0, "opus %s: decode failed (%s)", name, opus_strerror(got));
            ok = 0;
            break;
        }
        fbuf_push(&loop, out, (size_t)got);
    }

    if (ok) {
        size_t i;
        if (sq_phy_rx_set_sink(p, byte_collect, &dec) != SQ_OK)
            ok = 0;
        for (i = 0; ok && i < loop.n; i += SQ_FRAME) {
            size_t n = loop.n - i;
            if (n > SQ_FRAME)
                n = SQ_FRAME;
            if (sq_phy_rx_push(p, loop.v + i, n) != SQ_OK)
                ok = 0;
        }
        check(ok, "opus %s: RX accepted the decoded PCM", name);
        if (ok) {
            size_t errors = 0;
            off = find_sub(dec.v, dec.n, msg, N);
            check(off >= 0,
                  "opus %s: payload found after 64 kbps codec "
                  "(decoded=%zu, offset=%ld)", name, dec.n, off);
            if (off >= 0) {
                size_t i;
                for (i = 0; i < N; i++)
                    if (dec.v[off + (long)i] != msg[i])
                        errors++;
                check(errors == 0,
                      "opus %s: %zu/%zu bytes byte-exact (BER=%.4f)",
                      name, N - errors, N, (double)errors / (double)N);
            }
        }
    }

    if (decoder)
        opus_decoder_destroy(decoder);
    if (enc)
        opus_encoder_destroy(enc);
    sq_phy_destroy(p);
    fbuf_free(&pcm);
    fbuf_free(&loop);
    bbuf_free(&dec);
    free(msg);
}

/* Regression: the TX emits SQ_FRAME-sized chunks and used to hold the final
 * partial chunk until more audio arrived, so a 68-byte control frame
 * (28*960 + 320 samples) was truncated to 67 bytes at the peer.
 * sq_phy_tx_drain() must emit the pending chunk immediately, with no extra
 * silence, no phase reset and no leader reset; a second PHY must decode the
 * whole frame from exactly (leader + 10 bits/byte) samples. */
static void test_tx_drain(const char *name, int baud, float mark, float space,
                          size_t N)
{
    sq_phy *tx, *rx;
    fbuf pcm = { 0 };
    bbuf dec = { 0 };
    uint8_t *msg = malloc(N);
    uint8_t one = 0x5a;
    unsigned bit_nsamples = (unsigned)((float)SR / (float)baud + 0.5f);
    size_t expected = (size_t)(2 + 10 * N) * bit_nsamples;
    size_t before_flush, i;
    long off;

    printf("-- tx_drain: %zu random bytes @ %s, exact PCM length, no silence\n",
           N, name);
    if (!msg) {
        check(0, "tx_drain %s: malloc", name);
        return;
    }
    rng_state = 0xD2A1u + (uint32_t)baud * 1000u + (uint32_t)N;
    fill_random(msg, N);

    tx = sq_phy_create(baud, mark, space, 0.9f);
    rx = sq_phy_create(baud, mark, space, 0.9f);
    check(tx != NULL && rx != NULL, "tx_drain %s: two PHYs created", name);
    if (!tx || !rx) {
        sq_phy_destroy(tx);
        sq_phy_destroy(rx);
        free(msg);
        return;
    }

    check(sq_phy_tx_set_sink(tx, pcm_collect, &pcm) == SQ_OK,
          "tx_drain %s: TX sink", name);
    check(sq_phy_tx_bytes(tx, msg, N) == SQ_OK, "tx_drain %s: tx_bytes", name);
    check(sq_phy_tx_drain(tx) == SQ_OK, "tx_drain %s: tx_drain returns SQ_OK",
          name);

    check(pcm.n == expected,
          "tx_drain %s: PCM is exactly %zu samples (leader+frame, no 0.2 s "
          "silence), got %zu", name, expected, pcm.n);

    /* Feed exactly those samples to a second (RX) PHY in 960-sample chunks. */
    if (sq_phy_rx_set_sink(rx, byte_collect, &dec) != SQ_OK)
        check(0, "tx_drain %s: RX sink", name);
    for (i = 0; i < pcm.n; i += SQ_FRAME) {
        size_t n = pcm.n - i;
        if (n > SQ_FRAME)
            n = SQ_FRAME;
        if (sq_phy_rx_push(rx, pcm.v + i, n) != SQ_OK)
            check(0, "tx_drain %s: rx_push", name);
    }
    off = find_sub(dec.v, dec.n, msg, N);
    check(off >= 0, "tx_drain %s: payload found (decoded=%zu, offset=%ld)",
          name, dec.n, off);
    if (off >= 0) {
        check(memcmp(dec.v + off, msg, N) == 0,
              "tx_drain %s: all %zu bytes byte-exact", name, N);
    }
    check(dec.n == N, "tx_drain %s: exactly %zu bytes decoded, got %zu",
          name, N, dec.n);

    /* tx_flush() must be unchanged: +0.2 s silence and leader re-arm. */
    before_flush = pcm.n;
    check(sq_phy_tx_flush(tx) == SQ_OK, "tx_flush %s: returns SQ_OK", name);
    check(pcm.n == before_flush + (size_t)(SR / 5),
          "tx_flush %s: still appends exactly 0.2 s of silence (%zu -> %zu)",
          name, before_flush, pcm.n);
    check(sq_phy_tx_bytes(tx, &one, 1) == SQ_OK &&
          sq_phy_tx_drain(tx) == SQ_OK, "tx_flush %s: next burst TX", name);
    check(pcm.n == before_flush + (size_t)(SR / 5) +
                       (size_t)(2 + 10) * bit_nsamples,
          "tx_flush %s: leader re-armed for the next burst", name);

    sq_phy_destroy(tx);
    sq_phy_destroy(rx);
    fbuf_free(&pcm);
    bbuf_free(&dec);
    free(msg);
}

static void test_reset(void)
{
    const size_t N1 = 120, N2 = 300;
    uint8_t *m1 = malloc(N1), *m2 = malloc(N2);
    sq_phy *p;
    fbuf pcm = { 0 };
    bbuf dec = { 0 };
    size_t first_n;
    long off1, off2;
    size_t i;

    printf("-- reset + leader re-arm across two bursts (1200 baud)\n");
    if (!m1 || !m2) {
        check(0, "reset: malloc");
        free(m1);
        free(m2);
        return;
    }
    rng_state = 0xBEEF5EEDu;
    fill_random(m1, N1);
    fill_random(m2, N2);

    p = sq_phy_create(1200, 1200.0f, 2200.0f, 0.9f);
    check(p != NULL, "reset: sq_phy_create");
    if (!p) {
        free(m1);
        free(m2);
        return;
    }
    check(sq_phy_tx_set_sink(p, pcm_collect, &pcm) == SQ_OK, "reset: tx sink");
    check(sq_phy_rx_set_sink(p, byte_collect, &dec) == SQ_OK, "reset: rx sink");

    check(sq_phy_tx_bytes(p, m1, N1) == SQ_OK, "reset: tx burst 1");
    check(sq_phy_tx_flush(p) == SQ_OK, "reset: flush burst 1");
    first_n = pcm.n;
    check(sq_phy_tx_bytes(p, m2, N2) == SQ_OK, "reset: tx burst 2");
    check(sq_phy_tx_flush(p) == SQ_OK, "reset: flush burst 2");

    for (i = 0; i < first_n; i += SQ_FRAME) {
        size_t n = first_n - i;
        if (n > SQ_FRAME)
            n = SQ_FRAME;
        if (sq_phy_rx_push(p, pcm.v + i, n) != SQ_OK)
            check(0, "reset: rx push burst 1");
    }
    off1 = find_sub(dec.v, dec.n, m1, N1);
    check(off1 >= 0, "reset: burst 1 decoded (%zu bytes, offset=%ld)", dec.n, off1);

    sq_phy_rx_reset(p);
    dec.mark = dec.n;
    for (i = first_n; i < pcm.n; i += SQ_FRAME) {
        size_t n = pcm.n - i;
        if (n > SQ_FRAME)
            n = SQ_FRAME;
        if (sq_phy_rx_push(p, pcm.v + i, n) != SQ_OK)
            check(0, "reset: rx push burst 2");
    }
    off2 = find_sub(dec.v + dec.mark, dec.n - dec.mark, m2, N2);
    check(off2 >= 0, "reset: burst 2 decoded after reset (%zu new bytes, offset=%ld)",
          dec.n - dec.mark, off2);

    sq_phy_destroy(p);
    fbuf_free(&pcm);
    bbuf_free(&dec);
    free(m1);
    free(m2);
}

static void test_tones(void)
{
    fbuf f = { 0 };
    const char *keys = "0123456789*#ABCD";
    size_t k;
    int ok;

    printf("-- tones\n");

    /* DTMF '0' = 941 + 1336 Hz, 0.3 amplitude per tone. */
    ok = sq_tone_dtmf(pcm_collect, &f, '0', 100) == SQ_OK;
    check(ok && f.n == 4800, "DTMF '0' 100 ms -> %zu samples (want 4800)", f.n);
    if (ok && f.n > 0) {
        double m941 = goertzel(f.v, f.n, 941.0);
        double m1336 = goertzel(f.v, f.n, 1336.0);
        double m697 = goertzel(f.v, f.n, 697.0);
        double m1477 = goertzel(f.v, f.n, 1477.0);
        double m1100 = goertzel(f.v, f.n, 1100.0);
        printf("     DTMF '0': 941=%.3f 1336=%.3f 697=%.4f 1477=%.4f\n",
               m941, m1336, m697, m1477);
        check(m941 > 0.08 && m1336 > 0.08,
              "DTMF '0' has energy at 941 and 1336 Hz");
        check(m697 < 0.02 && m1477 < 0.02 && m1100 < 0.02,
              "DTMF '0' is clean at off-key frequencies");
    }
    fbuf_free(&f);

    /* Every keypad symbol must generate non-silent audio. */
    ok = 1;
    for (k = 0; keys[k]; k++) {
        double e = 0.0;
        size_t i;
        fbuf_free(&f);
        if (sq_tone_dtmf(pcm_collect, &f, keys[k], 50) != SQ_OK || f.n == 0) {
            ok = 0;
            break;
        }
        for (i = 0; i < f.n; i++)
            e += (double)f.v[i] * (double)f.v[i];
        if (e <= 0.0) {
            ok = 0;
            break;
        }
    }
    check(ok, "DTMF keys 0-9 * # A-D all generate non-silent audio");
    fbuf_free(&f);
    check(sq_tone_dtmf(pcm_collect, &f, 'Z', 50) == SQ_ERR,
          "DTMF 'Z' rejected");
    fbuf_free(&f);

    /* Pure tone: 1000 Hz, 0.5 amplitude -> Goertzel ~0.25. */
    ok = sq_tone_pure(pcm_collect, &f, 1000.0f, 200, 0.5f) == SQ_OK;
    check(ok && f.n == 9600, "pure 1000 Hz 200 ms -> %zu samples (want 9600)",
          f.n);
    if (ok && f.n > 0) {
        double m1000 = goertzel(f.v, f.n, 1000.0);
        double m1200 = goertzel(f.v, f.n, 1200.0);
        check(m1000 > 0.20, "pure tone has energy at 1000 Hz (%.3f)", m1000);
        check(m1200 < 0.01, "pure tone is clean at 1200 Hz (%.4f)", m1200);
    }
    fbuf_free(&f);

    /* Silence. */
    ok = sq_tone_silence(pcm_collect, &f, 100) == SQ_OK;
    {
        int silent = (f.n == 4800);
        size_t i;
        for (i = 0; silent && i < f.n; i++)
            if (f.v[i] != 0.0f)
                silent = 0;
        check(ok && silent, "silence 100 ms is exactly 4800 zero samples");
    }
    fbuf_free(&f);

    /* ANSam: 2100 Hz carrier, 15 Hz AM -> sidebands at 2085/2115 Hz.
     * Use the first 200 ms (before the first 450 ms phase reversal). */
    ok = sq_tone_ansam(pcm_collect, &f, 1000) == SQ_OK;
    check(ok && f.n == 48000, "ANSam 1000 ms -> %zu samples (want 48000)", f.n);
    if (ok && f.n >= SR / 5) {
        size_t w = SR / 5;    /* 9600 samples: integer cycles at 2100/2085/2115 */
        double c = goertzel(f.v, w, 2100.0);
        double lo = goertzel(f.v, w, 2085.0);
        double hi = goertzel(f.v, w, 2115.0);
        double ref = goertzel(f.v, w, 1800.0);
        printf("     ANSam: 2100=%.3f 2085=%.3f 2115=%.3f ref1800=%.4f\n",
               c, lo, hi, ref);
        check(c > 0.15, "ANSam carrier at 2100 Hz (%.3f)", c);
        check(lo > 0.04 && hi > 0.04, "ANSam 15 Hz sidebands at 2085/2115 Hz");
        check(lo < c && hi < c && ref < 0.02,
              "ANSam sidebands below carrier, ref tone absent");
    }
    if (ok && f.n >= 24000) {
        /* 180 deg phase reversal at 450 ms: correlate 50 ms windows on each
         * side with a sin(2100 Hz) reference; the sign must flip. */
        double a = correlate_sin(f.v, (size_t)(0.40 * SR), 2400, 2100.0);
        double b = correlate_sin(f.v, (size_t)(0.45 * SR), 2400, 2100.0);
        printf("     ANSam reversal: corr[400..450ms]=%.1f corr[450..500ms]=%.1f\n",
               a, b);
        check((a > 0.0 && b < 0.0) || (a < 0.0 && b > 0.0),
              "ANSam 180 deg phase reversal at 450 ms");
    }
    fbuf_free(&f);

    /* NULL sink must be rejected. */
    check(sq_tone_silence(NULL, NULL, 10) == SQ_ERR, "tone with NULL sink rejected");
}

static void test_phy_api(void)
{
    sq_phy *p;

    printf("-- PHY API edge cases\n");
    p = sq_phy_create(0, 0.0f, 0.0f, 0.0f);   /* 2400 baud, derived tones */
    check(p != NULL, "sq_phy_create(0,0,0,0) derives 2400 baud plan");
    if (p) {
        check(sq_phy_tx_bytes(p, NULL, 0) == SQ_OK, "tx_bytes(len=0) is SQ_OK");
        check(sq_phy_tx_set_sink(p, NULL, NULL) == SQ_ERR,
              "tx_set_sink(NULL) rejected");
        check(sq_phy_rx_set_sink(p, NULL, NULL) == SQ_ERR,
              "rx_set_sink(NULL) rejected");
        check(sq_phy_tx_drain(p) == SQ_ERR,
              "tx_drain with no TX sink rejected");
        check(sq_phy_rx_push(p, NULL, 0) == SQ_ERR,
              "rx_push before rx sink set is SQ_ERR");
        sq_phy_rx_reset(p);
    }
    sq_phy_destroy(p);
    sq_phy_destroy(NULL);
    sq_phy_rx_reset(NULL);
    check(1, "sq_phy_destroy(NULL)/rx_reset(NULL) are safe");
}

int main(void)
{
    printf("squawk PHY unit tests (SR=%d)\n", SR);

    test_phy_api();
    test_roundtrip("1200 baud Bell202", 1200, 1200.0f, 2200.0f, 0, 0);
    test_roundtrip("1200 baud Bell202", 1200, 0.0f, 0.0f, 0, 1);
    test_roundtrip("2400 baud", 2400, 1800.0f, 3800.0f, 1, 1);
    test_roundtrip("300 baud V.21", 300, 980.0f, 1180.0f, 1, 1);
    test_roundtrip("300 baud V.21", 300, 980.0f, 1180.0f, 0, 0);
    test_opus_roundtrip("1200 baud Bell202", 1200, 1200.0f, 2200.0f, 0);
    test_opus_roundtrip("2400 baud", 2400, 1800.0f, 3800.0f, 0);
    test_opus_roundtrip("2400 baud", 2400, 1800.0f, 3800.0f, 1);
    test_opus_roundtrip("300 baud V.21", 300, 980.0f, 1180.0f, 1);
    test_tx_drain("1200 baud Bell202", 1200, 1200.0f, 2200.0f, 68);
    test_tx_drain("2400 baud", 2400, 1800.0f, 3800.0f, 500);
    test_reset();
    test_tones();

    if (failures) {
        printf("\nRESULT: FAIL (%d check(s) failed)\n", failures);
        return 1;
    }
    printf("\nRESULT: PASS (all checks passed)\n");
    return 0;
}
