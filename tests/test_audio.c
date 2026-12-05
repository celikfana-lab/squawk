/*
 * squawk/tests/test_audio.c - acceptance tests for the inner codec and the
 * live audio plumbing.
 *
 * Build (from squawk/):
 *   cc -O2 -g -Wall -Wextra -Iinclude -I/tmp/dsh-deps/prefix/usr/include \
 *      -D_GNU_SOURCE tests/test_audio.c src/codec/codec.c src/audio/audio.c \
 *      src/common.c \
 *      -L/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -Wl,-rpath,/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -lopus -lpulse-simple -lpulse -lm -o /tmp/test_audio
 *
 * Hard failures (codec math, device creation) exit non-zero.  Missing
 * hardware / missing pactl only print SKIP.
 */
#include "audio.h"
#include "codec.h"
#include "squawk.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int n_pass;
static int n_fail;
static int n_skip;

static void t_result(const char *tag, const char *fmt, va_list ap)
{
    printf("%s: ", tag);
    vprintf(fmt, ap);
    putchar('\n');
    fflush(stdout);
}

static void t_pass(const char *fmt, ...)
{
    va_list ap;
    n_pass++;
    va_start(ap, fmt);
    t_result("PASS", fmt, ap);
    va_end(ap);
}

static void t_fail(const char *fmt, ...)
{
    va_list ap;
    n_fail++;
    va_start(ap, fmt);
    t_result("FAIL", fmt, ap);
    va_end(ap);
}

static void t_skip(const char *fmt, ...)
{
    va_list ap;
    n_skip++;
    va_start(ap, fmt);
    t_result("SKIP", fmt, ap);
    va_end(ap);
}

/* ---- synthetic pseudo-speech -------------------------------------------- */

/*
 * 2 s of speech-like audio: voiced harmonic bursts (f0 ~135-160 Hz, 8
 * harmonics) with a syllabic envelope and regular pauses.  Deterministic,
 * so repeated runs are identical.
 */
static void synth_pseudo_speech(float *pcm, size_t n, double amp)
{
    double phase = 0.0;

    for (size_t i = 0; i < n; i++) {
        size_t frame = i / SQ_FRAME;
        size_t seg = frame % 25; /* 0.5 s period: 8 frames pause + 17 voiced */
        double env;
        double f0, s;
        int k;

        if (seg < 8) {
            env = 0.0;
        } else {
            double x = (double)(seg - 8) / 17.0;
            env = sin(M_PI * x);
        }

        f0 = 135.0 + 25.0 * sin(2.0 * M_PI * 0.6 * (double)i / SQ_SR);
        phase += 2.0 * M_PI * f0 / SQ_SR;

        s = 0.0;
        for (k = 1; k <= 8; k++) {
            if (f0 * k > 3800.0) /* keep it speech-band-ish */
                break;
            s += sin(k * phase) / k;
        }
        /* harmonic sum <= ~sum(1/k) for k=1..8 = 2.72 */
        pcm[i] = (float)(amp * env * s / 2.72);
    }
}

/* ---- codec --------------------------------------------------------------- */

