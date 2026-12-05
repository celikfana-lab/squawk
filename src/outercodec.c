#include "outercodec.h"

#include <stdlib.h>
#include <string.h>

#include <opus/opus.h>

struct sq_outer {
    OpusEncoder *enc;
    OpusDecoder *dec;
    int kbps;
};

sq_outer *sq_outer_create(int kbps)
{
    if (kbps <= 0)
        return NULL;

    int err;
    OpusEncoder *enc = opus_encoder_create(SQ_SR, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !enc)
        return NULL;

    opus_encoder_ctl(enc, OPUS_SET_BITRATE(kbps * 1000));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc, OPUS_SET_DTX(0));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));

    OpusDecoder *dec = opus_decoder_create(SQ_SR, 1, &err);
    if (err != OPUS_OK || !dec) {
        opus_encoder_destroy(enc);
        return NULL;
    }

    sq_outer *o = calloc(1, sizeof *o);
    if (!o) {
        opus_encoder_destroy(enc);
        opus_decoder_destroy(dec);
        return NULL;
    }
    o->enc = enc;
    o->dec = dec;
    o->kbps = kbps;
    return o;
}

void sq_outer_destroy(sq_outer *o)
{
    if (!o)
        return;
    opus_encoder_destroy(o->enc);
    opus_decoder_destroy(o->dec);
    free(o);
}

int sq_outer_process(sq_outer *o, const float in[SQ_FRAME], float out[SQ_FRAME])
{
    unsigned char pkt[4000];
    int len = opus_encode_float(o->enc, in, SQ_FRAME, pkt, (opus_int32)sizeof pkt);
    if (len < 0)
        return -1;
    return opus_decode_float(o->dec, pkt, len, out, SQ_FRAME, 0);
}
