#!/bin/bash
# Builds the emulator-only preload libraries for the radio's own userland, from the pinned community
# emulator source: libglfwd.so (GL forwarding client, plus glfwd/0001-radio-libraries.patch)
# and libmib2emu.so (hardware shim: MCU link to mcu-sim.py, fake device files).
# usage: ./build-glfwd.sh [EXTRACTED]  (the unpacked stock update, default vw-rcd330-desay-b-version-air/firmware/extracted; its rootfs/ is linked against)
# Output: out/glfwd/libglfwd.so and libmib2emu.so.
#
# Headers: Wayland 1.9.0 (pinned; the radio's libwayland-client predates 1.9, and the 1.9 scanner emits only
# calls it has), Khronos EGL/GLES2 headers from Alpine's mesa-dev. Compiler: the Linaro GCC 4.7 used for
# libwcp-carplay.so, so the library runs on the radio's glibc.
. "$(dirname "$0")/env.sh"
X=${1:-$EXTRACTED}
need_extracted "$X"
need_image rcd330-wcp-kernel
WAYLAND_VERSION=1.9.0
WAYLAND_SHA256=9c8770720aa0034479735f58a4dc4ca9b172ecfede28f5134312e135b7301efa
O=$OUT/glfwd
SRC=$OUT/src
rm -rf "$O"; mkdir -p "$O/include" "$O/gen" "$O/radio-lib" "$SRC"

tarball=$SRC/wayland-$WAYLAND_VERSION.tar.xz
[ -f "$tarball" ] || curl -fL -o "$tarball" "https://wayland.freedesktop.org/releases/wayland-$WAYLAND_VERSION.tar.xz"
echo "$WAYLAND_SHA256  $tarball" | shasum -a 256 -c -
[ -d "$SRC/wayland-$WAYLAND_VERSION" ] || tar -C "$SRC" -xf "$tarball"

# The pinned community source (downloaded by ./build.sh in vw-rcd330-desay-b-version-air), patched for the radio's libraries.
docker run --rm -v "$WORK_VOLUME":/w -v "$O":/o alpine:3.20 sh -c '
    mkdir -p /o/src && tar -xzf /w/dl/emulator.tar.gz -C /o/src --strip-components=1'
patch -s -d "$O/src" -p1 < "$EMU_ROOT/glfwd/0001-radio-libraries.patch"

# Headers and generated code.
docker run --rm -v "$SRC/wayland-$WAYLAND_VERSION":/wl:ro -v "$O":/o alpine:3.20 sh -c '
set -e
apk add -q --no-cache build-base expat-dev mesa-dev python3 >/dev/null
gcc -O2 -I/wl/src -o /tmp/wayland-scanner /wl/src/scanner.c /wl/src/wayland-util.c -lexpat
/tmp/wayland-scanner client-header < /wl/protocol/wayland.xml > /o/include/wayland-client-protocol.h
cp /wl/src/wayland-client.h /wl/src/wayland-client-core.h /wl/src/wayland-util.h /wl/src/wayland-version.h \
   /wl/src/wayland-egl.h /wl/src/wayland-egl-core.h /o/include/ 2>/dev/null || true
cp -r /usr/include/EGL /usr/include/GLES2 /usr/include/KHR /o/include/
python3 /o/src/glfwd/glfwd-gen.py /o/gen'

# The radio's own libwayland-client to link against (only its exported symbols matter).
cp "$X/rootfs/usr/lib/libwayland-client.so.0.3.0" "$O/radio-lib/libwayland-client.so"

docker run --rm --platform linux/amd64 -v "$WORK_VOLUME":/w -v "$O":/o rcd330-wcp-kernel bash -c '
set -e
/w/kernel/toolchain/bin/arm-linux-gnueabihf-gcc -shared -fPIC -O2 -Wall -Wno-unused-function -std=gnu99 \
    -I/o/gen -I/o/src/glfwd -I/o/include -o /o/libglfwd.so /o/src/glfwd/glfwd-client.c \
    -ldl -lpthread -L/o/radio-lib -lwayland-client -Wl,--allow-shlib-undefined
/w/kernel/toolchain/bin/arm-linux-gnueabihf-strip --strip-unneeded /o/libglfwd.so
# The radio'"'"'s glibc 2.15 headers have no O_TMPFILE (Linux 3.11); the shim only tests it in open() flags.
/w/kernel/toolchain/bin/arm-linux-gnueabihf-gcc -shared -fPIC -O2 -Wall -std=gnu99 -DO_TMPFILE=0 \
    -o /o/libmib2emu.so /o/src/shim/mib2emu-shim.c -ldl -lpthread
/w/kernel/toolchain/bin/arm-linux-gnueabihf-strip --strip-unneeded /o/libmib2emu.so'
# Anything the radio library lacks would fail at load time; list what we need from it.
missing=$(nm -D --undefined-only "$O/libglfwd.so" | awk '{print $2}' | grep '^wl_' |
    while read -r s; do nm -D --defined-only "$O/radio-lib/libwayland-client.so" | grep -q " $s\$" || echo "$s"; done)
[ -z "$missing" ] || { echo "not in the radio's libwayland-client: $missing"; exit 1; }
echo "Built $O/libglfwd.so (all Wayland calls exist in the radio's libwayland-client) and $O/libmib2emu.so"