static void test_codec(void)
{
    enum { NFRAMES = 100 };
    static float pcm[NFRAMES * SQ_FRAME];
    float dec[SQ_FRAME];
    uint8_t pkt[8192];
    double e_in = 0.0, e_out = 0.0;
    int size_ok = 1, rt_ok = 1;
    int expected;
    sq_codec *c;
    int f;

    printf("\n-- codec --\n");
    synth_pseudo_speech(pcm, NFRAMES * SQ_FRAME, 0.30);

    c = sq_codec_create(6000);
    if (!c) {
        t_fail("codec: sq_codec_create(6000) returned NULL");
        return;
    }

    expected = sq_codec_packet_size(c);
    if (expected > 0)
        t_pass("codec: cached CBR packet size = %d bytes", expected);
    else
        t_fail("codec: sq_codec_packet_size() = %d", expected);

    for (f = 0; f < NFRAMES; f++) {
        const float *in = pcm + (size_t)f * SQ_FRAME;
        int len = sq_codec_encode(c, in, pkt, sizeof pkt);
        int got;

        if (len < 0) {
            size_ok = 0;
            rt_ok = 0;
            break;
        }
        if (len != expected)
            size_ok = 0;

        got = sq_codec_decode(c, pkt, (size_t)len, dec);
        if (got != SQ_FRAME) {
            rt_ok = 0;
            break;
        }
        for (int i = 0; i < SQ_FRAME; i++) {
            e_in += (double)in[i] * (double)in[i];
            e_out += (double)dec[i] * (double)dec[i];
        }
    }

    if (size_ok)
        t_pass("codec: constant packet size across %d frames (%d bytes each)",
               NFRAMES, expected);
    else
        t_fail("codec: packet size not constant or encode failed");

    if (rt_ok && e_in > 0.0) {
        double ratio = e_out / e_in;
        if (ratio > 0.10)
            t_pass("codec: encode/decode 2 s pseudo-speech, output energy "
                   "%.1f%% of input (> 10%%)",
                   100.0 * ratio);
        else
            t_fail("codec: roundtrip energy %.1f%% of input (<= 10%%)",
                   100.0 * ratio);
    } else {
        t_fail("codec: encode/decode roundtrip failed");
    }

    /* Packet-loss concealment: len == 0 must still produce one full frame. */
    {
        float plc[SQ_FRAME];
        int got, finite = 1;

        memset(plc, 0, sizeof plc);
        got = sq_codec_decode(c, NULL, 0, plc);
        for (int i = 0; i < SQ_FRAME; i++) {
            if (!isfinite(plc[i])) {
                finite = 0;
                break;
            }
        }
        if (got == SQ_FRAME && finite)
            t_pass("codec: PLC decode (len=0) returned %d samples", got);
        else
            t_fail("codec: PLC decode returned %d samples (want %d), finite=%d",
                   got, SQ_FRAME, finite);
    }

    sq_codec_destroy(c);

    /* Bitrate clamping: 1 bps must behave like 500, 1e6 like 512000. */
    {
        sq_codec *lo1 = sq_codec_create(1);
        sq_codec *lo2 = sq_codec_create(500);
        sq_codec *hi1 = sq_codec_create(1000000);
        sq_codec *hi2 = sq_codec_create(512000);

        if (lo1 && lo2 && hi1 && hi2) {
            int l1 = sq_codec_packet_size(lo1), l2 = sq_codec_packet_size(lo2);
            int h1 = sq_codec_packet_size(hi1), h2 = sq_codec_packet_size(hi2);
            if (l1 == l2 && h1 == h2)
                t_pass("codec: bitrate clamped (1->%d B, 1e6->%d B)", l1, h1);
            else
                t_fail("codec: bitrate clamp mismatch (%d/%d low, %d/%d high)",
                       l1, l2, h1, h2);
        } else {
            t_fail("codec: create failed for out-of-range bitrates");
        }

        sq_codec_destroy(lo1);
        sq_codec_destroy(lo2);
        sq_codec_destroy(hi1);
        sq_codec_destroy(hi2);
    }
}

/* ---- PulseAudio capture / playback -------------------------------------- */

static void test_capture(void)
{
    float frame[SQ_FRAME];
    sq_audio *a;
    int i;

    printf("\n-- capture --\n");
    a = sq_audio_capture_open(NULL, "squawk-test", "squawk-test-capture");
    if (!a) {
        t_skip("capture: no default source / PulseAudio connection");
        return;
    }

    for (i = 0; i < 25; i++) { /* 25 * 20 ms = 0.5 s */
        if (sq_audio_read(a, frame, SQ_FRAME) != SQ_FRAME) {
            sq_audio_close(a);
            t_skip("capture: read failed after %d/25 frames (device unavailable)",
                   i);
            return;
        }
    }
    sq_audio_close(a);
    t_pass("capture: read 0.5 s (25 x 20 ms frames) from default source");
}

