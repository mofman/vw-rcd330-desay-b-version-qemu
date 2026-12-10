#!/bin/bash
# Boots the RCD 330's own SW0317 kernel and userland on the dra7-lite QEMU machine, with our payload.
# usage: ./run.sh [EXTRACTED] [--usb VID:PID] [--modules|--wcp-init] [--auto] [--display] [--vnc] [--for SECONDS] [-- QEMU options]
#   EXTRACTED      the unpacked stock update: os/ (uImage, dra7-mib2-g.dtb) and rootfs/; not stored in this repo.
#                  Default: vw-rcd330-desay-b-version-air/firmware/extracted (its scripts/unpack_firmware.sh)
#   --usb VID:PID  pass that Mac USB device to the radio's USB1 port (hex). Storage devices need sudo.
#                  --usb VID passes any device of that vendor (for a dongle that changes ID when ejected).
#                  May be given more than once.
#   --usb-port B-P pass whatever is plugged into that Mac USB socket, now or later (usb-ports.sh lists them)
#   --modules      load our modules the way wcp-init does (no dongle needed), list them, unload them
#   --wcp-init     run our real wcp-init after boot and print its logs
#   --bt           our wcp-init and wcpd in the background with no screen (fast); fake-carplay answers
#                  carplayservice's socket, so pairing and iAP2 run up to the MFi certificate. Logs in
#                  /storage/data/wcp/wcp.log. Use with --usb 0bda:c820.
#   --hotplug      the radio's udevd and our service wrapper, for the dongle plug-in test; virtual disks are
#                  plugged in through the QEMU monitor (DRA7_MONITOR). Driven by test-hotplug.py
#   --wcp-off      with --hotplug: start with /storage/data/wcp/wcp-off set
#   --auto         power off when done instead of opening a shell
#   --faceplate    the live screen inside a picture of the radio in the browser, with the radio console, status
#                  and the USB devices attached; use --hmi for the app buttons. Ctrl-C quits (not Ctrl-A X)
#   --display      open a native Mac window; --hmi and --vnc also keep VNC available
#   --vnc          add the emulator screen (vnc://127.0.0.1:5902, password dongle), a USB keyboard and tablet
#   --weston SHELL with --display or --vnc: start the radio's Weston on the screen; SHELL is desktop (test) or ivi (radio)
#   --hmi          the radio's services and HMI (implies --vnc --net --weston ivi); needs mksvpdisk.sh and
#                  build-glfwd.sh; (re)starts host-servers.sh itself. The disk is stock SW0317 unless it was built
#                  with mksvpdisk.sh --candidate
#   --app CMD      with --weston and --net: run CMD (a radio program) with GL forwarding (glfwd-server, from host-servers.sh)
#   --card DIR     a virtual USB stick made from DIR (the emulator has no SD slot; the radio reads a stick the same
#                  way). DIR is either a radio/ folder (station names and logos, put at the stick's root as radio/)
#                  or a folder whose contents become the stick's root. Built in out/card.img; nothing on the Mac is
#                  formatted, and the radio's changes to it last only for this run
#   --net          USB network adapter; the Mac is 10.0.2.2 from inside (QEMU user networking)
#   --for N        stop after N seconds
# Ctrl-A X quits. Writes out/logs/console.txt (the radio's ttyS2), regs.log and regs.ann (register
# accesses, polling loops, with kernel function names). Register rules are in regs.txt.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
X=$EXTRACTED
if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then X=$1; shift; fi
need_extracted "$X"
faceplate= screen= vnc= backend=none serial=() card=
secs= usb=() virt=() append="console=ttyS2,115200n8 ignore_loglevel rdinit=/init"
while [ $# -gt 0 ]; do
    case $1 in
    --usb) # VID:PID, or VID alone for any device of that vendor: a dongle that switches from its
           # virtual CD to Wi-Fi changes product ID, and must stay with the emulator across the switch.
           # Can be given more than once. The first is named "dongle", later ones usb2, usb3, ...: the QEMU
           # monitor detaches one before a physical unplug (device_del dongle) and attaches it again after
           # (device_add usb-host,id=dongle,vendorid=0x0bda), as QEMU's macOS passthrough crashes when a
           # device it holds is pulled out.
           n=$(( ${#usb[@]} / 2 + 1 )); id=dongle; [ "$n" -gt 1 ] && id=usb$n
           case $2 in *:*) usb+=(-device "usb-host,id=$id,vendorid=0x${2%%:*},productid=0x${2##*:}") ;;
                      *) usb+=(-device "usb-host,id=$id,vendorid=0x$2") ;; esac; shift ;;
    --usb-port) # BUS-PORT (from usb-ports.sh): whatever is plugged into that Mac USB socket,
           # now or later, is attached to the radio (for any USB stick). Bus 0 would match that port number
           # on every bus in QEMU, so it is refused; use another socket.
           b=${2%%-*} p=${2#*-}
           case $b in ''|*[!0-9]*|0) echo "--usb-port $2: bus must be 1 or higher (see usb-ports.sh)"; exit 2 ;; esac
           usb+=(-device "usb-host,id=port$b-${p//./-},hostbus=$b,hostport=$p"); shift ;;
    --modules) append="$append wcptest=modules" ;;
    --wcp-init) append="$append wcptest=init" ;;
    --auto) append="$append wcpauto" ;;
    --faceplate) screen=1; faceplate=1 ;;
    --display) screen=1; backend=cocoa ;;
    --vnc) screen=1; vnc=1 ;;
    --hmi) screen=1; vnc=1; hmi=1; append="$append emunet emuweston=ivi emuhmi"
           virt+=(-netdev user,id=n0 -device usb-net,netdev=n0) ;;
    --net) # DRA7_HOSTFWD (e.g. hostfwd=tcp:127.0.0.1:2222-10.0.2.15:22) reaches a radio port from the Mac.
           append="$append emunet"; virt+=(-netdev "user,id=n0${DRA7_HOSTFWD:+,$DRA7_HOSTFWD}" -device usb-net,netdev=n0) ;;
    --bt)  # No screen or radio services: our wcp-init and wcpd on the radio's kernel, with fake-carplay
           # standing in for carplayservice's control socket. Network to the Mac included (10.0.2.2).
           bt=1; append="$append emunet wcptest=bt"; virt+=(-netdev user,id=n0 -device usb-net,netdev=n0) ;;
    --hotplug) # Plug-in test (test-hotplug.py drives it): radio udevd and our wrapper; disks are added later
               # through the QEMU monitor (DRA7_MONITOR, default tcp:127.0.0.1:5559).
               hotplug=1; append="$append wcptest=hotplug" ;;
    --wcp-off) append="$append wcpoff" ;;
    --weston) append="$append emuweston=$2"; shift ;;
    --app) append="$append emuapp=$2"; shift ;;
    --for) secs=$2; shift ;;
    --card) [ -d "$2" ] || { echo "--card $2: not a folder"; exit 2; }
            card=$(cd "$2" && pwd); shift ;;
    --) shift; break ;;
    *) echo "unknown option $1"; exit 2 ;;
    esac
    shift
