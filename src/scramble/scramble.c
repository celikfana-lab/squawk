#include "scramble.h"

#include <string.h>

#define POLY_TAPS 0x60u   /* bits 5 and 6: y[n-6] ^ y[n-7] */

void sq_scrambler_init(sq_scrambler *s)
{
    s->reg = 0x7Fu;   /* non-zero: the all-zero state is a fixed point */
}

static inline uint8_t next_bit(sq_scrambler *s, uint8_t in)
{
    uint8_t fb = (uint8_t)(((s->reg >> 5) ^ (s->reg >> 6)) & 1u);
    uint8_t out = (uint8_t)(in ^ fb);
    s->reg = (uint8_t)(((s->reg << 1) | out) & 0x7Fu);
    return out;
}

void sq_scrambler_scramble(sq_scrambler *s, uint8_t *bytes, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t in = bytes[i], out = 0;
        for (int b = 0; b < 8; b++)
            out |= (uint8_t)(next_bit(s, (uint8_t)((in >> b) & 1u)) << b);
        bytes[i] = out;
    }
}

void sq_scrambler_descramble(sq_scrambler *s, uint8_t *bytes, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t in = bytes[i], out = 0;
        for (int b = 0; b < 8; b++) {
            uint8_t y = (uint8_t)((in >> b) & 1u);
            uint8_t fb = (uint8_t)(((s->reg >> 5) ^ (s->reg >> 6)) & 1u);
            out |= (uint8_t)((y ^ fb) << b);
            s->reg = (uint8_t)(((s->reg << 1) | y) & 0x7Fu);
        }
        bytes[i] = out;
    }
}

void sq_scrambler_training(uint8_t out[SQ_TRAINING_BYTES])
{
    memset(out, 0x55, SQ_TRAINING_BYTES);
}