static void test_playback(void)
{
    float silence[SQ_FRAME];
    sq_audio *a;
    int ok = 1;

    printf("\n-- playback --\n");
    memset(silence, 0, sizeof silence);
    a = sq_audio_playback_open(NULL, "squawk-test", "squawk-test-playback");
    if (!a) {
        t_skip("playback: no default sink / PulseAudio connection");
        return;
    }

    for (int i = 0; i < 10 && ok; i++) {
        if (sq_audio_write(a, silence, SQ_FRAME) != SQ_FRAME)
            ok = 0;
    }
    if (ok && sq_audio_drain(a) != 0)
        ok = 0;
    sq_audio_close(a);

    if (ok)
        t_pass("playback: wrote 200 ms of silence and drained");
    else
        t_skip("playback: write/drain failed (device unavailable)");
}

/* ---- pactl virtual devices ---------------------------------------------- */

static int pactl_list_has(const char *what, const char *name)
{
    char cmd[256];
    char line[1024];
    FILE *f;
    int found = 0;

    snprintf(cmd, sizeof cmd, "pactl list short %s 2>/dev/null", what);
    f = popen(cmd, "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, name)) {
            found = 1;
            break;
        }
    }
    pclose(f);
    return found;
}

/* Device add/remove through PipeWire can be slightly asynchronous, so allow
 * up to ~1 s for a list entry to reach the expected state. */
static int pactl_wait_for(const char *what, const char *name, int present)
{
    for (int i = 0; i < 40; i++) {
        if (pactl_list_has(what, name) == present)
            return 1;
        usleep(25000);
    }
    return 0;
}

static void test_virtual(void)
{
    const char *sink = "squawk_test_sink";
    const char *src = "squawk_test_mic";

    printf("\n-- virtual devices --\n");

    if (system("command -v pactl >/dev/null 2>&1") != 0) {
        t_skip("virtual: pactl not found");
        return;
    }
    if (system("pactl info >/dev/null 2>&1") != 0) {
        t_skip("virtual: PulseAudio/PipeWire server unavailable");
        return;
    }

    /* Pre-clean any leftovers from a crashed earlier run. */
    sq_virtual_destroy(sink, src);

    if (sq_virtual_create(sink, src) != 0) {
        t_fail("virtual: sq_virtual_create(%s, %s) failed", sink, src);
        sq_virtual_destroy(sink, src);
        return;
    }

    if (pactl_wait_for("sinks", sink, 1) &&
        pactl_wait_for("sources", src, 1))
        t_pass("virtual: created %s + %s, both visible in pactl lists", sink,
               src);
    else
        t_fail("virtual: devices not visible after create");

    /* Idempotency: creating again must unload the leftovers and still work. */
    if (sq_virtual_create(sink, src) == 0 &&
        pactl_wait_for("sinks", sink, 1) &&
        pactl_wait_for("sources", src, 1))
        t_pass("virtual: second sq_virtual_create() is idempotent");
    else
        t_fail("virtual: idempotent re-create failed");

    if (sq_virtual_destroy(sink, src) != 0)
        t_fail("virtual: sq_virtual_destroy() returned an error");

    if (pactl_wait_for("sinks", sink, 0) &&
        pactl_wait_for("sources", src, 0))
        t_pass("virtual: destroy removed %s and %s", sink, src);
    else
        t_fail("virtual: devices still present after destroy");

    /* Always clean up, whatever path we took. */
    sq_virtual_destroy(sink, src);
}

int main(void)
{
    printf("== squawk audio + codec tests ==\n");

    test_codec();
    test_capture();
    test_playback();
    test_virtual();

    printf("\n== summary: %d passed, %d failed, %d skipped ==\n", n_pass,
           n_fail, n_skip);
    return n_fail ? 1 : 0;
}
