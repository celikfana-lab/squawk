#ifndef SQ_LINK_H
#define SQ_LINK_H

#include "squawk.h"
#include "crypto.h"   /* SQ_KEY_LEN */

/*
 * Wire frame:
 *   magic(2) = 'S','Q'
 *   type(1)
 *   seq(4, big endian)
 *   len(2, big endian)         = plaintext length
 *   ciphertext(len + 16)       = AES-128-GCM over plaintext, tag appended
 *   crc16(2, big endian)       = CRC-16 over magic..ciphertext
 *
 * AEAD nonce = session_id(4 BE) || seq(8 BE)
 * AEAD AAD   = the 9-byte header
 */
#define SQ_LINK_MAGIC0  0x53  /* 'S' */
#define SQ_LINK_MAGIC1  0x51  /* 'Q' */
#define SQ_LINK_TAG     16
#define SQ_LINK_HDR     9
#define SQ_LINK_OVERHEAD (SQ_LINK_HDR + SQ_LINK_TAG + 2)
#define SQ_LINK_MAX     (SQ_LINK_OVERHEAD + SQ_MAX_BLOCK)

typedef enum {
    SQ_FRAME_DATA    = 1,
    SQ_FRAME_BEACON  = 2,
    SQ_FRAME_HELLO   = 3,
    SQ_FRAME_ACCEPT  = 4,
    SQ_FRAME_CONFIRM = 5,
    SQ_FRAME_PROBE   = 6
} sq_frame_type;

typedef struct sq_link sq_link;
typedef void (*sq_frame_cb)(void *ctx, uint8_t type, const uint8_t *pt, size_t len);

/* session_id must match on both ends; seq starts at 1 */
sq_link *sq_link_create(const uint8_t key[SQ_KEY_LEN], uint32_t session_id);
void     sq_link_destroy(sq_link *l);

/* Encode one plaintext block into a complete wire frame.
 * Returns wire length, or <0 on error (out too small / len too large). */
int sq_link_encode(sq_link *l, uint8_t type, const uint8_t *pt, size_t len,
                   uint8_t *out, size_t cap);

/* Decode exactly one complete wire frame.
 * Returns SQ_OK on success (type/pt/ptlen filled), SQ_DROP on bad frame. */
sq_result sq_link_decode(sq_link *l, const uint8_t *frame, size_t flen,
                         uint8_t *type, uint8_t *pt, size_t ptcap, size_t *ptlen);

/* Streaming scanner over a byte stream from the PHY. Buffers partial frames
 * internally, skips garbage, invokes cb for each valid frame.
 * Rejects duplicate/old sequence numbers. */
sq_result sq_link_feed(sq_link *l, sq_frame_cb cb, void *ctx,
                       const uint8_t *bytes, size_t len);

void sq_link_stats(const sq_link *l, uint64_t *frames_ok, uint64_t *frames_bad,
                   uint64_t *seq_last);

#endif /* SQ_LINK_H */
