/*
 * squawk PHY -- byte <-> FSK audio at SQ_SR (48 kHz mono float32).
 *
 *   TX: 8-N-1 asynchronous framing, Bell-style FSK
 *         start bit = space (0), data bits = LSB first
 *         (1 = mark, 0 = space), stop bit = mark (1).
 *       The TX sine phase is continuous across bits and bytes (like
 *       minimodem's simple-tone-generator / its static sa_tone_cphase); only
 *       silence resets it.  Restarting the phase every bit would put a click
 *       train into the voice codec, which at 2400 baud (20 samples/bit) Opus
 *       turns into noise and destroys the FSK.
 *
 *   RX: adaptation of minimodem 0.24's receive loop (fsk_detect_carrier /
 *       fsk_find_frame, confidence squelch, frame-start tracking, fine
 *       re-scan on acquisition).  The receive algorithm and the vendored
 *       FSK core are GPL-3 by Kamal Mostafa; see vendor/minimodem/README.md.
 *
 * The FSK core is the vendored fsk.c, included directly: squawk's fixed
 * Makefile builds only src/phy/phy.c for this module, so the FSK symbols have
 * to live in this translation unit (needs fftw3f; -Ivendor/minimodem).
 */
#include "phy.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* GPL-3 minimodem FSK core (fsk.c/fsk.h are vendored verbatim).
 * Keep this include below the system includes above; fsk.c is self-contained. */
#include "fsk.c"

#define SQ_PHY_TWO_PI 6.28318530717958647692f

/* TX: number of idle mark bits emitted before the first byte of a burst.
 * minimodem uses 2 (tx_leader_bits_len); the receiver uses the leading mark
 * as the "previous stop bit" of the first frame. */
#define SQ_PHY_LEADER_BITS 2

/* TX: trailing silence emitted by sq_phy_tx_flush (msec). */
#define SQ_PHY_FLUSH_MS 200

/* 8-N-1 framing: prev_stop(1) start(0) 8 data(d) stop(1) = 11 bit window. */
#define SQ_PHY_EXPECT_BITS "10dddddddd1"

/* minimodem receive-path defaults (minimodem.c fsk_confidence_threshold /
 * fsk_confidence_search_limit; fsk_frame_overscan and FSK_MAX_NOCONFIDENCE_BITS
 * from its fsk_rx loop). */
#define SQ_PHY_CONFIDENCE_THRESHOLD  1.5f
/* Acquisition needs a firmer frame than tracking: a genuine frame start has
 * clean framing-bit margins, whereas a false lock half a bit off the byte
 * grid can score just above the tracking squelch (measured 1.55 @2400 baud
 * and 1.77 @300-baud V.21) and then lose the first payload bytes.  Real
 * acquisition frames measured 2.33 (V.21, the weakest) .. 3.6 (2400 baud).
 * Tracking stays at the minimodem threshold (1.5). */
#define SQ_PHY_ACQ_CONFIDENCE        2.0f
#define SQ_PHY_CONFIDENCE_SEARCH     2.3f
#define SQ_PHY_MAX_NOCONFIDENCE      20u
#define SQ_PHY_CARRIER_MIN_MAG       0.001f

/* Optional verbose receive tracing: compile with -DSQ_PHY_TRACE. */
#ifdef SQ_PHY_TRACE
# include <stdio.h>
# define SQ_TRACE(...) fprintf(stderr, __VA_ARGS__)
#else
# define SQ_TRACE(...) do { } while (0)
#endif

struct sq_phy {
    fsk_plan *fskp;              /* vendored minimodem FSK plan (FFTW3f) */

    int    baud;
    float  mark_hz;
    float  space_hz;
    float  amplitude;            /* 0..1 */
    float  nsamples_per_bit;      /* SQ_SR / baud, fractional */
    unsigned bit_nsamples;        /* samples per bit, rounded */
    unsigned frame_nsamples;      /* 10 bits worth of samples */
    unsigned expect_nsamples;     /* 11 bits worth of samples */
    unsigned overscan;            /* half a bit, >= 1 sample */

    /* --- TX state --- */
    sq_pcm_sink tx_sink;
    void       *tx_ctx;
    float      *txpend;          /* one chunk of pending PCM */
    size_t      txpend_n;
    bool        tx_leader_done;  /* leader emitted for the current burst */
    double      tx_phase;        /* continuous TX phase (radians) */

