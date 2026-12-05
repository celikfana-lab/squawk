/*
 * make_call_demo.c — scripted two-endpoint "voice call" using squawk's real
 * modem stack (PHY, discovery beacon, encrypted link).
 *
 * Timeline (call time):
 *   0.0 s   A joins, starts beaconing
 *  10.0 s   B joins, hears the beacon, handshake
 *  ~12 s    data phase; A sends a random 16 KiB file (512 B chunks, SHA-256
 *           verified by B), then
 *  ~55 s    A says goodbye: BYE metadata frame, raw Morse "GOODBYE", SK frames
 *           B listens, logs the metadata, hears SK, answers SK, both close.
 *
 * Both endpoints' uplink audio is written as WAV, and both sides keep a
 * timestamped log (plus one interleaved log). No PulseAudio is needed: the
 * "call" is an in-memory audio channel driven in real time.
 *
 * Build (from squawk/):
 *   cc -O2 -Wall -Iinclude -Ivendor/minimodem -I/tmp/dsh-deps/prefix/usr/include \
 *      -D_GNU_SOURCE tests/make_call_demo.c src/phy/phy.c src/phy/tones.c \
 *      src/beacon/beacon.c src/link/link.c src/crypto/crypto.c src/common.c \
 *      -L/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -Wl,-rpath,/tmp/dsh-deps/prefix/usr/lib/x86_64-linux-gnu \
 *      -lfftw3f -lcrypto -lm -o /tmp/make_call_demo
 */
#include "squawk.h"
#include "phy.h"
#include "tones.h"
#include "beacon.h"
#include "link.h"
#include "crypto.h"
#include "scramble.h"
#include "raw.h"

#include <stdarg.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SR 48000
#define TICK 960
#define TICK_MS 20
#define CTRL_BAUD 1200
#define DATA_BAUD 9600
#define CHUNK 512
#define FILE_SZ (16 * 1024)
#define NCHUNKS (FILE_SZ / CHUNK)
#define JOIN_MS 10000
#define HARD_CAP_MS 95000
#define LEADER_MS 100

enum { T_CHUNK = 1, T_END = 2, T_OK = 3, T_READY = 4, T_BYE = 5, T_SK = 6,
       T_CLIENT = 13,
       T_CAPS = 8, T_CAPS_ACK = 9, T_TRY = 10, T_PROBE = 11, T_PROBE_ACK = 12 };

#define N_RATES 3

typedef struct { int baud; float mark; float space; const char *name; } rate_t;
static const rate_t RATES[N_RATES] = {
    { 9600,  5400, 13400, "9600" },
    { 4800,  3000,  7000, "4800" },
    { 2400,  1800,  3800, "2400" },
};

typedef struct { float *v; size_t cap, head, tail; } fq;

typedef struct side side_t;
struct side {
    const char *name;
    bool active;
    int64_t join_ms;
    float t_s;
    FILE *log;

    sq_phy *ctrl, *data_tx, *data_rx;
    bool ctrl_link;            /* feed ctrl bytes into the link scanner */
    sq_beacon *beacon;
    sq_link *link;
    bool established, data_mode, peer_ready;
    int ready_log;
    int64_t last_ready_ms;
    int64_t last_link_ms;

    /* stage 2: capability menu + line probing */
    bool caps_sent, caps_acked, caps_done;
    uint8_t rates;               /* bit0=2400 bit1=4800 bit2=9600 */
    bool probing, probe_ok;
    int probe_idx, probes_sent, probes_acked;
    int64_t probe_start_ms, probe_last_rx_ms, caps_last_ms;
    int data_rate;

    fq tq;
    sq_scrambler tx_ctrl, rx_ctrl, tx_data, rx_data;
    sq_raw *raw;
    float *upl;
    size_t upl_n, upl_cap;

    bool is_sender;
    uint8_t *file;            /* sender: source; receiver: destination buffer */
    size_t file_len, file_off;
    uint32_t chunks_sent, chunks_recv, peer_chunks;
    uint8_t sha[32];
    bool end_sent, ok_sent, got_end, got_ok;
    bool check_ok;

    bool teardown, morse_queued, sk_sent, peer_bye, peer_sk, done;
    int64_t td_start, morse_done_ms, sk_ms, done_ms;
    char peer_meta[240];

    side_t *peer;
};

static FILE *g_both;
static struct timespec g_t0;
static int64_t g_t0_ns;
static int64_t g_call_ms;
static int g_raw;   /* 1 = raw-bit data path + FEC 3/4 */
static const char *g_mode;   /* "voip" or "volte" starts with DTMF dialing */
static float g_cutoff;         /* 0 = ideal channel; >0 = low-pass the call */
#define CHAN_TAPS 63

typedef struct { float h[CHAN_TAPS]; float hist[CHAN_TAPS]; int pos; } chan_t;

static void chan_init(chan_t *c, float cutoff)
{
    int m = CHAN_TAPS / 2;
    double sum = 0;
    for (int i = 0; i < CHAN_TAPS; i++) {
        double n = i - m;
        double sinc = (n == 0) ? 1.0 : sin(M_PI * cutoff / 24000.0 * n) / (M_PI * cutoff / 24000.0 * n);
        double w = 0.54 - 0.46 * cos(2 * M_PI * i / (CHAN_TAPS - 1));
        c->h[i] = (float)(sinc * w);
        sum += c->h[i];
    }
    for (int i = 0; i < CHAN_TAPS; i++) c->h[i] = (float)(c->h[i] / sum);
    memset(c->hist, 0, sizeof c->hist);
    c->pos = 0;
}

