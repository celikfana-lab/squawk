#ifndef SQ_RAW_H
#define SQ_RAW_H

#include <stddef.h>
#include <stdint.h>

/*
 * Raw-bit FSK modem: no 8-N-1 framing.  Frame =
 *   preamble 32 alternating bits | sync 32 | len 16 | FEC(payload | CRC16)
 * TX emits continuous-phase FSK PCM through a sink; RX consumes PCM, acquires
 * on the sync word, demodulates with a full-symbol matched filter (soft
 * metrics), Viterbi-decodes when FEC is enabled, and delivers verified payloads.
 */

typedef struct sq_raw sq_raw;
typedef void (*sq_raw_pcm_sink)(void *ctx, const float *pcm, size_t n);
typedef void (*sq_raw_byte_cb)(void *ctx, const uint8_t *data, size_t len);

#define SQ_RAW_MAX_PAYLOAD 1024

sq_raw *sq_raw_create(int baud, float mark_hz, float space_hz, int fec34,
                      float amplitude);
void sq_raw_destroy(sq_raw *r);

/* Appends the modulated frame for payload[0..len) to the sink.  Returns the
 * number of PCM samples emitted, or -1. */
int sq_raw_tx_frame(sq_raw *r, sq_raw_pcm_sink sink, void *ctx,
                    const uint8_t *payload, size_t len);

/* Push received PCM; invokes cb for every CRC-verified payload. */
void sq_raw_rx_push(sq_raw *r, const float *pcm, size_t n,
                    sq_raw_byte_cb cb, void *ctx);

#endif