    /* --- RX state --- */
    sq_byte_sink rx_sink;
    void        *rx_ctx;
    float       *rxbuf;          /* valid samples start at rxbuf[0] */
    size_t       rxlen;
    size_t       rxcap;
    int          carrier;
    unsigned long long rx_bytes_out;
    unsigned long long rx_pos;      /* absolute samples consumed (trace aid) */
    unsigned     noconfidence;
    float        peak_confidence;
    float        track_amplitude;
};

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static int rx_reserve(sq_phy *p, size_t need)
{
    size_t cap;
    float *nb;

    if (need <= p->rxcap)
        return 0;
    cap = p->rxcap ? p->rxcap : 4096;
    while (cap < need) {
        if (cap > (size_t)1 << 40)       /* paranoia: never overflow */
            return -1;
        cap *= 2;
    }
    nb = realloc(p->rxbuf, cap * sizeof(float));
    if (!nb)
        return -1;
    p->rxbuf = nb;
    p->rxcap = cap;
    return 0;
}

static void rx_consume(sq_phy *p, size_t advance)
{
    p->rx_pos += advance;
    if (advance >= p->rxlen) {
        p->rxlen = 0;
        return;
    }
    memmove(p->rxbuf, p->rxbuf + advance,
            (p->rxlen - advance) * sizeof(float));
    p->rxlen -= advance;
}

/* ------------------------------------------------------------------------- */
/* creation                                                                  */
/* ------------------------------------------------------------------------- */

sq_phy *sq_phy_create(int baud, float mark_hz, float space_hz, float amplitude)
{
    sq_phy *p;
    float mark, space, band_width;

    if (baud == 0)
        baud = 2400;
    if (baud < 10 || baud > SQ_SR / 2)
        return NULL;

    /* Header contract: mark/space == 0 -> derived numeric-mode pair
     * (mark = baud/2+600, space = mark + baud*5/6). */
    mark = mark_hz;
    space = space_hz;
    if (mark <= 0.0f || space <= 0.0f) {
        mark  = (float)baud / 2.0f + 600.0f;
        space = mark + (float)baud * 5.0f / 6.0f;
    }
    if (mark <= 0.0f || space <= 0.0f)
        return NULL;
    if (mark >= (float)SQ_SR / 2.0f || space >= (float)SQ_SR / 2.0f)
        return NULL;

    /* amplitude: 0 -> 0.9 (sq_config default), clamp above 1.0. */
    if (!(amplitude > 0.0f))
        amplitude = 0.9f;
    if (amplitude > 1.0f)
        amplitude = 1.0f;

    /* Same filter-bandwidth default derivation minimodem.c uses when -b is
     * not given, then "restrict band_width to <= data rate". */
    if (baud >= 400)
        band_width = 200.0f;
    else if (baud >= 100)
        band_width = 50.0f;
    else
        band_width = 10.0f;
    if (band_width > (float)baud)
        band_width = (float)baud;

    p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;

    p->baud = baud;
    p->mark_hz = mark;
    p->space_hz = space;
    p->amplitude = amplitude;
    p->nsamples_per_bit = (float)SQ_SR / (float)baud;
    p->bit_nsamples = (unsigned)(p->nsamples_per_bit + 0.5f);
    if (p->bit_nsamples == 0)
        p->bit_nsamples = 1;
    p->frame_nsamples = (unsigned)(p->nsamples_per_bit * 10.0f + 0.5f);
    p->expect_nsamples = (unsigned)(p->nsamples_per_bit * 11.0f);
    p->overscan = (unsigned)(p->nsamples_per_bit * 0.5f + 0.5f);
    if (p->overscan == 0)
        p->overscan = 1;

    p->txpend = malloc((size_t)SQ_FRAME * sizeof(float));
    if (!p->txpend) {
        free(p);
        return NULL;
    }

    p->fskp = fsk_plan_new((float)SQ_SR, mark, space, band_width);
    if (!p->fskp) {
        free(p->txpend);
        free(p);
        return NULL;
    }

    return p;
}

void sq_phy_destroy(sq_phy *p)
{
    if (!p)
        return;
    if (p->fskp)
        fsk_plan_destroy(p->fskp);
    free(p->txpend);
    free(p->rxbuf);
    free(p);
}

/* ------------------------------------------------------------------------- */
/* TX                                                                        */
/* ------------------------------------------------------------------------- */

/* Append n samples of a tone (hz <= 0 -> silence) to the TX chunk and hand
 * full chunks to the sink.
 *
 * The phase accumulator is continuous across calls, i.e. across bits and
 * bytes, exactly like minimodem's simpleaudio_tone().  Restarting the sine
 * phase per bit would splatter energy at every bit edge; at 2400 baud that is
 * a 20-sample click train which a voice codec (Opus) turns into noise.  Only
 * silence may reset the phase. */