static float chan_filter(chan_t *c, float x)
{
    c->hist[c->pos] = x;
    float y = 0;
    int p = c->pos;
    for (int i = 0; i < CHAN_TAPS; i++) {
        y += c->h[i] * c->hist[p];
        p = (p + CHAN_TAPS - 1) % CHAN_TAPS;
    }
    c->pos = (c->pos + 1) % CHAN_TAPS;
    return y;
}

static chan_t g_chan_ab, g_chan_ba;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t ns = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    return (ns - g_t0_ns) / 1000000;
}

static void slog(side_t *s, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(s->log, "[%8.3f] %s: %s\n", s->t_s, s->name, buf);
    fflush(s->log);
    if (g_both) {
        fprintf(g_both, "[%8.3f] %s: %s\n", s->t_s, s->name, buf);
        fflush(g_both);
    }
}

/* ------------------------------------------------------------- fq helpers */
static int fq_init(fq *q, size_t cap)
{
    q->v = calloc(cap, sizeof *q->v);
    q->cap = cap; q->head = q->tail = 0;
    return q->v ? 0 : -1;
}
static size_t fq_avail(const fq *q) { return (q->head + q->cap - q->tail) % q->cap; }
static void fq_push(fq *q, const float *s, size_t n)
{
    for (size_t i = 0; i < n && fq_avail(q) < q->cap - 1; i++) {
        q->v[q->head] = s[i];
        q->head = (q->head + 1) % q->cap;
    }
}
static size_t fq_pop(fq *q, float *s, size_t n)
{
    size_t i = 0;
    while (i < n && fq_avail(q)) {
        s[i++] = q->v[q->tail];
        q->tail = (q->tail + 1) % q->cap;
    }
    return i;
}

static void upl_append(side_t *s, const float *x, size_t n)
{
    if (s->upl_n + n > s->upl_cap) {
        size_t cap = s->upl_cap ? s->upl_cap * 2 : SR * 8;
        while (cap < s->upl_n + n) cap *= 2;
        s->upl = realloc(s->upl, cap * sizeof *s->upl);
        s->upl_cap = cap;
    }
    memcpy(s->upl + s->upl_n, x, n * sizeof *x);
    s->upl_n += n;
}

static void wav_write(const char *path, const float *x, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    uint32_t datasz = (uint32_t)(n * 2);
    uint32_t riff = 36 + datasz;
    uint16_t one = 1, bits = 16, fmt = 1;
    uint32_t sr = SR, br = SR * 2, fmtsz = 16;
    uint16_t ba = 2;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); fwrite(&fmtsz, 4, 1, f);
    fwrite(&fmt, 2, 1, f); fwrite(&one, 2, 1, f);
    fwrite(&sr, 4, 1, f); fwrite(&br, 4, 1, f);
    fwrite(&ba, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&datasz, 4, 1, f);
    for (size_t i = 0; i < n; i++) {
        float v = x[i];
        if (v > 1) v = 1; else if (v < -1) v = -1;
        int16_t s16 = (int16_t)(v * 32767);
        fwrite(&s16, 2, 1, f);
    }
    fclose(f);
}

/* --------------------------------------------------------- TX / RX plumbing */
static void pcm_to_tq(void *ctx, const float *x, size_t n)
{
    fq_push(&((side_t *)ctx)->tq, x, n);
}

static void data_frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len);

static void raw_rx_cb(void *ctx, const uint8_t *b, size_t n)
{
    side_t *s = ctx;
    if (s->link) sq_link_feed(s->link, data_frame_cb, s, b, n);
}

static void play_dial(side_t *s, const char *digits)
{
    for (const char *d = digits; *d; d++) {
        sq_tone_dtmf(pcm_to_tq, s, *d, 70);
        sq_tone_silence(pcm_to_tq, s, 60);
    }
    sq_tone_silence(pcm_to_tq, s, 350);
}

static void ctrl_byte_sink(void *ctx, const uint8_t *b, size_t n)
{
    side_t *s = ctx;
    uint8_t tmp[512];
    if (n > sizeof tmp) n = sizeof tmp;
    memcpy(tmp, b, n);
    sq_scrambler_descramble(&s->rx_ctrl, tmp, n);
    sq_beacon_feed(s->beacon, tmp, n);
    if (s->link && s->ctrl_link) sq_link_feed(s->link, data_frame_cb, s, tmp, n);
}

static void data_frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len);

static void data_byte_sink(void *ctx, const uint8_t *b, size_t n)
{
    side_t *s = ctx;
    uint8_t tmp[512];
    if (n > sizeof tmp) n = sizeof tmp;
    memcpy(tmp, b, n);
    sq_scrambler_descramble(&s->rx_data, tmp, n);
    sq_link_feed(s->link, data_frame_cb, s, tmp, n);
}

static void __attribute__((unused)) tx_leader(side_t *s, float hz)
{
    if (!s->data_mode) return;
    sq_tone_pure(pcm_to_tq, s, hz, LEADER_MS, 0.5f);
}

