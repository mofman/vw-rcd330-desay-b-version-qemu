#!/bin/bash
# Boots the RCD 330's MCU firmware (radio.bin) on the samv71-lite machine (samv71-lite.c, built by build.sh).
#
#   ./mcu-run.sh [RADIO_BIN] [--for N] [-- QEMU options]
#
# RADIO_BIN defaults to vw-rcd330-desay-b-version-air/firmware/extracted/radio.bin. Logs, in out/logs/:
#   mcu-regs.log   every peripheral register touched (once, with the code address), polling loops, flash commands
#   mcu-uart.log   bytes written to registers marked "tx" in mcu-regs.txt
#   mcu-qemu.log   exceptions (faults, interrupts) and guest errors, from QEMU's -d
#
# The file is first checked as the MCU's bootloader checks it when flashed (mcu-crc.py: a CRC-16 per sector,
# against the header at 0x406000). samv71-lite itself skips the bootloader, so without this it would boot a file
# the car refuses part-way through flashing. A file that fails is not run; MCU_CRC=off runs it anyway.
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
BIN=$EXTRACTED/radio.bin
FOR=
while [ $# -gt 0 ]; do
    case $1 in
    --for) FOR=$2; shift 2 ;;
    --) shift; break ;;
    *) BIN=$1; shift ;;
    esac
done
[ -f "$BIN" ] || { echo "no radio.bin at $BIN" >&2; exit 2; }
if ! python3 -I "$HERE/mcu-crc.py" "$BIN"; then
    [ "${MCU_CRC:-}" = off ] || { echo "not run: flashing this radio.bin would fail (MCU_CRC=off runs it anyway)" >&2; exit 3; }
    echo "MCU_CRC=off: running it anyway"
fi
mkdir -p "$LOGS"
export SAMV71_LOG=$LOGS/mcu-regs.log SAMV71_UART=$LOGS/mcu-uart.log SAMV71_REGS=${SAMV71_REGS:-$HERE/mcu-regs.txt} SAMV71_MAX_RESETS=${SAMV71_MAX_RESETS:-5}
cmd=("$OUT/qemu-system-arm" -M samv71-lite -kernel "$BIN" -nographic -serial none -monitor none
     -d ${MCU_QEMU_DEBUG:-guest_errors,unimp} -D "$LOGS/mcu-qemu.log" "$@")
echo "radio.bin: $BIN ($(md5 -q "$BIN"))"
if [ -n "$FOR" ]; then
    timeout "$FOR" "${cmd[@]}" || true
else
    "${cmd[@]}"
fi
echo "logs: $LOGS/mcu-regs.log $LOGS/mcu-qemu.log $LOGS/mcu-uart.log"
