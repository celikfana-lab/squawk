/*
 * squawk reliable block stream: TX cache with ACK-driven retransmission and an
 * RX reorder buffer with bounded playout.
 *
 * Blocks are ppb * packet_size bytes of Opus packets (one block = one frame's
 * payload). Indices are 32-bit internally and monotonically increasing; the
 * public face of an index is its 16-bit (mod 65536) value: push() returns it,
 * poll_tx() returns it so the caller can put it in the wire frame, and the
 * peer feeds it back through rx_block(). For v1 a session is assumed to run
 * for fewer than 65536 blocks (the live engine's ~2 s turns make this ample);
 * no explicit wrap-around remapping is done.
 *
 * TX: a fixed cache of SQ_STREAM_CACHE blocks. poll_tx() drains blocks that an
 * ACK marked missing before it hands out new ones, so retransmissions do not
 * wait behind the send queue. Retry budget is decremented when an ACK marks a
 * sent block missing; once it is exhausted the block is dropped and counted
 * in `given_up`. A never-sent block is never retransmitted (ACK processing
 * skips unsent blocks); it is simply sent for the first time in due course.
 *
 * RX: a ring of exactly SQ_STREAM_WINDOW slots keyed by idx % WINDOW. Because
 * the accepted window [next_expected, next_expected + WINDOW) is exactly one
 * ring long, every accepted index maps to a unique slot; older resident
 * indices are necessarily stale and are overwritten. poll_rx() plays blocks
 * in order; if the block at next_expected is absent and at least
 * SQ_STREAM_PLAYOUT later blocks are buffered, it declares a gap and skips
 * the missing index so the caller can conceal it with Opus PLC.
 */
#include "stream.h"

#include <stdlib.h>
#include <string.h>

struct sq_tx_slot {
    bool     valid;
    bool     sent;          /* at least one (re)transmission polled */
    bool     need_retx;     /* an ACK reported it missing; poll_tx owes a retx */
    int      retries_left;  /* retransmissions still allowed */
    uint32_t idx;           /* absolute block index */
    uint8_t *data;
};

struct sq_rx_slot {
    bool     valid;
    uint32_t idx;
    uint8_t *data;
};

struct sq_stream {
    int      packet_size;
    int      ppb;
    size_t   block_bytes;

    /* TX state */
    struct sq_tx_slot tx[SQ_STREAM_CACHE];
    uint8_t  *tx_buf;       /* SQ_STREAM_CACHE * block_bytes */
    int       tx_count;     /* cached (unacknowledged) blocks */
    int       tx_spare;     /* next slot to probe for a free entry */
    uint32_t  tx_next_push; /* absolute index of the next pushed block */
    uint32_t  tx_base;      /* highest cumulative ACK base applied */

    /* RX state */
    struct sq_rx_slot rx[SQ_STREAM_WINDOW];
    uint8_t  *rx_buf;       /* SQ_STREAM_WINDOW * block_bytes */
    uint32_t  rx_next;      /* next index poll_rx will play or skip */
    int       playout;      /* later blocks buffered before a gap is declared */

    /* stats */
    uint32_t  st_sent;
    uint32_t  st_retransmitted;
    uint32_t  st_given_up;
    uint32_t  st_rx_gaps;
};

static void tx_release(sq_stream *s, int slot)
{
    s->tx[slot].valid = false;
    s->tx[slot].sent = false;
    s->tx[slot].need_retx = false;
    s->tx[slot].retries_left = 0;
    s->tx[slot].idx = 0;
    s->tx_count--;
}

sq_stream *sq_stream_create(int packet_size, int ppb)
{
    /* default playout set after calloc below */
    if (packet_size <= 0 || ppb <= 0)
        return NULL;
    if ((size_t)ppb > SIZE_MAX / (size_t)packet_size)
        return NULL;

    size_t block_bytes = (size_t)packet_size * (size_t)ppb;
    if (block_bytes > SQ_MAX_BLOCK)
        return NULL;

    sq_stream *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;

    s->packet_size = packet_size;
    s->playout = SQ_STREAM_PLAYOUT;
    s->ppb = ppb;
    s->block_bytes = block_bytes;
    s->tx_buf = calloc(SQ_STREAM_CACHE, block_bytes);
    s->rx_buf = calloc(SQ_STREAM_WINDOW, block_bytes);
    if (!s->tx_buf || !s->rx_buf) {
        free(s->tx_buf);
        free(s->rx_buf);
        free(s);
        return NULL;
    }

    for (int i = 0; i < SQ_STREAM_CACHE; i++)
        s->tx[i].data = s->tx_buf + (size_t)i * block_bytes;
    for (int i = 0; i < SQ_STREAM_WINDOW; i++)
        s->rx[i].data = s->rx_buf + (size_t)i * block_bytes;
    return s;
}