static void wire_tx(side_t *s, sq_phy *phy, sq_scrambler *scr,
                    const uint8_t *bytes, size_t n)
{
    (void)s;
    uint8_t buf[SQ_MAX_BLOCK + SQ_TRAINING_BYTES];
    if (n + SQ_TRAINING_BYTES > sizeof buf) return;
    sq_scrambler_training(buf);
    memcpy(buf + SQ_TRAINING_BYTES, bytes, n);
    sq_scrambler_scramble(scr, buf, n + SQ_TRAINING_BYTES);
    sq_phy_tx_bytes(phy, buf, n + SQ_TRAINING_BYTES);
    sq_phy_tx_drain(phy);
}

static void send_ctrl(side_t *s, const uint8_t *f, size_t n)
{
    sq_tone_pure(pcm_to_tq, s, CTRL_BAUD / 2.0f + 600, LEADER_MS, 0.5f);
    wire_tx(s, s->ctrl, &s->tx_ctrl, f, n);
}

static void send_link_on(side_t *s, sq_phy *phy, bool idle_leader,
                         uint8_t type, const uint8_t *payload, size_t len)
{
    uint8_t pl[SQ_MAX_BLOCK];
    if (len + 1 > sizeof pl) return;
    pl[0] = type;
    if (len) memcpy(pl + 1, payload, len);
    uint8_t wire[SQ_LINK_MAX];
    int wlen = sq_link_encode(s->link, SQ_FRAME_DATA, pl, len + 1, wire, sizeof wire);
    if (wlen < 0) return;
    if (phy != s->ctrl && s->raw) {
        sq_raw_tx_frame(s->raw, pcm_to_tq, s, wire, (size_t)wlen);
        return;
    }
    if (idle_leader && fq_avail(&s->tq) == 0) {
        float hz = (phy == s->ctrl) ? CTRL_BAUD / 2.0f + 600
                                    : RATES[s->data_rate].mark;
        sq_tone_pure(pcm_to_tq, s, hz, LEADER_MS, 0.5f);
    }
    if (phy == s->ctrl)
        wire_tx(s, phy, &s->tx_ctrl, wire, (size_t)wlen);
    else
        wire_tx(s, phy, &s->tx_data, wire, (size_t)wlen);
}

static void send_link(side_t *s, uint8_t type, const uint8_t *payload, size_t len)
{
    if (s->raw) { send_link_on(s, NULL, false, type, payload, len); return; }
    if (!s->data_tx) return;
    send_link_on(s, s->data_tx, true, type, payload, len);
}

/* --------------------------------------------------------------- Morse TX */
static const struct { char c; const char *code; } MORSE[] = {
    {'A',".-"},{'B',"-..."},{'C',"-.-."},{'D',"-.."},{'E',"."},{'F',"..-."},
    {'G',"--."},{'H',"...."},{'I',".."},{'J',".---"},{'K',"-.-"},{'L',".-.."},
    {'M',"--"},{'N',"-."},{'O',"---"},{'P',".--."},{'Q',"--.-"},{'R',".-."},
    {'S',"..."},{'T',"-"},{'U',"..-"},{'V',"...-"},{'W',".--"},{'X',"-..-"},
    {'Y',"-.--"},{'Z',"--.."},{0,NULL}
};

static int morse_append(side_t *s, const char *text, int unit_ms, float hz)
{
    const int sr = SR;
    float chunk[TICK];
    size_t cn = 0;
    long produced = 0;
    double phase = 0.0, two_pi = 6.283185307179586;

#define FLUSHQ() do { if (cn) { fq_push(&s->tq, chunk, cn); produced += (long)cn; cn = 0; } } while (0)
#define ADDQ(ms, tone) do { \
        int ns = (int)((ms) * sr / 1000); \
        for (int k = 0; k < ns; k++) { \
            chunk[cn++] = (tone) ? (float)(0.5 * sin(phase)) : 0.0f; \
            if (tone) { phase += two_pi * hz / sr; if (phase > two_pi) phase -= two_pi; } \
            if (cn == TICK) FLUSHQ(); \
        } \
    } while (0)
    ADDQ(300, 0);
    for (const char *p = text; *p; p++) {
        char c = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
        const char *code = NULL;
        for (int i = 0; MORSE[i].c; i++) if (MORSE[i].c == c) code = MORSE[i].code;
        if (!code) continue;
        for (const char *q = code; *q; q++) {
            ADDQ(*q == '.' ? unit_ms : 3 * unit_ms, 1);
            if (q[1]) ADDQ(unit_ms, 0);
        }
        ADDQ(3 * unit_ms, 0);
    }
    ADDQ(400, 0);
    FLUSHQ();
#undef ADDQ
#undef FLUSHQ
    return (int)(produced * 1000 / sr);
}

