#ifndef SQ_SCRAMBLE_H
#define SQ_SCRAMBLE_H

#include "squawk.h"

/*
 * Self-synchronising bit scrambler (x^7 + x^6 + 1), applied to the data bits
 * of the wire byte stream before 8-N-1 framing.
 *
 * Why: real modems always scramble. A whitened bit stream avoids long runs of
 * 0/1 (which become long single tones), flattens the spectrum, and gives the
 * far-end clock recovery something to lock onto. The descrambler recovers the
 * data within 7 bits without any side channel, and re-syncs automatically
 * after a burst gap or a few bit errors.
 *
 * The state persists across calls; do not reset it between frames (only at
 * program start). The first 7 bits of a fresh stream are not recovered.
 */
typedef struct {
    uint8_t reg;   /* last 7 output bits, bit0 = newest */
} sq_scrambler;

void sq_scrambler_init(sq_scrambler *s);

/* In-place, LSB-first bit order (matches 8-N-1 framing on the wire). */
void sq_scrambler_scramble(sq_scrambler *s, uint8_t *bytes, size_t n);
void sq_scrambler_descramble(sq_scrambler *s, uint8_t *bytes, size_t n);

/* Training preamble: 0x55 bytes (alternating bits) for clock/frame sync.
 * Callers prepend this to the bytes they hand to the PHY; the receiver treats
 * the first bytes as training and the self-sync descrambler locks within 7
 * bits, so the following frame is clean. */
#define SQ_TRAINING_BYTES 16
void sq_scrambler_training(uint8_t out[SQ_TRAINING_BYTES]);

#endif /* SQ_SCRAMBLE_H */
