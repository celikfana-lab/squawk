/*
 * squawk run — live voice-over-audio-modem engine.
 *
 * Two-stream duplex with explicit token passing (half duplex):
 *   - control phase: plaintext BEACON/HELLO/CONFIRM at 1200 baud
 *   - data phase:    AES-GCM frames at the negotiated baud
 *
 * A turn is up to SQ_MAX_BLOCKS_PER_TURN AEAD blocks of 20 ms Opus packets.
 * The MORE flag in the block payload header tells the peer whether the wire
 * is about to go quiet (turn ends) or another block follows immediately.
 *
 * For headless tests the mic can come from a WAV file and the decoded output
 * can be recorded to a WAV file instead of the real devices.
 */
#include "squawk.h"
#include "phy.h"
#include "live.h"
#include "beacon.h"
#include "link.h"
#include "crypto.h"
#include "codec.h"
#include "audio.h"
#include "stream.h"
#include "tones.h"

#include <getopt.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sndfile.h>

#define SQ_MAX_BLOCKS_PER_TURN 4
#define SQ_MORE_FLAG 0x01
#define SQ_READY_FLAG 0x02   /* data-phase rendezvous: do not take the turn */
#define SQ_PAYLOAD_HDR 11          /* idx(2) count(2) flags(1) ack_base(2) ack_bitmap(4) */
#define SQ_IDX_KEEPALIVE 0xFFFFu
#define SQ_VAD_RMS 0.006f         /* below this a block is silence: don't transmit it */
#define SQ_TELEM_LEN 56
#define SQ_TELEM_VER 1
#define SQ_TELEM_MAGIC0 'B'
#define SQ_TELEM_MAGIC1 'Y'
#define SQ_MORSE_UNIT_MS 60
#define SQ_MORSE_HZ 700.0f

/* Morse table for the farewell (letters + digits). */
static const struct { char c; const char *code; } SQ_MORSE[] = {
    {'A',".-"},{'B',"-..."},{'C',"-.-."},{'D',"-.."},{'E',"."},{'F',"..-."},
    {'G',"--."},{'H',"...."},{'I',".."},{'J',".---"},{'K',"-.-"},{'L',".-.."},
    {'M',"--"},{'N',"-."},{'O',"---"},{'P',".--."},{'Q',"--.-"},{'R',".-."},
    {'S',"..."},{'T',"-"},{'U',"..-"},{'V',"...-"},{'W',".--"},{'X',"-..-"},
    {'Y',"-.--"},{'Z',"--.."},{'0',"-----"},{'1',".----"},{'2',"..---"},
    {'3',"...--"},{'4',"....-"},{'5',"....."},{'6',"-...."},{'7',"--..."},
    {'8',"---.."},{'9',"----."},{0,NULL}
};

typedef struct { float *v; size_t cap, head, tail; } fring;
typedef struct {
    SNDFILE *sf;
    int ch;
    bool loop;
    float tmp[4096 * 2];
} srcfile;

typedef struct {
    sq_config cfg;
    sq_live *live;
    sq_phy *ctrl_phy;
    sq_phy *data_phy;
    sq_beacon *beacon;
    sq_link *link;
    sq_stream *stream;
    sq_codec *codec;
    int pkt;
    int ppb;
    bool initiator;
    bool established;
    bool data_mode;
    bool pipe_peer_seen;
    int64_t pipe_peer_ms;
    bool token;
    bool peer_heard;
    int64_t established_ms, data_ready_ms, token_since_ms, ready_next_ms;
    int64_t last_rx_ms, last_tx_ms;
    fring mic, spk, txpcm;
    srcfile micfile;
    SNDFILE *spkfile;
    struct { uint16_t idx; int count; bool retrans; uint8_t data[SQ_MAX_BLOCK]; } txblk[SQ_MAX_BLOCKS_PER_TURN];
    uint64_t tx_blocks, rx_blocks, plc_frames;
    uint64_t call_frames, ctrl_rx_bytes, ctrl_tx_frames, loop_iters;
    uint64_t silence_dropped;
    int baud;
    int pipe_fd;
    char pipe_slave[64];
    uint8_t pipe_pend[4096];
    size_t pipe_pend_n;
    uint16_t pipe_tx_seq, pipe_rx_seq;
    bool pipe_waiting;
    int64_t pipe_last_ms, pipe_ack_ms;
    uint8_t pipe_last[220];
    size_t pipe_last_len;
    int64_t start_ms;
    const char *name;

    /* teardown / farewell */
    bool ending, end_done, bye_sent, morse_sent, sk_sent;
    bool peer_bye, peer_sk, peer_telem_valid;
    int end_reason, morse_dur_ms;
    int64_t end_start_ms, bye_ms, morse_ms, sk_ms;
    uint8_t peer_telem[SQ_TELEM_LEN];
    uint8_t telbuf[SQ_TELEM_LEN];
    size_t tell_len;
} run_state;

static volatile sig_atomic_t g_stop;    /* fatal error: leave immediately */
static volatile sig_atomic_t g_sigint;  /* Ctrl-C count: 1 = start teardown, 2 = force */
static const char *g_pipe_path;         /* --pipe PATH: PTY byte pipe for PPP */

static void on_sigint(int sig) { (void)sig; g_sigint++; }

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int fring_init(fring *r, size_t cap)
{
    r->v = calloc(cap, sizeof *r->v);
    if (!r->v) return -1;
    r->cap = cap; r->head = r->tail = 0;
    return 0;
}
static void fring_free(fring *r) { free(r->v); memset(r, 0, sizeof *r); }
static size_t fring_avail(const fring *r) { return (r->head + r->cap - r->tail) % r->cap; }
static size_t fring_push(fring *r, const float *s, size_t n)
{
    size_t done = 0;
    while (done < n && fring_avail(r) < r->cap - 1) {
        r->v[r->head] = s[done++];
        r->head = (r->head + 1) % r->cap;
    }
    return done;
}
static float fring_rms(const fring *r, size_t n)
{
    if (n > fring_avail(r)) n = fring_avail(r);
    if (n == 0) return 0.0f;
    double sum = 0.0;
    size_t idx = r->tail;
    for (size_t i = 0; i < n; i++) {
        double v = r->v[idx];
        sum += v * v;
        idx = (idx + 1) % r->cap;
    }
    return (float)sqrt(sum / (double)n);
}

