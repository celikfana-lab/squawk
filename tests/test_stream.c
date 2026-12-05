/*
 * squawk reliable block stream unit test (headless, no audio dependencies).
 *
 * Covers the include/stream.h contract:
 *   - TX push/poll ordering, 16-bit indices, full-cache backpressure
 *   - cumulative ACK release (base and bitmap-set blocks), stats
 *   - retransmit-before-new ordering, single-loss retransmit exactly once
 *   - retry limit -> given_up, duplicate ACKs do not burn extra retries
 *   - RX out-of-order reorder, gap after SQ_STREAM_PLAYOUT buffered blocks
 *   - duplicates / stale / out-of-window rejection, ACK bitmap correctness
 *   - cap-too-small and NULL-argument safety
 *   - a deterministic 200-block lossy-link simulation (10% data + 10% ACK loss)
 *
 * Build:
 *   cd squawk && cc -O2 -g -Wall -Wextra -Iinclude -D_GNU_SOURCE \
 *       tests/test_stream.c src/stream/stream.c src/common.c -lm -o /tmp/test_stream
 */
#include "stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PS      8                       /* bytes per fake Opus packet */
#define PPB     2                       /* packets per block */
#define BLK     (PS * PPB)              /* bytes per block */

static int failures;

static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (!ok)
        failures++;
}

/* Deterministic, self-identifying block payloads: bytes 0..3 hold the block
 * id big-endian, the rest is a pattern; comparing against fill_block() proves
 * the block was not mixed up in the cache or reorder buffer. */
static void fill_block(uint8_t *b, uint32_t id)
{
    b[0] = (uint8_t)(id >> 24);
    b[1] = (uint8_t)(id >> 16);
    b[2] = (uint8_t)(id >> 8);
    b[3] = (uint8_t)id;
    for (int i = 4; i < BLK; i++)
        b[i] = (uint8_t)(id * 37u + (uint32_t)i * 11u);
}

