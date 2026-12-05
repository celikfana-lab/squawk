#ifndef SQ_TONES_H
#define SQ_TONES_H

#include "squawk.h"

/* Tone generators for an authentic dial-up handshake preamble.
 * All emit 48 kHz mono float samples through a PCM sink. */

sq_result sq_tone_dtmf(sq_pcm_sink sink, void *ctx, char digit, int ms);
sq_result sq_tone_pure(sq_pcm_sink sink, void *ctx, float hz, int ms, float amp);

/* ANSam: 2100 Hz, 15 Hz amplitude modulation, 180 deg phase reversal every 450 ms */
sq_result sq_tone_ansam(sq_pcm_sink sink, void *ctx, int ms);

/* 100 ms of silence */
sq_result sq_tone_silence(sq_pcm_sink sink, void *ctx, int ms);

#endif /* SQ_TONES_H */
