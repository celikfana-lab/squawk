# P1 report — squawk v0.1

Date: 2026-10-29. Status: **P1 complete; file-based pipeline verified end to end.**

## Delivered

| File | Owner | Contents |
|---|---|---|
| `src/phy/phy.c`, `src/phy/tones.c` | phy-dev | FSK modem byte↔PCM, continuous-phase TX, RX with carrier detect and acquisition squelch; DTMF/pure/ANSam tones |
| `vendor/minimodem/fsk.c`, `fsk.h` | phy-dev | minimodem 0.24 FSK core, vendored verbatim (GPL-3, md5-verified) |
| `src/link/link.c` | link-dev | `SQ` wire frames, AES-128-GCM, CRC-16, replay rejection, streaming resync scanner |
| `src/crypto/crypto.c` | link-dev | AES-128-GCM, SHA-256, HKDF-SHA256, X25519 |
| `src/codec/codec.c` | audio-dev | Opus 48 kHz mono, 20 ms CBR, PLC |
| `src/audio/audio.c` | audio-dev | PulseAudio capture/playback, `pactl` virtual mic/sink, drain |
| `src/main.c`, `src/outercodec.c` | Lead | CLI, file-based end-to-end pipeline, outer voice-codec simulator |
| `tests/` | all | 75 PHY checks, 32 link/crypto checks, 10 audio checks, 5-profile E2E |

## Wire format (link layer)

```
'S' 'Q' | type(1) | seq(4 BE) | len(2 BE) | AES-128-GCM ciphertext(len+16 tag) | CRC-16(2 BE)
nonce = session_id(4 BE) || seq(8 BE);  AAD = 9-byte header
```

Inner block payload: `block_index(2 BE) | packet_count(2 BE) | Opus packets`,
one AEAD block per 500 ms by default.

## Verification

Unit tests (explicit gcc, all exit 0):

| suite | result |
|---|---|
| `tests/test_phy.c` | 75 PASS / 0 FAIL |
| `tests/test_link.c` | 32 PASS / 0 FAIL |
| `tests/test_audio.c` | 10 PASS / 0 FAIL |

PHY coverage of note: 1000 random bytes byte-exact at 1200 / 2400 / 300-baud V.21
on a clean channel; in-memory libopus 64 kbps CBR between TX and RX gives
**BER 0.0000 at 1200 and 2400 baud**, with and without the handshake preamble and
300 ms mark leader; DTMF/ANSam spectra verified (2100 Hz carrier, 2085/2115 Hz
15 Hz sidebands, 450 ms phase reversal).

End-to-end `tests/test_e2e.sh` (4 s synthetic speech, 0 PLC frames everywhere):

| inner Opus | baud | outer Opus | wire audio | RX |
|---|---|---|---|---|
| 800 bps | 1200 | 64 kbps | 5.62 s | 8/8 blocks |
| 1200 bps | 2400 | 64 kbps | 3.74 s | 8/8 blocks |
| 1200 bps | 2400 | clean | 3.73 s | 8/8 blocks |
| 1200 bps | 2400 | clean + dial-up handshake | 5.93 s | 8/8 blocks, 35 preamble garbage bytes skipped |
| 3000 bps | 4800 | 96 kbps | 4.06 s | 8/8 blocks |
| 5000 bps | 9600 | 96 kbps | 3.18 s | 8/8 blocks |
| 6000 bps | 12000 | 128 kbps | 2.92 s | 8/8 blocks |

## Bugs found during integration (and fixed)

1. **`include/link.h` was not self-contained** — used `SQ_KEY_LEN` without
   including `crypto.h`. Fixed (Lead-owned header).
2. **PHY TX reset the sine phase on every bit.** At 2400 baud each bit is 20
   samples, so this is a broadband click train; the real voice codec shreds it.
   Measured: our 2400 baud through 64 kbps Opus = BER 0.89, while 1200 baud
   (40 samples/bit) = BER 0.0000, and minimodem's own phase-continuous TX =
   BER 0.0000. Fixed with a continuous phase accumulator; regression test added
   (in-memory Opus, 64 kbps, 1200 + 2400 baud).
3. **Diagnostic artifact, not a code bug:** converting the outer-codec output to
   PCM-16 WAV clipped Opus overshoot (>1.0) and made the channel look dead. The
   P0 tool now writes float WAV again; `--wire-out` is float as well.

## Known limitations / next milestone (P2)

- **No live mode yet.** `src/audio` capture/playback and virtual devices are
  implemented and unit-tested, but there is no `squawk run` command wiring
  mic↔virtual mic↔modem↔speaker. That is the next step.
- **No discovery/handshake state machine yet.** X25519/HKDF primitives are
  implemented and tested; the beacon (V.21 burst announcing peer ID + public
  key) and session establishment are not wired into the link.
- **No automatic rate negotiation yet.** `--baud`/`--opus-bitrate` are manual;
  the plan is to probe 2400/4800/9600/12000 and lock the highest rate that
  passes CRC, like a real modem.
- **Half-duplex / TDD not implemented.** A voice call is one shared channel;
  simultaneous TX collides.
- Preamble handling relies on the link scanner skipping leading garbage; no
  payload corruption was observed.
- Acquisition squelch is tuned on clean streams; real Discord/phone paths with
  Krisp enabled will be much worse (noise suppression must be off).
- 4800 baud @ 96 kbps is not real-time (wire 4.06 s for 4 s speech); 2400 @ 64k
  is marginal (3.74 s). 9600/12000 have headroom.

## Reproduce

```
cd squawk && make
bash tests/test_e2e.sh
./bin/squawk sim --in tests/… --out /tmp/out.wav --baud 2400 --opus-bitrate 1200 --outer-kbps 64
```
