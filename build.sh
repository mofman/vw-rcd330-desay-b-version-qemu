#!/bin/bash
# Builds QEMU with the dra7-lite machine (dra7-lite.c), for booting the RCD 330's own kernel on a Mac.
# Downloads a pinned QEMU release, adds the machine, builds only the ARM system emulator.
# Output: out/qemu-system-arm. Needs the build tools Homebrew's qemu uses
# (brew install ninja meson pkg-config glib pixman).
set -euo pipefail
QEMU_VERSION=11.1.3
QEMU_SHA256=5a8289c7940dc77d3873c81a6c29ba3afe1446fc9d36e77fa1658cdbecb84b22
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
SRC=$OUT/src/qemu-$QEMU_VERSION
mkdir -p "$OUT/src"

if [ ! -d "$SRC" ]; then
    tarball=$OUT/src/qemu-$QEMU_VERSION.tar.xz
    [ -f "$tarball" ] || curl -fL -o "$tarball" "https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz"
    echo "$QEMU_SHA256  $tarball" | shasum -a 256 -c -
    tar -C "$OUT/src" -xf "$tarball"
fi

# Add the machine (idempotent): source file, Kconfig entry and meson entry.
cp "$HERE/dra7-lite.c" "$SRC/hw/arm/dra7-lite.c"
# Drop an older copy of the Kconfig entry (it is always last), then add the current one.
awk '/^config DRA7_LITE$/ {exit} {print}' "$SRC/hw/arm/Kconfig" > "$SRC/hw/arm/Kconfig.new"
mv "$SRC/hw/arm/Kconfig.new" "$SRC/hw/arm/Kconfig"
cat >> "$SRC/hw/arm/Kconfig" <<'EOF'
config DRA7_LITE
    bool
    default y
    depends on TCG && ARM
    select A15MPCORE
    select SERIAL_MM
    select USB_DWC3
EOF
grep -q 'dra7-lite.c' "$SRC/hw/arm/meson.build" ||
    printf "arm_common_ss.add(when: 'CONFIG_DRA7_LITE', if_true: files('dra7-lite.c'))\n" >> "$SRC/hw/arm/meson.build"

# Emulator-only: usb-storage takes vendorid= and productid=, so a disk can stand in for a device such as the
# Wi-Fi dongle's driver disk (0bda:1a2b) in test-hotplug.py. Applied once.
grep -q 'dra7-emu: stand in' "$SRC/hw/usb/dev-storage-classic.c" ||
    patch -d "$SRC" -p1 --forward < "$HERE/qemu-usb-storage-ids.patch"

cd "$SRC"
# slirp gives the emulated radio a network link to the Mac (QEMU user networking, brew install libslirp).
args="--target-list=arm-softmmu --disable-docs --disable-werror --disable-tools --disable-guest-agent \
--disable-capstone --enable-slirp"
# The build folder holds absolute paths, so it is made again when the options change or this repo has moved.
stamp="$args $PWD"
if [ "$(cat build/.dra7-configure 2>/dev/null)" != "$stamp" ]; then
    rm -rf build; ./configure $args; echo "$stamp" > build/.dra7-configure
fi
ninja -C build qemu-system-arm
# Replace, not overwrite: macOS kills a signed binary that was rewritten in place.
rm -f "$OUT/qemu-system-arm"; cp build/qemu-system-arm "$OUT/qemu-system-arm"
# Keyboard maps for the VNC screen (QEMU looks for them in its data directory, passed with -L).
rm -rf "$OUT/share"; mkdir -p "$OUT/share"; cp -R pc-bios/keymaps "$OUT/share/keymaps"
echo "Built $OUT/qemu-system-arm"
