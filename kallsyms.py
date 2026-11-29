#!/usr/bin/env python3
"""Print the symbol table (kallsyms) built into a decompressed 32-bit ARM Linux 3.x kernel image.

usage: kallsyms.py KERNEL_IMAGE [BASE]     prints "address type name", sorted by address
       BASE is the virtual address of the image's first byte (default 0xc0008000).

Layout in 3.14 (kernel/kallsyms.c), each table aligned to 4 or more bytes:
  kallsyms_addresses[num] (u32), kallsyms_num_syms (u32), kallsyms_names (len byte + token ids),
  kallsyms_markers[(num+255)/256] (u32), kallsyms_token_table (256 NUL-terminated strings),
  kallsyms_token_index[256] (u16 offsets into the token table).
The token index is found first, everything else is located backwards from it.
"""
import struct
import sys


def find_token_index(b):
    # u16[256] starting with 0, strictly increasing, small steps; the token table ends right before it.
    for off in range(0, len(b) - 512, 4):
        if b[off:off + 2] != b"\0\0":
            continue
        idx = struct.unpack_from("<256H", b, off)
        if not all(1 < idx[i + 1] - idx[i] < 32 for i in range(255)):  # tokens are 1+ chars
            continue
        # token table: the strings at idx[] must be NUL-terminated and contiguous
        for start in range(off - idx[255] - 2, off - idx[255] - 64, -1):
            if start < 0:
                break
            last = start + idx[255]
            end = b.find(b"\0", last)
            if end < 0 or end + 1 > off or off - (end + 1) > 16:  # tables are aligned to up to 16 bytes
                continue
            ok = all(b[start + idx[i + 1] - 1] == 0 for i in range(255))
            if ok:
                return off, start, idx
    raise SystemExit("token index not found")


def main():
    path = sys.argv[1]
    base = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0xC0008000
    b = open(path, "rb").read()
    ti_off, tt_off, idx = find_token_index(b)
    tokens = []
    for i in range(256):
        s = tt_off + idx[i]
        tokens.append(b[s:b.index(b"\0", s)].decode("latin-1"))

    # Scan backwards for num_syms: a u32 N followed by names that decode to N entries ending at the
    # markers table, which lies right before the token table.
    for cand in range(tt_off - 8, max(0, tt_off - 0x400000), -4):
        n = struct.unpack_from("<I", b, cand)[0]
        if not (1000 < n < 200000):
            continue
        # ARM's ".align 4" is 16 bytes: the tables after num_syms start on 16-byte boundaries.
        p = (cand + 4 + 15) & ~15
        names = []
        try:
            for _ in range(n):
                ln = b[p]
                if ln == 0:
                    raise ValueError
                names.append("".join(tokens[t] for t in b[p + 1:p + 1 + ln]))
                p += 1 + ln
        except (ValueError, IndexError):
            continue
        nmark = (n + 255) // 256
        markers = (p + 15) & ~15
        if not 0 <= tt_off - (markers + nmark * 4) < 16 or struct.unpack_from("<I", b, markers)[0] != 0:
            continue
        end = cand  # the address table is followed by zero padding up to num_syms
        while struct.unpack_from("<I", b, end - 4)[0] == 0:
            end -= 4
        addrs = struct.unpack_from("<%dI" % n, b, end - 4 * n)
        if sorted(addrs) != list(addrs) or not (base - 0x10000 <= addrs[n // 2] < base + 0x4000000):
            continue
        for a, nm in sorted(zip(addrs, names)):
            print("%08x %s %s" % (a, nm[0], nm[1:]))
        return
    raise SystemExit("kallsyms_num_syms not found")


if __name__ == "__main__":
    main()