static size_t fring_pop(fring *r, float *s, size_t n)
{
    size_t done = 0;
    while (done < n && fring_avail(r) > 0) {
        s[done++] = r->v[r->tail];
        r->tail = (r->tail + 1) % r->cap;
    }
    return done;
}

/* ---------------------------------------------------------------- mic file */

static int srcfile_open(srcfile *f, const char *path, bool loop)
{
    SF_INFO info;
    memset(&info, 0, sizeof info);
    f->sf = sf_open(path, SFM_READ, &info);
    if (!f->sf) {
        fprintf(stderr, "squawk: cannot open %s: %s\n", path, sf_strerror(NULL));
        return -1;
    }
    if (info.samplerate != SQ_SR) {
        fprintf(stderr, "squawk: %s is %d Hz, need %d\n", path, info.samplerate, SQ_SR);
        sf_close(f->sf); f->sf = NULL;
        return -1;
    }
    f->ch = info.channels;
    f->loop = loop;
    return 0;
}

static size_t srcfile_read(srcfile *f, float *out, size_t n)
{
    size_t done = 0;
    while (done < n) {
        size_t want = n - done;
        if (want > 4096) want = 4096;
        sf_count_t got = sf_readf_float(f->sf, f->tmp, (sf_count_t)want);
        if (got <= 0) {
            if (!f->loop) break;
            if (sf_seek(f->sf, 0, SEEK_SET) < 0) break;
            got = sf_readf_float(f->sf, f->tmp, (sf_count_t)want);
            if (got <= 0) break;
        }
        for (sf_count_t i = 0; i < got; i++) {
            if (f->ch == 1) out[done + (size_t)i] = f->tmp[i];
            else {
                float s = 0;
                for (int c = 0; c < f->ch; c++) s += f->tmp[i * f->ch + c];
                out[done + (size_t)i] = s / f->ch;
            }
        }
        done += (size_t)got;
    }
    return done;
}

/* ------------------------------------------------------------------ sinks */

static void run_pcm_sink(void *ctx, const float *s, size_t n)
{
    run_state *r = ctx;
    (void)fring_push(&r->txpcm, s, n);
}

static void ctrl_byte_sink(void *ctx, const uint8_t *b, size_t n)
{
    run_state *r = ctx;
    r->ctrl_rx_bytes += n;
    sq_beacon_feed(r->beacon, b, n);
}

static void run_frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len);
static void telem_feed(run_state *r, const uint8_t *b, size_t n);

static void data_byte_sink(void *ctx, const uint8_t *b, size_t n)
{
    run_state *r = ctx;
    telem_feed(r, b, n);
}

/* ------------------------------------------------- teardown / farewell */

static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void start_ending(run_state *r, int reason);

static const char *morse_code_for(char c)
{
    for (int i = 0; SQ_MORSE[i].c; i++)
        if (SQ_MORSE[i].c == c) return SQ_MORSE[i].code;
    return NULL;
}

/* Append raw Morse audio (700 Hz, keyed) to the modem TX queue.
 * Returns the produced duration in ms. This is unencrypted audio by design:
 * the farewell is meant to be audible/recognizable. */
static int morse_append(run_state *r, const char *text)
{
    float chunk[SQ_FRAME];
    size_t cn = 0;
    double phase = 0.0;
    long produced = 0;
    const int sr = SQ_SR;
    const int unit = SQ_MORSE_UNIT_MS;
    const double two_pi = 6.28318530717958647692;

#define MORSE_FLUSH() do { if (cn) { (void)fring_push(&r->txpcm, chunk, cn); produced += (long)cn; cn = 0; } } while (0)
#define MORSE_ADD(ms_val, is_tone) do { \
        int ns = (int)((ms_val) * sr / 1000); \
        for (int k = 0; k < ns; k++) { \
            chunk[cn++] = (is_tone) ? (float)(0.5 * sin(phase)) : 0.0f; \
            if (is_tone) { \
                phase += two_pi * SQ_MORSE_HZ / sr; \
                if (phase > two_pi) phase -= two_pi; \
            } \
            if (cn == SQ_FRAME) MORSE_FLUSH(); \
        } \
    } while (0)

    MORSE_ADD(300, 0);
    for (const char *p = text; *p; p++) {
        char c = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
        if (c == ' ') { MORSE_ADD(7 * unit, 0); continue; }
        const char *code = morse_code_for(c);
        if (!code) continue;
        for (const char *q = code; *q; q++) {
            MORSE_ADD(*q == '.' ? unit : 3 * unit, 1);
            if (q[1]) MORSE_ADD(unit, 0);
        }
        MORSE_ADD(3 * unit, 0);
    }
    MORSE_ADD(400, 0);
    MORSE_FLUSH();
#undef MORSE_ADD
#undef MORSE_FLUSH
    return (int)(produced * 1000 / sr);
}

/* Plaintext call-metadata frame: "BY" | ver | type | ... | crc16.
 * type 0..2 = farewell (reason), type 3 = final SK (end of contact). */
static void telem_build(run_state *r, int type, uint8_t *f)
{
    memset(f, 0, SQ_TELEM_LEN);
    f[0] = SQ_TELEM_MAGIC0;
    f[1] = SQ_TELEM_MAGIC1;
    f[2] = SQ_TELEM_VER;
    f[3] = (uint8_t)type;
    put16(f + 4, (uint16_t)(r->baud > 0 ? r->baud : r->cfg.baud));
    put32(f + 6, (uint32_t)r->cfg.opus_bitrate);
    put32(f + 10, (uint32_t)((now_ms() - r->start_ms) / 1000));
    put32(f + 14, (uint32_t)r->tx_blocks);
    put32(f + 18, (uint32_t)r->rx_blocks);
    put32(f + 22, (uint32_t)r->plc_frames);
    put32(f + 26, (uint32_t)r->silence_dropped);
    uint32_t sent = 0, retr = 0, gu = 0, gaps = 0;
    int pend = 0;
    if (r->stream)
        sq_stream_stats(r->stream, &sent, &retr, &gu, &gaps, &pend);
    put32(f + 30, retr);
    put32(f + 34, gu);
    put32(f + 38, r->beacon ? sq_beacon_session_id(r->beacon) : 0);
    if (r->beacon) {
        const uint8_t *pid = sq_beacon_peer_id(r->beacon);
        if (pid) memcpy(f + 42, pid, 8);
    }
    put16(f + SQ_TELEM_LEN - 2, sq_crc16(f, SQ_TELEM_LEN - 2));
}

