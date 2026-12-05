#!/bin/bash
# Laptop side: RTP/Opus bridge + squawk pipe + pppd (prompts for sudo).
set -u
exec 9>/tmp/squawk-dialup.laptop.lock
flock -n 9 || { echo "another squawk dial-up instance is already running"; exit 1; }
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 1
OUT_SINK=sq_out_l; IN_SINK=sq_in_l; TTY=/tmp/ttySQ_L
PI=192.168.1.74; LAP=192.168.1.26

pkill -x ffmpeg 2>/dev/null; pkill -x pacat 2>/dev/null; pkill -x squawk 2>/dev/null; sleep 0.5
pactl load-module module-null-sink sink_name=$OUT_SINK rate=48000 >/dev/null 2>&1
pactl load-module module-null-sink sink_name=$IN_SINK  rate=48000 >/dev/null 2>&1

cat > /tmp/recv_pi.sdp <<SDP
v=0
o=- 0 0 IN IP4 $PI
s=-
c=IN IP4 $PI
t=0 0
m=audio 5004 RTP/AVP 97
a=rtpmap:97 L16/48000/2
SDP

nohup bash -c "while :; do ffmpeg -hide_banner -loglevel error -protocol_whitelist file,rtp,udp -i /tmp/recv_pi.sdp -f s16le - | pacat --playback --device=$IN_SINK --rate=48000 --channels=2 --format=s16le; sleep 0.3; done" >/tmp/ffrecv_l.log 2>&1 &
nohup bash -c "while :; do ffmpeg -hide_banner -loglevel warning -re -f pulse -i $OUT_SINK.monitor -ac 1 -ar 48000 -c:a pcm_s16le -f rtp rtp://$PI:5006; sleep 0.2; done" >/tmp/ffsend_l.log 2>&1 &
sleep 1
ok=0; for i in $(seq 1 40); do ss -lun 2>/dev/null | grep -q ":5004 " && { ok=1; break; }; sleep 0.5; done
if [ "$ok" != 1 ]; then echo "RTP receiver on 5004 failed"; tail -8 /tmp/ffrecv_l.log 2>/dev/null; exit 1; fi

nohup ./bin/squawk run --role a --call-out $OUT_SINK --call-in $IN_SINK.monitor \
  --pipe "$TTY" --max-baud 4800 --duration 0 -v >/tmp/pipe_l.log 2>&1 &
SNAP=/tmp/pppd_snap_$$.log
if [ "${TRANSPORT_ONLY:-0}" != "1" ]; then if [ -n "${SUDO_PW:-}" ]; then echo "$SUDO_PW" | sudo -S sh -c 'pkill -x pppd 2>/dev/null; rm -f /var/lock/LCK..pts_* /run/lock/LCK..pts_*' 2>/dev/null; else sudo sh -c 'pkill -x pppd 2>/dev/null; rm -f /var/lock/LCK..pts_* /run/lock/LCK..pts_*'; fi; fi
# audible dialing (DTMF) + answer tone into the call, and monitor both directions
paplay --device=$OUT_SINK "$ROOT/scripts/dialup/intro.wav" 2>/dev/null &
paplay "$ROOT/scripts/dialup/intro.wav" 2>/dev/null &
DEF=$(pactl get-default-sink 2>/dev/null)
case "$DEF" in sq_out_l|sq_in_l|"") DEF="";; esac
[ -n "$DEF" ] && nohup bash -c "parec --device=$IN_SINK.monitor --format=s16le --rate=48000 --channels=2 --raw | pacat --playback --device=$DEF --rate=48000 --channels=2 --format=s16le" >/dev/null 2>&1 &
echo "waiting for squawk pipe $TTY ..."
for i in $(seq 1 600); do [ -e "$TTY" ] && break; sleep 1; done
[ -e "$TTY" ] || { echo "squawk pipe did not come up"; exit 1; }
echo "PIPE up: $TTY -> $(readlink -f "$TTY")"
TTY_DEV=$(readlink -f "$TTY")
if [ "${TRANSPORT_ONLY:-0}" = "1" ]; then
  echo "TRANSPORT ONLY: pipe=$TTY dev=$(readlink -f "$TTY")"; wait
fi
if [ -n "${SUDO_PW:-}" ]; then echo "$SUDO_PW" | sudo -S rm -f /tmp/pppd_l.log; else sudo rm -f /tmp/pppd_l.log; fi

if [ -n "${SUDO_PW:-}" ]; then
  echo "$SUDO_PW" | sudo -S /usr/sbin/pppd "$TTY_DEV" 115200 noauth local 10.0.0.2:10.0.0.1 \
  nodetach mtu 192 mru 192 noipdefault defaultroute \
  ip-up-script "$ROOT/scripts/dialup/ppp-up.sh" \
  ip-down-script "$ROOT/scripts/dialup/ppp-down.sh" | tee /tmp/pppd_l.log
else
  sudo /usr/sbin/pppd "$TTY_DEV" 115200 noauth local 10.0.0.2:10.0.0.1 \
    nodetach mtu 192 mru 192 noipdefault defaultroute \
    ip-up-script "$ROOT/scripts/dialup/ppp-up.sh" \
    ip-down-script "$ROOT/scripts/dialup/ppp-down.sh"; fi
