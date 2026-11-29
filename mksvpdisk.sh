#!/bin/bash
# Builds out/svp-disk.img (emulator only): an ext4 disk with the radio's /svp and /storage, plus the
# shim's fake device files, attached to dra7-lite as a USB disk (run.sh --hmi) and mounted by /init.
# Taken from the Docker emulator volume (emulator/prepare.sh), where the community setup has repaired the
# dump, raised appmgr's timeouts for slow emulation and installed the apps into /storage.
# ext4 features are limited to what the radio's 3.14 kernel supports.
# usage: ./mksvpdisk.sh [--candidate] [--appconnect] [--stock-timeouts]
#   default      stock SW0317: if the volume has our candidate installed (emulator/wcp-install.sh), it is
#                undone in the image (stock carplayservice back, /svp/wcp and /storage/data/wcp removed)
#   --candidate  stock plus our candidate from out/payload (the last ./build.sh), installed the way the update
#                installs it: /svp/bin/carplayservice wrapper and /svp/wcp
#   --appconnect with --candidate: App-Connect's name and Phones button turned on (off by default, vw-rcd330-desay-b-version-air docs/how-it-works.md)
#   --stock-timeouts  appmgr's own 10 s limits for an app to start or change state, as on the radio, instead
#                of the community setup's 65 s. An app that never reports ready then fails as it does in the car
#                (App-Connect, 24 November 2026); stock apps may also miss 10 s under emulation.
set -euo pipefail
keep= appc= stockto=
for a in "$@"; do
    case $a in
    --candidate) keep=--candidate ;;
    --appconnect) appc=1 ;;
    --stock-timeouts) stockto=1 ;;
    *) echo "unknown option $a" >&2; exit 2 ;;
    esac
done
. "$(dirname "$0")/env.sh"
need_image rcd330-emu
mkdir -p "$OUT"
if [ "$keep" = --candidate ]; then
    need_payload bin/carplayservice
fi
need_extracted "$EXTRACTED"
docker run --rm -e KEEP="$keep" -e APPC="$appc" -e STOCKTO="$stockto" -e EMU_VOLUME="$EMU_VOLUME" -e EXTRACTED="$EXTRACTED" -v "$EMU_VOLUME":/e:ro \
    -v "$PAYLOAD":/payload:ro -v "$EXTRACTED/svp/bin/carplayservice":/ref:ro -v "$OUT":/o alpine:3.20 sh -c '
set -e
# The volume must hold the same firmware as EXTRACTED (the kernel and root file system booted with this disk):
# its stock carplayservice is compared, from svp/wcp/stock when a candidate is installed in the volume.
v=/e/sysroot/svp/bin/carplayservice; [ -f /e/sysroot/svp/wcp/stock/carplayservice ] && v=/e/sysroot/svp/wcp/stock/carplayservice
if ! cmp -s "$v" /ref; then
    echo "volume $EMU_VOLUME is from other firmware than $EXTRACTED (its /svp/bin/carplayservice differs)." >&2
    echo "Build it from that firmware (EMU_VOLUME=NAME emulator/prepare.sh in vw-rcd330-desay-b-version-air) and" >&2
    echo "set EMU_VOLUME=NAME here." >&2
    exit 2
fi
apk add -q --no-cache e2fsprogs >/dev/null
mkdir -p /tmp/stage
cp -a /e/sysroot/svp /e/sysroot/storage /tmp/stage/
cp -a /e/sysroot/opt/mib2/fakeroot /tmp/stage/fakeroot
# Start from stock: undo a candidate the volume may have from emulator/wcp-install.sh.
if [ -f /tmp/stage/svp/wcp/stock/carplayservice ]; then
    cp -f /tmp/stage/svp/wcp/stock/carplayservice /tmp/stage/svp/bin/carplayservice
fi
rm -rf /tmp/stage/svp/wcp /tmp/stage/storage/data/wcp
# Undo the Docker emulator test scripts (vw-rcd330-desay-b-version-air emulator/*-test.sh): they patch an app in
# place and keep the stock program as NAME.orig (or NAME.real behind a wrapper). A test-patched radio needs the
# emulator-only fake tuner (/svp/wcp/fkt.so.1), so it never starts here and appmgr keeps retrying it.
for p in /tmp/stage/storage/app/*/bin/*.orig /tmp/stage/storage/app/*/bin/*.real; do
    [ -f "$p" ] || continue
    mv -f "$p" "${p%.*}"; echo "stock ${p#/tmp/stage} put back (an emulator test patch was left in the volume)"
done
rm -f /tmp/stage/storage/app/*/bin/*.new
if [ "$KEEP" = --candidate ]; then
    cp -a /payload/. /tmp/stage/svp/
    chmod 755 /tmp/stage/svp/bin/carplayservice
    mkdir -p /tmp/stage/storage/data/wcp; echo 0 > /tmp/stage/storage/data/wcp/failcount
    if [ -n "$APPC" ]; then : > /tmp/stage/storage/data/wcp/appconnect-on; echo "App-Connect changes on"; fi
    echo "svp-disk.img: stock SW0317 plus the candidate from out/payload"
else
    echo "svp-disk.img: stock SW0317"
fi
# The community patch (patch-emu.sh) raised three appmgr limits from 10000 ms (movw r1, #0x2710) to
# 65535 ms (movw r1, #0xffff). Put them back, checking each word first.
if [ -n "$STOCKTO" ]; then
    for off in $((0x744f0 - 0x8000)) $((0x73e0c - 0x8000)) $((0x73f18 - 0x8000)); do  # SW0317 appmgr
        cur=$(od -An -tx1 -j $off -N4 /tmp/stage/svp/bin/appmgr | tr -d " \n")
        case $cur in
        101702e3) ;;
        ff1f0fe3) printf "\020\027\002\343" | dd of=/tmp/stage/svp/bin/appmgr bs=1 seek=$off conv=notrunc 2>/dev/null ;;
        *) echo "appmgr at $off: unexpected $cur; not changed" >&2; exit 1 ;;
        esac
    done
    echo "appmgr: stock 10 s app timeouts"
fi
rm -f /o/svp-disk.img
mke2fs -q -t ext4 -L svpemu -O ^metadata_csum,^metadata_csum_seed,^64bit,^orphan_file,^huge_file \
    -d /tmp/stage /o/svp-disk.img 700M
echo "svp-disk.img: $(du -sh /tmp/stage | cut -f1) of files"'
