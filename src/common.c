#include "squawk.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void sq_config_defaults(sq_config *c)
{
    memset(c, 0, sizeof *c);
    c->baud = 2400;
    c->mark_hz = 0.0f;
    c->space_hz = 0.0f;
    c->amplitude = 0.9f;
    c->opus_bitrate = 6000;
    c->outer_kbps = 0;
    c->block_ms = 500;
    c->key_hex = NULL;
    c->verbose = false;
}

void sq_logf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[squawk] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

uint16_t sq_crc16(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint16_t crc = 0xFFFF; /* CRC-16/CCITT-FALSE */
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)p[i] << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

size_t sq_hex_decode(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = 0;
    if (!hex)
        return 0;
    while (hex[0] && hex[1] && n < cap) {
        int hi = hexval(hex[0]), lo = hexval(hex[1]);
        if (hi < 0 || lo < 0)
            break;
        out[n++] = (uint8_t)((hi << 4) | lo);
        hex += 2;
    }
    return n;
}