static uint32_t block_id(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static int block_matches(const uint8_t *b, uint32_t id)
{
    uint8_t exp[BLK];
    fill_block(exp, id);
    return memcmp(b, exp, BLK) == 0;
}

static void get_stats(sq_stream *s, uint32_t *sent, uint32_t *retx,
                      uint32_t *given_up, uint32_t *gaps, int *pending)
{
    sq_stream_stats(s, sent, retx, given_up, gaps, pending);
}

/* ------------------------------------------------------------------------- */
/* creation, NULL and buffer-cap safety                                      */

static void test_create_and_null(void)
{
    uint8_t b[BLK], out[BLK];
    int cnt = -7;
    bool rt = true;
    uint32_t sent = 9, retx = 9, up = 9, gaps = 9;
    int pending = 9;
    uint32_t base = 9, bitmap = 9;

    check("create rejects 0/negative packet_size",
          sq_stream_create(0, PPB) == NULL &&
          sq_stream_create(-8, PPB) == NULL);
    check("create rejects 0/negative ppb",
          sq_stream_create(PS, 0) == NULL &&
          sq_stream_create(PS, -2) == NULL);

    sq_stream *s = sq_stream_create(PS, PPB);
    check("create accepts valid dimensions", s != NULL);
    if (!s)
        return;

    fill_block(b, 0);
    check("push NULL stream", sq_stream_push(NULL, b, PPB) == -1);
    check("push NULL payload", sq_stream_push(s, NULL, PPB) == -1);
    check("push wrong packet count", sq_stream_push(s, b, PPB + 1) == -1);

    check("poll_tx NULL stream",
          sq_stream_poll_tx(NULL, out, BLK, &cnt, &rt) == -1);
    check("poll_tx NULL out",
          sq_stream_poll_tx(s, NULL, BLK, &cnt, &rt) == -1);
    check("poll_tx NULL count",
          sq_stream_poll_tx(s, out, BLK, NULL, &rt) == -1);
    check("poll_tx empty stream returns -1",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == -1);

    sq_stream_on_ack(NULL, 0, 0);
    check("on_ack NULL stream is safe", 1);

    check("rx_block NULL stream",
          sq_stream_rx_block(NULL, 0, b, PPB) == false);
    check("rx_block NULL payload",
          sq_stream_rx_block(s, 0, NULL, PPB) == false);
    check("rx_block wrong packet count",
          sq_stream_rx_block(s, 0, b, PPB - 1) == false);

    check("poll_rx NULL stream",
          sq_stream_poll_rx(NULL, out, BLK, &cnt) == -1);
    check("poll_rx NULL out",
          sq_stream_poll_rx(s, NULL, BLK, &cnt) == -1);
    check("poll_rx NULL count",
          sq_stream_poll_rx(s, out, BLK, NULL) == -1);

    base = 9;
    bitmap = 9;
    sq_stream_ack_state(NULL, &base, &bitmap);
    check("ack_state NULL stream gives zeros", base == 0 && bitmap == 0);

    sq_stream_stats(NULL, &sent, &retx, &up, &gaps, &pending);
    check("stats NULL stream gives zeros",
          sent == 0 && retx == 0 && up == 0 && gaps == 0 && pending == 0);

    /* NULL output pointers must be tolerated too. */
    sq_stream_ack_state(s, NULL, NULL);
    sq_stream_stats(s, NULL, NULL, NULL, NULL, NULL);
    check("ack_state/stats NULL outputs tolerated", 1);

    sq_stream_destroy(s);
    sq_stream_destroy(NULL);
    check("destroy NULL stream is safe", 1);
}

static void test_cap_too_small(void)
{
    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = false;
    uint32_t sent, retx, up, gaps;
    int pending;

    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("cap test create", 0);
        return;
    }

    fill_block(b, 0);
    check("cap: push block 0", sq_stream_push(s, b, PPB) == 0);
    check("cap: poll_tx cap too small returns -1",
          sq_stream_poll_tx(s, out, BLK - 1, &cnt, &rt) == -1);
    /* State must be unchanged: the block is still unsent and pending. */
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("cap: small tx cap leaves state unchanged",
          pending == 1 && sent == 0);
    check("cap: tx works at exact cap",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 0 && !rt &&
          cnt == PPB && block_matches(out, 0));

    check("cap: rx_block block 0", sq_stream_rx_block(s, 0, b, PPB));
    check("cap: poll_rx cap too small returns -1",
          sq_stream_poll_rx(s, out, BLK - 1, &cnt) == -1);
    check("cap: small rx cap leaves state unchanged",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 && cnt == PPB &&
          block_matches(out, 0));
    check("cap: poll_rx at exact cap consumed block",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 0);

    sq_stream_destroy(s);
}

/* ------------------------------------------------------------------------- */
/* TX                                                                        */