static void telem_send(run_state *r, int type, int copies)
{
    if (!r->data_phy) return;
    uint8_t f[SQ_TELEM_LEN];
    telem_build(r, type, f);
    for (int i = 0; i < copies; i++) {
        sq_phy_tx_bytes(r->data_phy, f, SQ_TELEM_LEN);
        sq_phy_tx_drain(r->data_phy);
    }
}

static void telem_handle(run_state *r, const uint8_t *f)
{
    if (f[0] != SQ_TELEM_MAGIC0 || f[1] != SQ_TELEM_MAGIC1 || f[2] != SQ_TELEM_VER)
        return;
    if (get16(f + SQ_TELEM_LEN - 2) != sq_crc16(f, SQ_TELEM_LEN - 2))
        return;
    memcpy(r->peer_telem, f, SQ_TELEM_LEN);
    r->peer_telem_valid = true;
    int type = f[3];
    if (type == 3) {
        r->peer_sk = true;
        if (r->cfg.verbose) printf("[squawk] peer SK (end of contact)\n");
        return;
    }
    if (!r->peer_bye) {
        printf("[squawk] PEER BYE: reason=%u dur=%us baud=%u opus=%u tx_blocks=%u "
           "rx_blocks=%u plc=%u retrans=%u gaveup=%u session=%08x\n",
           (unsigned)type, get32(f + 10), get16(f + 4), get32(f + 6),
           get32(f + 14), get32(f + 18), get32(f + 22), get32(f + 30),
               get32(f + 34), get32(f + 38));
        fflush(stdout);
    }
    r->peer_bye = true;
    if (!r->ending)
        start_ending(r, 2);
}

/* Byte scanner: teardown frames start with "BY"; everything else goes to the
 * encrypted link layer. */
static void telem_feed(run_state *r, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (r->tell_len == 0 && b[i] != SQ_TELEM_MAGIC0) {
            sq_link_feed(r->link, run_frame_cb, r, &b[i], 1);
            continue;
        }
        r->telbuf[r->tell_len++] = b[i];
        if (r->tell_len == 2 &&
            !(r->telbuf[0] == SQ_TELEM_MAGIC0 && r->telbuf[1] == SQ_TELEM_MAGIC1)) {
            uint8_t t = r->telbuf[0];
            memmove(r->telbuf, r->telbuf + 1, r->tell_len - 1);
            r->tell_len--;
            sq_link_feed(r->link, run_frame_cb, r, &t, 1);
        }
        if (r->tell_len == SQ_TELEM_LEN) {
            telem_handle(r, r->telbuf);
            r->tell_len = 0;
        }
    }
}

static void start_ending(run_state *r, int reason)
{
    if (r->ending) return;
    r->ending = true;
    r->end_done = false;
    r->end_reason = reason;
    r->end_start_ms = now_ms();
    r->bye_sent = r->morse_sent = r->sk_sent = false;
    r->morse_dur_ms = 0;
    printf("[squawk] +%lldms TEARDOWN start (reason=%d)\n",
           (long long)(r->end_start_ms - r->start_ms), reason);
    fflush(stdout);
}

/* Farewell sequence: BYE metadata frames -> raw Morse GOODBYE -> SK frames. */
static void run_teardown(run_state *r)
{
    int64_t t = now_ms();
    if (!r->bye_sent) {
        telem_send(r, r->end_reason, 3);
        r->bye_sent = true;
        r->bye_ms = t;
        return;
    }
    if (!r->morse_sent && t - r->bye_ms >= 500) {
        r->morse_dur_ms = morse_append(r, "GOODBYE");
        r->morse_sent = true;
        r->morse_ms = t;
        if (r->cfg.verbose)
            printf("[squawk] +%lldms sent Morse GOODBYE (%d ms)\n",
                   (long long)(t - r->start_ms), r->morse_dur_ms);
        return;
    }
    if (!r->sk_sent && r->morse_sent && t - r->morse_ms >= r->morse_dur_ms + 400) {
        telem_send(r, 3, 3);
        r->sk_sent = true;
        r->sk_ms = t;
        if (r->cfg.verbose)
            printf("[squawk] +%lldms sent SK\n", (long long)(t - r->start_ms));
        return;
    }
    if (r->sk_sent && (t - r->sk_ms >= 1200 || r->peer_sk))
        r->end_done = true;
    if (t - r->end_start_ms > 15000)
        r->end_done = true;
}

/* ---------------------------------------------------------- byte pipe (PPP) */
static int pipe_create(const char *linkpath, char *slave, size_t cap)
{
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0) return -1;
    if (grantpt(fd) != 0 || unlockpt(fd) != 0) { close(fd); return -1; }
    const char *sname = ptsname(fd);
    if (!sname) { close(fd); return -1; }
    snprintf(slave, cap, "%s", sname);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (linkpath && *linkpath) {
        unlink(linkpath);
        if (symlink(slave, linkpath) != 0)
            fprintf(stderr, "squawk: cannot link %s -> %s: %s\n",
                    linkpath, slave, strerror(errno));
    }
    return fd;
}

static void pipe_close(run_state *r)
{
    if (r->pipe_fd >= 0) { close(r->pipe_fd); r->pipe_fd = -1; }
    if (g_pipe_path && *g_pipe_path) unlink(g_pipe_path);
}

/* ------------------------------------------------------------- data phase */