/* ----------------------------------------------------------- state changes */
static void make_data_phy(side_t *s, int idx)
{
    if (s->raw) { sq_raw_destroy(s->raw); s->raw = NULL; }
    if (g_raw) {
        /* raw mode: symbol-rate-scaled tones; 12 kbaud is clean on this
         * (PCM) demo channel.  g_raw==2 enables FEC 3/4. */
        s->raw = sq_raw_create(9600, 9600.0f, 19200.0f,
                               g_raw == 2 ? 1 : 0, 0.5f);
        s->data_rate = idx;
        slog(s, "RAW data path: 9600 baud raw bits%s", g_raw == 2 ? " + FEC 3/4" : "");
        return;
    }
    if (s->data_tx) { sq_phy_destroy(s->data_tx); s->data_tx = NULL; }
    if (s->data_rx) { sq_phy_destroy(s->data_rx); s->data_rx = NULL; }
    s->data_tx = sq_phy_create(RATES[idx].baud, RATES[idx].mark, RATES[idx].space, 0.9f);
    s->data_rx = sq_phy_create(RATES[idx].baud, RATES[idx].mark, RATES[idx].space, 0.9f);
    if (!s->data_tx || !s->data_rx) { slog(s, "ERROR: data phy at %s", RATES[idx].name); return; }
    sq_phy_tx_set_sink(s->data_tx, pcm_to_tq, s);
    sq_phy_rx_set_sink(s->data_rx, data_byte_sink, s);
    s->data_rate = idx;
}

static void start_probe(side_t *s)
{
    while (s->probe_idx < N_RATES &&
           !(s->rates & (1 << (N_RATES - 1 - s->probe_idx))))
        s->probe_idx++;
    if (s->probe_idx >= N_RATES) {
        slog(s, "ERROR: no common rate survived; giving up");
        s->done = true;
        return;
    }
    int idx = s->probe_idx;
    uint8_t b = (uint8_t)idx;
    send_link_on(s, s->ctrl, true, T_TRY, &b, 1);
    make_data_phy(s, idx);
    s->probing = true;
    s->probes_sent = s->probes_acked = 0;
    s->probe_start_ms = g_call_ms;
    s->probe_last_rx_ms = g_call_ms;
    slog(s, "probe: trying %s baud (tones %.0f/%.0f Hz)", RATES[idx].name,
         RATES[idx].mark, RATES[idx].space);
}

static void enter_data(side_t *s)
{
    if (s->data_mode) return;
    s->link = sq_link_create(sq_beacon_key(s->beacon), sq_beacon_session_id(s->beacon));
    s->data_mode = true;
    s->caps_done = s->caps_acked = false;
    s->probe_ok = false;
    s->probing = false;
    s->probe_idx = 0;
    s->peer_ready = false;
    s->rates = 0x07;                 /* offer 2400, 4800, 9600 */
    s->ctrl_link = true;
    s->caps_last_ms = -1000;
    {
        char id[96];
        snprintf(id, sizeof id, "squawk/1.2 mode=%s raw=%d",
                 g_mode ? g_mode : "pstn", g_raw);
        send_link_on(s, s->ctrl, true, T_CLIENT, (const uint8_t *)id, strlen(id));
        slog(s, "announced client identity: %s", id);
    }
    slog(s, "session %08x; capability exchange starting", sq_beacon_session_id(s->beacon));
    if (s->is_sender) {
        uint8_t pl[2] = { 0x07, 0x03 };
        send_link_on(s, s->ctrl, true, T_CAPS, pl, 2);
        s->caps_sent = true;
        s->caps_last_ms = g_call_ms;
        slog(s, "CAPS offered: rates=9600/4800/2400 features=scrambler+training");
    }
}

static void start_teardown(side_t *s, int reason)
{
    if (s->teardown) return;
    s->teardown = true;
    s->td_start = now_ms();
    s->morse_done_ms = 0;

    char meta[200];
    int n = snprintf(meta, sizeof meta,
        "BYE v1 reason=%d dur=%.1fs bytes=%zu chunks=%u baud=%d session=%08x sha256=",
        reason, s->t_s, s->file_len, s->is_sender ? s->chunks_sent : s->chunks_recv,
        DATA_BAUD, s->link ? sq_beacon_session_id(s->beacon) : 0);
    for (int i = 0; i < 32; i++)
        n += snprintf(meta + n, sizeof meta - (size_t)n, "%02x", s->sha[i]);

    /* 1) plaintext-readable metadata frame (encrypted on the wire) */
    send_link(s, T_BYE, (const uint8_t *)meta, strlen(meta));
    slog(s, "TEARDOWN start (reason=%d): sent BYE metadata", reason);
    slog(s, "  %s", meta);
}

static void start_teardown_passive(side_t *s)
{
    if (s->teardown) return;
    s->teardown = true;
    s->td_start = now_ms();
    s->morse_done_ms = now_ms();
    slog(s, "TEARDOWN heard from peer; listening for GOODBYE/SK");
}

