#!/bin/bash
# End-to-end file-based test of the squawk pipeline.
# Clean channel first, then simulated 64 kbps outer voice codec.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT

fail=0
check() { # name file min_dur max_dur
  local name="$1" file="$2" lo="$3" hi="$4"
  if [ ! -s "$file" ]; then echo "FAIL $name: missing $file"; fail=1; return; fi
  local dur
  dur=$(python3 - "$file" <<'PY'
import sys, wave
w = wave.open(sys.argv[1])
print(w.getnframes() / w.getframerate())
PY
)
  python3 - "$name" "$dur" "$lo" "$hi" <<'PY'
import sys
name, d, lo, hi = sys.argv[1], float(sys.argv[2]), float(sys.argv[3]), float(sys.argv[4])
ok = lo <= d <= hi
print(("PASS " if ok else "FAIL ") + f"{name}: {d:.2f}s (want {lo}-{hi})")
sys.exit(0 if ok else 1)
PY
  [ $? -ne 0 ] && fail=1
}

echo "== generating test speech =="
python3 tests/gen_speech.py "$W/speech.wav" 4.0 || exit 1

echo
echo "== clean channel, 2400 baud, opus 1200 bps =="
./bin/squawk sim --in "$W/speech.wav" --out "$W/out_clean.wav" \
    --baud 2400 --opus-bitrate 1200 2>&1 | sed 's/^/  /'
[ ${PIPESTATUS[0]} -eq 0 ] || { echo "FAIL run"; fail=1; }
check "clean output" "$W/out_clean.wav" 3.7 4.3

echo
echo "== simulated 64 kbps outer codec =="
./bin/squawk sim --in "$W/speech.wav" --out "$W/out_64k.wav" \
    --wire-out "$W/wire_64k.wav" --baud 2400 --opus-bitrate 1200 --outer-kbps 64 \
    2>&1 | sed 's/^/  /'
[ ${PIPESTATUS[0]} -eq 0 ] || { echo "FAIL run"; fail=1; }
check "64k output" "$W/out_64k.wav" 3.7 4.3
[ -s "$W/wire_64k.wav" ] && echo "PASS wire audio written" || { echo "FAIL wire audio"; fail=1; }

echo
echo "== dial-up handshake preamble on the wire =="
./bin/squawk sim --in "$W/speech.wav" --out "$W/out_hs.wav" \
    --wire-out "$W/wire_hs.wav" --baud 2400 --opus-bitrate 1200 --handshake \
    2>&1 | sed 's/^/  /'
[ ${PIPESTATUS[0]} -eq 0 ] || { echo "FAIL run"; fail=1; }
check "handshake output" "$W/out_hs.wav" 3.7 4.3

echo
echo "== boosted channel: 9600 baud @ 96 kbps, opus 5000 bps =="
./bin/squawk sim --in "$W/speech.wav" --out "$W/out_96k.wav" \
    --baud 9600 --opus-bitrate 5000 --outer-kbps 96 2>&1 | sed 's/^/  /'
[ ${PIPESTATUS[0]} -eq 0 ] || { echo "FAIL run"; fail=1; }
check "96k output" "$W/out_96k.wav" 3.7 4.3

echo
echo "== boosted channel: 12000 baud @ 128 kbps, opus 6000 bps =="
./bin/squawk sim --in "$W/speech.wav" --out "$W/out_128k.wav" \
    --baud 12000 --opus-bitrate 6000 --outer-kbps 128 2>&1 | sed 's/^/  /'
[ ${PIPESTATUS[0]} -eq 0 ] || { echo "FAIL run"; fail=1; }
check "128k output" "$W/out_128k.wav" 3.7 4.3

echo
if [ "$fail" -eq 0 ]; then echo "E2E RESULT: PASS"; else echo "E2E RESULT: FAIL"; fi
exit "$fail"
