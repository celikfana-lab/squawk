# Stage 2 fallback demo — band-limited channel, rate negotiation

Generated with `tests/make_call_demo.sh 150000 4600`: the in-memory channel is
low-pass filtered at **4.6 kHz**, so the 9600 and 4800 probes cannot survive and
the negotiation must fall back to 2400 baud.

## Negotiation from the logs

| probe | tones | result |
|---|---|---|
| 9600 baud | 5400 / 13400 Hz | **0/5 ACKs -> timeout, fall back** |
| 4800 baud | 3000 / 7000 Hz | **0/5 ACKs -> timeout, fall back** |
| 2400 baud | 1800 / 3800 Hz | **3/5 ACKs -> SELECTED** |

B follows the TRY announcements, answers each PROBE, and stops its fallback
timer as soon as the first probe arrives (proof the rate is usable).

## Outcome

* selected rate: **2400 baud** (vs 9600 on an ideal channel)
* transfer: 32/32 chunks, 16384 bytes, **SHA-256 MATCH**
* 16384 B in ~75 s = ~217 B/s (2400-baud 8-N-1 ceiling is 240 B/s)
* whole call: 103.8 s
* source SHA-256: `3499e009b2ddd1dca3866df0a5d580184b87a6cc0c5376921483b9dff761ea07`
* received SHA-256: `1c56d1c7cff0dcb9fe0375244b26c27a6a60676897116f17eca5fcfe2dc9ae09`

Both sides kept full logs: `call_a.log`, `call_b.log`, `call_both.log`.

## Reproduce

```
bash tests/make_call_demo.sh 150000 4600
```
