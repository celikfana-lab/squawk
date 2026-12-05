#!/bin/bash
# Two-process live loopback test:
#   A transmits modem audio into sink bus_ab; B captures bus_ab.monitor.
#   B transmits into bus_ba; A captures bus_ba.monitor.
# A injects a WAV as its microphone; B records decoded speech to a WAV.
# Verifies discovery → X25519 handshake → encrypted duplex Opus over FSK.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
W="$(mktemp -d)"
DUR=${DUR:-15}
MAXBAUD=${MAXBAUD:-2400}
OPUS=${OPUS:-1200}

cleanup() {
  if command -v pactl >/dev/null 2>&1; then
    for m in $(pactl list short modules 2>/dev/null | awk '$3 ~ /squawk_bus_ab|squawk_bus_ba|squawk_dump/ {print $1}'); do
      pactl unload-module "$m" 2>/dev/null
    done
  fi
  rm -rf "$W"
}
trap cleanup EXIT

command -v pactl >/dev/null 2>&1 || { echo "SKIP: no pactl"; exit 0; }
[ -x bin/squawk ] || { echo "FAIL: bin/squawk missing (run make)"; exit 1; }

echo "== creating virtual call buses =="
pactl load-module module-null-sink sink_name=squawk_bus_ab >/dev/null || { echo "FAIL: sink ab"; exit 1; }
pactl load-module module-null-sink sink_name=squawk_bus_ba >/dev/null || { echo "FAIL: sink ba"; exit 1; }
pactl load-module module-null-sink sink_name=squawk_dump  >/dev/null || { echo "FAIL: sink dump"; exit 1; }

# WirePlumber re-applies persisted mute/volume ~200 ms after a node appears and
# a muted sink makes its monitor record silence. Settle, then force it clean.
sleep 1.2
for s in squawk_bus_ab squawk_bus_ba squawk_dump; do
  pactl set-sink-mute "$s" 0 2>/dev/null
  pactl set-sink-volume "$s" 100% 2>/dev/null
done
for m in squawk_bus_ab.monitor squawk_bus_ba.monitor; do
  pactl set-source-mute "$m" 0 2>/dev/null
  pactl set-source-volume "$m" 100% 2>/dev/null
done

python3 tests/gen_speech.py "$W/speech.wav" 4.0 >/dev/null || exit 1
python3 - "$W/silence.wav" <<'PY'
import sys, wave, struct
with wave.open(sys.argv[1], 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
    w.writeframes(b'\x00\x00' * (48000 * 4))
PY

echo "== starting two squawk instances for ${DUR}s =="
./bin/squawk run --role a \
    --call-out squawk_bus_ab --call-in squawk_bus_ba.monitor \
    --speaker squawk_dump --mic-file "$W/speech.wav" --spk-file "$W/a_rec.wav" \
    --max-baud "$MAXBAUD" --opus-bitrate "$OPUS" --duration "$DUR" --verbose >"$W/a.log" 2>&1 &
PA=$!
./bin/squawk run --role b \
    --call-out squawk_bus_ba --call-in squawk_bus_ab.monitor \
    --speaker squawk_dump --mic-file "$W/silence.wav" --spk-file "$W/b_rec.wav" \
    --max-baud "$MAXBAUD" --opus-bitrate "$OPUS" --duration "$DUR" --verbose >"$W/b.log" 2>&1 &
PB=$!
wait $PA; RCa=$?
wait $PB; RCb=$?

fail=0
check() { local ok=$1 name=$2; if [ "$ok" -eq 0 ]; then echo "PASS $name"; else echo "FAIL $name"; fail=1; fi; }

echo "== A log =="; sed 's/^/  /' "$W/a.log" | tail -14
echo "== B log =="; sed 's/^/  /' "$W/b.log" | tail -14

[ $RCa -eq 0 ] && [ $RCb -eq 0 ]; check $? "both processes exit 0"
grep -q "ESTABLISHED" "$W/a.log"; check $? "A established handshake"
grep -q "ESTABLISHED" "$W/b.log"; check $? "B established handshake"
grep -q "DATA:" "$W/a.log";      check $? "A entered data mode"
grep -q "DATA:" "$W/b.log";      check $? "B entered data mode"

python3 - "$W/b_rec.wav" <<'PY'
import sys, wave, struct, math
try:
    with wave.open(sys.argv[1], 'rb') as w:
        n = w.getnframes(); sr = w.getframerate()
        raw = w.readframes(n)
except Exception as e:
    print(f"FAIL B recording: {e}"); sys.exit(1)
if n == 0:
    print("FAIL B recording: empty"); sys.exit(1)
x = struct.unpack('<%dh' % n, raw)
rms = math.sqrt(sum(v * v for v in x) / n) / 32768.0
peak = max(abs(v) for v in x) / 32768.0
print(f"B recorded {n/sr:.2f}s rms={rms:.4f} peak={peak:.3f}")
if rms < 0.005:
    print("FAIL B recording: no decoded speech energy"); sys.exit(1)
print("PASS B decoded speech recorded")
PY
[ $? -ne 0 ] && fail=1

echo
if [ "$fail" -eq 0 ]; then echo "LIVE E2E RESULT: PASS"; else echo "LIVE E2E RESULT: FAIL"; fi
exit "$fail"
