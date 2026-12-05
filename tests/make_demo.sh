#!/bin/bash
# Build a two-client demo:
#   client A does the handshake, then pushes Morse code through the modem;
#   client B answers the handshake, receives the data and decodes it to audio.
# Captures each client's actual transmitted uplink audio plus B's decoded output.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
DUR=${DUR:-28}
MAXBAUD=${MAXBAUD:-4800}
OPUS=${OPUS:-2000}
TEXT=${TEXT:-"SOS SQUAWK"}
mkdir -p demo
W="$(mktemp -d)"
PIDS=()

cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null; done
  for m in $(pactl list short modules 2>/dev/null | awk '$3 ~ /squawk_bus_ab|squawk_bus_ba|squawk_dump/ {print $1}'); do
    pactl unload-module "$m" 2>/dev/null
  done
  rm -rf "$W"
}
trap cleanup EXIT

command -v pactl >/dev/null || { echo "SKIP: no pactl"; exit 0; }
[ -x bin/squawk ] || { echo "FAIL: bin/squawk missing (run make)"; exit 1; }

echo "== morse source =="
python3 tests/gen_morse.py demo/morse_sent_by_a.wav "$TEXT"

echo "== virtual call buses =="
for s in squawk_bus_ab squawk_bus_ba squawk_dump; do
  pactl load-module module-null-sink sink_name=$s >/dev/null || exit 1
done
sleep 1.2
for s in squawk_bus_ab squawk_bus_ba squawk_dump; do
  pactl set-sink-mute "$s" 0 2>/dev/null
  pactl set-sink-volume "$s" 100% 2>/dev/null
done

python3 - "$W/silence.wav" <<'PY'
import sys, wave
with wave.open(sys.argv[1], 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
    w.writeframes(b'\0\0' * (48000 * 6))
PY

echo "== capturing each client's uplink =="
parec --device=squawk_bus_ab.monitor --format=float32le --rate=48000 --channels=1 \
      --raw > "$W/client_a_raw.f32" 2>"$W/parec_a.err" &
PIDS+=($!)
parec --device=squawk_bus_ba.monitor --format=float32le --rate=48000 --channels=1 \
      --raw > "$W/client_b_raw.f32" 2>"$W/parec_b.err" &
PIDS+=($!)
sleep 0.4

echo "== starting clients for ${DUR}s =="
./bin/squawk run --role a \
  --call-out squawk_bus_ab --call-in squawk_bus_ba.monitor --speaker squawk_dump \
  --mic-file demo/morse_sent_by_a.wav --spk-file "$W/a_heard.wav" \
  --max-baud "$MAXBAUD" --opus-bitrate "$OPUS" --duration "$DUR" --verbose >"$W/a.log" 2>&1 &
A=$!
./bin/squawk run --role b \
  --call-out squawk_bus_ba --call-in squawk_bus_ab.monitor --speaker squawk_dump \
  --mic-file "$W/silence.wav" --spk-file "$W/b_heard.wav" \
  --max-baud "$MAXBAUD" --opus-bitrate "$OPUS" --duration "$DUR" --verbose >"$W/b.log" 2>&1 &
B=$!
wait "$A"; RCa=$?
wait "$B"; RCb=$?
sleep 0.4

echo "== trimming captures =="
for side in a b; do
  python3 - "$W/client_${side}_raw.f32" "demo/client_${side}.wav" <<'PYTRIM'
import sys, wave
import numpy as np
x = np.fromfile(sys.argv[1], dtype='<f4').astype(np.float64)
nz = np.nonzero(np.abs(x) > 0.002)[0]
if len(nz):
    a = max(0, nz[0] - 4800)
    b = min(len(x), nz[-1] + 4800)
    x = x[a:b]
pcm = (np.clip(x, -1, 1) * 32767).astype('<i2')
with wave.open(sys.argv[2], 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
    w.writeframes(pcm.tobytes())
print(f"  {sys.argv[2]}: {len(x)/48000:.2f}s")
PYTRIM
done

cp "$W/b_heard.wav" demo/morse_heard_by_b.wav
./bin/squawk sim --in demo/morse_sent_by_a.wav --out demo/morse_heard_clean.wav \
    --baud 9600 --opus-bitrate 5000 >/dev/null 2>&1 || true
[ -s "$W/a_heard.wav" ] && cp "$W/a_heard.wav" demo/a_heard.wav

echo "== farewell decode (end of A's uplink) =="
python3 - demo/client_a.wav "$W/a_tail.wav" <<'PYTAIL'
import sys, wave, numpy as np
w = wave.open(sys.argv[1]); sr = w.getframerate()
x = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64) / 32768.0
tail = x[-int(sr * 7.0):]
pcm = (np.clip(tail, -1, 1) * 32767).astype('<i2')
with wave.open(sys.argv[2], 'wb') as o:
    o.setnchannels(1); o.setsampwidth(2); o.setframerate(sr); o.writeframes(pcm.tobytes())
PYTAIL
DEC_BYE=$(python3 tests/decode_morse.py "$W/a_tail.wav" 0.06)
python3 - demo/morse_heard_by_b.wav "$W/b_tail.wav" <<'PYTAILB'
import sys, wave, numpy as np
w = wave.open(sys.argv[1]); sr = w.getframerate()
x = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64) / 32768.0
tail = x[-int(sr * 7.0):]
pcm = (np.clip(tail, -1, 1) * 32767).astype('<i2')
with wave.open(sys.argv[2], 'wb') as o:
    o.setnchannels(1); o.setsampwidth(2); o.setframerate(sr); o.writeframes(pcm.tobytes())
