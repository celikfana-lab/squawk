/*
 * squawk - encrypted Opus speech over an audio FSK modem.
 *
 * This file is the Lead-owned CLI and end-to-end pipeline.
 */
#include "squawk.h"
#include "phy.h"
#include "tones.h"
#include "link.h"
#include "crypto.h"
#include "codec.h"
#include "outercodec.h"

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sndfile.h>

/* ------------------------------------------------------------------ buffers */

typedef struct { float *v; size_t n, cap; } fbuf;
typedef struct { uint8_t *v; size_t n, cap; } bbuf;

static int fbuf_push(fbuf *b, const float *src, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n) cap *= 2;
        float *p = realloc(b->v, cap * sizeof *p);
        if (!p) return -1;
        b->v = p; b->cap = cap;
    }
    memcpy(b->v + b->n, src, n * sizeof *src);
    b->n += n;
    return 0;
}

static void fbuf_free(fbuf *b) { free(b->v); memset(b, 0, sizeof *b); }

static int bbuf_push(bbuf *b, const uint8_t *src, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n) cap *= 2;
        uint8_t *p = realloc(b->v, cap);
        if (!p) return -1;
        b->v = p; b->cap = cap;
    }
    memcpy(b->v + b->n, src, n);
    b->n += n;
    return 0;
}

static void bbuf_free(bbuf *b) { free(b->v); memset(b, 0, sizeof *b); }

static void pcm_sink_cb(void *ctx, const float *s, size_t n) { (void)fbuf_push(ctx, s, n); }
static void byte_sink_cb(void *ctx, const uint8_t *s, size_t n) { (void)bbuf_push(ctx, s, n); }

/* ------------------------------------------------------------- received blocks */

typedef struct {
    uint16_t idx, count;
    uint8_t *data;
    size_t len;
} rx_block;

typedef struct { rx_block *v; size_t n, cap; } block_list;

static int blocks_push(block_list *bl, uint16_t idx, uint16_t count,
                       const uint8_t *data, size_t len)
{
    if (bl->n == bl->cap) {
        size_t cap = bl->cap ? bl->cap * 2 : 64;
        rx_block *p = realloc(bl->v, cap * sizeof *p);
        if (!p) return -1;
        bl->v = p; bl->cap = cap;
    }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) return -1;
    memcpy(copy, data, len);
    bl->v[bl->n++] = (rx_block){ idx, count, copy, len };
    return 0;
}

static void blocks_free(block_list *bl)
{
    for (size_t i = 0; i < bl->n; i++) free(bl->v[i].data);
    free(bl->v);
    memset(bl, 0, sizeof *bl);
}

static void frame_cb(void *ctx, uint8_t type, const uint8_t *pt, size_t len)
{
    block_list *bl = ctx;
    if (type != SQ_FRAME_DATA || len < 4)
        return;
    uint16_t idx = (uint16_t)((pt[0] << 8) | pt[1]);
    uint16_t count = (uint16_t)((pt[2] << 8) | pt[3]);
    (void)blocks_push(bl, idx, count, pt + 4, len - 4);
}

/* ------------------------------------------------------------------- WAV I/O */

static int wav_read_mono(const char *path, fbuf *out)
{
    SF_INFO info;
    memset(&info, 0, sizeof info);
    SNDFILE *sf = sf_open(path, SFM_READ, &info);
    if (!sf) {
        fprintf(stderr, "squawk: cannot open %s: %s\n", path, sf_strerror(NULL));
        return -1;
    }
    if (info.samplerate != SQ_SR) {
        fprintf(stderr, "squawk: %s is %d Hz, need %d Hz mono/stereo WAV\n",
                path, info.samplerate, SQ_SR);
        sf_close(sf);
        return -1;
    }
    const int ch = info.channels;
    float *buf = malloc((size_t)4096 * ch * sizeof *buf);
    if (!buf) { sf_close(sf); return -1; }
    for (;;) {
        sf_count_t n = sf_readf_float(sf, buf, 4096);
        if (n <= 0) break;
        if (ch == 1) {
            if (fbuf_push(out, buf, (size_t)n)) { free(buf); sf_close(sf); return -1; }
        } else {
            float mono[4096];
            for (sf_count_t i = 0; i < n; i++) {
                float s = 0;
                for (int c = 0; c < ch; c++) s += buf[i * ch + c];
                mono[i] = s / ch;
            }
            if (fbuf_push(out, mono, (size_t)n)) { free(buf); sf_close(sf); return -1; }
        }
    }
    free(buf);
    sf_close(sf);
    return 0;
}