static sq_result tx_tone(sq_phy *p, float hz, unsigned n)
{
    unsigned i = 0;
    const double dphase = (double)SQ_PHY_TWO_PI * (double)hz / (double)SQ_SR;

    while (i < n) {
        size_t room = (size_t)SQ_FRAME - p->txpend_n;
        size_t take = n - i;
        size_t k;

        if (take > room)
            take = room;
        for (k = 0; k < take; k++) {
            if (hz > 0.0f) {
                p->txpend[p->txpend_n + k] =
                    p->amplitude * (float)sin(p->tx_phase);
                p->tx_phase += dphase;
            } else {
                p->txpend[p->txpend_n + k] = 0.0f;
            }
        }
        p->txpend_n += take;
        i += (unsigned)take;
        if (p->txpend_n == (size_t)SQ_FRAME) {
            p->tx_sink(p->tx_ctx, p->txpend, (size_t)SQ_FRAME);
            p->txpend_n = 0;
        }
    }

    if (hz <= 0.0f) {
        /* silence is the only thing that resets the phase */
        p->tx_phase = 0.0;
    } else if (p->tx_phase > 1.0e6) {
        /* keep the accumulator's floating point resolution high */
        p->tx_phase = fmod(p->tx_phase, (double)SQ_PHY_TWO_PI);
    }
    return SQ_OK;
}

static void tx_drain(sq_phy *p)
{
    if (p->txpend_n) {
        p->tx_sink(p->tx_ctx, p->txpend, p->txpend_n);
        p->txpend_n = 0;
    }
}

sq_result sq_phy_tx_set_sink(sq_phy *p, sq_pcm_sink sink, void *ctx)
{
    if (!p)
        return SQ_ERR;
    if (!sink)
        return SQ_ERR;
    p->tx_sink = sink;
    p->tx_ctx = ctx;
    return SQ_OK;
}

sq_result sq_phy_tx_bytes(sq_phy *p, const uint8_t *data, size_t len)
{
    size_t i;

    if (!p)
        return SQ_ERR;
    if (!data && len)
        return SQ_ERR;
    if (len == 0)
        return SQ_OK;
    if (!p->tx_sink)
        return SQ_ERR;

    /* Leading mark lets the receiver lock the first frame's prev-stop bit. */
    if (!p->tx_leader_done) {
        tx_tone(p, p->mark_hz,
                (unsigned)SQ_PHY_LEADER_BITS * p->bit_nsamples);
        p->tx_leader_done = true;
    }

    for (i = 0; i < len; i++) {
        uint8_t b = data[i];
        int k;

        tx_tone(p, p->space_hz, p->bit_nsamples);            /* start bit */
        for (k = 0; k < 8; k++)                              /* data LSB 1st */
            tx_tone(p, ((b >> k) & 1u) ? p->mark_hz : p->space_hz,
                    p->bit_nsamples);
        tx_tone(p, p->mark_hz, p->bit_nsamples);             /* stop bit */
    }
    return SQ_OK;
}

/* Push the pending partial TX chunk through the sink immediately.
 * No silence is appended and the tone phase / leader state are left untouched,
 * so a small frame (e.g. a 68-byte control frame = 28 chunks + 320 samples)
 * reaches the peer completely.  (tx_flush() stays the "end of transmission"
 * operation: trailing silence + phase/leader reset.) */
sq_result sq_phy_tx_drain(sq_phy *p)
{
    if (!p)
        return SQ_ERR;
    if (!p->tx_sink)
        return SQ_ERR;

    tx_drain(p);
    return SQ_OK;
}

sq_result sq_phy_tx_flush(sq_phy *p)
{
    if (!p)
        return SQ_ERR;
    if (!p->tx_sink)
        return SQ_ERR;

    tx_tone(p, 0.0f, (unsigned)(SQ_SR / 1000 * SQ_PHY_FLUSH_MS));
    tx_drain(p);
    p->tx_leader_done = false;   /* next burst starts with a fresh leader */
    return SQ_OK;
}

/* ------------------------------------------------------------------------- */
/* RX                                                                        */
/* ------------------------------------------------------------------------- */