done
[ -x "$OUT/qemu-system-arm" ] || { echo "run ./build.sh first"; exit 2; }
need_payload wcp

# The uImage holds a zImage after its 64-byte header; QEMU boots the zImage.
dd if="$X/os/uImage" of="$OUT/zImage" bs=64 skip=1 2>/dev/null
[ -s "$OUT/kallsyms.txt" ] || {
    # Symbols for the logs: decompress the kernel (LZO), then read its built-in symbol table.
    python3 -I "$HERE/unlzo-kernel.py" "$OUT/zImage" "$OUT/Image"
    python3 -I "$HERE/kallsyms.py" "$OUT/Image" > "$OUT/kallsyms.txt"
}
python3 -I "$HERE/emulator-dtb.py" "$X/os/dra7-mib2-g.dtb" "$OUT/emulator.dtb"
emu=()
if [ -n "${screen:-}" ]; then
    [ -f "$OUT/emufb.ko" ] || "$HERE/build-emufb.sh"
    rm -rf "$OUT/emu"; mkdir -p "$OUT/emu"; cp "$OUT/emufb.ko" "$OUT/emu/"; emu=("$OUT/emu")
    # GL forwarding client, if built (build-glfwd.sh); the server is glfwd-server.sh on the Mac side.
    [ -f "$OUT/glfwd/libglfwd.so" ] && cp "$OUT/glfwd/libglfwd.so" "$OUT/glfwd/libmib2emu.so" "$OUT/emu/"
fi
if [ -n "${bt:-}" ]; then
    [ -f "$OUT/fake-carplay" ] || "$HERE/build-fakecp.sh"
    [ -d "$OUT/emu" ] && [ -z "${screen:-}" ] && rm -rf "$OUT/emu"
    mkdir -p "$OUT/emu"; cp "$OUT/fake-carplay" "$OUT/emu/"; emu=("$OUT/emu")
fi
if [ -n "${hotplug:-}" ]; then
    need_payload bin/carplayservice
    [ -d "$OUT/emu" ] && [ -z "${screen:-}${bt:-}" ] && rm -rf "$OUT/emu"
    mkdir -p "$OUT/emu"; cp "$PAYLOAD/bin/carplayservice" "$OUT/emu/"; emu=("$OUT/emu")
    # A short start-up window, so the test reaches "watching for a dongle" quickly.
    printf 'WCP_USB_WAIT=5\n' > "$OUT/emu/test-wcp.conf"
    virt+=(-monitor "${DRA7_MONITOR:-tcp:127.0.0.1:5559,server,nowait}")
