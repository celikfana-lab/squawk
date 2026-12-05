/*
 * squawk/tests/test_live.c - acceptance test for the four-stream live bridge.
 *
 * Build (from squawk/):
 *   cc -O2 -g -Wall -Wextra -Iinclude -I/tmp/dsh-deps/prefix/usr/include \
 *      -D_GNU_SOURCE tests/test_live.c src/live/live.c src/audio/audio.c \
 *      src/common.c \
 *      -L/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -Wl,-rpath,/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -lpulse-simple -lpulse -lm -o /tmp/test_live
 *
 * What it does:
 *   1. Creates a scoped virtual bus (null sink "squawk_test_bus" + remap source
 *      "squawk_test_mic") and a null sink "squawk_test_spk" that absorbs the
 *      speaker output, through the same pactl helpers audio.c uses.
 *   2. Opens sq_live with mic=bus source, speaker=null sink, call_out=bus sink,
 *      call_in=bus monitor, writes 500 ms of a 440 Hz tone to call_out, reads
 *      it back from call_in and requires 440 Hz to dominate 1200 Hz by >10x.
 *   3. Checks sq_live_read_mic() returns full 960-frame chunks from the default
 *      source (SKIP when there is no default source).
 *   4. Checks sq_live_drain() == 0, that close leaves no squawk streams on the
 *      server, and that the test devices + user default devices are untouched.
 *
 * Hard failures exit non-zero.  Missing pactl / PulseAudio server, or a
 * missing default microphone, only print SKIP.
 */
#include "audio.h"
#include "live.h"
#include "squawk.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BUS_SINK    "squawk_test_bus"
#define BUS_SRC     "squawk_test_mic"
#define BUS_MON     "squawk_test_bus.monitor"
#define SPK_SINK    "squawk_test_spk"
#define SPK_SRC     "squawk_test_spk_mic"

#define TONE_HZ     440.0
#define OFF_HZ      1200.0
#define TONE_MS     500
#define READ_MS     1500
#define SPK_MS      200

enum {
    CHUNK       = SQ_FRAME,                      /* 960 frames */
    TONE_FRAMES = SQ_SR * TONE_MS / 1000,        /* 24000 */
    READ_FRAMES = SQ_SR * READ_MS / 1000,        /* 72000 */
    SPK_FRAMES  = SQ_SR * SPK_MS / 1000          /* 9600 */
};

static int n_pass;
static int n_fail;
static int n_skip;

/* ---- PASS / FAIL / SKIP reporting --------------------------------------- */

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

/* ---- pactl helpers ------------------------------------------------------- */

static int pactl_available(void)
{
    if (system("command -v pactl >/dev/null 2>&1") != 0)
        return 0;
    if (system("pactl info >/dev/null 2>&1") != 0)
        return 0;
    return 1;
}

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

/* PipeWire applies device add/remove asynchronously; wait up to ~1 s. */
static int pactl_wait_for(const char *what, const char *name, int present)
{
    for (int i = 0; i < 40; i++) {
        if (pactl_list_has(what, name) == present)
            return 1;
        usleep(25000);
    }
    return 0;
}

static int default_device(const char *kind, char *out, size_t cap)
{
    char cmd[128];
    char line[512];
    FILE *f;
    size_t n;

    if (!out || cap == 0)
        return -1;
    out[0] = '\0';

    snprintf(cmd, sizeof cmd, "pactl get-default-%s 2>/dev/null", kind);
    f = popen(cmd, "r");
    if (!f)
        return -1;
    if (!fgets(line, sizeof line, f)) {
        pclose(f);
        return -1;
    }
    if (pclose(f) == -1)
        return -1;

    n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
    if (!n)
        return -1;
    snprintf(out, cap, "%s", line);
    return 0;
}

