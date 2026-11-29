#!/usr/bin/env python3
"""Build the dra7-lite initramfs: the radio's own userland plus our payload, as a gzip'd newc cpio.

usage: mkinitramfs.py ROOTFS PAYLOAD INIT OUT [EMU_DIR]
  ROOTFS   the extracted stock rootfs (radio busybox, glibc, kmod, bluez, iw, stock kernel modules)
  PAYLOAD  out/payload/wcp from ./build.sh; placed at /svp/wcp, where the radio has it
  INIT     the script to run as /init
  EMU_DIR  optional emulator-only files (emufb.ko), placed at /emu
Written in Python so no root is needed for /dev/console, and so the extracted tree's absolute
symlinks (pointing into ROOTFS on this computer) become links inside the image.
"""
import gzip
import os
import stat
import sys

ROOTFS, PAYLOAD, INIT, OUT = sys.argv[1:5]
EMU_DIR = sys.argv[5] if len(sys.argv) > 5 else None
ROOTFS = os.path.realpath(ROOTFS)

TAKE = ["bin", "sbin", "lib", "etc", "usr/bin", "usr/sbin", "usr/lib", "usr/share/X11/xkb"]
# Only the fonts and firmware blobs are left out. The radio's services need the media libraries too
# (the stock carplayservice links libavcodec, mediaservice GStreamer).
SKIP_PREFIX = ["usr/lib/fonts", "lib/firmware"]
SKIP_NAME = ()

entries = {}  # path in image -> (mode, data, rdev)


def add_dirs(path):
    parts = path.strip("/").split("/")
    for i in range(1, len(parts)):
        entries.setdefault("/".join(parts[:i]), (stat.S_IFDIR | 0o755, b"", 0))


def add(path, mode, data=b"", rdev=0):
    path = path.strip("/")
    add_dirs(path)
    entries[path] = (mode, data, rdev)


def link_target(host_path):
    t = os.readlink(host_path)
    if os.path.isabs(t) and (t + "/").startswith(ROOTFS + "/"):
        t = "/" + os.path.relpath(t, ROOTFS)
    return t


def add_tree(host_root, image_root, skip=lambda rel: False):
    for dirpath, dirnames, filenames in os.walk(host_root):
        rel_dir = os.path.relpath(dirpath, host_root)
        for name in sorted(dirnames + filenames):
            hp = os.path.join(dirpath, name)
            rel = os.path.normpath(os.path.join(rel_dir, name))
            if skip(rel):
                if name in dirnames:
                    dirnames.remove(name)
                continue
            ip = os.path.join(image_root, rel)
            st = os.lstat(hp)
            if stat.S_ISLNK(st.st_mode):
                add(ip, stat.S_IFLNK | 0o777, link_target(hp).encode())
            elif stat.S_ISDIR(st.st_mode):
                add(ip, stat.S_IFDIR | 0o755)
            elif stat.S_ISREG(st.st_mode) and st.st_size == 0 and name.endswith(".kmod"):
                # The rootfs extraction turned kmod's symlinks (modprobe.kmod -> kmod) into empty files.
                add(ip, stat.S_IFLNK | 0o777, b"/bin/kmod")
            elif stat.S_ISREG(st.st_mode):
                add(ip, stat.S_IFREG | (st.st_mode & 0o777), open(hp, "rb").read())


for top in TAKE:
    def skip(rel, top=top):
        full = os.path.join(top, rel)
        return any(full.startswith(p) for p in SKIP_PREFIX) or (SKIP_NAME and os.path.basename(rel).startswith(SKIP_NAME))
    add_tree(os.path.join(ROOTFS, top), top, skip)

add_tree(PAYLOAD, "svp/wcp")
if EMU_DIR:
    add_tree(EMU_DIR, "emu")
for d in ("dev", "proc", "sys", "tmp", "run", "mnt", "media", "storage/data", "var/run", "var/lib", "root"):
    add(d, stat.S_IFDIR | 0o755)
add("dev/console", stat.S_IFCHR | 0o600, rdev=(5, 1))
add("dev/null", stat.S_IFCHR | 0o666, rdev=(1, 3))
add("init", stat.S_IFREG | 0o755, open(INIT, "rb").read())


def newc(ino, name, mode, data, rdev):
    nb = name.encode() + b"\0"
    maj, mnr = rdev if rdev else (0, 0)
    hdr = "070701" + "".join("%08X" % v for v in (
        ino, mode, 0, 0, 1, 0, len(data), 0, 0, maj, mnr, len(nb), 0))
    out = hdr.encode() + nb
    out += b"\0" * (-len(out) % 4) + data
    return out + b"\0" * (-len(out) % 4)


with gzip.open(OUT, "wb", compresslevel=1) as f:
    for ino, path in enumerate(sorted(entries), 1):
        mode, data, rdev = entries[path]
        f.write(newc(ino, path, mode, data, rdev))
    f.write(newc(0, "TRAILER!!!", 0, b"", 0))
print("%s: %d entries" % (OUT, len(entries)), file=sys.stderr)
