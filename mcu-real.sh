#!/bin/bash
# The real MCU firmware behind the emulated radio's MCU link, in place of mcu-sim.py (emulator only):
# samv71-lite runs radio.bin, and mcu-link.py speaks the kernel driver's SPI protocol to it and serves the
# shim's TCP port (127.0.0.1:7101, the radio's 10.0.2.2:7101).
#
#   ./mcu-real.sh [RADIO_BIN] [--port N] [--for N]     start both in the background; logs in out/logs:
#       mcu-link.log   every packet both ways, decoded ("SoC->MCU 5401 03 00"), and the MCU's power pins
#       mcu-regs.log   samv71-lite's register, pin, reset and DMA log (see samv71-lite.c)
#   ./mcu-real.sh stop
#   echo "cmd 5401 03 00" > out/mcu-link.ctl            send a command to the MCU by hand
#
# host-servers.sh starts this by default (MCU_REAL unset or 1: the stock radio.bin; a path: that radio.bin;
# MCU_REAL=0: mcu-sim.py instead).
# MCU_LINK_ARGS: mcu-link.py options. The default "--nm 01 --user-on --coding 3=1,5=1,6=1 --car mcu-car.txt" is a car
# with the ignition on: an OSEK NM partner keeps the CAN awake (without one the MCU powers the SoC down after about
# 6 s), the radio is told "user on" (the screen stays off otherwise), the coding has App-Connect on (CarLife, CarPlay
# and MirrorLink, as a real car's radio reports; the emulated MCU's own coding is blank), and mcu-car.txt sends the
# ignition and the frame that starts BAP.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
BIN=$EXTRACTED/radio.bin
PORT=7101
FOR=
stop() {
    if [ -f "$OUT/mcu-real.pids" ]; then
        kill $(cat "$OUT/mcu-real.pids") 2>/dev/null || true
        pkill -f "mcu-link.sock" 2>/dev/null || true     # mcu-run.sh's QEMU child
    fi
    rm -f "$OUT/mcu-real.pids"
    return 0
}
while [ $# -gt 0 ]; do
    case $1 in
    stop) stop; exit 0 ;;
    --port) PORT=$2; shift 2 ;;
    --for) FOR=$2; shift 2 ;;
    *) BIN=$1; shift ;;
    esac
done
[ -f "$BIN" ] || { echo "no radio.bin at $BIN" >&2; exit 2; }
# The bootloader's CRC check (mcu-crc.py), here in the foreground so run.sh --hmi stops with the reason; mcu-run.sh
# checks again. MCU_CRC=off runs a file that fails, to see what it would do if it were flashed.
if ! python3 -I "$HERE/mcu-crc.py" "$BIN" >&2; then
    [ "${MCU_CRC:-}" = off ] || { echo "MCU not started: the radio's bootloader would refuse this radio.bin (MCU_CRC=off runs it anyway)" >&2; exit 3; }
fi
stop
mkdir -p "$LOGS"
sock=$OUT/mcu-link.sock
rm -f "$sock" "$LOGS/mcu-link.log"
# MCU_QEMU_ARGS: more QEMU options (e.g. "-s -S" for a debugger on :1234). MCU_QEMU_MONITOR=PATH: a QEMU monitor on that Unix socket (to read the MCU's memory: xp /4xb 0x2040...)
nohup "$HERE/mcu-run.sh" "$BIN" ${FOR:+--for "$FOR"} -- ${MCU_QEMU_MONITOR:+-monitor unix:$MCU_QEMU_MONITOR,server=on,wait=off} ${MCU_QEMU_ARGS:-} \
    -chardev socket,id=mculink,path="$sock",server=on,wait=off > "$LOGS/mcu-run.out" 2>&1 &
echo $! > "$OUT/mcu-real.pids"
for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.05; done
nohup python3 -I "$HERE/mcu-link.py" --qemu "$sock" --listen "$PORT" --ctl "$OUT/mcu-link.ctl" \
    --log "$LOGS/mcu-link.log" ${MCU_LINK_ARGS:---nm 01 --user-on --coding 3=1,5=1,6=1 --car $HERE/mcu-car.txt} < /dev/null > "$LOGS/mcu-link.out" 2>&1 &
echo $! >> "$OUT/mcu-real.pids"
echo "MCU: $BIN ($(md5 -q "$BIN")) on 127.0.0.1:$PORT; logs $LOGS/mcu-link.log $LOGS/mcu-regs.log"
