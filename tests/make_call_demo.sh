#!/bin/bash
# Build and run the scripted two-endpoint call demo:
#   A beacons alone -> B joins at 10 s -> handshake -> 16 KiB file transfer
#   -> A says goodbye in raw Morse + metadata, B listens -> both close.
# Outputs go to demo/call/: call_a.wav, call_b.wav, call_a.log, call_b.log,
# call_both.log, random_16k.bin, received_16k.bin.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
DEPS=${DEPS:-/tmp/dsh-deps/prefix}
OUT=${OUT:-demo/call}
CAP=${1:-90000}
CUTOFF=${2:-0}
RAW=${3:-0}
MODE=${4:-}
mkdir -p "$OUT"

cc -O2 -g -Wall -Wextra -Iinclude -Ivendor/minimodem -I"$DEPS"/usr/include -D_GNU_SOURCE \
   tests/make_call_demo.c src/phy/phy.c src/phy/tones.c src/beacon/beacon.c \
   src/link/link.c src/crypto/crypto.c src/common.c \
   -L"$DEPS"/usr/lib/x86_64-linux-gnu -Wl,-rpath,"$DEPS"/usr/lib/x86_64-linux-gnu \
   -lfftw3f -lcrypto -lm -o /tmp/make_call_demo || exit 1

exec /tmp/make_call_demo "$OUT" "$CAP" "$CUTOFF" "$RAW" "$MODE"
