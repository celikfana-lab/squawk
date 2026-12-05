#include "fec.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FEC_STATES 64
#define FEC_INF 1e9f
#define PUNCT34 0xE     /* pattern 1,1,1,0 over 4 coded bits */

static int parity7(unsigned v, unsigned poly)
{
    unsigned x = v & poly;
    int p = 0;
    while (x) { p ^= (int)(x & 1u); x >>= 1; }
    return p;
}

size_t sq_fec_coded_bits(size_t info_bits, sq_fec_rate rate)
{
    if (rate == SQ_FEC_1_2)
        return info_bits * 2;
    /* 3/4: keep 3 of every 4 mother bits */
    size_t mother = info_bits * 2;
    size_t keep = (mother / 4) * 3;
    for (size_t i = (mother / 4) * 4; i < mother; i++)
        if (PUNCT34 & (1u << (3 - (i % 4))))
            keep++;
    return keep;
}

size_t sq_fec_encode(const uint8_t *info_bits, size_t n,
                     sq_fec_rate rate, uint8_t *out)
{
    size_t o = 0;
    unsigned state = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned window = ((state << 1) | (info_bits[i] ? 1u : 0u)) & 0x7Fu;
        unsigned p1 = (unsigned)parity7(window, 0171u);
        unsigned p2 = (unsigned)parity7(window, 0133u);
        state = window & 0x3Fu;
        if (rate == SQ_FEC_1_2) {
            out[o++] = (uint8_t)p1;
            out[o++] = (uint8_t)p2;
        } else {
            unsigned mother[2] = { p1, p2 };
            for (int k = 0; k < 2; k++) {
                size_t pos = i * 2 + (size_t)k;
                if (PUNCT34 & (1u << (3 - (pos % 4))))
                    out[o++] = (uint8_t)mother[k];
            }
        }
    }
    return o;
}

void sq_fec_decode(const float *soft, size_t n_coded, size_t n_info,
                   sq_fec_rate rate, uint8_t *out)
{
    size_t mother = n_info * 2;
    float *m = malloc(mother * sizeof *m);
    uint8_t *trace = malloc(n_info * FEC_STATES);
    if (!m || !trace) { free(m); free(trace); return; }

    if (rate == SQ_FEC_1_2) {
        for (size_t i = 0; i < mother; i++)
            m[i] = i < n_coded ? soft[i] : 0.0f;
    } else {
        size_t si = 0;
        for (size_t pos = 0; pos < mother; pos++) {
            if (PUNCT34 & (1u << (3 - (pos % 4))))
                m[pos] = si < n_coded ? soft[si++] : 0.0f;
            else
                m[pos] = 0.0f;   /* erasure */
        }
    }

    float metric[FEC_STATES], next[FEC_STATES];
    for (int s = 0; s < FEC_STATES; s++) metric[s] = -FEC_INF;
    metric[0] = 0.0f;

    for (size_t t = 0; t < n_info; t++) {
        float m0 = m[2 * t], m1 = m[2 * t + 1];
        for (int s = 0; s < FEC_STATES; s++) next[s] = -FEC_INF;
        for (int s = 0; s < FEC_STATES; s++) {
            if (metric[s] <= -FEC_INF / 2) continue;
            for (int ib = 0; ib < 2; ib++) {
                unsigned window = ((unsigned)s << 1 | (unsigned)ib) & 0x7Fu;
                int ns = (int)(window & 0x3Fu);
                float e0 = parity7(window, 0171u) ? 1.0f : -1.0f;
                float e1 = parity7(window, 0133u) ? 1.0f : -1.0f;
                float cand = metric[s] + e0 * m0 + e1 * m1;
                if (cand > next[ns]) {
                    next[ns] = cand;
                    trace[t * FEC_STATES + ns] = (uint8_t)(s * 2 + ib);
                }
            }
        }
        memcpy(metric, next, sizeof metric);
    }

    int st = 0;
    for (int s = 1; s < FEC_STATES; s++)
        if (metric[s] > metric[st]) st = s;
    for (size_t t = n_info; t-- > 0;) {
        uint8_t v = trace[t * FEC_STATES + st];
        out[t] = (uint8_t)(v & 1u);
        st = v >> 1;
    }
    free(m);
    free(trace);
}