static void run_enter_data(run_state *r)
{
    r->baud = sq_beacon_baud(r->beacon);
    r->link = sq_link_create(sq_beacon_key(r->beacon), sq_beacon_session_id(r->beacon));
    if (g_pipe_path) {
        r->pkt = 192;
        r->ppb = 1;
        r->stream = sq_stream_create(r->pkt, 1);
        sq_stream_set_playout(r->stream, 64);
        r->pipe_fd = pipe_create(g_pipe_path, r->pipe_slave, sizeof r->pipe_slave);
        if (!r->link || !r->stream || r->pipe_fd < 0) {
            fprintf(stderr, "squawk: cannot create pipe session\n");
            g_stop = 1;
            return;
        }
        printf("[squawk] +%lldms PIPE ready: %s (link %s), block %d B\n",
               (long long)(now_ms() - r->start_ms), r->pipe_slave, g_pipe_path, r->pkt);
        fflush(stdout);
    } else {
        r->codec = sq_codec_create(r->cfg.opus_bitrate);
        if (!r->link || !r->codec) {
            fprintf(stderr, "squawk: cannot create data session\n");
            g_stop = 1;
            return;
        }
        r->pkt = sq_codec_packet_size(r->codec);
        r->ppb = r->cfg.block_ms / SQ_FRAME_MS;
        if (r->ppb < 1) r->ppb = 1;
        r->stream = sq_stream_create(r->pkt, r->ppb);
    }
    if (!r->stream) { fprintf(stderr, "squawk: cannot create stream\n"); g_stop = 1; return; }
    r->data_phy = sq_phy_create(r->baud, r->cfg.mark_hz, r->cfg.space_hz, r->cfg.amplitude);
    if (!r->data_phy) { fprintf(stderr, "squawk: cannot create data phy\n"); g_stop = 1; return; }
    sq_phy_tx_set_sink(r->data_phy, run_pcm_sink, r);
    sq_phy_rx_set_sink(r->data_phy, data_byte_sink, r);
    r->token = r->initiator;
    r->token_since_ms = now_ms();
    r->peer_heard = true;
    r->data_ready_ms = r->token_since_ms;
    r->ready_next_ms = r->token_since_ms + (r->initiator ? 250 : 0);
    r->last_rx_ms = r->last_tx_ms = r->token_since_ms;
    r->data_mode = true;
    if (g_pipe_path)
        printf("[squawk] +%lldms DATA: baud %d, PIPE %d B/block, session %08x\n",
               (long long)(now_ms() - r->start_ms), r->baud, r->pkt, sq_beacon_session_id(r->beacon));
    else
        printf("[squawk] +%lldms DATA: baud %d, opus %d bps, %d B/packet, %d packets/block, session %08x\n",
               (long long)(now_ms() - r->start_ms), r->baud, r->cfg.opus_bitrate, r->pkt, r->ppb, sq_beacon_session_id(r->beacon));
    fflush(stdout);
}


static void pipe_send_payload(run_state *r, const uint8_t *pl, size_t n)
{
    int64_t t = now_ms();
    if (t - r->last_tx_ms > 250) {
        float mark = r->cfg.mark_hz > 0 ? r->cfg.mark_hz : r->baud / 2.0f + 600;
        sq_tone_pure(run_pcm_sink, r, mark, 150, r->cfg.amplitude);
    }
    r->last_tx_ms = t;
    uint8_t wire[SQ_LINK_MAX];
    int w = sq_link_encode(r->link, SQ_FRAME_DATA, pl, n, wire, sizeof wire);
    if (w > 0) {
        sq_phy_tx_bytes(r->data_phy, wire, (size_t)w);
        sq_phy_tx_drain(r->data_phy);
    }
}

static void pipe_send_ack(run_state *r)
{
    uint8_t pl[3] = { 2, (uint8_t)(r->pipe_rx_seq >> 8), (uint8_t)r->pipe_rx_seq };
    pipe_send_payload(r, pl, 3);
    if (r->cfg.verbose)
        printf("[squawk] +%lldms PIPE ack tx=%u\n",
               (long long)(now_ms() - r->start_ms), r->pipe_rx_seq);
}

static void pipe_flush(run_state *r)
{
    while (r->pipe_pend_n) {
        ssize_t w = write(r->pipe_fd, r->pipe_pend, r->pipe_pend_n);
        if (w <= 0) break;
        memmove(r->pipe_pend, r->pipe_pend + w, r->pipe_pend_n - (size_t)w);
        r->pipe_pend_n -= (size_t)w;
    }
}

static void pipe_frame(run_state *r, const uint8_t *pt, size_t len)
{
    if (len < 3) return;
    if (pt[0] == 1 && len >= 5) {
        uint16_t seq = (uint16_t)((pt[1] << 8) | pt[2]);
        uint16_t plen = (uint16_t)((pt[3] << 8) | pt[4]);
        if (len >= 5u + plen) {
            if (r->cfg.verbose)
                printf("[squawk] +%lldms PIPE rx seq=%u len=%u (want %u)\n",
                       (long long)(now_ms() - r->start_ms), seq, plen, r->pipe_rx_seq);
            if (seq == r->pipe_rx_seq &&
                r->pipe_pend_n + plen <= sizeof r->pipe_pend) {
                memcpy(r->pipe_pend + r->pipe_pend_n, pt + 5, plen);
                r->pipe_pend_n += plen;
                r->pipe_rx_seq++;
            }
            pipe_send_ack(r);
        }
    } else if (pt[0] == 2 && len >= 3) {
        uint16_t ack = (uint16_t)((pt[1] << 8) | pt[2]);
        if (r->cfg.verbose)
            printf("[squawk] +%lldms PIPE ack rx=%u want=%u\n",
                   (long long)(now_ms() - r->start_ms), ack, r->pipe_tx_seq);
        if (ack == r->pipe_tx_seq) r->pipe_waiting = false;
    }
}

static void run_frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len)
{
    run_state *r = ctx;
    if (type != SQ_FRAME_DATA)
        return;
    if (g_pipe_path) {
        if (!r->pipe_peer_seen) {
            r->pipe_peer_seen = true;
            r->pipe_peer_ms = now_ms();
        }
        pipe_frame(r, pt, len);
        return;
    }
    if (len < SQ_PAYLOAD_HDR)
        return;
    uint16_t idx = (uint16_t)((pt[0] << 8) | pt[1]);
    uint16_t count = (uint16_t)((pt[2] << 8) | pt[3]);
    uint8_t flags = pt[4];
    uint16_t ack_base = (uint16_t)((pt[5] << 8) | pt[6]);
    uint32_t ack_bits = ((uint32_t)pt[7] << 24) | ((uint32_t)pt[8] << 16) |
                        ((uint32_t)pt[9] << 8) | pt[10];

    sq_stream_on_ack(r->stream, ack_base, ack_bits);
    if (idx != SQ_IDX_KEEPALIVE && count > 0) {
        size_t avail = (len - SQ_PAYLOAD_HDR) / (size_t)r->pkt;
        int n = count < avail ? (int)count : (int)avail;
        (void)sq_stream_rx_block(r->stream, idx, pt + SQ_PAYLOAD_HDR, n);
    }
    r->rx_blocks++;
    r->last_rx_ms = now_ms();
    r->peer_heard = true;
    if (flags & SQ_READY_FLAG) {
        /* rendezvous frame: do not take a turn */
    } else if (!(flags & SQ_MORE_FLAG)) {
        r->token = true;
        r->token_since_ms = now_ms();
    }
    if (r->cfg.verbose)
        printf("[squawk] +%lldms rx frame idx=%u (%u packets%s ack=%u/%08x)\n",
               (long long)(now_ms() - r->start_ms), idx, count,
               (flags & SQ_MORE_FLAG) ? ", more" : "", ack_base, ack_bits);
}

