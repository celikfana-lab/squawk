#ifndef SQ_BEACON_H
#define SQ_BEACON_H

#include "squawk.h"

/*
 * Plaintext discovery + X25519 handshake for squawk.
 *
 * Control frames travel at 1200 baud Bell202 (survives a 64 kbps voice call):
 *
 *   "BK" | ver(1) | type(1) | peer_id(8) | pub(32) | nonce(8) | baud(2 BE)
 *        | name(12) | crc16(2)
 *
 *   BEACON  initiator announces peer id, ephemeral X25519 pubkey, nonce, max baud
 *   HELLO   responder answers with its own id/pubkey/nonce/baud
 *   CONFIRM initiator proves possession of the derived key (GCM tag over the
 *           whole BEACON||HELLO transcript)
 *
 * Session key     = HKDF-SHA256(salt=nonce_i||nonce_r, ikm=X25519(shared),
 *                               info="squawk-v1-session", 16 bytes)
 * Session id      = first 4 bytes of SHA-256(BEACON||HELLO)
 * Negotiated baud = min(initiator max baud, responder max baud)
 *
 * Both sides keep retransmitting their last control frame every ~1 s until the
 * session is established, so a lost frame only costs a second.
 */
#define SQ_BEACON_PEER_LEN 8
#define SQ_BEACON_NAME_LEN 12
#define SQ_BEACON_FRAME_LEN (2 + 1 + 1 + SQ_BEACON_PEER_LEN + SQ_PUB_LEN + 8 + 2 + SQ_BEACON_NAME_LEN + 2)
#define SQ_BEACON_BAUD     1200

typedef enum {
    SQ_BEACON_IDLE = 0,      /* initiator: beaconing; responder: listening */
    SQ_BEACON_WAIT_HELLO,    /* initiator: beacon sent, waiting for HELLO */
    SQ_BEACON_WAIT_CONFIRM,  /* responder: HELLO sent, waiting for CONFIRM */
    SQ_BEACON_ESTABLISHED,
    SQ_BEACON_FAILED         /* fatal error only (crypto) */
} sq_beacon_state;

typedef struct sq_beacon sq_beacon;

/* initiator == true  -> beacons and drives the handshake
 * initiator == false -> listens, answers a beacon
 * max_baud is our capability; the negotiated rate is min(ours, peer's). */
sq_beacon *sq_beacon_create(bool initiator,
                            const uint8_t peer_id[SQ_BEACON_PEER_LEN],
                            const char *name, int max_baud);
void sq_beacon_destroy(sq_beacon *b);

/* Pull the next control frame to transmit (call every main-loop iteration).
 * Returns frame length > 0, or 0 if nothing is due right now. */
int sq_beacon_poll(sq_beacon *b, uint8_t *out, size_t cap);

/* Feed control bytes received from the control PHY (arbitrary chunking).
 * Internally buffers/scans; ignores garbage. */
sq_result sq_beacon_feed(sq_beacon *b, const uint8_t *bytes, size_t len);

sq_beacon_state sq_beacon_get_state(const sq_beacon *b);
bool sq_beacon_established(const sq_beacon *b);

/* valid only once established */
const uint8_t *sq_beacon_key(const sq_beacon *b);        /* 16 bytes */
uint32_t       sq_beacon_session_id(const sq_beacon *b);
int            sq_beacon_baud(const sq_beacon *b);        /* negotiated data baud */
const uint8_t *sq_beacon_peer_id(const sq_beacon *b);     /* peer's 8 bytes */

#endif /* SQ_BEACON_H */
