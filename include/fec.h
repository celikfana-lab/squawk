#ifndef SQ_FEC_H
#define SQ_FEC_H

#include <stddef.h>
#include <stdint.h>

/*
 * K=7 convolutional code (0o171 / 0o133) with soft-decision Viterbi decoding
 * and puncturing.  Bit arrays are one byte per bit (0/1); soft values are
 * floats where positive means "likely 1".
 */
typedef enum {
    SQ_FEC_1_2 = 0,     /* mother code, rate 1/2 */
    SQ_FEC_3_4 = 1      /* punctured with pattern 1110 -> rate 3/4 */
} sq_fec_rate;

/* Number of coded bits produced for info_bits at the given rate. */
size_t sq_fec_coded_bits(size_t info_bits, sq_fec_rate rate);

/* Encodes info_bits (one byte per bit) into out (caller sized >= coded_bits).
 * Returns the number of coded bits written. */
size_t sq_fec_encode(const uint8_t *info_bits, size_t info_bits_n,
                     sq_fec_rate rate, uint8_t *out_bits);

/* Viterbi decode.  soft/n_coded are the received soft coded bits (for 3/4
 * these are already de-punctured by the caller; n_coded must equal 2*info
 * and punctured positions carry 0).  Writes info_bits_n decoded bits. */
void sq_fec_decode(const float *soft, size_t n_coded, size_t info_bits_n,
                   sq_fec_rate rate, uint8_t *out_bits);

#endif