fi
if [ -n "${hmi:-}" ]; then
    [ -f "$OUT/svp-disk.img" ] || "$HERE/mksvpdisk.sh"
    [ -f "$OUT/emu/libmib2emu.so" ] || { echo "run ./build-glfwd.sh $X first"; exit 2; }
    cp "$HERE/hmi.sh" "$OUT/emu/"
    cp "$HERE/fake-phone.sh" "$OUT/emu/"   # stands in for wcpd towards App-Connect (vw-rcd330-desay-b-version-air docs/how-it-works.md)
    # The Docker emulator's fake tuner (vw-rcd330-desay-b-version-air tests/fake-tuner, built by its
    # scripts/build_radio_dev.sh): hmi.sh preloads it into the apps; ./tune.sh or /emu/fake-tuner.sh drive it.
    cp "$HERE/fake-tuner.sh" "$OUT/emu/"
    if [ -f "$WCP_REPO/out/radio-dev/libwcp-fake-tuner.so" ]; then
        cp "$WCP_REPO/out/radio-dev/libwcp-fake-tuner.so" "$OUT/emu/"
    else
        echo "No fake tuner (run scripts/build_radio_dev.sh in vw-rcd330-desay-b-version-air for ./tune.sh)"
    fi
    # fake-carplay -c REQUEST talks to the real control socket here (as wcpd does), for tests by hand.
    [ -f "$OUT/fake-carplay" ] || "$HERE/build-fakecp.sh"
    cp "$OUT/fake-carplay" "$OUT/emu/"
    # A fresh render server and MCU (radio.bin on samv71-lite, or mcu-sim.py with MCU_REAL=0) for every boot: the
    # MCU powers the radio on once per session, and mcu-sim.py sends "power on" only once per
    # session, so a reused one leaves the radio off (black screen).
    "$HERE/host-servers.sh" >/dev/null
    # snapshot=on: the disk image stays as built; changes last only for this run
    virt+=(-drive if=none,id=svpdisk,file="$OUT/svp-disk.img",format=raw,snapshot=on
           -device usb-storage,drive=svpdisk)
