#!/bin/bash
# Hijack preset test: --hijack creates squawk_sink/squawk_mic + squawk_prog,
# --steal-default routes the user's defaults through them, and both the devices
# and the defaults are restored when squawk exits.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
DUR=${DUR:-6}
LOG="$(mktemp)"
fail=0
check() { if [ "$1" -eq 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }

command -v pactl >/dev/null 2>&1 || { echo "SKIP: no pactl"; exit 0; }
[ -x bin/squawk ] || { echo "FAIL: bin/squawk missing"; exit 1; }

cleanup() {
  for m in $(pactl list short modules 2>/dev/null | awk '$3 ~ /squawk_sink|squawk_prog|squawk_mic|squawk_prog_mon/ {print $1}'); do
    pactl unload-module "$m" 2>/dev/null
  done
  rm -f "$LOG"
}
trap cleanup EXIT

OLD_SINK=$(pactl get-default-sink)
OLD_SRC=$(pactl get-default-source)
echo "defaults before: $OLD_SINK / $OLD_SRC"

./bin/squawk run --role a --hijack --steal-default --duration "$DUR" --name hijacktest >"$LOG" 2>&1 &
PID=$!
sleep 2.5

# keep the program-audio monitor alive like a real call app would
timeout $((DUR + 3)) pacat --playback --device=squawk_prog --raw \
    --format=float32le --rate=48000 --channels=1 </dev/zero >/dev/null 2>&1 &
PACAT=$!

sinks=$(pactl list short sinks 2>/dev/null | awk '$2 ~ /^squawk_/ {print $2}' | sort | tr '\n' ' ')
srcs=$(pactl list short sources 2>/dev/null | awk '$2 ~ /^squawk_/ {print $2}' | sort | tr '\n' ' ')
echo "sinks while running:   $sinks"
echo "sources while running: $srcs"
case "$sinks" in *squawk_sink*) check 0 "virtual sink squawk_sink created";; *) check 1 "virtual sink squawk_sink created";; esac
case "$sinks" in *squawk_prog*) check 0 "virtual sink squawk_prog created";; *) check 1 "virtual sink squawk_prog created";; esac
case "$srcs" in *squawk_mic*) check 0 "virtual mic source created";; *) check 1 "virtual mic source created";; esac

[ "$(pactl get-default-sink)" = "squawk_prog" ]; check $? "default sink is squawk_prog"
[ "$(pactl get-default-source)" = "squawk_mic" ]; check $? "default source is squawk_mic"
grep -q "hijack: call_out=squawk_sink call_in=squawk_prog.monitor" "$LOG"; check $? "log reports hijack routing"

wait $PID; RC=$?
check "$RC" "squawk exits 0"
kill "$PACAT" 2>/dev/null; wait "$PACAT" 2>/dev/null

[ "$(pactl get-default-sink)" = "$OLD_SINK" ]; check $? "default sink restored"
[ "$(pactl get-default-source)" = "$OLD_SRC" ]; check $? "default source restored"
left=$(pactl list short sinks 2>/dev/null | awk '$2 ~ /^squawk_/ {print $2}')
[ -z "$left" ]; check $? "virtual sinks removed"
lefts=$(pactl list short sources 2>/dev/null | awk '$2 ~ /^squawk_/ {print $2}')
[ -z "$lefts" ]; check $? "virtual sources removed"

echo
if [ "$fail" -eq 0 ]; then echo "HIJACK RESULT: PASS"; else echo "HIJACK RESULT: FAIL"; echo "--- log ---"; sed 's/^/  /' "$LOG"; fi
exit "$fail"