void sq_stream_destroy(sq_stream *s)
{
    if (!s)
        return;
    free(s->tx_buf);
    free(s->rx_buf);
    free(s);
}

/* ---- TX ----------------------------------------------------------------- */

int sq_stream_push(sq_stream *s, const uint8_t *packets, int count)
{
    if (!s || !packets || count != s->ppb)
        return -1;
    if (s->tx_count >= SQ_STREAM_CACHE)
        return -1;

    int slot = -1;
    for (int i = 0; i < SQ_STREAM_CACHE; i++) {
        int cand = (s->tx_spare + i) % SQ_STREAM_CACHE;
        if (!s->tx[cand].valid) {
            slot = cand;
            break;
        }
    }
    if (slot < 0)
        return -1;

    struct sq_tx_slot *t = &s->tx[slot];
    t->valid = true;
    t->sent = false;
    t->need_retx = false;
    t->retries_left = SQ_STREAM_MAX_RETRY;
    t->idx = s->tx_next_push++;
    memcpy(t->data, packets, s->block_bytes);
    s->tx_count++;
    s->tx_spare = (slot + 1) % SQ_STREAM_CACHE;
    return (int)(t->idx & 0xFFFFu);
}

int sq_stream_poll_tx(sq_stream *s, uint8_t *out, size_t cap,
                      int *count, bool *retransmit)
{
    if (!s || !out || !count)
        return -1;
    if (cap < s->block_bytes)
        return -1;

    int best = -1;

    /* Retransmissions first: lowest index that an ACK reported missing. */
    for (int i = 0; i < SQ_STREAM_CACHE; i++) {
        struct sq_tx_slot *t = &s->tx[i];
        if (!t->valid || !t->need_retx)
            continue;
        if (best < 0 || t->idx < s->tx[best].idx)
            best = i;
    }
    if (best >= 0) {
        struct sq_tx_slot *t = &s->tx[best];
        memcpy(out, t->data, s->block_bytes);
        t->need_retx = false;
        s->st_retransmitted++;
        *count = s->ppb;
        if (retransmit)
            *retransmit = true;
        return (int)(t->idx & 0xFFFFu);
    }

    /* Otherwise the oldest block that has never been sent. */
    for (int i = 0; i < SQ_STREAM_CACHE; i++) {
        struct sq_tx_slot *t = &s->tx[i];
        if (!t->valid || t->sent)
            continue;
        if (best < 0 || t->idx < s->tx[best].idx)
            best = i;
    }
    if (best >= 0) {
        struct sq_tx_slot *t = &s->tx[best];
        memcpy(out, t->data, s->block_bytes);
        t->sent = true;
        s->st_sent++;
        *count = s->ppb;
        if (retransmit)
            *retransmit = false;
        return (int)(t->idx & 0xFFFFu);
    }

    *count = 0;
    if (retransmit)
        *retransmit = false;
    return -1;
}

void sq_stream_on_ack(sq_stream *s, uint32_t base, uint32_t bitmap)
{
    if (!s)
        return;

    /* ACK bases are cumulative and monotonic from a single peer; a stale
     * (older) base must not resurrect blocks with an old bitmap. */
    if (base < s->tx_base)
        return;
    s->tx_base = base;

    /* Nothing beyond what we have pushed can be meaningfully acknowledged. */
    uint32_t eff = base > s->tx_next_push ? s->tx_next_push : base;

    for (int i = 0; i < SQ_STREAM_CACHE; i++) {
        struct sq_tx_slot *t = &s->tx[i];
        if (!t->valid)
            continue;

        if (t->idx < eff) {
            /* Cumulative ACK covers everything below base. */
            tx_release(s, i);
            continue;
        }
        if (t->idx - eff >= SQ_STREAM_WINDOW)
            continue; /* not covered by this bitmap */
        if (!t->sent)
            continue; /* never transmit something the peer never got */

        uint32_t bit = t->idx - eff;
        if (bitmap & (1u << bit)) {
            /* Received out of order; no need to keep it for a retransmit. */
            tx_release(s, i);
        } else if (t->need_retx) {
            /* Already queued: do not burn another retry on a duplicate ACK. */
        } else if (t->retries_left > 0) {
            t->retries_left--;
            t->need_retx = true;
        } else {
            tx_release(s, i);
            s->st_given_up++;
        }
    }
}

