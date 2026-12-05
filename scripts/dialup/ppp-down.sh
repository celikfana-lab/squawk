#!/bin/sh
# Restore normal routing/DNS on hangup.
ip route replace default via 192.168.1.1 dev wlo1 2>/dev/null
ip route del 192.168.1.74/32 2>/dev/null
[ -f /tmp/resolv.squawk.bak ] && cp /tmp/resolv.squawk.bak /etc/resolv.conf 2>/dev/null
echo "squawk dialup: default route restored to wlo1" >&2