PYTAILB
DEC_BYE_B=$(python3 tests/decode_morse.py "$W/b_tail.wav" 0.06)
echo "  farewell tail (A uplink): $DEC_BYE"
echo "  farewell tail (B heard) : $DEC_BYE_B"

echo "== results =="
grep -hE 'ESTABLISHED|DATA:' "$W/a.log" "$W/b.log" | sed 's/^/  /'
echo "  A (sender)   : $(grep -c 'tx idx' "$W/a.log") data frames, exit=$RCa"
echo "  B (listener) : $(grep -c 'rx frame idx' "$W/b.log") frames received, exit=$RCb"
DEC_SRC=$(python3 tests/decode_morse.py demo/morse_sent_by_a.wav 0.09)
DEC_LIVE=$(python3 tests/decode_morse.py demo/morse_heard_by_b.wav 0.09)
DEC_CLEAN=$(python3 tests/decode_morse.py demo/morse_heard_clean.wav 0.09)
echo "  source       : $DEC_SRC"
echo "  live listener: $DEC_LIVE"
echo "  clean path   : $DEC_CLEAN"
printf '%s\n' "$DEC_CLEAN" | sed 's/.*decoded=//; s/^.//; s/.$//' > demo/morse_decoded_clean.txt

cat > demo/README.md <<'EOF'
# Two-client handshake + Morse demo

Generated by `tests/make_demo.sh` (two real `squawk` instances on virtual call
buses).

* **client A** (initiator) does the BEACON/HELLO/CONFIRM handshake, then pushes
  Morse code (@TEXT@) through the audio modem as encrypted Opus data.
* **client B** (responder) answers the handshake, receives the frames and
  decodes the payload to its speaker output.

| file | what it is |
|---|---|
| `client_a.wav` | A's transmitted uplink audio: handshake frames + Morse modem data |
| `client_b.wav` | B's transmitted uplink audio: handshake replies + ACK/keepalive frames |
| `morse_sent_by_a.wav` | the Morse source fed into A's microphone |
| `morse_heard_by_b.wav` | B's decoded speaker output, live (may contain Opus PLC gaps) |
| `morse_heard_clean.wav` | the same Morse decoded through the file-path pipeline (9600 baud / opus 5000, no loss) |
| `morse_decoded_clean.txt` | text decoded from `morse_heard_clean.wav` |

Settings: live link @MAXBAUD@ baud / opus @OPUS@ bps, duration @DUR@ s.

Morse decode (90 ms unit):
* source: @SRC@
* live listener (B): @LIVE@
* clean path: @CLEAN@
* farewell (end of A's uplink): @BYE@
* farewell as heard by B: @BYEB@

At the end of the call both clients run the teardown: plaintext `BY` metadata
frames (session, duration, frames, PLC, retransmits, reason) are exchanged,
A/B send raw Morse `GOODBYE` on the audio channel, then final `SK` frames end
the contact.

B's live audio can contain short Opus PLC gaps where modem blocks were lost,
which perturbs Morse timing; `morse_heard_clean.wav` shows the same payload
decoded without loss.
EOF
sed -i "s/@TEXT@/$TEXT/g; s/@MAXBAUD@/$MAXBAUD/g; s/@OPUS@/$OPUS/g; s/@DUR@/$DUR/g; s/@SRC@/$DEC_SRC/g; s/@LIVE@/$DEC_LIVE/g; s/@CLEAN@/$DEC_CLEAN/g; s/@BYE@/$DEC_BYE/g; s/@BYEB@/$DEC_BYE_B/g" demo/README.md

echo "== demo/ =="
ls -l demo/
