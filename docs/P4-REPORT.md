# P4 report — squawk v0.4 (throughput/latency tuning)

Date: 2026-10-29. Status: **P4 complete (tuning).** The live link's real
bottleneck turned out not to be bandwidth, rate, or retransmission — it is
half-duplex turn overhead plus short-burst RX acquisition. P4 measured that,
removed the silence-transmission waste, and improved the live figure from
3.5–4.0 s to a stable **4.5 s decoded per 20 s run**.

## What changed

| Change | Result |
|---|---|
| **Speech-gated TX (VAD)** in `src/run.c` | Blocks whose RMS is below `SQ_VAD_RMS` are dropped, never encoded or sent. A silent mic (the responder in tests) now sends only tiny ACK bursts instead of 500 ms silence blocks. |
| **ACK burst repetition** | A pure-ACK turn is sent as 3 back-to-back frames (MORE on the first two). Doubled the ACKs the initiator could actually decode (rx frames 3 → 6). |
| **Mark-tone leaders** | 150 ms before control frames, 300 ms at the start of each data turn, so the far-end RX can re-acquire after silence. |
| **Turn size** | Kept at 4 blocks (2 s); an 8-block variant increased queued frames but not decoded audio and raised latency, so it was reverted. |
| **Mic buffer** | Back to 2 s (4 s variant tested, reverted). |

Experiments that were measured and reverted (kept out of the final tree):

- **2400-baud control phase**: handshake was not faster (control frames were
  lost at the same rate); reverted to the more robust 1200 baud.
- **Data-phase rendezvous (READY frames)**: intended to align both sides' data
  start; measured *slower* (1.82 s vs 3.50 s decoded) because the short READY
  bursts suffered the same acquisition problem. Removed.
- **8 blocks per turn / 8 s mic buffer**: no decoded-audio gain.

## Measurements (live two-process, 20 s, virtual call buses)

| Config | Decoded speech |
|---|---|
| P3 baseline (no VAD, 4-block turns) | 3.5–4.0 s (variable) |
| P4 final (VAD + ACK bursts + leaders) | **4.5 s, stable over repeated runs** |
| VAD + rendezvous | 1.8 s (rejected) |
| VAD + 8-block turns | 3.5 s (rejected) |

Stats at 4.5 s: initiator sends ~20 frames/run, ~7 s of speech; the responder
conceals little (PLC 0), and both sides stay ESTABLISHED/in DATA.

## The finding

The link is **turn-latency-bound, not rate-bound**. At 2400 baud there is
enough raw capacity for 1200 bps Opus. What limits decoded audio is:

1. **Half-duplex turns**: each turn carries at most a few hundred ms of wire
   time before the peer must reply, and every reply costs a round trip.
2. **Short-burst RX acquisition**: the peer's ACK/keepalive bursts (38–100
   bytes after a long silence) are often not acquired by the FSK receiver,
   which forces watchdog retakes and stalls. Repeating the ACK burst helps but
   does not eliminate it.
3. **ARQ cannot fix this**: a retransmission arrives a full turn later, after
   playout has moved on. ARQ is correct (112 unit checks) but only useful when
   the turn rate is high relative to the audio rate.

## Deferred to P5 (with reasons)

- **Active rate probing** (2400/4800/9600/12000): the channel is not the limit
  at these settings; probing would not raise decoded audio. It matters once
  turn scheduling is fixed.
- **Playout delay + retry policy**: needs a jitter buffer that holds blocks for
  ~2 turns; that adds latency but would let ARQ land. Needs a stream buffer
  change.
- **Slot-clock TDD**: removes watchdog retakes and halves turn overhead; the
  right structural fix, but requires a shared epoch/explicit scheduling.

## Verification

```
cd squawk && make
# unit: 100 phy + 32 link + 10 audio + 175 beacon + 13 live + 112 stream = 442 PASS, 0 FAIL
bash tests/test_e2e.sh      # PASS
bash tests/test_hijack.sh   # PASS
DUR=20 bash tests/test_live_e2e.sh   # PASS (4.5 s decoded)
```
