/*
 * squawk/src/live/live.c - four-stream live audio bridge.
 *
 * Opens four independent PulseAudio simple streams at 48 kHz mono float32:
 *
 *   mic       plaintext capture    (record)
 *   speaker   plaintext playback   (playback)
 *   call_out  ciphertext playback  (playback, into the call app)
 *   call_in   ciphertext capture   (record, from the call app)
 *
 * A NULL device name means the server default.  Capture devices may be
 * monitor sources such as "squawk_bus.monitor".  Access to the PulseAudio /
 * PipeWire-pulse server is exactly the same as squawk/src/audio/audio.c, but
 * sq_live keeps its own handles so the four streams can be used from a
 * duplex loop without sharing state.
 */
#include "live.h"

#include <pulse/error.h>
#include <pulse/sample.h>
#include <pulse/simple.h>

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct sq_live {
    pa_simple *mic;
    pa_simple *speaker;
    pa_simple *call_out;
    pa_simple *call_in;
};

static pa_sample_spec live_sample_spec(void)
{
    pa_sample_spec ss;

    memset(&ss, 0, sizeof ss);
    ss.format   = PA_SAMPLE_FLOAT32LE;
    ss.rate     = SQ_SR;
    ss.channels = 1;
    return ss;
}

static const char *live_dev_name(const char *device)
{
    return (device && *device) ? device : "default";
}

/* Open one stream; on failure log an error that names role + device. */
static pa_simple *live_stream_open(pa_stream_direction_t dir, const char *device,
                                   const char *role, const char *stream_name)
{
    pa_sample_spec ss = live_sample_spec();
    pa_simple *pa;
    int err = PA_ERR_UNKNOWN;

    pa = pa_simple_new(NULL, "squawk", dir,
                       (device && *device) ? device : NULL, stream_name, &ss,
                       NULL, NULL, &err);
    if (!pa) {
        sq_logf("live: cannot open %s stream on device \"%s\": %s", role,
                live_dev_name(device), pa_strerror(err));
        return NULL;
    }
    return pa;
}

static void live_free_all(sq_live *l)
{
    if (!l)
        return;
    if (l->mic)
        pa_simple_free(l->mic);
    if (l->speaker)
        pa_simple_free(l->speaker);
    if (l->call_out)
        pa_simple_free(l->call_out);
    if (l->call_in)
        pa_simple_free(l->call_in);
    free(l);
}

sq_live *sq_live_open(const sq_live_config *cfg)
{
    sq_live_config c;
    sq_live *l;
    int err = 0;

    /* A NULL config means "all default devices" (handy for tests). */
    if (cfg) {
        c = *cfg;
    } else {
        memset(&c, 0, sizeof c);
    }

    l = calloc(1, sizeof *l);
    if (!l) {
        sq_logf("live: out of memory");
        return NULL;
    }

    l->mic = live_stream_open(PA_STREAM_RECORD, c.mic, "mic capture",
                              "squawk-mic");
    if (!l->mic)
        goto fail;

    l->speaker = live_stream_open(PA_STREAM_PLAYBACK, c.speaker,
                                  "speaker playback", "squawk-speaker");
    if (!l->speaker)
        goto fail;

    l->call_out = live_stream_open(PA_STREAM_PLAYBACK, c.call_out,
                                   "call_out playback", "squawk-call-out");
    if (!l->call_out)
        goto fail;

    l->call_in = live_stream_open(PA_STREAM_RECORD, c.call_in,
                                  "call_in capture", "squawk-call-in");
    if (!l->call_in)
        goto fail;

    return l;

fail:
    /* Best effort: playback streams opened so far have no queued data, so
     * draining them cannot block.  Free everything, including the failure. */
    if (l->speaker)
        (void)pa_simple_drain(l->speaker, &err);
    if (l->call_out)
        (void)pa_simple_drain(l->call_out, &err);
    live_free_all(l);
    return NULL;
}

void sq_live_close(sq_live *l)
{
    int err = 0;

    if (!l)
        return;

    /* Let buffered playback reach the server before tearing the streams
     * down; failures here are not fatal to closing. */
    if (l->speaker)
        (void)pa_simple_drain(l->speaker, &err);
    if (l->call_out)
        (void)pa_simple_drain(l->call_out, &err);

    live_free_all(l);
}

static int live_frames_ok(const void *pcm, size_t frames)
{
    if (!pcm || frames == 0)
        return 0;
    if (frames > SIZE_MAX / sizeof(float))
        return 0;
    if (frames > (size_t)LONG_MAX)
        return 0;
    return 1;
}

long sq_live_read_mic(sq_live *l, float *pcm, size_t frames)
{
    int err = 0;

    if (!l || !l->mic || !live_frames_ok(pcm, frames))
        return -1;
    if (pa_simple_read(l->mic, pcm, frames * sizeof(float), &err) < 0) {
        sq_logf("live: mic capture read failed: %s", pa_strerror(err));
        return -1;
    }
    return (long)frames;
}

long sq_live_read_call(sq_live *l, float *pcm, size_t frames)
{
    int err = 0;

    if (!l || !l->call_in || !live_frames_ok(pcm, frames))
        return -1;
    if (pa_simple_read(l->call_in, pcm, frames * sizeof(float), &err) < 0) {
        sq_logf("live: call_in capture read failed: %s", pa_strerror(err));
        return -1;
    }
    return (long)frames;
}

long sq_live_write_call(sq_live *l, const float *pcm, size_t frames)
{
    int err = 0;

    if (!l || !l->call_out || !live_frames_ok(pcm, frames))
        return -1;
    if (pa_simple_write(l->call_out, pcm, frames * sizeof(float), &err) < 0) {
        sq_logf("live: call_out playback write failed: %s", pa_strerror(err));
        return -1;
    }
    return (long)frames;
}

long sq_live_write_speaker(sq_live *l, const float *pcm, size_t frames)
{
    int err = 0;

    if (!l || !l->speaker || !live_frames_ok(pcm, frames))
        return -1;
    if (pa_simple_write(l->speaker, pcm, frames * sizeof(float), &err) < 0) {
        sq_logf("live: speaker playback write failed: %s", pa_strerror(err));
        return -1;
    }
    return (long)frames;
}

int sq_live_drain(sq_live *l)
{
    int err = 0;

    if (!l)
        return -1;
    if (l->speaker && pa_simple_drain(l->speaker, &err) < 0) {
        sq_logf("live: speaker drain failed: %s", pa_strerror(err));
        return -1;
    }
    if (l->call_out && pa_simple_drain(l->call_out, &err) < 0) {
        sq_logf("live: call_out drain failed: %s", pa_strerror(err));
        return -1;
    }
    return 0;
}
