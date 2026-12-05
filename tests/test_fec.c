#include "fec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static void check(int c, const char *n)
{
    printf("%s: %s\n", c ? "PASS" : "FAIL", n);
    if (!c) fails++;
}

static void test_rate(sq_fec_rate rate, const char *name)
{
    enum { N = 2000 };
    uint8_t info[N], coded[2 * N], dec[N];
    float soft[2 * N];

    srand(7);
    for (int i = 0; i < N; i++) info[i] = (uint8_t)(rand() & 1);
    size_t ncod = sq_fec_encode(info, N, rate, coded);
    check(ncod == sq_fec_coded_bits(N, rate), "coded bit count matches");
    for (size_t i = 0; i < ncod; i++) soft[i] = coded[i] ? 1.0f : -1.0f;
    sq_fec_decode(soft, ncod, N, rate, dec);
    check(memcmp(info, dec, N) == 0, "clean decode");
}

int main(void)
{
    test_rate(SQ_FEC_1_2, "rate 1/2");
    test_rate(SQ_FEC_3_4, "rate 3/4");

    /* error correction: flip ~3 % of soft bits moderately */
    enum { N = 4000 };
    uint8_t info[N], coded[2 * N], dec[N];
    float soft[2 * N];
    srand(11);
    for (int i = 0; i < N; i++) info[i] = (uint8_t)(rand() & 1);
    sq_fec_encode(info, N, SQ_FEC_1_2, coded);
    for (int i = 0; i < 2 * N; i++) {
        soft[i] = coded[i] ? 1.0f : -1.0f;
        if ((rand() % 100) < 3) soft[i] = -soft[i];
    }
    sq_fec_decode(soft, 2 * N, N, SQ_FEC_1_2, dec);
    check(memcmp(info, dec, N) == 0, "corrects ~3 % soft-bit errors");

    printf("\n%s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
