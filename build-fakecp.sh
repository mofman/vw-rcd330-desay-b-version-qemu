#!/bin/bash
# Builds fake-carplay (fake-carplay.c), the emulator-only stand-in for carplayservice's control socket used
# by run.sh --bt, with the same Linaro GCC 4.7 as our radio programs, so it runs on the radio's glibc.
# Output: out/fake-carplay.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
need_image rcd330-wcp-kernel
O=$OUT
mkdir -p "$O"
docker run --rm --platform linux/amd64 -v "$WORK_VOLUME":/w -v "$HERE":/s:ro -v "$O":/o rcd330-wcp-kernel bash -c '
set -e
/w/kernel/toolchain/bin/arm-linux-gnueabihf-gcc -O2 -Wall -std=gnu99 -o /o/fake-carplay /s/fake-carplay.c
/w/kernel/toolchain/bin/arm-linux-gnueabihf-strip /o/fake-carplay'
echo "Built $O/fake-carplay"
