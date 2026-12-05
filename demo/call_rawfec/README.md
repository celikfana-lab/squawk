# Raw-bit + FEC 3/4 call demo

Same as `demo/call_raw`, but the raw modem applies a K=7 convolutional code
(0o171/0o133) punctured to rate 3/4 with soft-decision Viterbi decoding.

* transfer: **22.2 s** for 16 KiB = **~738 B/s** payload
* on this clean PCM channel FEC is a net cost (8-N-1 is 18.8 s); it is the
  option for noisy/marginal channels — `tests/test_fec.c` shows correction of
  ~3 % soft-bit errors, and `tests/test_raw.c` passes frames under heavy noise
* 32/32 chunks, 16384 bytes, **SHA-256 MATCH**
* source SHA-256: `1eb132e5779e76a72ba1af94e46de0700208031471fd34359b621155ad2350ff`
* received SHA-256: `1eb132e5779e76a72ba1af94e46de0700208031471fd34359b621155ad2350ff`
* whole call: 45.2 s

Reproduce:

```
OUT=demo/call_rawfec bash tests/make_call_demo.sh 90000 0 2
```
