#!/bin/bash
# Builds emufb/emufb.ko (emulator only) for the radio's own kernel, and checks every import
# against the radio kernel's CRCs. Output: out/emufb.ko
#
# Uses its own copy of the radio-compatible tree (/w/kernel/emu) with FB_TILEBLITTING off: the radio
# kernel was built that way (register_framebuffer's CRC only matches with it off), and the option adds a
# field to struct fb_info. The Wi-Fi/Bluetooth tree (/w/kernel/wcp) is not touched.
. "$(dirname "$0")/env.sh"
need_image rcd330-wcp-kernel
mkdir -p "$OUT"
docker run --rm --platform linux/amd64 -v "$EMU_ROOT/emufb":/emufb:ro -v "$OUT":/out -v "$WORK_VOLUME":/w \
    rcd330-wcp-kernel bash -c '
set -euo pipefail
K=/w/kernel E=/w/kernel/emu
export ARCH=arm CROSS_COMPILE=$K/toolchain/bin/arm-linux-gnueabihf-
[ -f $K/wcp/Module.symvers ] || { echo "run ./build.sh in vw-rcd330-desay-b-version-air first (kernel tree)"; exit 2; }
if [ ! -f $E/.emu-configured ]; then
    rm -rf $E; cp -a $K/wcp $E
    $K/src/scripts/config --file $E/.config -d FB_TILEBLITTING
    make -s -C $K/src O=$E olddefconfig
    make -s -C $K/src O=$E LOCALVERSION= prepare
    touch $E/.emu-configured
fi
# Link against the radio kernel'"'"'s own export list. modpost also reads vmlinux when it exists, and this
# tree'"'"'s vmlinux (built with FB_TILEBLITTING on) would override it with the wrong CRCs.
cp /w/fw/radio.symvers $E/Module.symvers
rm -f $E/vmlinux
rm -rf /tmp/emufb; cp -r /emufb /tmp/emufb; echo "obj-m := emufb.o" > /tmp/emufb/Kbuild
make -s -C $K/src O=$E M=/tmp/emufb LOCALVERSION= modules
cp /tmp/emufb/emufb.ko /tmp/emufb/emufb.mod.c /out/
# Independent check: the CRC this tree computes for an fb symbol must equal the radio'"'"'s.
make -s -C $K/src O=$E LOCALVERSION= drivers/video/fbdev/core/fbmem.o
own=$(${CROSS_COMPILE}nm $E/drivers/video/fbdev/core/fbmem.o | awk "/__crc_register_framebuffer\$/{print \$1}")
radio=$(awk -F"\t" "\$2==\"register_framebuffer\"{print \$1}" /w/fw/radio.symvers)
[ $((0x$own)) -eq $((radio)) ] || { echo "struct fb_info differs from the radio kernel ($own vs $radio)"; exit 1; }
echo "emufb: built; struct fb_info layout matches the radio kernel (register_framebuffer CRC $radio)"'
