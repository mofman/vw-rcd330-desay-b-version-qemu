#!/bin/bash
# From the Mac: the fake tuner's stations in a running ./run.sh --hmi --faceplate, typed into the radio's console
# (as vw-rcd330-desay-b-version-air's emulator/radio-test.sh tune does for the Docker emulator).
#   ./tune.sh "fm 97.4 COOL FM" ["fm 99.7 BBC R1" ...]   the first is tuned at once, the rest answer a preset tap
#   ./tune.sh off
# Lines: band (fm|am), frequency (MHz or kHz), then the RDS name (up to 8 characters), "rotate A|B|C", or nothing.
set -euo pipefail
[ $# -gt 0 ] || { sed -n 2,6p "$0"; exit 2; }
port=
for d in $(ls -dt /tmp/dra7-faceplate.* 2>/dev/null); do [ -s "$d/port" ] && { port=$(cat "$d/port"); break; }; done
[ -n "$port" ] || { echo "no faceplate running: start ./run.sh --hmi --faceplate first" >&2; exit 2; }
cmd=/emu/fake-tuner.sh
for a in "$@"; do
    case $a in *"'"*|*$'\n'*) echo "no quotes or line breaks in: $a" >&2; exit 2 ;; esac
    cmd+=" '$a'"
done
curl -sf -X POST -H "Origin: http://127.0.0.1:$port" -H "Host: 127.0.0.1:$port" \
    --data-binary "$cmd"$'\r' "http://127.0.0.1:$port/console" >/dev/null ||
    { echo "the faceplate on port $port did not take it" >&2; exit 1; }
echo "sent: $cmd (the reply is in the faceplate's console)"
