#include "raw.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static void check(int c, const char *n)
{
    printf("%s: %s\n", c ? "PASS" : "FAIL", n);
    if (!c) fails++;
}

typedef struct { float *x; size_t n, cap; } pcm_t;
static void pcm_sink(void *ctx, const float *x, size_t n)
{
    pcm_t *p = ctx;
    if (p->n + n > p->cap) {
        p->cap = (p->n + n) * 2;
        p->x = realloc(p->x, p->cap * sizeof(float));
    }
    memcpy(p->x + p->n, x, n * sizeof(float));
    p->n += n;
}

typedef struct { uint8_t buf[4096]; size_t len; int frames; } out_t;
static void out_cb(void *ctx, const uint8_t *d, size_t n)
{
    out_t *o = ctx;
    memcpy(o->buf, d, n);
    o->len = n;
    o->frames++;
}

static int one_frame(int baud, float mark, float space, int fec34,
                     const uint8_t *payload, size_t len, float noise)
{
    sq_raw *tx = sq_raw_create(baud, mark, space, fec34, 0.5f);
    sq_raw *rx = sq_raw_create(baud, mark, space, fec34, 0.5f);
    pcm_t p = { 0 };
    out_t o = { 0 };
    sq_raw_tx_frame(tx, pcm_sink, &p, payload, len);
    for (int i = 0; i < (int)p.n; i++) p.x[i] += noise * (float)((rand() / (double)RAND_MAX) * 2 - 1);
    sq_raw_rx_push(rx, p.x, p.n, out_cb, &o);
    int ok = (o.frames == 1 && o.len == len && memcmp(o.buf, payload, len) == 0);
    free(p.x);
    sq_raw_destroy(tx);
    sq_raw_destroy(rx);
    return ok;
}

int main(void)
{
    uint8_t payload[400];
    srand(3);
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)rand();

    check(one_frame(4800, 4800, 9600, 0, payload, 400, 0.0f), "4800 raw, no FEC, clean");
    check(one_frame(6000, 6000, 12000, 0, payload, 400, 0.0f), "6000 raw, no FEC, clean");
    check(one_frame(6857, 6857, 13714, 1, payload, 400, 0.0f), "6857 raw, FEC 3/4, clean");
    check(one_frame(6857, 6857, 13714, 0, payload, 512, 0.0f), "6857 raw, 512 B");

    /* modest noise: FEC should still pass where raw may not */
    check(one_frame(6857, 6857, 13714, 1, payload, 400, 0.05f), "6857 raw, FEC 3/4, noise");
    check(one_frame(6857, 6857, 13714, 1, payload, 400, 0.15f), "6857 raw, FEC 3/4, heavy noise");

    printf("\n%s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