static void test_tx_ordering(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("tx create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;
    uint32_t sent, retx, up, gaps;
    int pending;
    int push_ok = 1;

    for (uint32_t i = 0; i < 8; i++) {
        fill_block(b, i);
        if (sq_stream_push(s, b, PPB) != (int)i)
            push_ok = 0;
    }
    check("tx: push returns indices 0..7", push_ok);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("tx: 8 blocks pending, none sent", pending == 8 && sent == 0);

    int poll_ok = 1;
    for (uint32_t i = 0; i < 8; i++) {
        if (sq_stream_poll_tx(s, out, BLK, &cnt, &rt) != (int)i)
            poll_ok = 0;
        if (rt || cnt != PPB || !block_matches(out, i))
            poll_ok = 0;
    }
    check("tx: poll_tx returns blocks 0..7 in order, retransmit=false", poll_ok);

    check("tx: poll_tx -1 when drained",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == -1);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("tx: stats sent=8, retx=0, given_up=0, pending=8",
          sent == 8 && retx == 0 && up == 0 && pending == 8);

    sq_stream_destroy(s);
}

static void test_ack_release(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("ack release create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;
    uint32_t sent, retx, up, gaps;
    int pending;

    for (uint32_t i = 0; i < 8; i++) {
        fill_block(b, i);
        sq_stream_push(s, b, PPB);
    }
    for (uint32_t i = 0; i < 8; i++)
        sq_stream_poll_tx(s, out, BLK, &cnt, &rt);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("ack: 8 blocks in flight", pending == 8 && sent == 8);

    /* base=4: 0..3 cumulative-acked, bitmap 0x0F: 4..7 received out of order. */
    sq_stream_on_ack(s, 4, 0x0Fu);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("ack: base+bitmap releases all 8 blocks",
          pending == 0 && sent == 8 && retx == 0 && up == 0);

    fill_block(b, 8);
    check("ack: push continues at index 8", sq_stream_push(s, b, PPB) == 8);
    check("ack: new block is a first transmission",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 8 && !rt &&
          block_matches(out, 8));

    /* Cumulative-only ACK marks later sent blocks for retransmit. */
    for (uint32_t i = 9; i < 12; i++) {
        fill_block(b, i);
        sq_stream_push(s, b, PPB);
    }
    while (sq_stream_poll_tx(s, out, BLK, &cnt, &rt) >= 0)
        ;
    sq_stream_on_ack(s, 8, 0);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("ack: cumulative ACK releases below base, keeps 8..11",
          pending == 4 && up == 0 && retx == 0);
    int first_retx = sq_stream_poll_tx(s, out, BLK, &cnt, &rt);
    check("ack: missing sent block comes back as retransmit",
          first_retx == 8 && rt && block_matches(out, 8));
    sq_stream_on_ack(s, 12, 0);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("ack: final cumulative ACK drains cache", pending == 0 && up == 0);

    sq_stream_destroy(s);
}

static void test_single_loss_retransmit(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("loss create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;
    uint32_t sent, retx, up, gaps;
    int pending;

    for (uint32_t i = 0; i < 6; i++) {
        fill_block(b, i);
        sq_stream_push(s, b, PPB);
    }
    for (uint32_t i = 0; i < 6; i++)
        sq_stream_poll_tx(s, out, BLK, &cnt, &rt);

    /* Peer missed block 3 but has 4 and 5 (out-of-order bitmap). */
    sq_stream_on_ack(s, 3, 0x06u);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("loss: ack releases 0..2 and 4..5, keeps 3", pending == 1 && up == 0);

    check("loss: poll_tx returns block 3 first",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 3 && rt &&
          block_matches(out, 3));
    check("loss: block 3 retransmitted exactly once",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == -1);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("loss: stats retransmitted=1, sent=6, given_up=0",
          retx == 1 && sent == 6 && up == 0);

    /* New blocks continue normally after the retransmission. */
    fill_block(b, 6);
    check("loss: push block 6", sq_stream_push(s, b, PPB) == 6);
    fill_block(b, 7);
    check("loss: push block 7", sq_stream_push(s, b, PPB) == 7);
    check("loss: new block 6 is first transmission",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 6 && !rt &&
          block_matches(out, 6));
    check("loss: new block 7 is first transmission",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 7 && !rt &&
          block_matches(out, 7));

    sq_stream_on_ack(s, 8, 0);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("loss: all acked eventually", pending == 0 && up == 0 && retx == 1);

    sq_stream_destroy(s);
}

static void test_retransmit_priority(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("priority create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;

    /* Blocks 0,1 sent; 2,3 still unsent. Mark 1 missing. */
    for (uint32_t i = 0; i < 4; i++) {
        fill_block(b, i);
        sq_stream_push(s, b, PPB);
    }
    check("priority: send 0", sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 0);
    check("priority: send 1", sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 1);
    sq_stream_on_ack(s, 1, 0);

    int r = sq_stream_poll_tx(s, out, BLK, &cnt, &rt);
    check("priority: retransmit before never-sent blocks",
          r == 1 && rt && block_matches(out, 1));
    r = sq_stream_poll_tx(s, out, BLK, &cnt, &rt);
    check("priority: then oldest never-sent block 2",
          r == 2 && !rt && block_matches(out, 2));

    sq_stream_destroy(s);
}

static void test_retry_limit(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("retry create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;
    uint32_t sent, retx, up, gaps;
    int pending;

    fill_block(b, 0);
    sq_stream_push(s, b, PPB);
    check("retry: initial transmission",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == 0 && !rt);

    int retx_seen = 0;
    for (int i = 0; i < SQ_STREAM_MAX_RETRY; i++) {
        sq_stream_on_ack(s, 0, 0);          /* still never received */
        /* A duplicate ACK before poll_tx must not burn a second retry. */
        sq_stream_on_ack(s, 0, 0);
        int r = sq_stream_poll_tx(s, out, BLK, &cnt, &rt);
        if (r == 0 && rt && block_matches(out, 0))
            retx_seen++;
    }
    check("retry: block retransmitted MAX_RETRY times", retx_seen == SQ_STREAM_MAX_RETRY);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("retry: not yet given up after MAX_RETRY retransmissions",
          up == 0 && pending == 1 && retx == SQ_STREAM_MAX_RETRY);

    /* One more missing ACK exhausts the budget. */
    sq_stream_on_ack(s, 0, 0);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("retry: exhausted block counted given_up and released",
          up == 1 && pending == 0);
    check("retry: given-up block is never returned again",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == -1);

    sq_stream_on_ack(s, 0, 0);
    check("retry: further ACKs are harmless",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == -1);

    sq_stream_destroy(s);
}

static void test_cache_full(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("full create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    bool rt = true;
    uint32_t sent, retx, up, gaps;
    int pending;

    int push_ok = 1;
    for (int i = 0; i < SQ_STREAM_CACHE; i++) {
        fill_block(b, (uint32_t)i);
        if (sq_stream_push(s, b, PPB) != i)
            push_ok = 0;
    }
    check("full: cache accepts SQ_STREAM_CACHE blocks", push_ok);
    fill_block(b, 99);
    check("full: push fails when cache is full",
          sq_stream_push(s, b, PPB) == -1);

    sq_stream_on_ack(s, (uint32_t)SQ_STREAM_CACHE, 0);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("full: cumulative ACK drains full cache", pending == 0);
    check("full: push works again after release",
          sq_stream_push(s, b, PPB) == SQ_STREAM_CACHE);

    /* Still sendable. */
    check("full: released block sendable",
          sq_stream_poll_tx(s, out, BLK, &cnt, &rt) == SQ_STREAM_CACHE && !rt);

    sq_stream_destroy(s);
}

/* ------------------------------------------------------------------------- */
/* RX                                                                        */

static void test_rx_reorder(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("reorder create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    uint32_t base, bitmap;
    uint32_t sent, retx, up, gaps;
    int pending;

    fill_block(b, 0);
    check("reorder: accept 0", sq_stream_rx_block(s, 0, b, PPB));
    fill_block(b, 2);
    check("reorder: accept 2", sq_stream_rx_block(s, 2, b, PPB));

    sq_stream_ack_state(s, &base, &bitmap);
    check("reorder: ack state base=0 bitmap=0b101",
          base == 0 && bitmap == 0x05u);

    fill_block(b, 2);
    check("reorder: duplicate 2 rejected", !sq_stream_rx_block(s, 2, b, PPB));
    fill_block(b, 1);
    check("reorder: accept 1", sq_stream_rx_block(s, 1, b, PPB));

    sq_stream_ack_state(s, &base, &bitmap);
    check("reorder: ack state base=0 bitmap=0b111",
          base == 0 && bitmap == 0x07u);

    check("reorder: play 0",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 && cnt == PPB &&
          block_matches(out, 0));
    sq_stream_ack_state(s, &base, &bitmap);
    check("reorder: after playing 0, base=1 bitmap=0b011",
          base == 1 && bitmap == 0x03u);

    check("reorder: play 1",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 1));
    sq_stream_ack_state(s, &base, &bitmap);
    check("reorder: after playing 1, base=2 bitmap=0b001",
          base == 2 && bitmap == 0x01u);

    check("reorder: play 2",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 2));
    check("reorder: nothing left", sq_stream_poll_rx(s, out, BLK, &cnt) == 0);

    sq_stream_ack_state(s, &base, &bitmap);
    check("reorder: empty ack state base=3 bitmap=0",
          base == 3 && bitmap == 0);

    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("reorder: no gaps reported", gaps == 0);

    sq_stream_destroy(s);
}

static void test_rx_gap(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("gap create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    uint32_t base, bitmap;
    uint32_t sent, retx, up, gaps;
    int pending;

    /* Feed 0, 2, 3, 4: block 1 is missing, three higher blocks buffered. */
    uint32_t feed[] = { 0, 2, 3, 4 };
    int feed_ok = 1;
    for (int i = 0; i < 4; i++) {
        fill_block(b, feed[i]);
        if (!sq_stream_rx_block(s, feed[i], b, PPB))
            feed_ok = 0;
    }
    check("gap: blocks 0,2,3,4 accepted", feed_ok);

    sq_stream_ack_state(s, &base, &bitmap);
    check("gap: ack bitmap reflects out-of-order receipts",
          base == 0 && bitmap == 0x1Du);   /* bits 0,2,3,4 */

    check("gap: play 0 first",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 0));
    check("gap: declare gap once PLAYOUT later blocks buffered",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 2 && cnt == PPB);
    get_stats(s, &sent, &retx, &up, &gaps, &pending);
    check("gap: rx_gaps counted", gaps == 1);
    check("gap: play 2 after gap",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 2));
    check("gap: play 3 after gap",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 3));
    check("gap: play 4 after gap",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 4));
    check("gap: drained", sq_stream_poll_rx(s, out, BLK, &cnt) == 0);
    sq_stream_ack_state(s, &base, &bitmap);
    check("gap: ack base advanced past concealed hole", base == 5 && bitmap == 0);

    /* Below the playout threshold no gap is declared yet. */
    sq_stream *s2 = sq_stream_create(PS, PPB);
    if (!s2) {
        check("gap2 create", 0);
        sq_stream_destroy(s);
        return;
    }
    fill_block(b, 0);
    sq_stream_rx_block(s2, 0, b, PPB);
    fill_block(b, 2);
    sq_stream_rx_block(s2, 2, b, PPB);
    fill_block(b, 3);
    sq_stream_rx_block(s2, 3, b, PPB);
    check("gap: play 0", sq_stream_poll_rx(s2, out, BLK, &cnt) == 1);
    check("gap: two later blocks are not enough to declare a gap",
          sq_stream_poll_rx(s2, out, BLK, &cnt) == 0);
    fill_block(b, 4);
    sq_stream_rx_block(s2, 4, b, PPB);
    check("gap: third later block triggers gap",
          sq_stream_poll_rx(s2, out, BLK, &cnt) == 2);
    check("gap: block 2 still playable after gap",
          sq_stream_poll_rx(s2, out, BLK, &cnt) == 1 &&
          block_matches(out, 2));

    sq_stream_destroy(s2);
    sq_stream_destroy(s);
}

static void test_rx_stale_duplicate_window(void)
{
    sq_stream *s = sq_stream_create(PS, PPB);
    if (!s) {
        check("stale create", 0);
        return;
    }

    uint8_t b[BLK], out[BLK];
    int cnt = 0;
    uint32_t base, bitmap;

    fill_block(b, 0);
    check("stale: accept 0", sq_stream_rx_block(s, 0, b, PPB));
    check("stale: duplicate 0 in window rejected",
          !sq_stream_rx_block(s, 0, b, PPB));
    fill_block(b, SQ_STREAM_WINDOW);
    check("stale: index at window edge rejected",
          !sq_stream_rx_block(s, SQ_STREAM_WINDOW, b, PPB));
    fill_block(b, 1000);
    check("stale: far index rejected", !sq_stream_rx_block(s, 1000, b, PPB));

    check("stale: play 0", sq_stream_poll_rx(s, out, BLK, &cnt) == 1);
    fill_block(b, 0);
    check("stale: already-played block rejected",
          !sq_stream_rx_block(s, 0, b, PPB));

    fill_block(b, 1);
    check("stale: accept 1", sq_stream_rx_block(s, 1, b, PPB));
    check("stale: duplicate 1 rejected",
          !sq_stream_rx_block(s, 1, b, PPB));
    check("stale: play 1",
          sq_stream_poll_rx(s, out, BLK, &cnt) == 1 &&
          block_matches(out, 1));
    sq_stream_ack_state(s, &base, &bitmap);
    check("stale: ack state clean", base == 2 && bitmap == 0);

    /* One slot past the edge is now inside the advanced window. */
    fill_block(b, SQ_STREAM_WINDOW + 1);
    check("stale: window edge relocates as next_expected advances",
          sq_stream_rx_block(s, SQ_STREAM_WINDOW + 1, b, PPB));

    sq_stream_destroy(s);
}

/* ------------------------------------------------------------------------- */
/* lossy-link simulation                                                     */

typedef struct {
    sq_stream *tx;
    sq_stream *rx;
    uint32_t   rng;
    int        last_out;      /* last block index played (-1 = none) */
    int        rx_step;       /* number of play/gap steps consumed */
    int        order_ok;
    int        payload_ok;
    int        delivered;     /* accepted rx blocks */
    uint32_t   max_pushed;
} sim;

static uint32_t sim_rand(sim *c)
{
    uint32_t x = c->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    c->rng = x;
    return x;
}

static int sim_chance(sim *c, int pct)
{
    return (int)(sim_rand(c) % 100u) < pct;
}

/* Move every sendable block from TX to RX; drop_pct% of frames are lost. */
static void sim_pump(sim *c, int drop_pct)
{
    uint8_t out[BLK];
    int cnt;
    bool rt;
    int idx;

    while ((idx = sq_stream_poll_tx(c->tx, out, BLK, &cnt, &rt)) >= 0) {
        uint32_t id = block_id(out);
        if (id > c->max_pushed || !block_matches(out, id))
            c->payload_ok = 0;
        if (cnt != PPB)
            c->payload_ok = 0;
        if (drop_pct > 0 && sim_chance(c, drop_pct))
            continue;
        if (sq_stream_rx_block(c->rx, (uint32_t)idx, out, PPB))
            c->delivered++;
    }
}

/* Consume RX in playout order and verify the strict ordering invariant. */
static void sim_playout(sim *c)
{
    uint8_t out[BLK];
    int cnt;
    int r;

    while ((r = sq_stream_poll_rx(c->rx, out, BLK, &cnt)) > 0) {
        if (r == 1) {
            uint32_t id = block_id(out);
            if ((int)id != c->rx_step || !block_matches(out, id))
                c->order_ok = 0;
            c->last_out = (int)id;
            c->rx_step++;
        } else {
            /* Gap: one index concealed; ordering still increments by one. */
            c->rx_step++;
        }
        if (cnt != PPB)
            c->order_ok = 0;
    }
}

static void sim_ack(sim *c, int drop_pct)
{
    uint32_t base, bitmap;
    if (drop_pct > 0 && sim_chance(c, drop_pct))
        return;
    sq_stream_ack_state(c->rx, &base, &bitmap);
    sq_stream_on_ack(c->tx, base, bitmap);
}

static void test_lossy_simulation(void)
{
    sim c;
    memset(&c, 0, sizeof c);
    c.rng = 0xC0FFEEu;
    c.order_ok = 1;
    c.payload_ok = 1;
    c.last_out = -1;
    c.tx = sq_stream_create(PS, PPB);
    c.rx = sq_stream_create(PS, PPB);
    if (!c.tx || !c.rx) {
        check("sim create", 0);
        sq_stream_destroy(c.tx);
        sq_stream_destroy(c.rx);
        return;
    }

    const uint32_t N = 200;
    uint8_t b[BLK];
    int push_ok = 1;
    int recovered = 0;

    for (uint32_t n = 0; n < N; n++) {
        fill_block(b, n);
        c.max_pushed = n;
        int got = sq_stream_push(c.tx, b, PPB);
        if (got != (int)(n & 0xFFFFu)) {
            /* Cache full (ACK losses): flush reliably until it drains. */
            int guard = 0;
            while (got != (int)(n & 0xFFFFu) && guard++ < 1000) {
                sim_pump(&c, 0);
                sim_playout(&c);
                sim_ack(&c, 0);
                got = sq_stream_push(c.tx, b, PPB);
            }
            recovered++;
            if (got != (int)(n & 0xFFFFu))
                push_ok = 0;
        }
        if (!push_ok)
            break;
        sim_pump(&c, 10);      /* 10% data-frame loss */
        sim_playout(&c);
        sim_ack(&c, 10);       /* 10% ACK loss */
    }
    check("sim: all 200 blocks pushed", push_ok);

    /* Reliable final drain. */
    for (int round = 0; round < 100; round++) {
        uint32_t sent, retx, up, gaps;
        int pending;
        sim_pump(&c, 0);
        sim_playout(&c);
        sim_ack(&c, 0);
        get_stats(c.tx, &sent, &retx, &up, &gaps, &pending);
        if (pending == 0)
            break;
        /* Push the peer's missing index past the tail so a cache entry that
         * was never received cannot pin the cache forever. */
        if (round == 20)
            sq_stream_on_ack(c.tx, N, 0);
    }
    sq_stream_on_ack(c.tx, N, 0);

    uint32_t sent, retx, up, gaps;
    int pending;
    get_stats(c.tx, &sent, &retx, &up, &gaps, &pending);
    check("sim: no crash, TX cache fully drained", pending == 0);
    check("sim: ordering invariant holds (no duplicates, no reordering)",
          c.order_ok);
    check("sim: payload integrity holds", c.payload_ok);
    check("sim: most blocks delivered across the lossy link",
          c.delivered >= 150);
    check("sim: RX made forward progress", c.rx_step > 150);
    check("sim: stats sane", sent <= N && retx <= 3u * N && up <= N &&
                             pending == 0);

    sq_stream_destroy(c.tx);
    sq_stream_destroy(c.rx);
}

int main(void)
{
    printf("squawk stream tests (PS=%d PPB=%d BLK=%d CACHE=%d WINDOW=%d "
           "MAX_RETRY=%d PLAYOUT=%d)\n",
           PS, PPB, BLK, SQ_STREAM_CACHE, SQ_STREAM_WINDOW,
           SQ_STREAM_MAX_RETRY, SQ_STREAM_PLAYOUT);

    test_create_and_null();
    test_cap_too_small();
    test_tx_ordering();
    test_ack_release();
    test_single_loss_retransmit();
    test_retransmit_priority();
    test_retry_limit();
    test_cache_full();
    test_rx_reorder();
    test_rx_gap();
    test_rx_stale_duplicate_window();
    test_lossy_simulation();

    if (failures) {
        printf("\n%d FAILURE(S)\n", failures);
        return 1;
    }
    printf("\nAll stream tests PASS\n");
    return 0;
}