/* Float WAV for the wire signal: sample values can exceed 1.0 (Opus overshoot),
 * and clipping them would hide real channel behaviour from analysis. */
static int wav_write_mono_float(const char *path, const float *v, size_t n)
{
    SF_INFO info;
    memset(&info, 0, sizeof info);
    info.samplerate = SQ_SR;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_FLOAT;
    SNDFILE *sf = sf_open(path, SFM_WRITE, &info);
    if (!sf) {
        fprintf(stderr, "squawk: cannot write %s: %s\n", path, sf_strerror(NULL));
        return -1;
    }
    sf_writef_float(sf, v, (sf_count_t)n);
    sf_close(sf);
    return 0;
}

static int wav_write_mono(const char *path, const float *v, size_t n)
{
    SF_INFO info;
    memset(&info, 0, sizeof info);
    info.samplerate = SQ_SR;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE *sf = sf_open(path, SFM_WRITE, &info);
    if (!sf) {
        fprintf(stderr, "squawk: cannot write %s: %s\n", path, sf_strerror(NULL));
        return -1;
    }
    sf_writef_float(sf, v, (sf_count_t)n);
    sf_close(sf);
    return 0;
}

/* --------------------------------------------------------------------- key */

static const uint8_t DEFAULT_KEY[SQ_KEY_LEN] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
};

static int get_key(const sq_config *cfg, uint8_t key[SQ_KEY_LEN])
{
    if (!cfg->key_hex) {
        memcpy(key, DEFAULT_KEY, SQ_KEY_LEN);
        return 0;
    }
    if (sq_hex_decode(cfg->key_hex, key, SQ_KEY_LEN) != SQ_KEY_LEN) {
        fprintf(stderr, "squawk: --key must be exactly 32 hex characters\n");
        return -1;
    }
    return 0;
}

/* --------------------------------------------------------------------- sim */

