#ifndef SQ_PHY_H
#define SQ_PHY_H

#include "squawk.h"

/*
 * PHY: byte <-> FSK audio at SQ_SR.
 *
 * TX turns 8-N-1 framed bytes into PCM via a PCM sink.
 * RX consumes PCM and emits decoded bytes via a byte sink.
 * The same object may be used for both directions.
 */
typedef struct sq_phy sq_phy;

/* baud=0 -> 2400; mark/space=0 -> derived (mark = baud/2+600,
 * space = mark + baud*5/6, matching minimodem's numeric mode). */
sq_phy *sq_phy_create(int baud, float mark_hz, float space_hz, float amplitude);
void    sq_phy_destroy(sq_phy *p);

/* --- TX ------------------------------------------------------------------ */
sq_result sq_phy_tx_set_sink(sq_phy *p, sq_pcm_sink sink, void *ctx);
sq_result sq_phy_tx_bytes(sq_phy *p, const uint8_t *data, size_t len);
sq_result sq_phy_tx_flush(sq_phy *p);        /* trailing silence + flush */
/* Emit any buffered partial chunk immediately, WITHOUT adding silence.
 * Call after the last byte of a frame so the peer sees the whole frame. */
sq_result sq_phy_tx_drain(sq_phy *p);

/* --- RX ------------------------------------------------------------------ */
sq_result sq_phy_rx_set_sink(sq_phy *p, sq_byte_sink sink, void *ctx);
sq_result sq_phy_rx_push(sq_phy *p, const float *samples, size_t n);
void      sq_phy_rx_reset(sq_phy *p);

#endif /* SQ_PHY_H */