static int run_send_frame(run_state *r, uint16_t idx, int count,
                          const uint8_t *packets, uint8_t flags)
{
    uint8_t payload[SQ_MAX_BLOCK];
    uint32_t ack_base = 0, ack_bits = 0;
    size_t plen = SQ_PAYLOAD_HDR;

    sq_stream_ack_state(r->stream, &ack_base, &ack_bits);
    payload[0] = (uint8_t)(idx >> 8);
    payload[1] = (uint8_t)idx;
    payload[2] = (uint8_t)(count >> 8);
    payload[3] = (uint8_t)count;
    payload[4] = flags;
    payload[5] = (uint8_t)(ack_base >> 8);
    payload[6] = (uint8_t)ack_base;
    payload[7] = (uint8_t)(ack_bits >> 24);
    payload[8] = (uint8_t)(ack_bits >> 16);
    payload[9] = (uint8_t)(ack_bits >> 8);
    payload[10] = (uint8_t)ack_bits;
    if (count > 0 && packets) {
        memcpy(payload + plen, packets, (size_t)count * (size_t)r->pkt);
        plen += (size_t)count * (size_t)r->pkt;
    }

    uint8_t wire[SQ_LINK_MAX];
    int wlen = sq_link_encode(r->link, SQ_FRAME_DATA, payload, plen, wire, sizeof wire);
    if (wlen < 0) return -1;
    if (sq_phy_tx_bytes(r->data_phy, wire, (size_t)wlen) != SQ_OK) return -1;
    if (sq_phy_tx_drain(r->data_phy) != SQ_OK) return -1;
    return 0;
}

/*
 * Continuous full-duplex pump.
 *
 * A real voice call has separate uplink and downlink streams, so there is no
 * shared wire to arbitrate: both ends may send at the same time.  We send one
 * frame whenever the modem TX queue has drained, keeping the pipe busy without
 * building latency.  ACKs are carried in every frame (piggybacked), and the
 * stream's jitter buffer gives retransmissions time to land.
 */
static void run_pump_tx(run_state *r, int64_t t)
{
    if (fring_avail(&r->txpcm) != 0)
        return;

    size_t need = (size_t)r->ppb * SQ_FRAME;
    float mark = r->cfg.mark_hz > 0 ? r->cfg.mark_hz : r->baud / 2.0f + 600;

    if (g_pipe_path) {
        int64_t now = now_ms();
        if (!r->pipe_peer_seen) {
            if (now - r->pipe_ack_ms > 200) {
                pipe_send_ack(r);
                r->pipe_ack_ms = now;
            }
            return;
        }
        if (now - r->pipe_peer_ms <= 300)
            return;
        if (!r->pipe_waiting) {
            uint8_t raw[190];
            ssize_t n = read(r->pipe_fd, raw, sizeof raw);
            if (n > 0) {
                uint8_t pl[5 + sizeof raw];
                pl[0] = 1;
                pl[1] = (uint8_t)(r->pipe_tx_seq >> 8);
                pl[2] = (uint8_t)r->pipe_tx_seq;
                pl[3] = (uint8_t)((size_t)n >> 8);
                pl[4] = (uint8_t)n;
                memcpy(pl + 5, raw, (size_t)n);
                memcpy(r->pipe_last, pl, 5 + (size_t)n);
                r->pipe_last_len = 5 + (size_t)n;
                pipe_send_payload(r, pl, 5 + (size_t)n);
                if (r->cfg.verbose)
                    printf("[squawk] +%lldms PIPE tx seq=%u len=%zd\n",
                           (long long)(now_ms() - r->start_ms), r->pipe_tx_seq, n);
                r->pipe_waiting = true;
                r->pipe_last_ms = now;
                r->pipe_tx_seq++;
            } else if (now - r->pipe_ack_ms > 200) {
                pipe_send_ack(r);
                r->pipe_ack_ms = now;
            }
        } else if (now - r->pipe_last_ms > 700) {
            pipe_send_payload(r, r->pipe_last, r->pipe_last_len);
            r->pipe_last_ms = now;
        }
        return;
    }

    /* Do not start streaming speech until the peer is actually in data mode:
     * the responder switches a second or two after us, and those first blocks
     * were simply lost. */
    if (!g_pipe_path && r->peer_heard && fring_avail(&r->mic) >= need) {
        if (fring_rms(&r->mic, need) < SQ_VAD_RMS) {
            float drop[SQ_FRAME];
            for (int i = 0; i < r->ppb; i++)
                fring_pop(&r->mic, drop, SQ_FRAME);
            r->silence_dropped += (uint64_t)r->ppb;
        } else {
            uint8_t tmp[SQ_MAX_BLOCK];
            float pcm[SQ_FRAME];
            size_t plen = 0;
            int pc = 0;
            for (int i = 0; i < r->ppb; i++) {
                fring_pop(&r->mic, pcm, SQ_FRAME);
                int len = sq_codec_encode(r->codec, pcm, tmp + plen, sizeof tmp - plen);
                if (len <= 0) break;
                plen += (size_t)len;
                pc++;
            }
            if (pc > 0)
                (void)sq_stream_push(r->stream, tmp, pc);
        }
    }

    /* Prefer fresh audio over retransmissions: with a real-time playout a
     * late retransmit is usually wasted, and spending wire time on it starves
     * new speech.  (The stream keeps retransmits; we just look past them.) */
    int count = 0;
    bool retrans = false;
    int idx = -1;
    for (int attempt = 0; attempt < 4; attempt++) {
        idx = sq_stream_poll_tx(r->stream, r->txblk[0].data,
                                sizeof r->txblk[0].data, &count, &retrans);
        if (idx < 0)
            break;
        if (!retrans || g_pipe_path)
            break;
    }
    if (idx >= 0 && (!retrans || g_pipe_path)) {
        if (t - r->last_tx_ms > 250)
            sq_tone_pure(run_pcm_sink, r, mark, 150, r->cfg.amplitude);
        if (run_send_frame(r, (uint16_t)idx, count, r->txblk[0].data, 0) == 0) {
            r->tx_blocks++;
            r->last_tx_ms = t;
            if (r->cfg.verbose)
                printf("[squawk] +%lldms tx idx=%d (%d packets)\n",
                       (long long)(t - r->start_ms), idx, count);
        }
        return;
    }

    /* Nothing to say.  The uplink is independent of the downlink, so keep it
     * continuously busy with ACK frames: a gap-free modem stream keeps the
     * peer's RX locked (isolated short bursts were only ~1/13 decoded). */
    if (t - r->last_tx_ms > 250)
        sq_tone_pure(run_pcm_sink, r, mark, 150, r->cfg.amplitude);
    (void)run_send_frame(r, SQ_IDX_KEEPALIVE, 0, NULL, 0);
    r->last_tx_ms = t;
}

