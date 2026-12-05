/*
 * squawk/src/audio/audio.c - live audio plumbing.
 *
 * Two independent pieces:
 *  1. PulseAudio simple API I/O (works on PulseAudio and PipeWire's pulse
 *     compatibility layer): 48 kHz mono float32, device NULL = default.
 *  2. Virtual devices via pactl:
 *       <sink_name>   module-null-sink      (apps play into it)
 *       <source_name> module-remap-source   (apps record from sink monitor)
 */
#include "audio.h"

#include <pulse/error.h>
#include <pulse/sample.h>
#include <pulse/simple.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

/* ---- PulseAudio simple I/O ---------------------------------------------- */

struct sq_audio {
    pa_simple             *pa;
    pa_stream_direction_t  dir;
};

static pa_sample_spec sq_sample_spec(void)
{
    pa_sample_spec ss;

    memset(&ss, 0, sizeof ss);
    ss.format   = PA_SAMPLE_FLOAT32LE;
    ss.rate     = SQ_SR;
    ss.channels = 1;
    return ss;
}

static sq_audio *sq_audio_open(pa_stream_direction_t dir, const char *device,
                               const char *app_name, const char *stream_name)
{
    pa_sample_spec ss = sq_sample_spec();
    sq_audio *a;
    pa_simple *pa;
    int err = PA_ERR_INVALID;

    pa = pa_simple_new(NULL, app_name ? app_name : "squawk", dir, device,
                       stream_name ? stream_name : "squawk", &ss, NULL, NULL,
                       &err);
    if (!pa)
        return NULL;

    a = calloc(1, sizeof *a);
    if (!a) {
        pa_simple_free(pa);
        return NULL;
    }
    a->pa = pa;
    a->dir = dir;
    return a;
}

sq_audio *sq_audio_capture_open(const char *device, const char *app_name,
                                const char *stream_name)
{
    return sq_audio_open(PA_STREAM_RECORD, device, app_name, stream_name);
}

sq_audio *sq_audio_playback_open(const char *device, const char *app_name,
                                 const char *stream_name)
{
    return sq_audio_open(PA_STREAM_PLAYBACK, device, app_name, stream_name);
}

void sq_audio_close(sq_audio *a)
{
    if (!a)
        return;
    if (a->pa) {
        /* Flush any buffered playback samples before tearing the stream down. */
        if (a->dir == PA_STREAM_PLAYBACK) {
            int err = 0;
            (void)pa_simple_drain(a->pa, &err);
        }
        pa_simple_free(a->pa);
    }
    free(a);
}

long sq_audio_read(sq_audio *a, float *pcm, size_t frames)
{
    int err = 0;

    if (!a || !a->pa || !pcm || frames == 0)
        return -1;
    if (a->dir != PA_STREAM_RECORD)
        return -1;
    if (frames > SIZE_MAX / sizeof(float))
        return -1;

    if (pa_simple_read(a->pa, pcm, frames * sizeof(float), &err) < 0)
        return -1;
    return (long)frames;
}

long sq_audio_write(sq_audio *a, const float *pcm, size_t frames)
{
    int err = 0;

    if (!a || !a->pa || !pcm || frames == 0)
        return -1;
    if (a->dir != PA_STREAM_PLAYBACK)
        return -1;
    if (frames > SIZE_MAX / sizeof(float))
        return -1;

    if (pa_simple_write(a->pa, pcm, frames * sizeof(float), &err) < 0)
        return -1;
    return (long)frames;
}

int sq_audio_drain(sq_audio *a)
{
    int err = 0;

    if (!a || !a->pa)
        return -1;
    if (a->dir != PA_STREAM_PLAYBACK)
        return -1;
    if (pa_simple_drain(a->pa, &err) < 0)
        return -1;
    return 0;
}

/* ---- pactl virtual devices ---------------------------------------------- */

/* Device names are interpolated into shell commands, so restrict them to a
 * conservative charset. */
