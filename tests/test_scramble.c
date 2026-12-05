#include "scramble.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int cond, const char *name)
{
    printf("%s: %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) fails++;
}

static void bits_of(const uint8_t *b, size_t n, uint8_t *out)
{
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 8; k++)
            out[i * 8 + k] = (uint8_t)((b[i] >> k) & 1u);
}

int main(void)
{
    uint8_t data[1200], scr[1200], dec[1200];
    uint8_t b1[1200 * 8], b2[1200 * 8];

    srand(1234);
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)rand();

    sq_scrambler tx, rx;
    sq_scrambler_init(&tx);
    sq_scrambler_init(&rx);
    memcpy(scr, data, sizeof data);
    sq_scrambler_scramble(&tx, scr, sizeof scr);
    memcpy(dec, scr, sizeof dec);
    sq_scrambler_descramble(&rx, dec, sizeof dec);

    bits_of(data, sizeof data, b1);
    bits_of(dec, sizeof data, b2);
    int exact = 1;
    for (size_t i = 0; i < sizeof data * 8; i++)
        if (b1[i] != b2[i]) { exact = 0; break; }
    check(exact, "exact round-trip when both sides share the initial state");

    int rest_ok = 1;
    for (size_t i = 64; i < sizeof data * 8; i++)
        if (b1[i] != b2[i]) { rest_ok = 0; break; }
    check(rest_ok, "all bits after the first 7 recover exactly");

    /* whitening: 500 zero bytes should not contain long constant runs */
    uint8_t zeros[500];
    memset(zeros, 0, sizeof zeros);
    sq_scrambler t2;
    sq_scrambler_init(&t2);
    sq_scrambler_scramble(&t2, zeros, sizeof zeros);
    uint8_t zb[500 * 8];
    bits_of(zeros, 500, zb);
    int run = 1, maxrun = 1;
    for (size_t i = 1; i < sizeof zeros * 8; i++) {
        run = (zb[i] == zb[i - 1]) ? run + 1 : 1;
        if (run > maxrun) maxrun = run;
    }
    check(maxrun <= 20, "all-zero input does not produce long runs (max <= 20 bits)");

    /* self-sync: corrupt a few bytes, then recover */
    sq_scrambler t3, r3;
    sq_scrambler_init(&t3);
    sq_scrambler_init(&r3);
    uint8_t x[600];
    for (size_t i = 0; i < sizeof x; i++) x[i] = (uint8_t)(i * 37);
    memcpy(scr, x, sizeof x);
    sq_scrambler_scramble(&t3, scr, sizeof x);
    for (int i = 20; i < 23; i++) scr[i] ^= 0xFF;
    memcpy(dec, scr, sizeof x);
    sq_scrambler_descramble(&r3, dec, sizeof x);
    bits_of(x, 200, b1);
    bits_of(dec, 200, b2);
    int ok = 1;
    for (size_t i = 192; i < 200 * 8; i++)
        if (b1[i] != b2[i]) { ok = 0; break; }
    check(ok, "re-synchronises after corrupted bytes");

    /* persistence across separate calls (frames) */
    sq_scrambler t4, r4;
    sq_scrambler_init(&t4);
    sq_scrambler_init(&r4);
    int chunks_ok = 1;
    for (int c = 0; c < 50; c++) {
        uint8_t buf[32], orig[32];
        for (int i = 0; i < 32; i++) orig[i] = buf[i] = (uint8_t)rand();
        sq_scrambler_scramble(&t4, buf, sizeof buf);
        sq_scrambler_descramble(&r4, buf, sizeof buf);
        /* after the very first chunk, everything must match */
        if (c > 0 && memcmp(buf, orig, sizeof buf) != 0) { chunks_ok = 0; break; }
    }
    check(chunks_ok, "state persists correctly across frame-sized calls");

    printf("\n%s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