static void run_drain_rx(run_state *r)
{
    uint8_t blk[SQ_MAX_BLOCK];
    int count = 0;
    int st;

    if (g_pipe_path) { pipe_flush(r); return; }
    while ((st = sq_stream_poll_rx(r->stream, blk, sizeof blk, &count)) != 0) {
        if (st < 0) return;
        if (st == 1) {
            for (int i = 0; i < count; i++) {
                float pcm[SQ_FRAME];
                int got = sq_codec_decode(r->codec, blk + (size_t)i * (size_t)r->pkt,
                                          (size_t)r->pkt, pcm);
                if (got != SQ_FRAME) {
                    if (sq_codec_decode(r->codec, NULL, 0, pcm) != SQ_FRAME) break;
                    r->plc_frames++;
                }
                (void)fring_push(&r->spk, pcm, SQ_FRAME);
            }
        } else {
            float pcm[SQ_FRAME];
            for (int i = 0; i < r->ppb; i++) {
                if (sq_codec_decode(r->codec, NULL, 0, pcm) != SQ_FRAME) break;
                (void)fring_push(&r->spk, pcm, SQ_FRAME);
                r->plc_frames++;
            }
        }
    }
}

/* ------------------------------------------------------------------- main */

/* ---- hijack preset helpers ------------------------------------------- */

typedef struct {
    bool hijacked;
    bool defaults_changed;
    bool have_old;
    char old_sink[256];
    char old_source[256];
} preset_state;

static int pactl_get_default(const char *kind, char *out, size_t cap)
{
    char cmd[64];
    snprintf(cmd, sizeof cmd, "pactl get-default-%s 2>/dev/null", kind);
    FILE *p = popen(cmd, "r");
    if (!p)
        return -1;
    if (!fgets(out, (int)cap, p)) { pclose(p); return -1; }
    pclose(p);
    char *nl = strchr(out, '\n');
    if (nl) *nl = 0;
    return out[0] ? 0 : -1;
}

static void preset_cleanup(preset_state *ps)
{
    if (ps->defaults_changed && ps->have_old)
        sq_virtual_set_default(ps->old_sink, ps->old_source);
    if (ps->hijacked) {
        sq_virtual_destroy("squawk_sink", "squawk_mic");
        sq_virtual_destroy("squawk_prog", "squawk_prog_mon");
    }
    ps->defaults_changed = false;
    ps->hijacked = false;
}

static void run_usage(void)
{
    fprintf(stderr,
        "usage: squawk run --role a|b [options]\n"
        "  --role a|b          a = initiator (beacons), b = responder\n"
        "  --call-out DEV      playback device the call app hears (virtual mic)\n"
        "  --call-in DEV       capture device with the call app's audio (monitor source)\n"
        "  --mic DEV           plaintext capture device (default: system default)\n"
        "  --speaker DEV       plaintext playback device (default: system default)\n"
        "  --mic-file F        use a WAV file (looping) instead of the mic\n"
        "  --spk-file F        record decoded speech to a WAV file\n"
        "  --pipe PATH         expose a PTY byte pipe for PPP (IP-over-squawk)\n"
        "  --max-baud N        highest data baud to offer (default 2400)\n"
        "  --opus-bitrate B    inner opus bitrate (default 1200)\n"
        "  --block-ms MS       AEAD block size (default 500)\n"
        "  --name TEXT         advertised name (12 chars)\n"
        "  --hijack            create squawk_sink/squawk_mic + squawk_prog and use them\n"
        "  --steal-default     with --hijack: make squawk_prog/squawk_mic the defaults\n"
        "  --duration S        stop after S seconds (0 = forever)\n"
        "  --amp F             TX amplitude 0..1\n"
        "  -v, --verbose\n");
}