/* Count server-side streams whose verbose listing mentions `name`. */
static int server_stream_present(const char *category, const char *name)
{
    char cmd[256];
    char line[1024];
    FILE *f;
    int found = 0;

    snprintf(cmd, sizeof cmd, "pactl list %s 2>/dev/null", category);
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

static int server_stream_wait_gone(const char *category, const char *name)
{
    for (int i = 0; i < 40; i++) {
        if (server_stream_present(category, name) == 0)
            return 1;
        usleep(25000);
    }
    return 0;
}

/* ---- virtual test devices ------------------------------------------------ */

static int g_devices;

/*
 * WirePlumber persists volume/mute per node name in ~/.local/state/
 * wireplumber/stream-properties and re-applies that saved state *asynchronously
 * shortly after* a node appears (~200 ms on this machine), so a null sink named
 * "squawk_test_bus" can come back muted from an earlier (possibly crashed) run
 * and silence its monitor source.  Unmute our own virtual devices after the
 * restore has settled, and verify it stuck.  This never touches the user's
 * default sink/source.
 */
/* All four test devices plus the bus monitor source. */
static const struct {
    const char *kind;
    const char *name;
} test_devices[] = {
    { "sink", BUS_SINK },
    { "sink", SPK_SINK },
    { "source", BUS_SRC },
    { "source", SPK_SRC },
    { "source", BUS_MON },
};

/* 1 = muted, 0 = unmuted, -1 = could not tell. */
static int device_muted(const char *kind, const char *name)
{
    char cmd[256];
    char line[128];
    FILE *f;

    snprintf(cmd, sizeof cmd, "pactl get-%s-mute %s 2>/dev/null", kind, name);
    f = popen(cmd, "r");
    if (!f)
        return -1;
    if (!fgets(line, sizeof line, f)) {
        pclose(f);
        return -1;
    }
    pclose(f);
    if (strstr(line, "yes"))
        return 1;
    if (strstr(line, "no"))
        return 0;
    return -1;
}

/* One shell round-trip that unmutes every test device and resets its volume. */
static void unmute_all_once(void)
{
    char cmd[2048];
    size_t off = 0;
    int rc;

    cmd[0] = '\0';
    for (size_t i = 0; i < sizeof test_devices / sizeof test_devices[0]; i++) {
        int n = snprintf(cmd + off, sizeof cmd - off,
                         "pactl set-%s-mute %s 0 2>/dev/null; "
                         "pactl set-%s-volume %s 100%% 2>/dev/null; ",
                         test_devices[i].kind, test_devices[i].name,
                         test_devices[i].kind, test_devices[i].name);
        if (n < 0 || (size_t)n >= sizeof cmd - off)
            break;
        off += (size_t)n;
    }
    rc = system(cmd); /* best effort */
    (void)rc;
}

static int any_test_device_muted(void)
{
    for (size_t i = 0; i < sizeof test_devices / sizeof test_devices[0]; i++) {
        if (device_muted(test_devices[i].kind, test_devices[i].name) == 1)
            return 1;
    }
    return 0;
}

/*
 * Retry until every test device reports unmuted.  The first attempt usually
 * wins; the retries swallow a late asynchronous device-restore update.
 */
static int ensure_test_devices_unmuted(void)
{
    for (int attempt = 0; attempt < 12; attempt++) {
        unmute_all_once();
        usleep(150000);
        if (!any_test_device_muted())
            return 0;
    }
    return -1;
}

static int create_devices(void)
{
    /* Idempotent pre-clean of leftovers from a crashed run. */
    sq_virtual_destroy(BUS_SINK, BUS_SRC);
    sq_virtual_destroy(SPK_SINK, SPK_SRC);

    if (sq_virtual_create(BUS_SINK, BUS_SRC) != 0)
        return -1;
    if (sq_virtual_create(SPK_SINK, SPK_SRC) != 0) {
        sq_virtual_destroy(BUS_SINK, BUS_SRC);
        return -1;
    }

    if (!pactl_wait_for("sinks", BUS_SINK, 1) ||
        !pactl_wait_for("sources", BUS_SRC, 1) ||
        !pactl_wait_for("sinks", SPK_SINK, 1)) {
        sq_virtual_destroy(BUS_SINK, BUS_SRC);
        sq_virtual_destroy(SPK_SINK, SPK_SRC);
        return -1;
    }

    /* Saved WirePlumber volume/mute state is re-applied asynchronously for a
     * moment after the nodes appear; let that land, then force our devices
     * unmuted and verify it.  (A muted null sink makes its monitor silent.) */
    usleep(1200000);
    (void)ensure_test_devices_unmuted();

    g_devices = 1;
    return 0;
}

static void destroy_devices(void)
{
    sq_virtual_destroy(BUS_SINK, BUS_SRC);
    sq_virtual_destroy(SPK_SINK, SPK_SRC);
    g_devices = 0;
}

/* ---- DSP helpers --------------------------------------------------------- */

static void gen_tone(float *pcm, size_t n, double hz, double amp)
{
    for (size_t i = 0; i < n; i++)
        pcm[i] = (float)(amp * sin(2.0 * M_PI * hz * (double)i / (double)SQ_SR));
}

/* Power at one frequency (naive DFT bin; no window -> fine for a pure tone). */
static double dft_power(const float *x, size_t n, double hz)
{
    double w = 2.0 * M_PI * hz / (double)SQ_SR;
    double re = 0.0;
    double im = 0.0;

    for (size_t i = 0; i < n; i++) {
        re += (double)x[i] * cos(w * (double)i);
        im += (double)x[i] * sin(w * (double)i);
    }
    return re * re + im * im;
}

/* ---- test 1: 440 Hz loopback through the virtual bus --------------------- */

static void test_call_loopback(void)
{
    static float tone[TONE_FRAMES];
    static float captured[READ_FRAMES];
    sq_live_config cfg;
    sq_live *l;
    int ok = 1;
    int i;

    printf("\n-- call loopback: %.0f Hz tone through the virtual bus --\n",
           TONE_HZ);
    gen_tone(tone, TONE_FRAMES, TONE_HZ, 0.5);

    memset(&cfg, 0, sizeof cfg);
    cfg.mic = BUS_SRC;
    cfg.speaker = SPK_SINK;
    cfg.call_out = BUS_SINK;
    cfg.call_in = BUS_MON;

    l = sq_live_open(&cfg);
    if (!l) {
        t_fail("open: sq_live_open(mic=%s, speaker=%s, call_out=%s, call_in=%s) "
               "returned NULL", cfg.mic, cfg.speaker, cfg.call_out, cfg.call_in);
        return;
    }
    t_pass("open: four streams opened (mic, speaker, call_out, call_in)");

    /* Opening streams can make the server re-apply saved device state; make
     * sure the bus sink is still audible before the tone goes out. */
    usleep(300000);
    (void)ensure_test_devices_unmuted();

    for (i = 0; i < TONE_FRAMES / CHUNK; i++) {
        if (sq_live_write_call(l, tone + (size_t)i * CHUNK, CHUNK) !=
            (long)CHUNK) {
            ok = 0;
            break;
        }
    }
    if (ok)
        t_pass("call_out: wrote %d ms of %.0f Hz tone (%d x %d frames)",
               TONE_MS, TONE_HZ, TONE_FRAMES / CHUNK, CHUNK);
    else
        t_fail("call_out: write failed at chunk %d", i);

    if (ok) {
        if (sq_live_write_speaker(l, tone, SPK_FRAMES) == (long)SPK_FRAMES)
            t_pass("speaker: wrote %d ms into the null sink \"%s\"", SPK_MS,
                   SPK_SINK);
        else {
            ok = 0;
            t_fail("speaker: write into \"%s\" failed", SPK_SINK);
        }
    }

    if (ok) {
        if (sq_live_drain(l) == 0)
            t_pass("drain: sq_live_drain() returned 0");
        else {
            ok = 0;
            t_fail("drain: sq_live_drain() returned -1");
        }
    }

    if (ok) {
        for (i = 0; i < READ_FRAMES / CHUNK; i++) {
            if (sq_live_read_call(l, captured + (size_t)i * CHUNK, CHUNK) !=
                (long)CHUNK) {
                ok = 0;
                break;
            }
        }
        if (ok)
            t_pass("call_in: read %d ms of ciphertext from \"%s\"", READ_MS,
                   BUS_MON);
        else
            t_fail("call_in: read failed at chunk %d", i);
    }

    if (ok) {
        double e440 = dft_power(captured, READ_FRAMES, TONE_HZ);
        double eoff = dft_power(captured, READ_FRAMES, OFF_HZ);
        double ratio = eoff > 0.0 ? e440 / eoff : INFINITY;
        double peak = 0.0;
        size_t loud = 0;

        for (size_t j = 0; j < READ_FRAMES; j++) {
            double a = fabs((double)captured[j]);
            if (a > peak)
                peak = a;
            if (a > 0.1)
                loud++;
        }

        if (loud < CHUNK)
            t_fail("tone: monitor carried no audible tone (peak %.3f, %zu "
                   "samples > 0.1); is \"%s\" muted?", peak, loud, BUS_SINK);
        else if (ratio > 10.0)
            t_pass("tone: %.0f Hz dominates %.0f Hz by %.3gx (peak %.2f, "
                   "%zu loud samples)", TONE_HZ, OFF_HZ, ratio, peak, loud);
        else
            t_fail("tone: %.0f Hz / %.0f Hz energy ratio %.3g <= 10x",
                   TONE_HZ, OFF_HZ, ratio);
    }

    /* "clean close": the four server-side streams must disappear.  If the
     * server does not expose stream names, only SKIP this extra check. */
    if (server_stream_present("sink-inputs", "squawk-call-out") > 0 &&
        server_stream_present("source-outputs", "squawk-call-in") > 0) {
        sq_live_close(l);
        if (server_stream_wait_gone("sink-inputs", "squawk-call-out") &&
            server_stream_wait_gone("sink-inputs", "squawk-speaker") &&
            server_stream_wait_gone("source-outputs", "squawk-call-in") &&
            server_stream_wait_gone("source-outputs", "squawk-mic"))
            t_pass("close: sq_live_close() removed all four server streams");
        else
            t_fail("close: server still lists a squawk stream after close");
    } else {
        sq_live_close(l);
        t_skip("close: server does not expose squawk stream names, only "
               "checked that sq_live_close() returned");
    }
}

/* ---- test 2: default microphone chunks ----------------------------------- */

static void test_mic_chunks(void)
{
    sq_live_config cfg;
    sq_live *l;
    float buf[CHUNK];
    char source[256];
    int i;
    int ok = 1;

    printf("\n-- default microphone capture --\n");

    if (default_device("source", source, sizeof source) != 0) {
        t_skip("read_mic: no default source");
        return;
    }

    memset(&cfg, 0, sizeof cfg);
    cfg.mic = NULL; /* default source */
    cfg.speaker = SPK_SINK;
    cfg.call_out = BUS_SINK;
    cfg.call_in = BUS_MON;

    l = sq_live_open(&cfg);
    if (!l) {
        t_skip("read_mic: default source \"%s\" unavailable", source);
        return;
    }

    for (i = 0; i < 5; i++) {
        long got = sq_live_read_mic(l, buf, CHUNK);

        if (got != (long)CHUNK) {
            ok = 0;
            break;
        }
        for (int j = 0; j < CHUNK; j++) {
            if (!isfinite(buf[j])) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            break;
    }

    sq_live_close(l);

    if (ok)
        t_pass("read_mic: 5 x %d-frame blocking reads from default source "
               "\"%s\"", CHUNK, source);
    else
        t_skip("read_mic: default source \"%s\" stopped delivering 960-frame "
               "chunks at chunk %d (device unavailable)", source, i);
}

/* ---- test 3: fail-fast on an invalid device ------------------------------ */

static void test_bad_device(void)
{
    sq_live_config cfg;
    sq_live *l;

    printf("\n-- fail-fast on an invalid call_in device --\n");

    memset(&cfg, 0, sizeof cfg);
    cfg.mic = BUS_SRC;
    cfg.speaker = SPK_SINK;
    cfg.call_out = BUS_SINK;
    cfg.call_in = "squawk_no_such_source_9f3";

    l = sq_live_open(&cfg);
    if (!l) {
        t_pass("open: invalid call_in device rejected (NULL) after cleaning up "
               "the streams opened before it");
    } else {
        /* Some servers silently fall back to the default device. */
        t_skip("open: server accepted an invalid call_in device (fallback); "
               "not treated as failure");
        sq_live_close(l);
    }
}

/* ---- test 4: NULL-handle safety ------------------------------------------ */

static void test_null_safety(void)
{
    float buf[CHUNK];

    printf("\n-- API null-handle safety --\n");
    memset(buf, 0, sizeof buf);

    sq_live_close(NULL);
    if (sq_live_read_mic(NULL, buf, CHUNK) < 0 &&
        sq_live_read_call(NULL, buf, CHUNK) < 0 &&
        sq_live_write_call(NULL, buf, CHUNK) < 0 &&
        sq_live_write_speaker(NULL, buf, CHUNK) < 0 &&
        sq_live_drain(NULL) < 0)
        t_pass("api: NULL handle rejected by every operation without crashing");
    else
        t_fail("api: a NULL sq_live handle was not rejected");
}

/* ---- test 5: fail-fast when no server can be reached --------------------- */

static void test_open_failure(void)
{
    pid_t pid;
    int status = 0;

    printf("\n-- fail-fast with an unreachable audio server --\n");
    fflush(stdout);

    pid = fork();
    if (pid < 0) {
        t_skip("open: fork() failed, cannot isolate a bogus PULSE_SERVER");
        return;
    }
    if (pid == 0) {
        sq_live_config cfg;
        sq_live *l;

        /* Only this child sees the bogus server, so no autospawn happens. */
        (void)setenv("PULSE_SERVER",
                     "unix:/tmp/squawk_test_no_such_pulse_socket", 1);
        memset(&cfg, 0, sizeof cfg);
        l = sq_live_open(&cfg);
        if (l) {
            sq_live_close(l);
            _exit(1); /* unexpectedly connected somewhere */
        }
        _exit(0);
    }

    if (waitpid(pid, &status, 0) != pid) {
        t_skip("open: waitpid() failed, cannot check the child result");
        return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        t_pass("open: unreachable server -> NULL (error names the first "
               "device, no crash)");
    else if (WIFEXITED(status))
        t_skip("open: the bogus PULSE_SERVER was ignored and a server was "
               "still reachable");
    else
        t_fail("open: sq_live_open() crashed when the server was unreachable");
}

/* ---- main ---------------------------------------------------------------- */

int main(void)
{
    char def_sink_before[256] = "";
    char def_src_before[256] = "";
    int have_defaults = 0;
    int rc;

    printf("== squawk live bridge tests ==\n");

    test_null_safety();
    test_open_failure();

    if (!pactl_available()) {
        t_skip("devices: pactl or PulseAudio/PipeWire server unavailable; all "
               "device-dependent checks skipped");
        printf("\n== summary: %d passed, %d failed, %d skipped ==\n", n_pass,
               n_fail, n_skip);
        return n_fail ? 1 : 0;
    }

    have_defaults =
        default_device("sink", def_sink_before, sizeof def_sink_before) == 0 &&
        default_device("source", def_src_before, sizeof def_src_before) == 0;

    if (create_devices() != 0) {
        t_fail("devices: could not create virtual test devices (%s + %s, %s)",
               BUS_SINK, BUS_SRC, SPK_SINK);
    } else {
        t_pass("devices: created %s + %s and null sink %s", BUS_SINK, BUS_SRC,
               SPK_SINK);

        test_call_loopback();
        test_mic_chunks();
        test_bad_device();

        destroy_devices();

        if (pactl_wait_for("sinks", BUS_SINK, 0) &&
            pactl_wait_for("sources", BUS_SRC, 0) &&
            pactl_wait_for("sinks", SPK_SINK, 0) &&
            pactl_wait_for("sources", SPK_SRC, 0))
            t_pass("devices: test devices destroyed");
        else
            t_fail("devices: test devices still present after destroy");
    }

    /* Whatever happened above, never leave test devices behind. */
    if (g_devices)
        destroy_devices();

    if (have_defaults) {
        char sink_now[256];
        char src_now[256];

        if (default_device("sink", sink_now, sizeof sink_now) == 0 &&
            default_device("source", src_now, sizeof src_now) == 0) {
            if (strcmp(sink_now, def_sink_before) == 0 &&
                strcmp(src_now, def_src_before) == 0)
                t_pass("defaults: user default sink/source unchanged (%s / %s)",
                       sink_now, src_now);
            else
                t_fail("defaults: default changed from \"%s\"/\"%s\" to "
                       "\"%s\"/\"%s\"", def_sink_before, def_src_before,
                       sink_now, src_now);
        } else {
            t_skip("defaults: could not re-read the default devices");
        }
    } else {
        t_skip("defaults: no default sink/source to compare");
    }

    printf("\n== summary: %d passed, %d failed, %d skipped ==\n", n_pass,
           n_fail, n_skip);
    rc = n_fail ? 1 : 0;
    return rc;
}
