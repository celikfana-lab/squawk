# Real-call validation checklist (Discord / phone)

The automated tests use virtual null-sink "call buses". This is the procedure
for testing two real machines through an actual call app.

## 1. Disable the call app's audio processing

Discord (Voice & Video settings):

- **Noise Suppression → None** (Krisp will treat modem tones as noise and gate
  them; this is the #1 cause of failure).
- **Echo Cancellation → Off** (it adapts a filter to the tones).
- **Automatic Gain Control → Off** if available.
- Set the server voice channel bitrate as high as you can (96 / 128 kbps with
  boosts). 64 kbps works at 2400 baud.

## 2. Start squawk on each machine (one command)

```
./bin/squawk run --role a --hijack --steal-default --max-baud 2400 --opus-bitrate 1200
./bin/squawk run --role b --hijack --steal-default --max-baud 2400 --opus-bitrate 1200
```

- `--hijack` creates `squawk_sink` (apps' speaker), `squawk_mic` (apps' mic),
  `squawk_prog` (program audio capture).
- `--steal-default` makes them the system defaults and restores the previous
  defaults on exit.
- Use `--max-baud 4800 --opus-bitrate 2000` if the call is 96 kbps+ and both
  machines are on a clean link.

## 3. Place the call

In Discord, pick `squawk_mic` as your input and `squawk_prog` as your output
(the defaults already do this). You should hear the dial-up-style handshake
screech for a few seconds, then:

```
[squawk] ESTABLISHED peer=… session=… baud=2400
[squawk] DATA: baud 2400, opus 1200 bps, …
```

Talk into the mic; the far side should hear decoded speech after ~1 s.

## 4. Troubleshooting

| Symptom | Check |
|---|---|
| No ESTABLISHED | Are both ends using the same control baud? Is noise suppression really off? Check `pactl list short sources` for `squawk_mic`/monitors. |
| ESTABLISHED but no audio | Verify the far end is in DATA mode; try `--max-baud 2400`. |
| Robotic/gappy voice | Lower `--opus-bitrate` (e.g. 800) or raise channel bitrate; 64 kbps supports ~2400/1200. |
| Echo/feedback | Make sure the call app's output goes to `squawk_prog`, not the real speakers; squawk's own speaker output must be the physical device. |
| Call app mutes the mic | Some apps mute non-speech input; disable any "voice detection" gating. |

## 5. Notes

- Only use this on calls you control and with the other party's consent;
  injecting modem tones into someone else's call can violate provider terms.
- The modem audio is loud by nature (it is a voice-band modem). Keep call
  volume reasonable.
- For a fully local test without a call app, use `tests/test_live_e2e.sh`.
