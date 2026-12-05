/*
 * squawk/src/codec/codec.c - inner speech codec.
 *
 * Opus, 48 kHz mono, 20 ms frames, OPUS_APPLICATION_VOIP, CBR (VBR off),
 * DTX off, complexity 10, inband FEC off, OPUS_SIGNAL_VOICE.
 *
 * The link needs a *constant* packet size so a 20 ms frame always maps to the
 * same number of bytes. Rather than assume `round(bitrate * 20 / 8000)` we
 * encode one silent frame at create time and cache whatever libopus emits.
 */
#include "codec.h"

#include <opus/opus.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define SQ_OPUS_RATE        48000
#define SQ_OPUS_CHANNELS    1
#define SQ_OPUS_COMPLEXITY  10
#define SQ_OPUS_MIN_BITRATE 500
#define SQ_OPUS_MAX_BITRATE 512000

/* Generous upper bound for a single 20 ms Opus packet (spec max is far less). */
#define SQ_OPUS_PROBE_CAP   4096

struct sq_codec {
    OpusEncoder *enc;
    OpusDecoder *dec;
    int          packet_size; /* cached CBR size in bytes, -1 until known */
};

sq_codec *sq_codec_create(int bitrate_bps)
{
    int err = OPUS_OK;
    sq_codec *c;

    if (bitrate_bps < SQ_OPUS_MIN_BITRATE)
        bitrate_bps = SQ_OPUS_MIN_BITRATE;
    if (bitrate_bps > SQ_OPUS_MAX_BITRATE)
        bitrate_bps = SQ_OPUS_MAX_BITRATE;

    c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->packet_size = -1;

    c->enc = opus_encoder_create(SQ_OPUS_RATE, SQ_OPUS_CHANNELS,
                                 OPUS_APPLICATION_VOIP, &err);
    if (!c->enc || err != OPUS_OK) {
        sq_codec_destroy(c);
        return NULL;
    }

    if (opus_encoder_ctl(c->enc, OPUS_SET_BITRATE(bitrate_bps)) != OPUS_OK)
        goto fail;
    if (opus_encoder_ctl(c->enc, OPUS_SET_VBR(0)) != OPUS_OK)          /* CBR */
        goto fail;
    if (opus_encoder_ctl(c->enc, OPUS_SET_DTX(0)) != OPUS_OK)          /* no DTX: fixed size */
        goto fail;
    if (opus_encoder_ctl(c->enc, OPUS_SET_INBAND_FEC(0)) != OPUS_OK)
        goto fail;
    if (opus_encoder_ctl(c->enc, OPUS_SET_COMPLEXITY(SQ_OPUS_COMPLEXITY)) != OPUS_OK)
        goto fail;
    if (opus_encoder_ctl(c->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)) != OPUS_OK)
        goto fail;

    c->dec = opus_decoder_create(SQ_OPUS_RATE, SQ_OPUS_CHANNELS, &err);
    if (!c->dec || err != OPUS_OK)
        goto fail;

    /*
     * Derive the CBR packet size empirically: encode one frame of silence.
     * Silence is the worst case for DTX, but DTX is off, so this is the same
     * length every 20 ms frame will produce.
     */
    {
        float silence[SQ_FRAME] = {0};
        uint8_t probe[SQ_OPUS_PROBE_CAP];
        int n = opus_encode_float(c->enc, silence, SQ_FRAME, probe,
                                  (opus_int32)sizeof probe);
        if (n <= 0)
            goto fail;
        c->packet_size = n;
    }

    /* Keep the encoder state clean for the first real frame. */
    (void)opus_encoder_ctl(c->enc, OPUS_RESET_STATE);
    return c;

fail:
    sq_codec_destroy(c);
    return NULL;
}

void sq_codec_destroy(sq_codec *c)
{
    if (!c)
        return;
    if (c->enc)
        opus_encoder_destroy(c->enc);
    if (c->dec)
        opus_decoder_destroy(c->dec);
    free(c);
}

int sq_codec_packet_size(const sq_codec *c)
{
    return c ? c->packet_size : -1;
}

int sq_codec_encode(sq_codec *c, const float pcm[SQ_FRAME], uint8_t *out,
                    size_t cap)
{
    int n;

    if (!c || !c->enc || !pcm || !out)
        return SQ_ERR;
    if (cap > (size_t)INT_MAX)
        cap = (size_t)INT_MAX;

    n = opus_encode_float(c->enc, pcm, SQ_FRAME, out, (opus_int32)cap);
    return n < 0 ? SQ_ERR : n;
}

int sq_codec_decode(sq_codec *c, const uint8_t *pkt, size_t len,
                    float pcm[SQ_FRAME])
{
    int n;

    if (!c || !c->dec || !pcm)
        return SQ_ERR;
    if (len > (size_t)INT_MAX)
        return SQ_ERR;

    if (len == 0) {
        /* Lost packet: run Opus packet-loss concealment. */
        n = opus_decode_float(c->dec, NULL, 0, pcm, SQ_FRAME, 0);
    } else {
        n = opus_decode_float(c->dec, pkt, (opus_int32)len, pcm, SQ_FRAME, 0);
    }
    return n < 0 ? SQ_ERR : n;
}
