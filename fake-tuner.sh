#!/bin/sh
# Emulator only (dra7-emu, /emu/fake-tuner.sh): what the fake tuner in the radio app answers. The emulator has no
# tuner and no RDS; libwcp-fake-tuner.so (vw-rcd330-desay-b-version-air tests/fake-tuner, preloaded by hmi.sh)
# stands in for the tuner service, as in that repo's Docker emulator (emulator/radio-test.sh tune).
#
#   fake-tuner.sh LINE...   one station per line; the first is tuned at once, the rest answer a preset tap:
#                           fake-tuner.sh "fm 97.4 COOL FM" "fm 99.7 BBC R1" "fm 101.0 rotate NOW ON|SCOTT|MILLS"
#   fake-tuner.sh off       no stations: preset taps only show the frequency
# From the Mac, with --faceplate: ./tune.sh LINE... types this into the radio's console.
R=/tmp/run/wcp
[ -f /emu/libwcp-fake-tuner.so ] || { echo "no fake tuner in this run (vw-rcd330-desay-b-version-air: scripts/build_radio_dev.sh, then run.sh --hmi)"; exit 2; }
[ $# -gt 0 ] || { sed -n 6,10p "$0"; exit 2; }
mkdir -p "$R"
# The tuner reads the file when it changes, so "off" writes a list with no stations rather than removing it.
if [ "$1" = off ]; then echo "# off" > "$R/fake-tuner.tmp" && mv -f "$R/fake-tuner.tmp" "$R/fake-tuner"; exit 0; fi
printf '%s\n' "$@" > "$R/fake-tuner.tmp" && mv -f "$R/fake-tuner.tmp" "$R/fake-tuner"
echo "fake tuner: $1"
