# VoIP / VoLTE mode: DTMF dial first, then identify the client

When started in `voip` or `volte` mode the caller first "dials a number" with
real DTMF tones, then the normal squawk handshake runs, and immediately after
connecting both sides exchange client identity strings.

## Timeline (from the logs)

| time | event |
|---|---|
| 0.0 s | A dials DTMF **5550199** (70 ms tone / 60 ms gap), then ANSam + beaconing |
| 10.0 s | B joins, plays ANSam answer tone |
| ~11.7 s | handshake established |
| 11.7 s | A announces `squawk/1.2 mode=voip raw=0`; B does the same |
| ~13.2 s | each side logs **peer client identified** |
| 15.8-34.6 s | 16 KiB transfer, SHA-256 verified |
| 42.9 s | goodbye / SK, both close |

The DTMF digits are real touch-tones: decoding the first 1.4 s of
`call_a.wav` recovers **5550199** exactly.

## Client identity

Sent as an encrypted link frame right after the handshake, before capability
negotiation:

* `announced client identity: squawk/1.2 mode=voip raw=0`
* `peer client identified: squawk/1.2 mode=voip raw=0`

(Change the version/mode strings in `tests/make_call_demo.c` to yours.)

## Verification

* 32/32 chunks, 16384 bytes, **SHA-256 MATCH**
* source SHA-256: `5505bec5a17233a42fe3b12aebecd5ab697aa4fb73565f018344d12fdb8374b9`
* received SHA-256: `5505bec5a17233a42fe3b12aebecd5ab697aa4fb73565f018344d12fdb8374b9`
* whole call: 42.9 s

## Reproduce

```
OUT=demo/call_voip bash tests/make_call_demo.sh 60000 0 0 voip
```

Use `volte` instead of `voip` to label the mode differently; combine with raw
data by passing `1` as the RAW argument before the mode.