static int sq_name_ok(const char *s)
{
    if (!s || !*s)
        return 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

/*
 * Run a command through the shell, capture stdout (bounded) and return the
 * exit status, or -1 if the command could not be run.
 */
static int sq_capture(const char *cmd, char *out, size_t cap)
{
    FILE *f;
    size_t n = 0;
    int st;

    if (out && cap)
        out[0] = '\0';

    f = popen(cmd, "r");
    if (!f)
        return -1;

    if (out && cap) {
        int ch;
        while ((ch = fgetc(f)) != EOF && n + 1 < cap)
            out[n++] = (char)ch;
        out[n] = '\0';
    } else {
        char tmp[256];
        while (fgets(tmp, sizeof tmp, f))
            ;
    }

    st = pclose(f);
    if (st == -1 || !WIFEXITED(st))
        return -1;
    return WEXITSTATUS(st);
}

/* Does `pactl list short <what>` mention name? 1 = yes, 0 = no, -1 = error. */
static int sq_pactl_list_contains(const char *what, const char *name)
{
    char cmd[256];
    char out[16384];

    snprintf(cmd, sizeof cmd, "pactl list short %s 2>/dev/null", what);
    if (sq_capture(cmd, out, sizeof out) != 0)
        return -1;
    return strstr(out, name) ? 1 : 0;
}

/*
 * Unload every module whose argument string mentions either device name.
 * This makes create/destroy idempotent across crashed runs.
 * Returns 0 on success, -1 if pactl could not be queried.
 */
static int sq_virtual_unload(const char *sink_name, const char *source_name)
{
    FILE *f;
    char line[1024];

    f = popen("pactl list short modules 2>/dev/null", "r");
    if (!f)
        return -1;

    while (fgets(line, sizeof line, f)) {
        char *save = NULL;
        char *idx  = strtok_r(line, "\t\n", &save);
        char *name = strtok_r(NULL, "\t\n", &save);
        char *args = strtok_r(NULL, "\t\n", &save);
        char cmd[256];
        char *p;
        int numeric = 1;

        if (!idx || !name)
            continue;
        if (args && !strstr(args, sink_name) && !strstr(args, source_name))
            continue;
        if (!args)
            continue;
        for (p = idx; *p; p++) {
            if (!isdigit((unsigned char)*p)) {
                numeric = 0;
                break;
            }
        }
        if (!numeric)
            continue;

        snprintf(cmd, sizeof cmd, "pactl unload-module %s >/dev/null 2>&1", idx);
        (void)sq_capture(cmd, NULL, 0);
    }

    if (pclose(f) == -1)
        return -1;
    return 0;
}

int sq_virtual_create(const char *sink_name, const char *source_name)
{
    char cmd[1024];
    char out[256];
    char monitor[512];
    int rc;

    if (!sq_name_ok(sink_name) || !sq_name_ok(source_name))
        return -1;

    /* Idempotent: clear leftovers from a previous (possibly crashed) run. */
    if (sq_virtual_unload(sink_name, source_name) != 0)
        return -1;

    snprintf(cmd, sizeof cmd,
             "pactl load-module module-null-sink sink_name=%s "
             "sink_properties=device.description=%s 2>/dev/null",
             sink_name, sink_name);
    if (sq_capture(cmd, out, sizeof out) != 0)
        return -1;

    snprintf(monitor, sizeof monitor, "%s.monitor", sink_name);
    snprintf(cmd, sizeof cmd,
             "pactl load-module module-remap-source master=%s "
             "source_name=%s 2>/dev/null",
             monitor, source_name);
    rc = sq_capture(cmd, out, sizeof out);
    if (rc != 0) {
        /* Do not leave the half-created sink behind. */
        (void)sq_virtual_unload(sink_name, source_name);
        return -1;
    }

    if (sq_pactl_list_contains("sinks", sink_name) != 1 ||
        sq_pactl_list_contains("sources", source_name) != 1) {
        (void)sq_virtual_unload(sink_name, source_name);
        return -1;
    }
    return 0;
}

int sq_virtual_destroy(const char *sink_name, const char *source_name)
{
    if (!sq_name_ok(sink_name) || !sq_name_ok(source_name))
        return -1;
    return sq_virtual_unload(sink_name, source_name) == 0 ? 0 : -1;
}

int sq_virtual_set_default(const char *sink_name, const char *source_name)
{
    char cmd[512];

    if (!sq_name_ok(sink_name) || !sq_name_ok(source_name))
        return -1;

    snprintf(cmd, sizeof cmd, "pactl set-default-sink %s 2>/dev/null", sink_name);
    if (sq_capture(cmd, NULL, 0) != 0)
        return -1;

    snprintf(cmd, sizeof cmd, "pactl set-default-source %s 2>/dev/null",
             source_name);
    if (sq_capture(cmd, NULL, 0) != 0)
        return -1;

    return 0;
}