static int cmd_sim(const sq_config *cfg, const char *inpath, const char *outpath,
                   const char *wirepath, bool handshake, uint32_t session)
{
    int rc = 1;
    fbuf in = {0}, tx = {0}, out = {0};
    bbuf rxbytes = {0};
    block_list blocks = {0};
    uint8_t *packets = NULL, *wire = NULL, *payload = NULL;
    sq_codec *codec = NULL;
    sq_phy *phy = NULL;
    sq_link *link = NULL;
    sq_outer *outer = NULL;

    if (wav_read_mono(inpath, &in) || in.n == 0) {
        fprintf(stderr, "squawk: input is empty or unreadable\n");
        goto done;
    }

    codec = sq_codec_create(cfg->opus_bitrate);
    if (!codec) { fprintf(stderr, "squawk: codec init failed\n"); goto done; }
    int pkt = sq_codec_packet_size(codec);
    if (pkt <= 0) { fprintf(stderr, "squawk: bad packet size\n"); goto done; }

    int ppb = cfg->block_ms / SQ_FRAME_MS;
    if (ppb < 1) ppb = 1;
    if (ppb > 200) ppb = 200;

    size_t nframes = (in.n + SQ_FRAME - 1) / SQ_FRAME;
    if (nframes == 0) nframes = 1;
    packets = malloc(nframes * (size_t)pkt);
    if (!packets) goto done;

    /* inner Opus encode */
    for (size_t i = 0; i < nframes; i++) {
        float pcm[SQ_FRAME] = {0};
        size_t off = i * SQ_FRAME;
        size_t n = in.n > off ? in.n - off : 0;
        if (n > SQ_FRAME) n = SQ_FRAME;
        if (n) memcpy(pcm, in.v + off, n * sizeof(float));
        int len = sq_codec_encode(codec, pcm, packets + i * (size_t)pkt, (size_t)pkt);
        if (len != pkt) {
            fprintf(stderr, "squawk: opus packet size mismatch (%d != %d)\n", len, pkt);
            goto done;
        }
    }

    /* PHY + link TX */
    phy = sq_phy_create(cfg->baud, cfg->mark_hz, cfg->space_hz, cfg->amplitude);
    if (!phy) { fprintf(stderr, "squawk: phy init failed\n"); goto done; }
    if (sq_phy_tx_set_sink(phy, pcm_sink_cb, &tx) != SQ_OK) goto done;

    if (handshake) {
        /* authentic dial-up preamble. Use DTMF '9' (852/1477 Hz): '0' would be
         * 941 Hz, too close to the V.21 mark at 980 Hz, and would fake frames. */
        sq_tone_silence(pcm_sink_cb, &tx, 50);
        sq_tone_dtmf(pcm_sink_cb, &tx, '9', 250);
        sq_tone_silence(pcm_sink_cb, &tx, 100);
        sq_tone_pure(pcm_sink_cb, &tx, 2100.0f, 500, 0.5f);
        sq_tone_ansam(pcm_sink_cb, &tx, 900);
        sq_tone_silence(pcm_sink_cb, &tx, 100);

        /* mark-tone leader gives the receiver a clean acquisition edge */
        float mark = cfg->mark_hz > 0 ? cfg->mark_hz : cfg->baud / 2.0f + 600;
        sq_tone_pure(pcm_sink_cb, &tx, mark, 300, cfg->amplitude);
    }

    uint8_t key[SQ_KEY_LEN];
    if (get_key(cfg, key)) goto done;
    link = sq_link_create(key, session);
    if (!link) { fprintf(stderr, "squawk: link init failed\n"); goto done; }

    wire = malloc(SQ_LINK_MAX);
    payload = malloc(SQ_MAX_BLOCK);
    if (!wire || !payload) goto done;

    size_t txbytes = 0;
    uint16_t bidx = 0;
    for (size_t p = 0; p < nframes; p += (size_t)ppb) {
        size_t cnt = nframes - p;
        if (cnt > (size_t)ppb) cnt = (size_t)ppb;
        size_t plen = 4 + cnt * (size_t)pkt;
        if (plen > SQ_MAX_BLOCK) { fprintf(stderr, "squawk: block too large\n"); goto done; }
        payload[0] = (uint8_t)(bidx >> 8);
        payload[1] = (uint8_t)bidx;
        payload[2] = (uint8_t)(cnt >> 8);
        payload[3] = (uint8_t)cnt;
        memcpy(payload + 4, packets + p * (size_t)pkt, cnt * (size_t)pkt);

        int wlen = sq_link_encode(link, SQ_FRAME_DATA, payload, plen, wire, SQ_LINK_MAX);
        if (wlen < 0) { fprintf(stderr, "squawk: link encode failed\n"); goto done; }
        if (sq_phy_tx_bytes(phy, wire, (size_t)wlen) != SQ_OK) {
            fprintf(stderr, "squawk: phy tx failed\n");
            goto done;
        }
        txbytes += (size_t)wlen;
        bidx++;
    }
    if (sq_phy_tx_flush(phy) != SQ_OK) goto done;

    /* optional outer voice codec damage */
    if (cfg->outer_kbps > 0) {
        while (tx.n % SQ_FRAME)
            if (fbuf_push(&tx, (float[]){0}, 1)) goto done;
        outer = sq_outer_create(cfg->outer_kbps);
        if (!outer) { fprintf(stderr, "squawk: outer codec init failed\n"); goto done; }
        float tmp[SQ_FRAME];
        for (size_t i = 0; i < tx.n; i += SQ_FRAME) {
            if (sq_outer_process(outer, tx.v + i, tmp) != SQ_FRAME) {
                fprintf(stderr, "squawk: outer codec failed\n");
                goto done;
            }
            memcpy(tx.v + i, tmp, sizeof tmp);
        }
    }

    if (wirepath && wav_write_mono_float(wirepath, tx.v, tx.n)) goto done;

    /* PHY RX */
    if (sq_phy_rx_set_sink(phy, byte_sink_cb, &rxbytes) != SQ_OK) goto done;
    for (size_t i = 0; i < tx.n; i += SQ_FRAME) {
        size_t n = tx.n - i;
        if (n > SQ_FRAME) n = SQ_FRAME;
        if (sq_phy_rx_push(phy, tx.v + i, n) != SQ_OK) goto done;
    }

    /* framing / decrypt */
    sq_link_feed(link, frame_cb, &blocks, rxbytes.v, rxbytes.n);

    /* decode received blocks, concealing gaps */
    uint32_t expect = 0;
    size_t plc = 0, got_packets = 0;
    for (size_t bi = 0; bi < blocks.n; bi++) {
        rx_block *b = &blocks.v[bi];
        if (b->idx < expect)
            continue; /* duplicate / old */
        if (b->idx > expect) {
            size_t lost = (size_t)(b->idx - expect) * (size_t)ppb;
            for (size_t k = 0; k < lost; k++) {
                float pcm[SQ_FRAME];
                if (sq_codec_decode(codec, NULL, 0, pcm) != SQ_FRAME) break;
                if (fbuf_push(&out, pcm, SQ_FRAME)) goto done;
                plc++;
            }
        }
        size_t usable = b->len / (size_t)pkt;
        if (usable > b->count) usable = b->count;
        for (size_t k = 0; k < usable; k++) {
            float pcm[SQ_FRAME];
            int got = sq_codec_decode(codec, b->data + k * (size_t)pkt, (size_t)pkt, pcm);
            if (got != SQ_FRAME) {
                if (sq_codec_decode(codec, NULL, 0, pcm) != SQ_FRAME) break;
                plc++;
            }
            if (fbuf_push(&out, pcm, SQ_FRAME)) goto done;
            got_packets++;
        }
        expect = (uint32_t)b->idx + 1;
    }

    if (blocks.n == 0) {
        fprintf(stderr, "squawk: no frames decoded (channel too damaged?)\n");
        goto done;
    }
    if (wav_write_mono(outpath, out.v, out.n)) goto done;

    printf("input      : %.2f s (%zu samples)\n", (double)in.n / SQ_SR, in.n);
    printf("codec      : opus %d bps, %d B/packet, block %d ms (%d packets)\n",
           cfg->opus_bitrate, pkt, cfg->block_ms, ppb);
    printf("phy        : baud %d, mark %.0f Hz, space %.0f Hz, amp %.2f\n",
           cfg->baud,
           cfg->mark_hz > 0 ? cfg->mark_hz : cfg->baud / 2.0f + 600,
           cfg->space_hz > 0 ? cfg->space_hz : (cfg->baud / 2.0f + 600) + cfg->baud * 5.0f / 6.0f,
           cfg->amplitude);
    printf("wire       : %zu bytes, %.2f s of audio%s\n", txbytes,
           (double)tx.n / SQ_SR, cfg->outer_kbps ? " (after outer codec)" : "");
    printf("rx         : %zu bytes, %zu/%zu blocks, %zu packets, %zu PLC frames\n",
           rxbytes.n, blocks.n, nframes / (size_t)ppb + (nframes % (size_t)ppb ? 1 : 0),
           got_packets, plc);
    printf("output     : %.2f s -> %s\n", (double)out.n / SQ_SR, outpath);
    rc = 0;

done:
    sq_outer_destroy(outer);
    sq_link_destroy(link);
    sq_phy_destroy(phy);
    sq_codec_destroy(codec);
    free(packets); free(wire); free(payload);
    blocks_free(&blocks);
    bbuf_free(&rxbytes);
    fbuf_free(&out); fbuf_free(&tx); fbuf_free(&in);
    return rc;
}

