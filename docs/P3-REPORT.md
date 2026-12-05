# P3 report — squawk v0.3 (hijack + reliability)

Date: 2026-10-29. Status: **P3 complete.** One-command audio hijack, a reliable
ACK/retransmit/reorder block stream, and lost-CONFIRM handshake recovery are in
and verified.

## Delivered

| File | Owner | Contents |
|---|---|---|
| `src/run.c` | Lead | `--hijack` / `--steal-default` preset (creates `squawk_sink`+`squawk_mic`+`squawk_prog`, takes defaults, restores them on exit); 11-byte data header with ACK fields; retransmit-first turns; reorder playout with PLC gaps; data-start latency guard; idle turn passing; asymmetric watchdog |
| `include/stream.h`, `src/stream/stream.c` | stream-dev | 16-block TX cache, cumulative ACK + 32-bit bitmap, retransmit with retry budget, 32-slot reorder buffer, gap reporting, stats |
| `src/beacon/beacon.c` | beacon-dev | ESTABLISHED initiator re-emits the cached CONFIRM when the identical HELLO is retransmitted (900 ms rate limit); differing HELLOs ignored; keys never re-derived |
| `tests/test_stream.c`, `tests/test_hijack.sh` | stream-dev / Lead | 112 stream checks; device + default takeover/restore test |

### Data frame header (encrypted payload)

```
idx(2 BE) | count(2 BE) | flags(1) | ack_base(2 BE) | ack_bitmap(4 BE) | packets
flags bit0 = MORE (another block follows in this turn)
ack_base/ack_bitmap = receiver's cumulative + bitmap ACK, piggybacked on every frame
idx = 0xFFFF, count = 0  -> pure ACK / turn-pass frame
```

`--hijack` routes:

```
mic (real) --opus/aes/fsK--> squawk_sink (monitor = squawk_mic)  -> call app's microphone
call app output -> squawk_prog (default sink) --fsK/aes/opus--> speaker (real)
```

`--steal-default` sets default source = `squawk_mic`, default sink =
`squawk_prog`, and restores the previous names + unloads the devices on exit.

## Verification

| Suite | Result |
|---|---|
| `tests/test_phy.c` | 100 PASS |
| `tests/test_link.c` | 32 PASS |
| `tests/test_audio.c` | 10 PASS |
| `tests/test_beacon.c` | 175 PASS |
| `tests/test_live.c` | 13 PASS |
| `tests/test_stream.c` | 112 PASS |
| `tests/test_e2e.sh` | PASS |
| `tests/test_hijack.sh` | PASS (devices created, defaults switched, restored, devices removed) |
| `tests/test_live_e2e.sh` | PASS (2400/1200 and 9600/3000) |

Live two-process runs (20 s, headless, virtual call buses): both sides
ESTABLISHED and in DATA mode; B records **3.5–4.0 s** of decoded speech
(rms 0.13–0.21, peak ~1.0). Stats example: `stream sent=7 retrans=8 gave_up=4
rx_gaps=2`, `plc=50` frames concealed.

## Fixes made during integration

1. **Premature turn passing.** The engine passed an empty turn after 400 ms of
   silence, but a block needs 500 ms of mic audio to fill — at data start this
   stole the initiator's first turn and cost ~2.5 s. Now it waits for a full
   block (or a genuinely dry mic after 2×block+1 s).
2. **Data-start race.** The initiator now waits 1200 ms after entering data
   mode so the responder's PHY switch has landed.
3. **Lost CONFIRM stranded the responder.** The initiator ignored duplicate
   HELLOs once established; it now re-emits the cached CONFIRM (1 s rate limit),
   so the responder establishes one retransmit later.
4. **ACQUIRE/flow control.** A turn is only generated when the modem TX queue is
   empty; up to 4 blocks per turn with a MORE flag; watchdog is asymmetric
   (initiator 3.5 s, responder 4.5 s) so both sides do not retake simultaneously.

## Honest findings

- **The live link is latency-bound, not bandwidth-bound.** At 2400 baud there is
  roughly real-time capacity, but the half-duplex turn cycle (~1–2 s) and the
  1 s beacon cadence dominate total throughput; 9600 baud does not improve the
  recorded-seconds figure because the protocol, not the wire, is the limit.
- **ARQ cannot beat turn latency.** A retransmission arrives at best one turn
  later, and the reorder buffer only spans 3 blocks; retransmits therefore
  consume capacity that fresh audio needs at 2400 baud. The machinery is
  correct and unit-tested; a playout delay / retry policy is the next step
  (P4) to make it useful when the channel has slack.
- **Handshake is slow by design** (1 s BEACON/HELLO cadence at 1200 baud,
  0.57 s/frame). A 2400-baud control phase with a 0.5 s cadence should cut it
  to ~2–3 s.
- `--steal-default` restores defaults only when both old defaults were readable;
  otherwise it leaves them changed (documented).

## Next (P4)

1. Slot-clock TDD: shared epoch from the handshake, fixed 500 ms slots, no
   watchdog retakes; cuts latency and collisions.
2. 2400-baud control phase and shorter beacon cadence for a ~2–3 s handshake.
3. Playout delay + retry policy so ARQ helps when the channel has slack.
4. Active rate probing (2400/4800/9600/12000) with measured fallback.

## Reproduce

```
cd squawk && make
bash tests/test_hijack.sh
DUR=20 bash tests/test_live_e2e.sh
DUR=20 MAXBAUD=9600 OPUS=3000 bash tests/test_live_e2e.sh
```
