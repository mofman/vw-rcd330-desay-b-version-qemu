#!/bin/bash
# Starts the Mac-side helpers for dra7-lite (emulator only), in the Docker emulator image:
#   port 7100  glfwd-server (Mesa llvmpipe): renders the radio programs' OpenGL ES calls (libglfwd)
#   port 7101  mcu-sim.py: the radio's MCU (power, keys, vehicle), reached through the shim (libmib2emu)
# From inside the emulated radio these are 10.0.2.2:7100 and 10.0.2.2:7101 (QEMU user networking).
# usage: ./host-servers.sh [stop]
# Needs the Docker emulator built (emulator/prepare.sh); both programs come from its pinned source.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
NAME=rcd330-dra7-host
docker rm -f "$NAME" rcd330-dra7-glfwd >/dev/null 2>&1 || true
[ "${1:-}" = stop ] && exit 0
docker run -d --name "$NAME" --platform linux/arm64 -p 127.0.0.1:7100:7100 -p 127.0.0.1:7101:7101 \
    -v "${EMU_VOLUME:-rcd330-emu}":/home/ubuntu/mib2emu:ro -v "$HERE":/t:ro rcd330-emu bash -c '
    B=/home/ubuntu/mib2emu
    GALLIUM_DRIVER=llvmpipe $B/glfwd-server /tmp/glfwd.sock > /tmp/glfwd-server.log 2>&1 &
    python3 $B/scripts/mcu-sim.py --sock /tmp/mcu.sock --log /tmp/mcu-sim.log > /tmp/mcu-sim.out 2>&1 &
    for _ in $(seq 50); do [ -S /tmp/glfwd.sock ] && [ -S /tmp/mcu.sock ] && break; sleep 0.2; done
    python3 /t/emu-bridge.py 7101 /tmp/mcu.sock packets > /tmp/bridge-mcu.log 2>&1 &
    exec python3 /t/emu-bridge.py 7100 /tmp/glfwd.sock' >/dev/null
sleep 3
docker exec "$NAME" sh -c 'ls -la /tmp/*.sock; tail -n 2 /tmp/glfwd-server.log /tmp/mcu-sim.out /tmp/bridge-mcu.log'
echo "Host servers running in container $NAME. Stop: $0 stop"
