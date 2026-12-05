# Dial-up mode: all laptop traffic over an Opus-64 call to the Pi

Working pieces (verified): Pi↔laptop Opus 64 RTP media plane; squawk encrypted
byte pipe over it; Pi pppd opens ppp0; Pi forwarding + NAT configured.

Remaining privileged step (laptop): pppd must run as root. In this tool shell
the setuid bit is not effective, so run it from your own terminal.

## Run

Terminal 1 (Pi):
```
ssh miku@192.168.1.74
cd ~/squawk && bash scripts/dialup/pi-dial.sh
```

Terminal 2 (laptop, prompts for sudo password once):
```
cd ~/Documents/deepseek-harness/default-workspace/squawk
bash scripts/dialup/laptop-dial.sh
```

When pppd prints `local IP address 10.0.0.2` / `remote 10.0.0.1`, the up-script
switches the default route to ppp0 (keeping 192.168.1.74 on wlan0) and sets DNS.

Test:
```
ping 10.0.0.1
curl -m 30 http://example.com/     # slow by design: ~0.4-0.5 kB/s
```

Hang up: Ctrl-C pppd on both sides; ppp-down restores routes/DNS.

## Caveats

* MTU 192, so expect ~0.3-0.5 kB/s — "barely usable", as requested.
* If your Wi-Fi gateway is not 192.168.1.1 or interface not wlo1, edit
  `ppp-up.sh` / `ppp-down.sh`.
* Keep SSH/terminal access: the host route keeps the Pi reachable over wlan0.
