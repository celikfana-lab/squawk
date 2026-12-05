/*
 * squawk tone generators -- dial-up handshake sounds at 48 kHz mono float32.
 *
 * All generators write through a sq_pcm_sink in small chunks.  Phase starts at
 * 0 for each call and advances per sample (no lookup tables), matching
 * p0/handshake_gen.py, whose DTMF/2100/ANSam/V.21 preamble was measured to
 * survive a voice-call Opus channel.
 */
#include "tones.h"

#include <math.h>
#include <stddef.h>

#define SQ_TONE_TWO_PI 6.28318530717958647692f
#define SQ_TONE_CHUNK  1024

/* DTMF low/high group frequencies (Hz). */
static const float dtmf_low[4]  = { 697.0f, 770.0f, 852.0f, 941.0f };
static const float dtmf_high[4] = { 1209.0f, 1336.0f, 1477.0f, 1633.0f };

/* Standard keypad grid: rows 1..4 x cols 1..4. */
static const char dtmf_keys[4][4] = {
    { '1', '2', '3', 'A' },
    { '4', '5', '6', 'B' },
    { '7', '8', '9', 'C' },
    { '*', '0', '#', 'D' },
};

/* DTMF per-tone amplitude (dual tone -> up to 0.6 peak), as in p0. */
#define SQ_TONE_DTMF_AMP 0.3f

/* ANSam parameters (Bell 103 answer tone with phase reversals). */
#define SQ_ANSAM_CARRIER_HZ 2100.0f
#define SQ_ANSAM_AM_HZ      15.0f
#define SQ_ANSAM_REV_S      0.45f        /* 180 deg phase reversal every 450 ms */
#define SQ_ANSAM_DC         0.5f
#define SQ_ANSAM_AM_DEPTH   0.4f         /* env = 0.5 + 0.4*cos(2*pi*15t) */

static sq_result emit(sq_pcm_sink sink, void *ctx, const float *buf, size_t n)
{
    if (!sink)
        return SQ_ERR;
    sink(ctx, buf, n);
    return SQ_OK;
}

static int dtmf_lookup(char digit, int *row, int *col)
{
    int r, c;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            if (dtmf_keys[r][c] == digit) {
                *row = r;
                *col = c;
                return 0;
            }
        }
    }
    /* accept lower-case a-d too */
    if (digit >= 'a' && digit <= 'd')
        return dtmf_lookup((char)(digit - 'a' + 'A'), row, col);
    return -1;
}

sq_result sq_tone_dtmf(sq_pcm_sink sink, void *ctx, char digit, int ms)
{
    float buf[SQ_TONE_CHUNK];
    int row, col;
    long total, done;
    float f_lo, f_hi;

    if (!sink || ms < 0)
        return SQ_ERR;
    if (dtmf_lookup(digit, &row, &col) < 0)
        return SQ_ERR;

    f_lo = dtmf_low[row];
    f_hi = dtmf_high[col];
    total = (long)((long long)SQ_SR * ms / 1000);
    done = 0;

    while (done < total) {
        size_t n = (size_t)(total - done);
        size_t i;

        if (n > SQ_TONE_CHUNK)
            n = SQ_TONE_CHUNK;
        for (i = 0; i < n; i++) {
            float t = (float)(done + (long)i) / (float)SQ_SR;
            buf[i] = SQ_TONE_DTMF_AMP * sinf(SQ_TONE_TWO_PI * f_lo * t)
                   + SQ_TONE_DTMF_AMP * sinf(SQ_TONE_TWO_PI * f_hi * t);
        }
        if (emit(sink, ctx, buf, n) != SQ_OK)
            return SQ_ERR;
        done += (long)n;
    }
    return SQ_OK;
}

sq_result sq_tone_pure(sq_pcm_sink sink, void *ctx, float hz, int ms,
                       float amp)
{
    float buf[SQ_TONE_CHUNK];
    long total, done;

    if (!sink || ms < 0 || hz <= 0.0f || hz >= (float)SQ_SR / 2.0f)
        return SQ_ERR;

    total = (long)((long long)SQ_SR * ms / 1000);
    done = 0;

    while (done < total) {
        size_t n = (size_t)(total - done);
        size_t i;

        if (n > SQ_TONE_CHUNK)
            n = SQ_TONE_CHUNK;
        for (i = 0; i < n; i++) {
            float t = (float)(done + (long)i) / (float)SQ_SR;
            buf[i] = amp * sinf(SQ_TONE_TWO_PI * hz * t);
        }
        if (emit(sink, ctx, buf, n) != SQ_OK)
            return SQ_ERR;
        done += (long)n;
    }
    return SQ_OK;
}

sq_result sq_tone_ansam(sq_pcm_sink sink, void *ctx, int ms)
{
    float buf[SQ_TONE_CHUNK];
    long total, done;

    if (!sink || ms < 0)
        return SQ_ERR;

    total = (long)((long long)SQ_SR * ms / 1000);
    done = 0;

    while (done < total) {
        size_t n = (size_t)(total - done);
        size_t i;

        if (n > SQ_TONE_CHUNK)
            n = SQ_TONE_CHUNK;
        for (i = 0; i < n; i++) {
            float t = (float)(done + (long)i) / (float)SQ_SR;
            /* phase reversal: +pi every 450 ms (1 -> 0 -> 1 ...) */
            long rev = (long)floorf(t / SQ_ANSAM_REV_S);
            float phase = SQ_TONE_TWO_PI * SQ_ANSAM_CARRIER_HZ * t
                        + (float)((rev & 1L) ? M_PI : 0.0);
            float env = SQ_ANSAM_DC
                      + SQ_ANSAM_AM_DEPTH
                            * cosf(SQ_TONE_TWO_PI * SQ_ANSAM_AM_HZ * t);
            buf[i] = env * sinf(phase);
        }
        if (emit(sink, ctx, buf, n) != SQ_OK)
            return SQ_ERR;
        done += (long)n;
    }
    return SQ_OK;
}

sq_result sq_tone_silence(sq_pcm_sink sink, void *ctx, int ms)
{
    float buf[SQ_TONE_CHUNK];
    long total, done;

    if (!sink || ms < 0)
        return SQ_ERR;

    total = (long)((long long)SQ_SR * ms / 1000);
    done = 0;

    while (done < total) {
        size_t n = (size_t)(total - done);
        size_t i;

        if (n > SQ_TONE_CHUNK)
            n = SQ_TONE_CHUNK;
        for (i = 0; i < n; i++)
            buf[i] = 0.0f;
        if (emit(sink, ctx, buf, n) != SQ_OK)
            return SQ_ERR;
        done += (long)n;
    }
    return SQ_OK;
}