/* ---- RX ----------------------------------------------------------------- */

bool sq_stream_rx_block(sq_stream *s, uint32_t idx, const uint8_t *packets,
                        int count)
{
    if (!s || !packets || count != s->ppb)
        return false;

    uint32_t ne = s->rx_next;
    if (idx < ne)
        return false;                     /* stale / already played or skipped */
    if (idx - ne >= SQ_STREAM_WINDOW)
        return false;                     /* beyond the reorder window */

    struct sq_rx_slot *r = &s->rx[idx % SQ_STREAM_WINDOW];
    if (r->valid && r->idx == idx)
        return false;                     /* duplicate within the window */

    /* A resident slot with a different index is older than the window base
     * (any newer collision is out of window and was rejected above). */
    r->valid = true;
    r->idx = idx;
    memcpy(r->data, packets, s->block_bytes);
    return true;
}

int sq_stream_poll_rx(sq_stream *s, uint8_t *out, size_t cap, int *count)
{
    if (!s || !out || !count)
        return -1;
    if (cap < s->block_bytes)
        return -1;

    uint32_t ne = s->rx_next;
    struct sq_rx_slot *r = &s->rx[ne % SQ_STREAM_WINDOW];
    if (r->valid && r->idx == ne) {
        memcpy(out, r->data, s->block_bytes);
        r->valid = false;
        s->rx_next = ne + 1;
        *count = s->ppb;
        return 1;
    }

    int buffered_later = 0;
    for (int i = 0; i < SQ_STREAM_WINDOW; i++) {
        if (s->rx[i].valid && s->rx[i].idx > ne)
            buffered_later++;
    }
    if (buffered_later >= s->playout) {
        /* The missing block is old enough that waiting longer only adds
         * latency; skip it and let the caller conceal ppb packets. */
        s->rx_next = ne + 1;
        s->st_rx_gaps++;
        *count = s->ppb;
        return 2;
    }

    *count = 0;
    return 0;
}

void sq_stream_ack_state(const sq_stream *s, uint32_t *base, uint32_t *bitmap)
{
    uint32_t b = 0, m = 0;
    if (s) {
        b = s->rx_next;
        for (int i = 0; i < SQ_STREAM_WINDOW; i++) {
            const struct sq_rx_slot *r = &s->rx[i];
            if (!r->valid || r->idx < b)
                continue;
            uint32_t off = r->idx - b;
            if (off < SQ_STREAM_WINDOW)
                m |= 1u << off;
        }
    }
    if (base)
        *base = b;
    if (bitmap)
        *bitmap = m;
}

void sq_stream_set_playout(sq_stream *s, int blocks)
{
    if (s && blocks > 0) s->playout = blocks;
}

void sq_stream_stats(const sq_stream *s, uint32_t *sent, uint32_t *retransmitted,
                     uint32_t *given_up, uint32_t *rx_gaps, int *tx_pending)
{
    uint32_t sent_v = 0, retx_v = 0, up_v = 0, gaps_v = 0;
    int pending_v = 0;
    if (s) {
        sent_v = s->st_sent;
        retx_v = s->st_retransmitted;
        up_v = s->st_given_up;
        gaps_v = s->st_rx_gaps;
        pending_v = s->tx_count;
    }
    if (sent)
        *sent = sent_v;
    if (retransmitted)
        *retransmitted = retx_v;
    if (given_up)
        *given_up = up_v;
    if (rx_gaps)
        *rx_gaps = gaps_v;
    if (tx_pending)
        *tx_pending = pending_v;
}
