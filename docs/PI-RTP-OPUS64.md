# Raspberry Pi ↔ laptop over Opus 64 RTP (working setup)

Verified 2026-11-01 on:
- Pi: `raspberrypi` 192.168.1.74 (Debian 13 aarch64, Ethernet; Wi-Fi rfkill-blocked)
- Laptop: 192.168.1.26 (Linux, PipeWire Pulse)

## Topology

Two independent RTP/Opus 64 one-way streams = full-duplex audio:

```
Pi  sq_out_p  --ffmpeg opus 64k-->  192.168.1.26:5004  --pacat--> laptop sq_in_l
Pi  sq_in_p   <--pacat--  ffmpeg <-- 192.168.1.74:5006 <--opus--  laptop sq_out_l
```

On each side two Pulse null sinks are created:

```
pactl load-module module-null-sink sink_name=sq_out_p rate=48000   # squawk TX -> RTP
pactl load-module module-null-sink sink_name=sq_in_p  rate=48000   # RTP -> squawk RX
```

## SDP files

`/tmp/recv_lap.sdp` on the Pi (decodes laptop -> Pi):

```
v=0
o=- 0 0 IN IP4 192.168.1.26
s=-
c=IN IP4 192.168.1.26          # MUST be the sender's address (RTP source filter)
t=0 0
m=audio 5006 RTP/AVP 97
a=rtpmap:97 opus/48000/2
a=fmtp:97 useinbandfec=1
```

`/tmp/recv_pi.sdp` on the laptop is the mirror image (`c=IN IP4 192.168.1.74`,
`m=audio 5004`, payload type **97**).

## Encoders/decoders

Sender (each side):

```
ffmpeg -re -f pulse -i sq_out_p.monitor -ac 1 -ar 48000 \
  -c:a libopus -b:a 64k -application voip -frame_duration 20 -vbr off \
  -f rtp rtp://192.168.1.26:5004
```

Receiver (each side) — **pipe into pacat**, because ffmpeg's pulse muxer ignores
the positional device and plays to the default sink:

```
ffmpeg -protocol_whitelist file,rtp,udp -i /tmp/recv_lap.sdp -f s16le - \
  | pacat --playback --device=sq_in_p --rate=48000 --channels=2 --format=s16le
```

## Result

* tone end-to-end Pi→laptop: RMS 2208; laptop→Pi: RMS 1904 (Opus 64)
* `squawk run --max-baud 4800` over this link: handshake established, tx/rx
  frame counters advanced on both sides, teardown completed.

Squawk invocation (Pi, responder):

```
./bin/squawk run --role b --call-out sq_out_p --call-in sq_in_p.monitor \
  --mic-file /tmp/tone.wav --duration 30 --max-baud 4800 -v
```

Laptop (initiator) mirrors it with `sq_out_l` / `sq_in_l.monitor`, `--role a`.

## Gotchas found

* ffmpeg Opus RTP uses dynamic payload type **97**; SDP must match.
* SDP `c=` must be the **sender** IP, not the receiver's.
* ffmpeg pulse output muxer ignored `-device`/positional name in this build;
  `pacat` is the reliable route.
* Pi's gcc rejects C23 `0o` octal literals and double `fsk.h` include; both
  fixed in the source tree.

## Not done yet

SIP signalling (RTP media plane is working; Pi has baresip, laptop has no
installable SIP client without root), and the `squawk pipe`/PPP/SOCKS layer
needed to carry IP and actually browse.
