#ifndef SQ_CODEC_H
#define SQ_CODEC_H

#include "squawk.h"

/*
 * Inner speech codec: Opus, 48 kHz mono, 20 ms CBR, VOIP application,
 * DTX disabled so the packet size is constant and framing stays trivial.
 */
typedef struct sq_codec sq_codec;

sq_codec *sq_codec_create(int bitrate_bps);
void      sq_codec_destroy(sq_codec *c);

/* Constant packet size in bytes for a 20 ms frame at the chosen bitrate.
 * Returns <0 if the codec has no fixed size (should not happen). */
int sq_codec_packet_size(const sq_codec *c);

/* pcm: SQ_FRAME samples. Returns packet length (>0) or <0 on error. */
int sq_codec_encode(sq_codec *c, const float pcm[SQ_FRAME], uint8_t *out, size_t cap);

/* Decode one packet into SQ_FRAME samples. len == 0 means "lost packet":
 * run Opus packet-loss concealment. Returns SQ_FRAME or <0. */
int sq_codec_decode(sq_codec *c, const uint8_t *pkt, size_t len, float pcm[SQ_FRAME]);

#endif /* SQ_CODEC_H */
