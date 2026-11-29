#!/usr/bin/env python3
"""Decompress an LZO-compressed ARM zImage (like the RCD 330 kernel) to the plain kernel Image.

usage: unlzo-kernel.py ZIMAGE_OR_UIMAGE OUT_IMAGE
Needs liblzo2 (macOS: brew install lzo; Debian: apt install liblzo2-2).
"""
import ctypes
import ctypes.util
import struct
import sys
import zlib

raw = open(sys.argv[1], "rb").read()
MAGIC = b"\x89LZO\0\r\n\x1a\n"


def header_ok(at):
    # The decompressor code itself contains the magic too; the real stream has a valid header checksum.
    d = raw[at:]
    try:
        q = 9 + 2 + 2 + 2 + 1 + 1 + 4 + 4 + 4 + 4
        q += 1 + d[q]
        return zlib.adler32(d[9:q]) & 0xFFFFFFFF == struct.unpack_from(">I", d, q)[0]
    except (IndexError, struct.error):
        return False


start = raw.find(MAGIC)
while start >= 0 and not header_ok(start):
    start = raw.find(MAGIC, start + 1)
if start < 0:
    raise SystemExit("no LZO stream found")
data, p = raw[start:], 9


def get(fmt):
    global p
    v = struct.unpack_from(fmt, data, p)[0]
    p += struct.calcsize(fmt)
    return v


get(">H"); get(">H"); get(">H"); get(">B"); get(">B")  # versions, method, level
flags = get(">I")
if flags & 0x800:
    raise SystemExit("LZO filter flag not supported")
get(">I"); get(">I"); get(">I")  # mode, mtime
name_len = get(">B")  # (p += get() would read p before get() moves it)
p += name_len
header_sum = get(">I")
assert zlib.adler32(data[9:p - 4]) & 0xFFFFFFFF == header_sum, "LZO header checksum"

path = ctypes.util.find_library("lzo2")
for cand in (path, "/opt/homebrew/lib/liblzo2.dylib", "/usr/local/lib/liblzo2.dylib", "liblzo2.so.2"):
    try:
        lib = ctypes.CDLL(cand)
        break
    except (OSError, TypeError):
        continue
else:
    raise SystemExit("liblzo2 not found (brew install lzo)")
fn = lib.lzo1x_decompress_safe
fn.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t), ctypes.c_void_p]
fn.restype = ctypes.c_int

out = bytearray()
while True:
    usize = get(">I")
    if usize == 0:
        break
    csize = get(">I")
    adler_d = get(">I") if flags & 1 else None
    crc_d = get(">I") if flags & 0x100 else None
    if flags & 2 and csize < usize:
        get(">I")
    if flags & 0x200 and csize < usize:
        get(">I")
    body = data[p:p + csize]
    p += csize
    if csize == usize:
        plain = body
    else:
        dest = ctypes.create_string_buffer(usize)
        n = ctypes.c_size_t(usize)
        assert fn(body, csize, dest, ctypes.byref(n), None) == 0 and n.value == usize, "LZO block"
        plain = dest.raw
    if adler_d is not None:
        assert zlib.adler32(plain) & 0xFFFFFFFF == adler_d, "block checksum"
    if crc_d is not None:
        assert zlib.crc32(plain) & 0xFFFFFFFF == crc_d, "block checksum"
    out += plain
open(sys.argv[2], "wb").write(out)
print("decompressed %d bytes" % len(out), file=sys.stderr)
