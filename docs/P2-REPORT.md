# P2 report — squawk v0.2 (live + discovery)

Date: 2026-10-29. Status: **P2 complete.** Two squawk processes discover each
other over an audio bus, complete an X25519 handshake, and stream encrypted
Opus speech in both directions through a half-duplex FSK link.

## Delivered

| File | Owner | Contents |
|---|---|---|
| `include/beacon.h`, `src/beacon/beacon.c` | beacon-dev | 68-byte "BK" control frames, retransmit state machine, X25519 + HKDF-SHA256 session key, SHA-256 session id, AES-128-GCM CONFIRM over the transcript, baud negotiation, byte-stream resync |
| `include/live.h`, `src/live/live.c` | live-dev | four-stream PulseAudio bridge (mic, speaker, call_out, call_in), fail-fast device errors, drain/close |
| `src/run.c` | Lead | live engine: 1200-baud control phase → negotiated data phase, half-duplex turns, MORE flag, flow control, asymmetric watchdog, WAV mic/speaker test hooks |
| `include/phy.h`, `src/phy/phy.c` | phy-dev | `sq_phy_tx_drain()` (flush partial 20 ms chunk without silence) and RX end-of-burst frame fix |
| `tests/test_beacon.c`, `tests/test_live.c`, `tests/test_live_e2e.sh` | all | 151 + 13 headless checks and a two-process live E2E |

## Protocol

Control (plaintext, 1200 baud Bell202, 68-byte frames):

```
"BK" | ver=1 | type | peer_id(8) | X25519 pub(32) | nonce(8) | baud(2) | name(12) | crc16(2)
BEACON (initiator) -> HELLO (responder) -> CONFIRM (initiator, GCM tag over BEACON||HELLO)
key = HKDF-SHA256(salt=nonce_i||nonce_r, ikm=X25519(shared), info="squawk-v1-session", 16 B)
session id = first 4 bytes of SHA-256(transcript)
negotiated baud = min(initiator max, responder max), clamped 300..12000
```

Data (encrypted, negotiated baud):

```
SQ | DATA | seq | len | AES-128-GCM( block_index(2) | packet_count(2) | flags(1) | opus packets )
flags bit 0 = MORE: another block follows immediately, do not take the turn yet
```

Half duplex: exactly one side holds the turn. A turn is up to 4 AEAD blocks
(2 s of speech). The MORE flag ends the turn. An empty block passes the turn
when the holder has nothing to say.

## Verification

| Suite | Result |
|---|---|
| `tests/test_phy.c` | 100 PASS / 0 FAIL |
| `tests/test_link.c` | 32 PASS / 0 FAIL |
| `tests/test_audio.c` | 10 PASS / 0 FAIL |
| `tests/test_beacon.c` | 151 PASS / 0 FAIL |
| `tests/test_live.c` | 13 PASS / 0 FAIL |
| `tests/test_e2e.sh` (file, 5 profiles) | PASS |
| `tests/test_live_e2e.sh` (2 processes) | PASS |

The live E2E creates two null-sink "call buses", runs A as initiator and B as
responder with `--max-baud 2400 --opus-bitrate 1200`, injects a 4 s speech WAV
looping on A's microphone, and records B's decoded output. Repeat runs: B
recorded 4.9-5.4 s of speech in a 20 s run (rms 0.145, peak 1.0), both sides
ESTABLISHED and in DATA mode, `plc=0` at the packet level.

## Bugs found and fixed during integration

1. **PHY TX lost the last byte of every frame.** TX chunked at 960 samples and
   held the partial tail, so a 68-byte control frame delivered only 67 bytes;
   the handshake could never complete. Added `sq_phy_tx_drain()`. While fixing
   it, phy-dev also found minimodem's RX loop needs `expect+overscan` samples
   and could not decode the final frame of an exactly-sized burst; added a
   narrow step-1 end-of-burst frame scan with a strict confidence gate.
2. **Startup deadlock on monitor sources.** Both peers opened capture first;
   a monitor of an idle null sink delivers nothing, so both blocked forever.
   Fixed with a short playback pre-roll before the loop.
3. **WirePlumber persists per-node mute** and re-applies it ~200 ms after a
   null sink appears, silently muting the monitor. The live test and E2E
   harness now unmute/verify their own virtual devices after creation.
4. **TDD flow control.** Generating a new turn while previous modem audio was
   still queued caused multi-second backlogs and collisions. Now a turn is only
   generated when the TX queue is empty; the MAX MORE flag sends up to 4 blocks
   per turn; watchdog recovery is asymmetric (initiator 2.5 s, responder 3.5 s)
   so both sides do not retake the turn simultaneously.

## Known limitations / next milestone (P3)

- Throughput at 2400 baud / 1200 bps Opus is roughly real-time but block loss
  during recovery means the far end records ~25% of wall time as speech.
  Options: 4-block turns are already in; better ARQ/retransmit; 4800 baud when
  the outer codec allows it.
- No active rate probing/fallback: the negotiated rate is the min of both
  sides' `--max-baud`, with no measurement.
- `run` needs explicit device names; no one-command `--hijack` preset yet
  (auto-create `squawk_sink`/`squawk_mic`, optionally set as defaults).
- Turn latency ~1-2 s; suitable for walkie-talkie style use, not full duplex.
- Beacon cadence is 1 s and a lost frame costs a second.

## Reproduce

```
cd squawk && make
bash tests/test_e2e.sh
DUR=20 bash tests/test_live_e2e.sh
```
