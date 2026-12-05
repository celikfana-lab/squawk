# P5 report — squawk v0.5 (full-duplex rewrite)

Date: 2026-10-29. Status: **P5 complete.** The turn-based half-duplex protocol
was replaced with continuous full-duplex streaming. Live decoded audio rose
from 4.5 s to a stable **6.06 s per 20 s run** (P3 was 3.5–4.0 s).

## The structural insight

A voice call has **separate uplink and downlink streams** — your mic goes up,
the remote audio comes down. The two directions do not share a wire, so there
was never anything to arbitrate. The P2–P4 token/turn/watchdog machinery was
solving a problem that only existed because I modelled a single shared bus.

P5 therefore deletes the TDD protocol in data mode:

- both ends transmit whenever they have something to send (and keep their
  uplink busy otherwise);
- ACKs are piggybacked in every frame (unchanged header);
- no tokens, no MORE handoff, no watchdog retakes, no turn timeouts.

## Measured diagnosis (why earlier attempts failed)

| Experiment | Result |
|---|---|
| Short bursts (38 B) through the PHY in isolation | **5/5 decode** — the PHY is fine |
| Same short ACK bursts in the live path | **~1/13 decoded** — isolated bursts after silence were not acquired |
| Continuous ACK uplink (no gaps) | peer RX locks: initiator rx frames **1 → 37** |
| Retransmission-first scheduling | retransmits starve fresh audio (sent 7 new / 11 retrans; 3.0 s decoded) |
| **Fresh-audio priority** (skip retransmits) | **6.06 s decoded** |

Two fixes made the difference:
1. **Keep the uplink continuously busy.** When a side has no speech it sends
   back-to-back ACK frames instead of one burst every 300 ms. A gap-free modem
   stream keeps the peer's RX locked.
2. **Never let retransmissions crowd out new speech.** In real-time playout a
   late retransmit is usually wasted; the pump now looks past retransmit
   candidates and sends fresh audio. PLC conceals any loss.

Also kept from P4: speech-gated TX (silence is never encoded/transmitted),
mark-tone leaders after idle, and a larger playback pre-roll to cut startup.

## Measured results (live two-process, 20 s, virtual call buses)

| Version | Decoded speech |
|---|---|
| P3 (turn-based) | 3.5–4.0 s |
| P4 (turn-based + VAD) | 4.5 s |
| P5 continuous duplex (retransmit-first) | 3.0 s |
| **P5 final (continuous + continuous ACK uplink + fresh-audio priority)** | **6.06 s, stable** |

The 9600-baud profile measured *worse* (2.9 s) with the current pacing; 2400
baud is the sweet spot for this implementation.

Remaining gap: ~30 % of sent blocks are still lost (RX gaps under continuous
traffic); handshake still takes ~7 s of the 20 s run. Both are the next targets.

## Verification

```
cd squawk && make
# 100 phy + 32 link + 10 audio + 175 beacon + 13 live + 112 stream = 442 PASS, 0 FAIL
bash tests/test_e2e.sh      # PASS
bash tests/test_hijack.sh   # PASS
DUR=20 bash tests/test_live_e2e.sh   # PASS, 6.06 s decoded
```

## Next (P6)

1. Handshake speed: 2400-baud control with better framing, or a shorter control
   frame (the X25519 pubkey is 32 of the 68 bytes).
2. RX gap reduction under continuous traffic: reorder/playout tuning, maybe
   adaptive ACK duty.
3. Adaptive baud: at 9600 the current pacing underperforms; needs per-rate
   pacing (frames are shorter than the mic fill interval).
4. Real-call validation: Discord/phone with noise suppression off, and the
   `--hijack` route end to end.
