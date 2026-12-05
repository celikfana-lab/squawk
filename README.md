# squawk

A C ELF that carries encrypted Opus speech over a voice call as an audio FSK
modem, with discovery beacons, an X25519 handshake, hijack-mode virtual audio,
and a reliable block stream.

**Status: v1.3 / VoIP-VoLTE dial preamble + client identity exchange.** One command now takes over the mic and program
audio (`--hijack --steal-default`), two instances discover each other and
handshake over the audio channel, and speech is carried as ACKed/reordered
AES-GCM blocks with PLC concealment.

## What works

| Module | State |
|---|---|
| `src/beacon/` | "BK" beacons (peer id, X25519 pubkey, nonce, max baud, name), HELLO/CONFIRM handshake, HKDF session key, lost-CONFIRM recovery (re-CONFIRM on duplicate HELLO, 1 s rate limit) |
| `src/stream/` | reliable block stream: 16-block TX cache, cumulative ACK + 32-bit bitmap, retransmit with retry budget, reorder buffer, gap reporting |
| `src/run.c` | live engine: 1200-baud control → negotiated-baud data, half-duplex turns, flow control, asymmetric watchdog, `--hijack`/`--steal-default`, WAV test hooks |
| `src/live/` | four-stream PulseAudio bridge (mic, speaker, call_out, call_in monitors) |
| `src/phy/` | minimodem FSK core, continuous-phase TX, `tx_drain()`, RX end-of-burst fix |
| `src/link/` `src/crypto/` `src/codec/` `src/audio/` | AES-GCM frames, X25519/HKDF, Opus 20 ms CBR + PLC, Pulse I/O + virtual devices |

## Build

```
make            # -> bin/squawk
```

Dependencies: libopus, libsndfile, fftw3f, libpulse-simple, libcrypto.
Local dev headers on this machine: `/tmp/dsh-deps/prefix` (adjust `DEPS=`).

## One-command hijack

```
./bin/squawk run --role a --hijack --steal-default
```

This creates `squawk_sink` + `squawk_mic` (apps' new microphone) and
`squawk_prog` (apps' new speaker), makes them the PulseAudio defaults, and
restores the previous defaults and removes the devices on exit. Optional
overrides: `--mic`, `--speaker`, `--call-out`, `--call-in`, `--max-baud`,
`--opus-bitrate`, `--duration`.

Without `--steal-default`, `--hijack` only creates the devices and routes
squawk through them; route apps manually in `pavucontrol`.

## Two-endpoint manual setup

```
./bin/squawk run --role a --call-out squawk_sink --call-in squawk_prog.monitor \
    --mic "alsa_input.…" --speaker "alsa_output.…"
./bin/squawk run --role b ...   # same, other side
```

## Demo: two clients, handshake + Morse

`demo/` contains audio captured from a real two-client session (virtual call
buses): `client_a.wav` is A's uplink (handshake + Morse carried as encrypted
Opus over the modem), `client_b.wav` is B's uplink (handshake replies + ACKs),
and `morse_heard_clean.wav` is the listener's decoded Morse.

```
TEXT="SOS SQUAWK" bash tests/make_demo.sh     # regenerate
```

Each call now also ends with a **teardown handshake**: plaintext `BY` metadata
frames (session id, duration, baud, opus, block counts, PLC, retransmits, end
reason), then raw Morse `GOODBYE` on the audio channel, then `SK` frames. The
demo's `client_a.wav` ends with the unmistakable `GOODBYE`; the listener logs
and prints the peer's metadata.

See `demo/README.md` for the file map and decode results.

## Demo: full scripted call (A beacons, B joins, 16 KiB transfer, goodbye)

`demo/call/` is a complete two-endpoint call generated with squawk's real
modem stack: A beacons alone from t=0, B joins at t=10 s, handshake, a random
16 KiB file is transferred at 9600 baud continuously (no silent gaps, ~900 B/s)
and SHA-256 verified, then A sends metadata plus raw Morse `GOODBYE` and SK
while B listens; both close at 38.9 s.

```
bash tests/make_call_demo.sh        # real-time, ~61 s
```

Files: `call_a.wav`, `call_b.wav` (each side's uplink audio), `call_a.log`,
`call_b.log`, `call_both.log`, `random_16k.bin`, `received_16k.bin`.
See `demo/call/README.md`.

## Tests

```
bash tests/test_hijack.sh     # virtual devices + defaults takeover/restore
DUR=20 bash tests/test_live_e2e.sh                 # 2400 baud / 1200 bps
DUR=20 MAXBAUD=9600 OPUS=3000 bash tests/test_live_e2e.sh   # higher-rate profile
bash tests/test_e2e.sh        # file-based, 5 channel profiles
```

## Measured results (P3)

Unit: **442 checks, 0 FAIL** — PHY 100, link/crypto 32, codec/audio 10,
beacon 175, live 13, stream 112. `test_e2e.sh` PASS, `test_hijack.sh` PASS,
`test_live_e2e.sh` PASS.

P5 replaced turn-based half-duplex with **continuous full-duplex streaming**
(separate uplink/downlink, ACKs in every frame, silent side keeps its uplink
busy). P6 removed the remaining start-alignment loss: a side now waits until
it hears the peer before streaming speech.

Live two-process steady state (30-40 s runs), decoded speech at the far end:

| profile | 30 s run | 40 s run |
|---|---|---|
| 2400 baud / opus 1200 (64 kbps safe) | 13.9 s | — |
| **4800 baud / opus 2000 (96 kbps+)** | **17.1 s** | **25.8 s** |
| 9600 baud / opus 3000 | 9.5 s (RX gaps) | — |

Details in `docs/P6-REPORT.md`; real-call procedure in `docs/REAL-CALL.md`.

## Known limitations / next (P4)

- Handshake still takes ~6-9 s (1200-baud control frames); it is the largest
  fixed cost in short calls.
- 9600 baud underperforms (RX gaps) because a 500 ms block is only ~0.12 s of
  wire; needs per-rate pacing (repeat frames or longer blocks).
- Retransmissions are deprioritised (fresh audio wins); ARQ remains available.
- No active rate probing; rate is `min(our --max-baud, peer max)`.
- Real Discord/phone validation is documented but not yet executed here.
- `--steal-default` restores defaults only if both old defaults were readable.

## Layout

```
include/        frozen interface contract
src/beacon/     discovery + X25519 handshake
src/stream/     reliable block stream (ACK/retransmit/reorder)
src/run.c       live engine (TDD, flow control, hijack, file test hooks)
src/live/       four-stream PulseAudio bridge
src/phy/        FSK PHY + dial-up tones
src/link/       wire frames, replay protection, resync scanner
src/crypto/     AES-128-GCM, HKDF-SHA256, X25519
src/codec/      Opus 20 ms CBR + PLC
src/audio/      PulseAudio I/O + virtual device setup
vendor/minimodem/  GPL-3 FSK core (fsk.c/fsk.h, verbatim)
tests/          unit + end-to-end tests
docs/           P1-P6 reports, real-call checklist
```

## License

GPL-3.0-or-later. `vendor/minimodem` is GPL-3 (Kamal Mostafa et al.);
linking it makes the resulting binary GPL-3.
