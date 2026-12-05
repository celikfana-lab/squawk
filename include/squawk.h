#ifndef SQUAWK_H
#define SQUAWK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- audio / framing constants ------------------------------------------ */
#define SQ_SR           48000
#define SQ_FRAME_MS     20
#define SQ_FRAME        (SQ_SR * SQ_FRAME_MS / 1000)   /* 960 samples */
#define SQ_MAX_PACKET   512
#define SQ_MAX_BLOCK    8192

typedef enum {
    SQ_OK    =  0,
    SQ_ERR   = -1,
    SQ_AGAIN =  1,
    SQ_DROP  =  2
} sq_result;

typedef struct {
    int   baud;           /* 0 -> 2400 */
    float mark_hz;        /* 0 -> derived from baud */
    float space_hz;       /* 0 -> derived from baud */
    float amplitude;      /* 0..1, 0 -> 0.9 */
    int   opus_bitrate;   /* inner opus bps, 0 -> 6000 */
    int   outer_kbps;     /* simulated outer codec kbps, 0 -> bypass */
    int   block_ms;       /* AEAD block duration ms, 0 -> 500 */
    const char *key_hex;  /* 32 hex chars = 128-bit PSK, NULL -> built-in test key */
    bool  verbose;
} sq_config;

/* PCM / byte sink callbacks used by PHY and tone generators */
typedef void (*sq_pcm_sink)(void *ctx, const float *samples, size_t n);
typedef void (*sq_byte_sink)(void *ctx, const uint8_t *bytes, size_t n);

void     sq_config_defaults(sq_config *c);
void     sq_logf(const char *fmt, ...);
uint16_t sq_crc16(const void *data, size_t len);
size_t   sq_hex_decode(const char *hex, uint8_t *out, size_t cap);

#endif /* SQUAWK_H */