fi
if [ -n "$card" ]; then
    # A FAT32 stick, made in a throwaway Alpine container; a radio/ folder goes to the stick's root as radio/.
    sub=; [ "$(basename "$card")" = radio ] && sub=radio
    mkdir -p "$OUT"
    # Copied on the Mac first, without macOS's own files: a card from the Mac carries AppleDouble "._*" files,
    # which Docker may not read from /Volumes ("Operation not permitted"), and the radio does not need them.
    stage=$(mktemp -d "${TMPDIR:-/tmp}/dra7-card.XXXXXX")
    rsync -a --exclude '._*' --exclude .DS_Store --exclude .Spotlight-V100 --exclude .Trashes \
        --exclude .fseventsd --exclude .TemporaryItems "$card/" "$stage/" ||
        { echo "--card: copying $card failed" >&2; rm -rf "$stage"; exit 1; }
    trap 'rm -rf "$stage"' EXIT
    # Sized from the copy: du on the card itself reads macOS's own folders, which it may not open.
    mb=$(( $(du -sm "$stage" | cut -f1) + 64 ))
    docker run --rm -v "$stage":/src:ro -v "$OUT":/o -e SUB="$sub" -e MB="$mb" alpine:3.20 sh -c '
        set -e; apk add -q --no-cache dosfstools mtools >/dev/null
        rm -f /o/card.img; dd if=/dev/zero of=/o/card.img bs=1M count=$MB 2>/dev/null
        mkfs.vfat -F 32 -n CARD /o/card.img >/dev/null
        export MTOOLS_SKIP_CHECK=1
        if [ -n "$SUB" ]; then mmd -i /o/card.img ::/$SUB; dest=::/$SUB; else dest=::/; fi
        for f in /src/* /src/.[!.]*; do [ -e "$f" ] && mcopy -s -i /o/card.img "$f" "$dest/"; done; true'
    echo "Card: $card as a USB stick${sub:+ (at /radio)} (out/card.img)"
    virt+=(-drive if=none,id=card,file="$OUT/card.img",format=raw,snapshot=on
           -device usb-storage,drive=card,removable=on)
fi
python3 -I "$HERE/mkinitramfs.py" "$X/rootfs" "$PAYLOAD/wcp" "$HERE/init" "$OUT/initramfs.gz" ${emu[@]+"${emu[@]}"}

display=(-nographic)
# DRA7_SERIAL=tcp:127.0.0.1:5558,server,nowait: the radio console on a local socket instead of this
# terminal, for scripted runs (console.py sends commands to it and prints their output).
[ -n "${DRA7_SERIAL:-}" ] && display=(-display none -serial "$DRA7_SERIAL")
if [ -n "${screen:-}" ]; then
    # Local only, with a fixed password because macOS Screen Sharing always asks for one.
    # DRA7_SERIAL (e.g. tcp:127.0.0.1:5558,server,nowait) puts the radio console on a socket instead.
    display=(-display "$backend" -device usb-kbd -device usb-tablet)
    serial=(-serial "${DRA7_SERIAL:-mon:stdio}")
    if [ -n "${vnc:-}" ]; then
        display+=(-object secret,id=vncpw,data=dongle -vnc 127.0.0.1:2,password-secret=vncpw)
        echo "Screen: vnc://127.0.0.1:5902 (password: dongle)"
    fi
    append="console=tty0 consoleblank=0 $append"   # kernel messages on the screen too, never blanked
    # A QEMU monitor on a local socket, for screenshots: echo "screendump x.png -f png" | nc 127.0.0.1 5557
    display+=(-monitor tcp:127.0.0.1:5557,server,nowait)
fi
if [ -n "$faceplate" ]; then
    plate_dir=$(mktemp -d /tmp/dra7-faceplate.XXXXXX)
    python3 -I "$HERE/faceplate.py" "$plate_dir" "$EMU_ROOT/assets/faceplate.png" ${hmi:+"$HERE/host-servers.sh"} &
    plate_pid=$!
    trap 'kill "$plate_pid" 2>/dev/null || true; wait "$plate_pid" 2>/dev/null || true; rm -rf "$plate_dir"' EXIT
    while [ ! -s "$plate_dir/port" ]; do kill -0 "$plate_pid" || exit 1; sleep 0.1; done
    append="$append faceplate_port=$(cat "$plate_dir/port")"
    display+=(-qmp "unix:$plate_dir/qmp,server=off")
    if [ -z "${DRA7_SERIAL:-}" ]; then
        # The radio console in both this terminal and the page: a hub joins the two. A hub cannot hold the
        # monitor multiplexer (mon:stdio), so Ctrl-A X is not available here: Ctrl-C in this terminal quits
        # QEMU, and Ctrl-C typed in the page's console goes to the radio.
        # With --for, stdin is /dev/null: a stdio backend would see end-of-file at once and be dropped from the
        # hub, so the console log goes to stdout as an output-only file instead.
        term=(-chardev stdio,id=term,signal=on)
        [ -n "$secs" ] && term=(-chardev file,id=term,path=/dev/stdout)
        serial=("${term[@]}" -chardev "socket,id=web,path=$plate_dir/serial,server=off"
                -chardev hub,id=con,chardevs.0=term,chardevs.1=web -serial chardev:con)
        echo "Console: here and in the faceplate page. Ctrl-C here quits the emulator."
    fi
fi
cmd=("$OUT/qemu-system-arm" -L "$OUT/share" -M dra7-lite "${display[@]}" ${serial[@]+"${serial[@]}"} -no-reboot -kernel "$OUT/zImage"
     -dtb "$OUT/emulator.dtb" -initrd "$OUT/initramfs.gz" -append "$append"
     ${usb[@]+"${usb[@]}"} ${virt[@]+"${virt[@]}"} "$@")
mkdir -p "$LOGS"
export DRA7_LOG=$LOGS/regs.log DRA7_REGS=$HERE/regs.txt
: > "$DRA7_LOG"  # created by this user, so a QEMU run under sudo does not leave it owned by root
if [ ${#usb[@]} -gt 0 ] && [ "$(id -u)" != 0 ]; then
    # macOS only releases a USB device (storage in particular) to QEMU when QEMU runs as root.
    echo "USB passthrough: QEMU runs under sudo"
    cmd=(sudo env DRA7_LOG="$DRA7_LOG" DRA7_REGS="$DRA7_REGS" "${cmd[@]}")
fi
if [ -n "$secs" ]; then
    timeout "$secs" "${cmd[@]}" </dev/null >"$LOGS/console.txt" 2>&1 || true
else
    "${cmd[@]}" | tee "$LOGS/console.txt"
fi
python3 -I "$HERE/annotate.py" "$OUT/kallsyms.txt" "$LOGS/regs.log" > "$LOGS/regs.ann"
echo "polling loops: $(grep -c '^POLL' "$LOGS/regs.log" || true), registers touched: $(grep -c '^[RW] ' "$LOGS/regs.log" || true)"