/* ---------------------------------------------------------- receive frames */
static void data_frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len)
{
    side_t *s = ctx;
    if (type != SQ_FRAME_DATA || len < 1) return;
    uint8_t t = pt[0];
    const uint8_t *p = pt + 1;
    size_t n = len - 1;

    switch (t) {
    case T_CLIENT: {
        char id[96];
        size_t k = n < sizeof id - 1 ? n : sizeof id - 1;
        memcpy(id, p, k); id[k] = 0;
        slog(s, "peer client identified: %s", id);
        break;
    }
    case T_CAPS: {
        if (n < 2) break;
        uint8_t peer_rates = p[0], feats = p[1];
        s->rates = peer_rates & 0x07;
        if (!s->is_sender) {
            uint8_t pl[2] = { 0x07, 0x03 };
            send_link_on(s, s->ctrl, true, T_CAPS_ACK, pl, 2);
            s->caps_done = s->caps_acked = true;
            slog(s, "CAPS received (features=%02x); common rates=%s%s%s", feats,
                 (s->rates & 4) ? "9600 " : "", (s->rates & 2) ? "4800 " : "",
                 (s->rates & 1) ? "2400" : "");
        }
        break;
    }
    case T_CAPS_ACK:
        if (!s->is_sender) break;
        if (n >= 1) s->rates &= p[0];
        s->caps_acked = s->caps_done = true;
        s->ctrl_link = false;
        s->probe_idx = 0;
        slog(s, "CAPS-ACK; common rates=%s%s%s",
             (s->rates & 4) ? "9600 " : "", (s->rates & 2) ? "4800 " : "",
             (s->rates & 1) ? "2400" : "");
        break;
    case T_TRY: {
        if (n < 1 || p[0] >= N_RATES) break;
        int idx = p[0];
        make_data_phy(s, idx);
        s->probing = true;
        s->ctrl_link = false;
        s->probe_last_rx_ms = g_call_ms;
        s->probes_acked = 0;
        slog(s, "TRY %s received; data phy ready, listening for probes",
             RATES[idx].name);
        break;
    }
    case T_PROBE: {
        uint32_t seq = (n >= 4) ? (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                                   ((uint32_t)p[2] << 8) | p[3]) : 0;
        uint8_t ackseq[4] = { (uint8_t)(seq >> 24), (uint8_t)(seq >> 16),
                              (uint8_t)(seq >> 8), (uint8_t)seq };
        send_link(s, T_PROBE_ACK, ackseq, 4);
        s->probe_last_rx_ms = g_call_ms;
        bool first_probe = !s->probe_ok;
        s->probing = false;      /* a received probe proves this rate works */
        s->probe_ok = true;
        if (first_probe) slog(s, "PROBE %u received; ACK sent (rate usable)", seq);
        break;
    }
    case T_PROBE_ACK:
        if (s->is_sender) s->probes_acked++;
        break;
    case T_READY:
        if (!s->peer_ready) {
            s->peer_ready = true;
            s->probe_ok = true;
            slog(s, "peer is in DATA mode (READY received)");
        }
        break;
    case T_CHUNK: {
        if (n < 7) break;
        s->probing = false;
        s->probe_ok = true;
        s->probe_last_rx_ms = g_call_ms;
        uint32_t idx = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                       ((uint32_t)p[2] << 8) | p[3];
        uint16_t dlen = (uint16_t)((p[4] << 8) | p[5]);
        if (n < 6u + dlen) break;
        if (idx == s->chunks_recv && s->file &&
            (size_t)idx * CHUNK + dlen <= 65536) {
            memcpy(s->file + (size_t)idx * CHUNK, p + 6, dlen);
            s->chunks_recv++;
            if (idx % 4 == 0 || idx == NCHUNKS - 1)
                slog(s, "file chunk %u/%u received (%u B)", idx + 1, NCHUNKS, dlen);
        } else {
            slog(s, "WARN: unexpected chunk idx=%u (expected %u)", idx, s->chunks_recv);
        }
        break;
    }
    case T_END: {
        if (n < 40) break;
        uint32_t sz = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                      ((uint32_t)p[2] << 8) | p[3];
        uint32_t nc = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
                      ((uint32_t)p[6] << 8) | p[7];
        const uint8_t *sha = p + 8;
        s->peer_chunks = nc;
        uint8_t mine[32];
        sq_sha256(s->file, sz, mine);
        bool ok = (sz == FILE_SZ) && (nc == NCHUNKS) && (memcmp(mine, sha, 32) == 0);
        s->check_ok = ok;
        memcpy(s->sha, sha, 32);
        s->file_len = sz;
        s->got_end = true;
        if (ok) {
            slog(s, "file complete: %u bytes, SHA-256 OK", sz);
            slog(s, "  sha256=");
            for (int i = 0; i < 32; i++) fprintf(s->log, "%02x", sha[i]);
            fprintf(s->log, "\n");
            uint8_t st = 1;
            send_link(s, T_OK, &st, 1);
            s->ok_sent = true;
            slog(s, "sent FILE-OK; waiting for A's goodbye");
        } else {
            slog(s, "ERROR: file verification failed; requesting retransmit is not "
                    "implemented in this demo");
            uint8_t st = 0;
            send_link(s, T_OK, &st, 1);
            s->ok_sent = true;
        }
        break;
    }
    case T_OK:
        s->got_ok = (n >= 1 && p[0] == 1);
        slog(s, "A: FILE-OK from peer (verify=%s)", s->got_ok ? "good" : "bad");
        break;
    case T_BYE: {
        size_t k = n < sizeof s->peer_meta - 1 ? n : sizeof s->peer_meta - 1;
        memcpy(s->peer_meta, p, k);
        s->peer_meta[k] = 0;
        s->peer_bye = true;
        slog(s, "A says goodbye; metadata: %s", s->peer_meta);
        start_teardown_passive(s);
        break;
    }
    case T_SK:
        s->peer_sk = true;
        slog(s, "heard SK (end of contact); closing");
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- TX per tick */
static void data_tx_tick(side_t *s, int64_t t)
{
    if (s->teardown) {
        if (s->is_sender) {
            if (!s->morse_queued && t - s->td_start >= 500) {
                int ms = morse_append(s, "GOODBYE", 60, 700);
                s->morse_queued = true;
                s->morse_done_ms = t + ms;
                slog(s, "sent raw Morse GOODBYE (%d ms)", ms);
            } else if (s->morse_queued && !s->sk_sent && t >= s->morse_done_ms + 400) {
                for (int i = 0; i < 3; i++) send_link(s, T_SK, NULL, 0);
                s->sk_sent = true;
                s->sk_ms = t;
                slog(s, "sent SK (end of contact)");
            } else if (s->sk_sent && t - s->sk_ms > 1400) {
                s->done = true;
                slog(s, "closing");
            }
        } else {
            if (!s->sk_sent && (s->peer_sk || t - s->td_start > 8000)) {
                for (int i = 0; i < 2; i++) send_link(s, T_SK, NULL, 0);
                s->sk_sent = true;
                s->sk_ms = t;
                slog(s, "sent SK; closing");
            }
            if (s->sk_sent && t - s->sk_ms > 400) {
                s->done = true;
            }
        }
        return;
    }

    if (!s->caps_done) {
        if (s->is_sender && t - s->caps_last_ms >= 600) {
            uint8_t pl[2] = { 0x07, 0x03 };
            send_link_on(s, s->ctrl, true, T_CAPS, pl, 2);
            s->caps_last_ms = t;
        }
        return;
    }

    if (!s->probe_ok) {
        if (s->is_sender) {
            if (!s->probing) {
                start_probe(s);
            } else if (s->probes_acked >= 3) {
                s->probe_ok = true;
                s->probing = false;
                s->peer_ready = true;    /* probes prove the path is usable */
                slog(s, "probe %s: %d/5 ACKs -> SELECTED (starting transfer)",
                     RATES[s->data_rate].name, s->probes_acked);
            } else if (t - s->probe_start_ms > 2500) {
                slog(s, "probe %s: timeout (%d/5 ACKs) -> falling back",
                     RATES[s->data_rate].name, s->probes_acked);
                s->probing = false;
                if (s->data_tx) { sq_phy_destroy(s->data_tx); s->data_tx = NULL; }
                if (s->data_rx) { sq_phy_destroy(s->data_rx); s->data_rx = NULL; }
                s->probe_idx++;
                s->probes_sent = s->probes_acked = 0;
                if (s->probe_idx >= N_RATES) {
                    slog(s, "ERROR: no rate survived probing; aborting");
                    s->done = true;
                }
            } else if (s->probes_sent < 5 && fq_avail(&s->tq) < 2 * TICK) {
                uint8_t pl[12];
                uint32_t seq = (uint32_t)s->probes_sent;
                pl[0] = (uint8_t)(seq >> 24); pl[1] = (uint8_t)(seq >> 16);
                pl[2] = (uint8_t)(seq >> 8); pl[3] = (uint8_t)seq;
                for (int i = 4; i < 12; i++) pl[i] = 0xA5;
                send_link(s, T_PROBE, pl, 12);
                s->probes_sent++;
                slog(s, "sent PROBE %u on %s", seq, RATES[s->data_rate].name);
            }
        } else if (s->probing && t - s->probe_last_rx_ms > 900) {
            slog(s, "probe: no probe frames for 0.9 s -> back to control");
            s->probing = false;
            s->ctrl_link = true;
            if (s->data_tx) { sq_phy_destroy(s->data_tx); s->data_tx = NULL; }
                if (s->data_rx) { sq_phy_destroy(s->data_rx); s->data_rx = NULL; }
        }
        return;
    }

    if (!s->is_sender) return;   /* listener: nothing to send until END */

    if (!s->end_sent) {
        if (s->file_off < s->file_len) {
            if (fq_avail(&s->tq) < 2 * TICK) {
                uint8_t pl[6 + CHUNK];
                uint32_t idx = (uint32_t)(s->file_off / CHUNK);
                uint16_t dlen = (uint16_t)((s->file_len - s->file_off) < CHUNK
                                           ? (s->file_len - s->file_off) : CHUNK);
                pl[0] = idx >> 24; pl[1] = idx >> 16; pl[2] = idx >> 8; pl[3] = idx;
                pl[4] = dlen >> 8; pl[5] = dlen;
                memcpy(pl + 6, s->file + s->file_off, dlen);
                send_link(s, T_CHUNK, pl, 6u + dlen);
                s->file_off += dlen;
                s->chunks_sent++;
                slog(s, "file chunk %u/%u sent (%u B)", s->chunks_sent, NCHUNKS, dlen);
            }
        } else if (fq_avail(&s->tq) < 2 * TICK) {
            uint8_t pl[40];
            pl[0] = (FILE_SZ >> 24) & 0xFF; pl[1] = (FILE_SZ >> 16) & 0xFF;
            pl[2] = (FILE_SZ >> 8) & 0xFF; pl[3] = FILE_SZ & 0xFF;
            pl[4] = NCHUNKS >> 24; pl[5] = NCHUNKS >> 16; pl[6] = NCHUNKS >> 8; pl[7] = NCHUNKS;
            sq_sha256(s->file, s->file_len, s->sha);
            memcpy(pl + 8, s->sha, 32);
            send_link(s, T_END, pl, 40);
            s->end_sent = true;
            slog(s, "transfer complete; sent FILE-END (%zu bytes, %u chunks, sha256=%02x%02x%02x%02x...)",
                 s->file_len, s->chunks_sent, s->sha[0], s->sha[1], s->sha[2], s->sha[3]);
        }
    } else if (s->got_ok && !s->teardown) {
        start_teardown(s, 0);
    }
}

/* --------------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    const char *outdir = argc > 1 ? argv[1] : "demo";
    char path[512];
    int64_t cap_ms = argc > 2 ? atoll(argv[2]) : HARD_CAP_MS;
    g_cutoff = argc > 3 ? (float)atof(argv[3]) : 0.0f;
    g_raw = argc > 4 ? atoi(argv[4]) : 0;
    g_mode = argc > 5 && (strcmp(argv[5], "voip") == 0 || strcmp(argv[5], "volte") == 0) ? argv[5] : NULL;
    if (g_cutoff > 0) {
        chan_init(&g_chan_ab, g_cutoff);
        chan_init(&g_chan_ba, g_cutoff);
        printf("channel: low-pass at %.0f Hz (forces rate fallback)\n", g_cutoff);
    }
    if (g_raw) {
        printf("data path: raw-bit FSK + FEC 3/4 (no 8-N-1 framing)\n");
    }
    if (g_mode) {
        printf("mode: %s (DTMF dial preamble + client identity exchange)\n", g_mode);
    }

    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    g_t0_ns = (int64_t)g_t0.tv_sec * 1000000000 + g_t0.tv_nsec;
    snprintf(path, sizeof path, "%s/call_both.log", outdir);
    g_both = fopen(path, "w");

    /* random source file */
    uint8_t *data = malloc(FILE_SZ);
    if (!data) return 1;
    snprintf(path, sizeof path, "%s/random_16k.bin", outdir);
    FILE *rf = fopen("/dev/urandom", "rb");
    if (!rf || fread(data, 1, FILE_SZ, rf) != FILE_SZ) { perror("urandom"); return 1; }
    fclose(rf);
    FILE *wf = fopen(path, "wb");
    fwrite(data, 1, FILE_SZ, wf);
    fclose(wf);
    uint8_t sha_src[32];
    sq_sha256(data, FILE_SZ, sha_src);

    side_t A, B;
    memset(&A, 0, sizeof A);
    memset(&B, 0, sizeof B);
    A.name = "A"; A.peer = &B; A.is_sender = true;
    B.name = "B"; B.peer = &A;
    A.file = data; A.file_len = FILE_SZ;
    B.file = calloc(1, 65536);
    A.active = true; A.join_ms = 0;
    B.active = false; B.join_ms = JOIN_MS;

    snprintf(path, sizeof path, "%s/call_a.log", outdir);
    A.log = fopen(path, "w");
    snprintf(path, sizeof path, "%s/call_b.log", outdir);
    B.log = fopen(path, "w");
    if (!A.log || !B.log) return 1;

    fq_init(&A.tq, SR * 8);
    fq_init(&B.tq, SR * 8);

    /* A joins immediately: control phy + beacon (initiator) */
    uint8_t ida[8], idb[8];
    for (int i = 0; i < 8; i++) { ida[i] = (uint8_t)(0xA0 + i); idb[i] = (uint8_t)(0xB0 + i); }
    if (g_mode) {
        play_dial(&A, "5550199");
        slog(&A, "%s mode: dialing DTMF 5550199 (dial-up preamble)", g_mode);
    }
    sq_scrambler_init(&A.tx_ctrl); sq_scrambler_init(&A.rx_ctrl);
    sq_scrambler_init(&A.tx_data); sq_scrambler_init(&A.rx_data);
    sq_tone_ansam(pcm_to_tq, &A, 800);
    A.ctrl = sq_phy_create(CTRL_BAUD, 0, 0, 0.9f);
    sq_phy_tx_set_sink(A.ctrl, pcm_to_tq, &A);
    sq_phy_rx_set_sink(A.ctrl, ctrl_byte_sink, &A);
    A.beacon = sq_beacon_create(true, ida, "alpha", DATA_BAUD);
    slog(&A, "joined the call; played ANSam answer tone; beaconing (scrambled + training preamble)");
    printf("A beaconing; B joins at %.1fs...\n", JOIN_MS / 1000.0);

    float ca[TICK], cb[TICK];
    int64_t call_ms = 0;
    bool b_started = false;
    int64_t tick = 0;

    for (;;) {
        call_ms = tick * TICK_MS;    /* virtual call clock, one tick = 20 ms */
        g_call_ms = call_ms;
        A.t_s = call_ms / 1000.0;
        B.t_s = call_ms / 1000.0;

        /* B joins at 10 s */
        if (!b_started && call_ms >= JOIN_MS) {
            b_started = true;
            B.active = true;
            sq_scrambler_init(&B.tx_ctrl); sq_scrambler_init(&B.rx_ctrl);
            sq_scrambler_init(&B.tx_data); sq_scrambler_init(&B.rx_data);
            sq_tone_ansam(pcm_to_tq, &B, 800);
            B.ctrl = sq_phy_create(CTRL_BAUD, 0, 0, 0.9f);
            sq_phy_tx_set_sink(B.ctrl, pcm_to_tq, &B);
            sq_phy_rx_set_sink(B.ctrl, ctrl_byte_sink, &B);
            B.beacon = sq_beacon_create(false, idb, "bravo", DATA_BAUD);
            slog(&B, "joined the call; played ANSam answer tone; listening (scrambled + training preamble)");
            if (g_mode) slog(&B, "%s mode: answered after caller's DTMF dial", g_mode);
        }

        /* TX scheduling for each active side */
        side_t *sides[2] = { &A, &B };
        for (int i = 0; i < 2; i++) {
            side_t *s = sides[i];
            if (!s->active) continue;
            if (!s->data_mode) {
                uint8_t f[128];
                int n;
                while ((n = sq_beacon_poll(s->beacon, f, sizeof f)) > 0)
                    send_ctrl(s, f, (size_t)n);
                if (!s->established && sq_beacon_established(s->beacon)) {
                    s->established = true;
                    slog(s, "handshake ESTABLISHED peer=%02x%02x%02x%02x session=%08x",
                         sq_beacon_peer_id(s->beacon)[0], sq_beacon_peer_id(s->beacon)[1],
                         sq_beacon_peer_id(s->beacon)[2], sq_beacon_peer_id(s->beacon)[3],
                         sq_beacon_session_id(s->beacon));
                    enter_data(s);
                }
            } else {
                data_tx_tick(s, call_ms);
            }
        }

        /* flush one 20 ms chunk of each uplink */
        if (A.active) {
            size_t got = fq_pop(&A.tq, ca, TICK);
            if (got < TICK) memset(ca + got, 0, (TICK - got) * sizeof(float));
            upl_append(&A, ca, TICK);
        } else {
            memset(ca, 0, sizeof ca);
        }
        if (B.active) {
            size_t got = fq_pop(&B.tq, cb, TICK);
            if (got < TICK) memset(cb + got, 0, (TICK - got) * sizeof(float));
        } else {
            memset(cb, 0, sizeof cb);
        }
        upl_append(&B, cb, TICK);
        if (!b_started) memset(cb, 0, sizeof cb);

        /* channel: filter (optional) and deliver each side's chunk to both of
         * the peer's receivers (control and data); wrong-phy decodes are
         * rejected by the beacon/link CRCs. */
        float fa[TICK], fb[TICK];
        for (int i = 0; i < TICK; i++) {
            fa[i] = g_cutoff > 0 ? chan_filter(&g_chan_ba, cb[i]) : cb[i];
            fb[i] = g_cutoff > 0 ? chan_filter(&g_chan_ab, ca[i]) : ca[i];
        }
        if (A.active) {
            if (A.ctrl) sq_phy_rx_push(A.ctrl, fa, TICK);
            if (A.data_rx) sq_phy_rx_push(A.data_rx, fa, TICK);
            else if (A.raw) sq_raw_rx_push(A.raw, fa, TICK, raw_rx_cb, &A);
        }
        if (B.active) {
            if (B.ctrl) sq_phy_rx_push(B.ctrl, fb, TICK);
            if (B.data_rx) sq_phy_rx_push(B.data_rx, fb, TICK);
            else if (B.raw) sq_raw_rx_push(B.raw, fb, TICK, raw_rx_cb, &B);
        }

        tick++;
        if (call_ms >= cap_ms) { slog(&A, "hard cap reached; stopping"); break; }
        if (A.done && B.done) break;

        /* real-time pacing to the next virtual 20 ms tick */
        int64_t target_ns = g_t0_ns + tick * TICK_MS * 1000000LL;
        struct timespec ts;
        ts.tv_sec = target_ns / 1000000000LL;
        ts.tv_nsec = target_ns % 1000000000LL;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }

    printf("call finished after %.1fs\n", call_ms / 1000.0);
    slog(&A, "call closed");
    slog(&B, "call closed");

    snprintf(path, sizeof path, "%s/call_a.wav", outdir);
    wav_write(path, A.upl, A.upl_n);
    snprintf(path, sizeof path, "%s/call_b.wav", outdir);
    wav_write(path, B.upl, B.upl_n);
    snprintf(path, sizeof path, "%s/received_16k.bin", outdir);
    FILE *of = fopen(path, "wb");
    fwrite(B.file, 1, FILE_SZ, of);
    fclose(of);

    uint8_t sha_recv[32];
    sq_sha256(B.file, FILE_SZ, sha_recv);
    printf("transfer: %u/%u chunks, %u bytes, SHA-256 %s\n",
           B.chunks_recv, NCHUNKS, FILE_SZ,
           memcmp(sha_recv, sha_src, 32) == 0 ? "MATCH" : "MISMATCH");
    printf("A uplink %.1fs, B uplink %.1fs\n", A.upl_n / (double)SR, B.upl_n / (double)SR);
    if (g_both) fclose(g_both);
    return memcmp(sha_recv, sha_src, 32) == 0 ? 0 : 2;
}
