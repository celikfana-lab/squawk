# Raw-bit call demo (no 8-N-1 framing)

Data phase uses squawk's raw-bit FSK modem at **9600 baud** (symbol-scaled tones
9600/19200 Hz) with a 32-bit preamble, 32-bit sync word, length, and CRC-16.
Negotiation still uses the 8-N-1 control channel.

* transfer: **14.9 s** for 16 KiB (32 x 512 B) = **~1100 B/s** payload
* same demo with the 8-N-1 data path: **18.8 s / ~870 B/s** -> **+26 %**
* 32/32 chunks, 16384 bytes, **SHA-256 MATCH**
* source SHA-256: `fa27351922900ab95a44ea9fd8ab78ed11a3fd3f9cad03d44ddbe9b300e90005`
* received SHA-256: `fa27351922900ab95a44ea9fd8ab78ed11a3fd3f9cad03d44ddbe9b300e90005`
* whole call: 38.9 s

Reproduce (rebuilds and runs, writes this directory):

```
OUT=demo/call_raw bash tests/make_call_demo.sh 90000 0 1
```

Unit tests: `tests/test_raw.c` (loopback at 4800/6000/6857, FEC, noise).
