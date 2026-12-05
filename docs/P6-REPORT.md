# P6 report — squawk v0.6 (alignment + measured profiles)

Date: 2026-10-29. Status: **P6 complete.** The data path's real loss was not
the channel but the *start*: the initiator streamed speech while the responder
was still switching into data mode, and short test runs ended with blocks still
in flight. P6 fixed the alignment and re-measured the profiles properly.

## Changes

1. **Peer-heard gating** (`src/run.c`): before streaming any speech, a side now
   waits until it has received at least one valid frame from the peer. Until
   then it only sends ACK frames. This removes the "responder still switching"
   loss window (it was ~1–2 s of blocks).
2. **Steady-state measurement**: 20 s runs are dominated by the ~6–9 s
   handshake and tail-in-flight blocks, so throughput is now reported from
   30–40 s runs.
3. **Profile comparison** at 30 s / 40 s (previous P5 numbers were 20 s and
   understated the link).

## Measured results

30 s live two-process runs (4 s speech loop on A's mic, silence on B's):

| profile | decoded speech |
|---|---|
| 2400 baud / opus 1200 | 13.9 s |
| **4800 baud / opus 2000** | **16.5–17.1 s** |
| 9600 baud / opus 3000 | 9.5 s (450 PLC frames, 18 rx gaps) |

40 s run at 4800/2000: **25.8 s decoded**. Data phase is ~31 s of the 40 s
(handshake ~9 s), so steady-state delivery is ~83 %; the 30 s figure is ~90 %.

Notes:
- The 4800/2000 profile is the best on a clean PCM channel.
- 9600 loses to RX gaps: the 500 ms block is only ~0.12 s of wire at 9600, so
  frames are sparse and the current pacing does not keep the RX locked; it
  needs per-rate pacing (repeat frames / larger blocks).
- At 64 kbps outer codecs, 4800 is bimodal (P0), so 2400/1200 remains the safe
  profile; 4800/2000 is for 96 kbps+ channels.

## Verification

```
cd squawk && make
# 442 unit checks: 100 phy + 32 link + 10 audio + 175 beacon + 13 live + 112 stream
bash tests/test_e2e.sh                       # PASS
bash tests/test_hijack.sh                    # PASS
DUR=30 MAXBAUD=4800 OPUS=2000 bash tests/test_live_e2e.sh   # PASS, 17.06 s
```

## Remaining

- Handshake still ~6–9 s; it is now the largest fixed cost in short calls.
- 9600 pacing (repeat frames or 1–2 s blocks) to use the wider channel.
- Real call validation (Discord/phone) — see `REAL-CALL.md`.
