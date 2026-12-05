#!/bin/sh
# Runs as root from pppd (ip-up-script). Keeps the LAN route to the Pi alive,
# then routes everything else through ppp0.
LAN_GW=192.168.1.1
PI=192.168.1.74
LAN_DEV=wlo1
ip route replace "$PI/32" via "$LAN_GW" dev "$LAN_DEV"
ip route replace default dev ppp0
[ -f /etc/resolv.conf ] && cp /etc/resolv.conf /tmp/resolv.squawk.bak 2>/dev/null
printf 'nameserver 1.1.1.1\nnameserver 9.9.9.9\n' > /etc/resolv.conf
echo "squawk dialup: default route -> ppp0, $PI kept on $LAN_DEV" >&2