/* -------------------------------------------------------------------- main */

static void usage(void)
{
    printf(
        "squawk - encrypted Opus over an audio FSK modem\n"
        "\n"
        "usage: squawk <command> [options]\n"
        "\n"
        "commands:\n"
        "  sim      run the file-based end-to-end pipeline\n"
        "  run      live encrypted voice over a call/audio bridge\n"
        "  keygen   print a random 128-bit key (hex)\n"
        "  help     this message\n"
        "\n"
        "sim options:\n"
        "  -i, --in FILE          input speech WAV (48 kHz mono/stereo)\n"
        "  -o, --out FILE         decoded output WAV\n"
        "  -w, --wire-out FILE    also write the modem audio that goes on the wire\n"
        "  -b, --baud N           FSK baud rate (default 2400)\n"
        "  -M, --mark HZ          mark frequency (default derived)\n"
        "  -S, --space HZ         space frequency (default derived)\n"
        "  -a, --amp F            TX amplitude 0..1 (default 0.9)\n"
        "  -O, --opus-bitrate B   inner Opus bitrate (default 6000)\n"
        "  -X, --outer-kbps K     simulate a K kbps outer voice codec\n"
        "  -B, --block-ms MS      AEAD block size in ms (default 500)\n"
        "  -k, --key HEX          128-bit key as 32 hex chars\n"
        "  -s, --session N        session id (default 0x5A17C0DE)\n"
        "  -H, --handshake        prepend DTMF/2100/ANSam dial-up preamble\n"
        "  -v, --verbose\n");
}

