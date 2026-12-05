#ifndef SQ_STREAM_H
#define SQ_STREAM_H

#include "squawk.h"

/*
 * Reliable, reordering block stream for real-time audio over the half-duplex
 * squawk link.
 *
 * TX side: push encoded blocks; poll_tx hands back the next block to send
 * (new or retransmission); on_ack feeds the peer's cumulative ACK + bitmap.
 *
 * RX side: rx_block stores blocks; poll_rx hands them back in block order,
 * reporting a gap when a missing block is older than the reorder window so
 * the caller can conceal it with Opus PLC.
 */

#define SQ_STREAM_CACHE   16   /* TX blocks kept for retransmission */
#define SQ_STREAM_WINDOW  32   /* ACK bitmap width (bits) */
#define SQ_STREAM_MAX_RETRY 8  /* retransmissions before giving up */
#define SQ_STREAM_PLAYOUT 3    /* later blocks buffered before declaring a gap */

typedef struct sq_stream sq_stream;

/* packet_size = bytes per 20 ms Opus packet, ppb = packets per block */
sq_stream *sq_stream_create(int packet_size, int ppb);
void sq_stream_destroy(sq_stream *s);

/* ---- TX ----------------------------------------------------------------- */

/* Queue a newly encoded block. Returns its 16-bit index, or -1 on error/full. */
int sq_stream_push(sq_stream *s, const uint8_t *packets, int count);

/* Pick the next block to transmit. Returns the block index (>= 0) and fills
 * out/count/retransmit, or -1 when there is nothing to send.
 * cap must be >= ppb*packet_size. The caller puts the index in the frame. */
int sq_stream_poll_tx(sq_stream *s, uint8_t *out, size_t cap,
                      int *count, bool *retransmit);

/* Peer ACK: base = first index the peer is missing; bit i of bitmap means
 * block (base + i) was received. Acknowledged blocks are released. */
void sq_stream_on_ack(sq_stream *s, uint32_t base, uint32_t bitmap);

/* ---- RX ----------------------------------------------------------------- */

/* Feed a received block. Returns true if accepted (new and in window),
 * false for duplicates/stale/out-of-window blocks. */
bool sq_stream_rx_block(sq_stream *s, uint32_t idx, const uint8_t *packets, int count);

/* Pull the next in-order block:
 *   1 = filled out/count with a block
 *   2 = gap: caller must conceal ppb packets, then call again
 *   0 = nothing ready
 */
int sq_stream_poll_rx(sq_stream *s, uint8_t *out, size_t cap, int *count);

/* ACK fields to piggyback on the next outgoing frame. */
void sq_stream_ack_state(const sq_stream *s, uint32_t *base, uint32_t *bitmap);

/* stats */
/* How many later blocks may buffer before a missing block is skipped. */
void sq_stream_set_playout(sq_stream *s, int blocks);

void sq_stream_stats(const sq_stream *s, uint32_t *sent, uint32_t *retransmitted,
                     uint32_t *given_up, uint32_t *rx_gaps, int *tx_pending);

#endif /* SQ_STREAM_H */