int sq_cmd_run(int argc, char **argv)
{
    const char *role = NULL, *call_out = NULL, *call_in = NULL;
    const char *mic = NULL, *speaker = NULL;
    const char *micfile = NULL, *spkfile = NULL;
    const char *name = "squawk";
    int max_baud = 2400, duration = 0;
    bool hijack = false, steal_default = false;
    run_state r;
    memset(&r, 0, sizeof r);
    r.pipe_fd = -1;
    sq_config_defaults(&r.cfg);
    r.cfg.opus_bitrate = 1200;
    r.cfg.block_ms = 500;

    static const struct option opts[] = {
        {"role", required_argument, 0, 'r'},
        {"call-out", required_argument, 0, 'o'},
        {"call-in", required_argument, 0, 'i'},
        {"mic", required_argument, 0, 'm'},
        {"speaker", required_argument, 0, 's'},
        {"mic-file", required_argument, 0, 'M'},
        {"spk-file", required_argument, 0, 'S'},
        {"max-baud", required_argument, 0, 'b'},
        {"opus-bitrate", required_argument, 0, 'O'},
        {"block-ms", required_argument, 0, 'B'},
        {"name", required_argument, 0, 'n'},
        {"hijack", no_argument, 0, 'H'},
        {"steal-default", no_argument, 0, 'T'},
        {"duration", required_argument, 0, 'd'},
        {"amp", required_argument, 0, 'a'},
        {"pipe", required_argument, 0, 'P'},
        {"verbose", no_argument, 0, 'v'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };

    optind = 2;
    int c;
    while ((c = getopt_long(argc, argv, "r:o:i:m:s:M:S:b:O:B:n:d:a:P:vHTh", opts, NULL)) != -1) {
        switch (c) {
        case 'r': role = optarg; break;
        case 'o': call_out = optarg; break;
        case 'i': call_in = optarg; break;
        case 'm': mic = optarg; break;
        case 's': speaker = optarg; break;
        case 'M': micfile = optarg; break;
        case 'S': spkfile = optarg; break;
        case 'b': max_baud = atoi(optarg); break;
        case 'O': r.cfg.opus_bitrate = atoi(optarg); break;
        case 'B': r.cfg.block_ms = atoi(optarg); break;
        case 'n': name = optarg; break;
        case 'H': hijack = true; break;
        case 'T': steal_default = true; break;
        case 'd': duration = atoi(optarg); break;
        case 'a': r.cfg.amplitude = (float)atof(optarg); break;
        case 'P': g_pipe_path = optarg; break;
        case 'v': r.cfg.verbose = true; break;
        case 'h': run_usage(); return 0;
        default: run_usage(); return 1;
        }
    }
    if (!role || (strcmp(role, "a") && strcmp(role, "b"))) {
        run_usage();
        return 1;
    }
    r.initiator = (role[0] == 'a');
    r.name = name;

    preset_state ps;
    memset(&ps, 0, sizeof ps);
    if (steal_default)
        hijack = true;
    if (hijack) {
        ps.have_old = (pactl_get_default("sink", ps.old_sink, sizeof ps.old_sink) == 0 &&
                       pactl_get_default("source", ps.old_source, sizeof ps.old_source) == 0);
        if (sq_virtual_create("squawk_sink", "squawk_mic")) {
            fprintf(stderr, "squawk: --hijack: cannot create squawk_sink/squawk_mic\n");
            goto fail;
        }
        if (sq_virtual_create("squawk_prog", "squawk_prog_mon")) {
            fprintf(stderr, "squawk: --hijack: cannot create squawk_prog\n");
            goto fail;
        }
        ps.hijacked = true;
        if (!call_out) call_out = "squawk_sink";
        if (!call_in)  call_in = "squawk_prog.monitor";
        if (steal_default) {
            if (sq_virtual_set_default("squawk_prog", "squawk_mic")) {
                fprintf(stderr, "squawk: --steal-default failed\n");
                goto fail;
            }
            ps.defaults_changed = true;
            /* our own plaintext side must stay on the real devices */
            if (!speaker && ps.have_old) speaker = ps.old_sink;
            if (!mic && ps.have_old)     mic = ps.old_source;
        }
        printf("[squawk] hijack: call_out=%s call_in=%s mic=%s speaker=%s%s\n",
               call_out, call_in, mic ? mic : "(default)",
               speaker ? speaker : "(default)",
               steal_default ? " [defaults taken over]" : "");
    }
    if (!call_out || !call_in) {
        run_usage();
        return 1;
    }

    if (fring_init(&r.mic, SQ_SR * 4) || fring_init(&r.spk, SQ_SR * 2) ||
        fring_init(&r.txpcm, SQ_SR * 12)) {
        fprintf(stderr, "squawk: out of memory\n");
        return 1;
    }

    if (micfile && srcfile_open(&r.micfile, micfile, true)) goto fail;
    if (spkfile) {
        SF_INFO info;
        memset(&info, 0, sizeof info);
        info.samplerate = SQ_SR; info.channels = 1;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
        r.spkfile = sf_open(spkfile, SFM_WRITE, &info);
        if (!r.spkfile) { fprintf(stderr, "squawk: cannot write %s\n", spkfile); goto fail; }
    }

    sq_live_config lc = { .mic = mic, .speaker = speaker,
                          .call_out = call_out, .call_in = call_in };
    r.live = sq_live_open(&lc);
    if (!r.live) { fprintf(stderr, "squawk: cannot open audio streams\n"); goto fail; }

    uint8_t peer_id[SQ_BEACON_PEER_LEN];
    if (sq_random(peer_id, sizeof peer_id)) { fprintf(stderr, "squawk: rng failed\n"); goto fail; }

    r.ctrl_phy = sq_phy_create(SQ_BEACON_BAUD, 0, 0, r.cfg.amplitude);
    if (!r.ctrl_phy) { fprintf(stderr, "squawk: cannot create control phy\n"); goto fail; }
    sq_phy_tx_set_sink(r.ctrl_phy, run_pcm_sink, &r);
    sq_phy_rx_set_sink(r.ctrl_phy, ctrl_byte_sink, &r);

    r.beacon = sq_beacon_create(r.initiator, peer_id, name, max_baud);
    if (!r.beacon) { fprintf(stderr, "squawk: cannot create beacon\n"); goto fail; }

    /* Pre-roll: open + feed the playback streams so the call buses are
     * running before anybody starts reading monitor sources.  Without this,
     * two peers both block on a monitor of an idle sink and deadlock. */
    {
        float silence[SQ_FRAME];
        memset(silence, 0, sizeof silence);
        for (int i = 0; i < 50; i++) {
            sq_live_write_call(r.live, silence, SQ_FRAME);
            sq_live_write_speaker(r.live, silence, SQ_FRAME);
        }
    }

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    printf("[squawk] %s role=%c control baud=%d max data baud=%d\n",
           name, role[0], SQ_BEACON_BAUD, max_baud);
    fflush(stdout);

    int64_t start = now_ms();
    r.start_ms = start;
    int64_t last_status = start;
    for (;;) {
        int64_t nowt = now_ms();
        if (g_stop) break;
        if (g_sigint >= 2) break;
        if (!r.ending) {
            if (g_sigint == 1)
                start_ending(&r, 0);
            else if (duration > 0 && nowt - start >= (int64_t)duration * 1000)
                start_ending(&r, r.data_mode ? 1 : 3);
        }
        if (r.ending && r.end_done) break;
        if (r.ending && nowt - r.end_start_ms > 16000) break;
        if (r.ending && !r.data_mode) break;

        float callbuf[SQ_FRAME];
        long got = sq_live_read_call(r.live, callbuf, SQ_FRAME);
        if (got < 0) { fprintf(stderr, "squawk: call capture failed\n"); break; }
        size_t ncall = (size_t)got;
        r.call_frames += ncall;
        r.loop_iters++;
        if (ncall == 0) { memset(callbuf, 0, sizeof callbuf); ncall = SQ_FRAME; }

        if (!r.data_mode) {
            sq_phy_rx_push(r.ctrl_phy, callbuf, ncall);
            uint8_t fbuf[256];
            int n;
            while ((n = sq_beacon_poll(r.beacon, fbuf, sizeof fbuf)) > 0) {
                /* A short tone leader lets the far-end RX acquire the carrier
                 * after a silent gap; 68-byte control bursts are otherwise too
                 * short to lock reliably at 2400 baud. */
                float mark = r.cfg.mark_hz > 0 ? r.cfg.mark_hz : SQ_BEACON_BAUD / 2.0f + 600;
                sq_tone_pure(run_pcm_sink, &r, mark, 150, r.cfg.amplitude);
                sq_phy_tx_bytes(r.ctrl_phy, fbuf, (size_t)n);
                sq_phy_tx_drain(r.ctrl_phy);   /* flush the partial 20 ms tail */
                sq_tone_silence(run_pcm_sink, &r, 60);
                r.ctrl_tx_frames++;
            }
            if (!r.established && sq_beacon_established(r.beacon)) {
                r.established = true;
                r.established_ms = now_ms();
                const uint8_t *pid = sq_beacon_peer_id(r.beacon);
                printf("[squawk] +%lldms ESTABLISHED peer=%02x%02x%02x%02x session=%08x baud=%d\n",
                       (long long)(now_ms() - start), pid[0], pid[1], pid[2], pid[3],
                       sq_beacon_session_id(r.beacon), sq_beacon_baud(r.beacon));
                fflush(stdout);
            }
            if (r.established && fring_avail(&r.txpcm) == 0) {
                int64_t settle = r.initiator ? 300 : 0;
                if (now_ms() - r.established_ms >= settle)
                    run_enter_data(&r);
            }
        } else if (r.ending) {
            sq_phy_rx_push(r.data_phy, callbuf, ncall);
            run_drain_rx(&r);
            /* let the operator hear the peer's raw Morse farewell */
            (void)fring_push(&r.spk, callbuf, ncall);
            run_teardown(&r);
        } else {
            /* audio capture for our own turn */
            float micbuf[SQ_FRAME];
            size_t got_mic = 0;
            if (micfile) {
                got_mic = srcfile_read(&r.micfile, micbuf, SQ_FRAME);
            } else {
                long gm = sq_live_read_mic(r.live, micbuf, SQ_FRAME);
                got_mic = gm > 0 ? (size_t)gm : 0;
            }
            if (got_mic) fring_push(&r.mic, micbuf, got_mic);

            sq_phy_rx_push(r.data_phy, callbuf, ncall);
            run_drain_rx(&r);

            int64_t t = now_ms();
            run_pump_tx(&r, t);
        }

        /* play queued modem audio to the call */
        float out[SQ_FRAME];
        size_t have = fring_pop(&r.txpcm, out, SQ_FRAME);
        if (have < SQ_FRAME) memset(out + have, 0, (SQ_FRAME - have) * sizeof(float));
        sq_live_write_call(r.live, out, SQ_FRAME);

        /* play decoded speech (and record it if requested) */
        have = fring_pop(&r.spk, out, SQ_FRAME);
        if (r.spkfile && have)
            sf_writef_float(r.spkfile, out, (sf_count_t)have);
        if (have < SQ_FRAME) memset(out + have, 0, (SQ_FRAME - have) * sizeof(float));
        sq_live_write_speaker(r.live, out, SQ_FRAME);

        if (r.cfg.verbose && now_ms() - last_status > 1000) {
            printf("[squawk] status t=%lldms iters=%llu call_fr=%llu ctrl_rx_b=%llu ctrl_tx_fr=%llu txq=%zu tx=%llu rx=%llu\n",
                   (long long)(now_ms() - start), (unsigned long long)r.loop_iters,
                   (unsigned long long)r.call_frames, (unsigned long long)r.ctrl_rx_bytes,
                   (unsigned long long)r.ctrl_tx_frames, fring_avail(&r.txpcm),
                   (unsigned long long)r.tx_blocks, (unsigned long long)r.rx_blocks);
            fflush(stdout);
            last_status = now_ms();
        }
    }

    for (int i = 0; i < 100 && fring_avail(&r.txpcm) > 0; i++) {
        float out[SQ_FRAME];
        size_t have = fring_pop(&r.txpcm, out, SQ_FRAME);
        if (have < SQ_FRAME) memset(out + have, 0, (SQ_FRAME - have) * sizeof(float));
        sq_live_write_call(r.live, out, SQ_FRAME);
    }
    if (r.peer_telem_valid) {
        const uint8_t *f = r.peer_telem;
        printf("[squawk] peer teardown: reason=%u dur=%us baud=%u opus=%u "
               "tx_blocks=%u rx_blocks=%u plc=%u retrans=%u gaveup=%u session=%08x\n",
               f[3], get32(f + 10), get16(f + 4), get32(f + 6), get32(f + 14),
               get32(f + 18), get32(f + 22), get32(f + 30), get32(f + 34),
               get32(f + 38));
    }
    if (r.live) sq_live_drain(r.live);
    if (r.spkfile) { sf_close(r.spkfile); r.spkfile = NULL; }

    {
        uint32_t sent = 0, retrans = 0, gave_up = 0, gaps = 0;
        int pending = 0;
        if (r.stream)
            sq_stream_stats(r.stream, &sent, &retrans, &gave_up, &gaps, &pending);
        printf("[squawk] done: tx_blocks=%llu rx_blocks=%llu plc=%llu established=%d data=%d "
               "| stream sent=%u retrans=%u gave_up=%u rx_gaps=%u pending=%d silence_dropped=%llu\n",
               (unsigned long long)r.tx_blocks, (unsigned long long)r.rx_blocks,
               (unsigned long long)r.plc_frames, r.established, r.data_mode,
               sent, retrans, gave_up, gaps, pending, (unsigned long long)r.silence_dropped);
    }
    fflush(stdout);

    sq_beacon_destroy(r.beacon);
    sq_phy_destroy(r.ctrl_phy);
    sq_phy_destroy(r.data_phy);
    sq_link_destroy(r.link);
    sq_codec_destroy(r.codec);
    sq_stream_destroy(r.stream);
    pipe_close(&r);
    sq_live_close(r.live);
    if (r.micfile.sf) sf_close(r.micfile.sf);
    fring_free(&r.mic); fring_free(&r.spk); fring_free(&r.txpcm);
    preset_cleanup(&ps);
    return 0;

fail:
    if (r.micfile.sf) sf_close(r.micfile.sf);
    if (r.spkfile) sf_close(r.spkfile);
    sq_beacon_destroy(r.beacon);
    sq_phy_destroy(r.ctrl_phy);
    sq_phy_destroy(r.data_phy);
    sq_link_destroy(r.link);
    sq_codec_destroy(r.codec);
    sq_stream_destroy(r.stream);
    pipe_close(&r);
    sq_live_close(r.live);
    fring_free(&r.mic); fring_free(&r.spk); fring_free(&r.txpcm);
    preset_cleanup(&ps);
    return 1;
}