extern int sq_cmd_run(int argc, char **argv);

int main(int argc, char **argv)
{
    if (argc < 2) { usage(); return 1; }

    const char *cmd = argv[1];
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
        usage();
        return 0;
    }
    if (!strcmp(cmd, "keygen")) {
        uint8_t k[SQ_KEY_LEN];
        if (sq_random(k, sizeof k)) return 1;
        for (size_t i = 0; i < sizeof k; i++) printf("%02x", k[i]);
        printf("\n");
        return 0;
    }
    if (!strcmp(cmd, "run"))
        return sq_cmd_run(argc, argv);
    if (strcmp(cmd, "sim")) {
        fprintf(stderr, "squawk: unknown command '%s'\n", cmd);
        usage();
        return 1;
    }

    sq_config cfg;
    sq_config_defaults(&cfg);
    const char *inpath = NULL, *outpath = NULL, *wirepath = NULL;
    uint32_t session = 0x5A17C0DEu;
    bool handshake = false;

    static const struct option opts[] = {
        {"in", required_argument, 0, 'i'},
        {"out", required_argument, 0, 'o'},
        {"wire-out", required_argument, 0, 'w'},
        {"baud", required_argument, 0, 'b'},
        {"mark", required_argument, 0, 'M'},
        {"space", required_argument, 0, 'S'},
        {"amp", required_argument, 0, 'a'},
        {"opus-bitrate", required_argument, 0, 'O'},
        {"outer-kbps", required_argument, 0, 'X'},
        {"block-ms", required_argument, 0, 'B'},
        {"key", required_argument, 0, 'k'},
        {"session", required_argument, 0, 's'},
        {"handshake", no_argument, 0, 'H'},
        {"verbose", no_argument, 0, 'v'},
        {0, 0, 0, 0}
    };

    optind = 2;
    int c;
    while ((c = getopt_long(argc, argv, "i:o:w:b:M:S:a:O:X:B:k:s:Hv", opts, NULL)) != -1) {
        switch (c) {
        case 'i': inpath = optarg; break;
        case 'o': outpath = optarg; break;
        case 'w': wirepath = optarg; break;
        case 'b': cfg.baud = atoi(optarg); break;
        case 'M': cfg.mark_hz = (float)atof(optarg); break;
        case 'S': cfg.space_hz = (float)atof(optarg); break;
        case 'a': cfg.amplitude = (float)atof(optarg); break;
        case 'O': cfg.opus_bitrate = atoi(optarg); break;
        case 'X': cfg.outer_kbps = atoi(optarg); break;
        case 'B': cfg.block_ms = atoi(optarg); break;
        case 'k': cfg.key_hex = optarg; break;
        case 's': session = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'H': handshake = true; break;
        case 'v': cfg.verbose = true; break;
        default: usage(); return 1;
        }
    }

    if (!inpath || !outpath) {
        fprintf(stderr, "squawk: sim needs --in and --out\n");
        return 1;
    }
    if (cfg.baud <= 0) cfg.baud = 2400;
    if (cfg.amplitude <= 0 || cfg.amplitude > 1.0f) cfg.amplitude = 0.9f;
    if (cfg.opus_bitrate < 500) cfg.opus_bitrate = 500;
    if (cfg.block_ms < 20) cfg.block_ms = 20;

    return cmd_sim(&cfg, inpath, outpath, wirepath, handshake, session);
}