/* One step of minimodem's fsk_rx() frame-search loop. */
static void rx_process(sq_phy *p)
{
    for (;;) {
        unsigned try_max, try_first, step;
        float confidence, amplitude = 0.0f;
        unsigned long long bits = 0;
        unsigned frame_start = 0;
        int do_refine = 0;
        int end_of_data = 0;

        if (p->carrier) {
            /* locked: track +-0.75 bit around the expected frame start */
            try_max = (unsigned)(p->nsamples_per_bit * 0.75f + 0.5f)
                      + p->overscan;
            try_first = p->overscan;
        } else {
            /* searching: scan a bit-and-a-half for a frame */
            try_max = (unsigned)p->nsamples_per_bit + p->overscan;
            try_first = 0;
        }

        /* Need the whole 11-bit analysis window plus the scan range.
         *
         * At the end of a burst (the TX only drained its partial chunk and the
         * caller pushed no trailing silence) the last frame's 11-bit window
         * still fits, but the full tracking scan range does not.  Scan the
         * small start-offset range around overscan that the advance rule can
         * leave us with, and if the window does not fit yet simply wait for
         * more samples instead of consuming anything. */
        if (p->rxlen < (size_t)p->expect_nsamples + try_max) {
            unsigned lo, hi, max_t;

            if (!p->carrier ||
                p->rxlen < (size_t)p->expect_nsamples)
                return;
            max_t = (unsigned)(p->rxlen - p->expect_nsamples);
            lo = (p->overscan > p->bit_nsamples / 4)
                     ? p->overscan - p->bit_nsamples / 4 : 0;
            hi = p->overscan + p->bit_nsamples / 4;
            if (hi > max_t)
                hi = max_t;
            if (max_t < lo)
                return;              /* a whole frame window does not fit */
            try_first = lo;
            try_max = hi + 1;
            end_of_data = 1;
        }

        /* Carrier squelch: while unlocked, only spend FFTs when there is
         * some energy in the band.  fsk_detect_carrier() is called with
         * exactly bit_nsamples so the FFT input cache keeps the invariant
         * fsk_bit_analyze() relies on (everything past bit_nsamples == 0). */
        if (!p->carrier) {
            int band = fsk_detect_carrier(p->fskp, p->rxbuf,
                                          p->bit_nsamples,
                                          SQ_PHY_CARRIER_MIN_MAG);
            if (band < 0) {
                SQ_TRACE("phy: silence skip pos=%llu\n", p->rx_pos);
                rx_consume(p, p->bit_nsamples);
                continue;
            }
        }

        step = end_of_data ? 1 : try_max / 3;   /* FSK_ANALYZE_NSTEPS */
        if (step == 0)
            step = 1;

        confidence = fsk_find_frame(p->fskp, p->rxbuf, p->expect_nsamples,
                                    try_first, try_max, step,
                                    end_of_data ? INFINITY
                                                : SQ_PHY_CONFIDENCE_SEARCH,
                                    SQ_PHY_EXPECT_BITS,
                                    &bits, &amplitude, &frame_start);

        /* Acquisition can miss the exact bit boundary when the coarse
         * FSK_ANALYZE_NSTEPS positions happen to straddle it: at a half-bit
         * offset the start/stop bit tests sit on tie magnitudes and the frame
         * is rejected (or a low-confidence false frame is found).  When the
         * coarse scan did not produce a confident frame, re-scan every sample
         * of the same window; that always lands on the boundary when this
         * window contains it.  (Only while unlocked: once locked, minimodem's
         * tracking behaviour is kept.) */
        if (!p->carrier && confidence < SQ_PHY_CONFIDENCE_SEARCH) {
            unsigned long long bits2 = 0;
            float confidence2, amplitude2 = 0.0f;
            unsigned frame_start2 = 0;

            confidence2 = fsk_find_frame(p->fskp, p->rxbuf,
                                         p->expect_nsamples, try_first,
                                         try_max, 1,
                                         SQ_PHY_CONFIDENCE_SEARCH,
                                         SQ_PHY_EXPECT_BITS,
                                         &bits2, &amplitude2,
                                         &frame_start2);
            if (confidence2 > confidence) {
                confidence = confidence2;
                amplitude = amplitude2;
                bits = bits2;
                frame_start = frame_start2;
            }
        }
        SQ_TRACE("phy: scan pos=%llu carrier=%d try_max=%u conf=%.2f amp=%.2f fs=%u\n",
                 p->rx_pos, p->carrier, try_max, (double)confidence,
                 (double)amplitude, frame_start);
        if (!(confidence > 0.0f))    /* also catches NaN from all-silence */
            confidence = 0.0f;

        if (end_of_data) {
            /* Only trust a well-aligned frame at the very end of a burst;
             * a shifted one would decode a wrong byte. */
            if (!(confidence > SQ_PHY_CONFIDENCE_SEARCH))
                return;              /* last frame not (yet) decodable */
        } else {
        if (confidence < p->peak_confidence * 0.75f) {
            do_refine = 1;
            p->peak_confidence = 0.0f;
        }

        /* Abrupt amplitude drop -> treat as no confidence (hysteresis). */
        if (amplitude < p->track_amplitude * 0.25f)
            confidence = 0.0f;

        if (confidence <= (p->carrier ? SQ_PHY_CONFIDENCE_THRESHOLD
                                      : SQ_PHY_ACQ_CONFIDENCE)) {
            if (++p->noconfidence > SQ_PHY_MAX_NOCONFIDENCE) {
                if (p->carrier)
                    SQ_TRACE("phy: carrier lost after %llu bytes\n",
                             p->rx_bytes_out);
                p->carrier = 0;
                p->noconfidence = 0;
                p->peak_confidence = 0.0f;
                p->track_amplitude = 0.0f;
            }
            rx_consume(p, try_max);
            continue;
        }

        if (!p->carrier) {
            /* just acquired carrier: re-scan finely for the best frame */
            SQ_TRACE("phy: carrier acquired conf=%.2f amp=%.2f frame_start=%u pos=%llu\n",
                     (double)confidence, (double)amplitude, frame_start, p->rx_pos);
            p->carrier = 1;
            do_refine = 1;
        }

        if (do_refine && step > 1) {
            /* FSK_ANALYZE_NSTEPS_FINE, unlimited search */
            unsigned fine = try_max / 8;
            float confidence2, amplitude2 = 0.0f;
            unsigned long long bits2 = 0;
            unsigned frame_start2 = 0;

            if (fine == 0)
                fine = 1;
            confidence2 = fsk_find_frame(p->fskp, p->rxbuf,
                                         p->expect_nsamples,
                                         try_first, try_max, fine,
                                         INFINITY, SQ_PHY_EXPECT_BITS,
                                         &bits2, &amplitude2,
                                         &frame_start2);
            if (confidence2 > confidence) {
                confidence = confidence2;
                bits = bits2;
                amplitude = amplitude2;
                frame_start = frame_start2;
            }
        }
        } /* end_of_data == 0 */

        p->track_amplitude = (p->track_amplitude + amplitude) / 2.0f;
        if (p->peak_confidence < confidence)
            p->peak_confidence = confidence;
        p->noconfidence = 0;

        /* Advance past the junk before the frame and past this 10-bit frame,
         * keeping half a bit of overscan for tracking (minimodem's advance). */
        {
            unsigned advance = frame_start + p->frame_nsamples - p->overscan;
            uint8_t byte;

            if (advance == 0)
                advance = 1;

            /* bits: [prev_stop(1)] [start] [8 data, LSB first] [stop] */
            bits >>= 1;                 /* drop previous stop bit */
            bits = (bits >> 1) & 0xFF;  /* drop start bit, keep 8 data bits */
            byte = (uint8_t)bits;

            SQ_TRACE("phy: byte %02x conf=%.2f frame_start=%u adv=%u pos=%llu\n",
                     byte, (double)confidence, frame_start, advance, p->rx_pos);
            rx_consume(p, advance);
            p->rx_bytes_out++;

            if (p->rx_sink)
                p->rx_sink(p->rx_ctx, &byte, 1);
        }
    }
}

sq_result sq_phy_rx_set_sink(sq_phy *p, sq_byte_sink sink, void *ctx)
{
    if (!p)
        return SQ_ERR;
    if (!sink)
        return SQ_ERR;
    p->rx_sink = sink;
    p->rx_ctx = ctx;
    return SQ_OK;
}

sq_result sq_phy_rx_push(sq_phy *p, const float *samples, size_t n)
{
    if (!p)
        return SQ_ERR;
    if (!samples && n)
        return SQ_ERR;
    if (!p->rx_sink)
        return SQ_ERR;
    if (n == 0)
        return SQ_OK;

    if (rx_reserve(p, p->rxlen + n) < 0)
        return SQ_ERR;
    memcpy(p->rxbuf + p->rxlen, samples, n * sizeof(float));
    p->rxlen += n;

    rx_process(p);
    return SQ_OK;
}

void sq_phy_rx_reset(sq_phy *p)
{
    if (!p)
        return;
    p->rxlen = 0;
    p->carrier = 0;
    p->noconfidence = 0;
    p->peak_confidence = 0.0f;
    p->track_amplitude = 0.0f;
}
