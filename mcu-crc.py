#!/usr/bin/env python3
"""Checks a radio.bin the way the MCU's bootloader does when it is flashed (emulator only).

usage: mcu-crc.py RADIO_BIN        exit 0: the bootloader would accept it; 1: it would not; 2: not a radio.bin

samv71-lite loads radio.bin straight into flash, so it boots files the real bootloader refuses. Flashed, such a
file stops part-way and leaves the radio in its bootloader (a friend's patched SW0317 radio.bin, which kept the
stock CRCs, stopped at 65%: the end of the first changed sector).

What the bootloader does (SW0317, read with REA; vw-rcd330-desay-b-version-air docs/mcu.md):
  sectors   the table at 0x405834: 9 x (address, length), 0x406000 (the header, 8 KB), 0x408000 (96 KB),
            0x420000 ... 0x4e0000 (128 KB each)
  check     after writing a sector (0x400ebc, state 7), 0x4011ec takes CRC-16/XMODEM (0x401354, table
            0x4045a8, init 0) of the sector padded to its full length with FF and compares it with the header's;
            two retries, then status 0x55a5 and no RUN_APPLICATION marker (the app is not started)
  header    at 0x406000: +0x00 "RUN_APPLICATION", +0x10 "GEN2_PQ_MP2017"; +0x38 u32 byte sum of the
            FF-padded 1 MB image; +0x3c 12 u16 CRCs: 3 bootloader blocks of 8 KB, the header sector, then one
            per table sector; +0x54 their complements (the ones used), then the sum's. The header sector's own
            CRC is taken with +0x38..+0x53 zeroed and +0x54..+0xd3 FF
The sum and the complements are reported but not seen checked by the bootloader; a CRC mismatch is fatal.
"""
import struct
import sys

BASE, SIZE, HDR, TABLE = 0x400000, 0x100000, 0x6000, 0x5834


def crc16(data, c=0):
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    raw = open(sys.argv[1], "rb").read()
    if len(raw) > SIZE or len(raw) < HDR + 0x100:
        print("radio.bin check: %s is %d bytes, not a radio.bin" % (sys.argv[1], len(raw)))
        return 2
    img = bytearray(raw + b"\xff" * (SIZE - len(raw)))
    h = img[HDR:HDR + 0x100]
    if not h.startswith(b"RUN_APPLICATION") or h[0x10:0x1e] != b"GEN2_PQ_MP2017":
        print("radio.bin check: no RUN_APPLICATION / GEN2_PQ_MP2017 header at 0x406000")
        return 2
    want = struct.unpack("<12H", h[0x3c:0x54])
    bad, notes = [], []

    blocks = [(BASE + i * 0x2000, 0x2000) for i in range(3)]
    blocks += [struct.unpack("<II", img[TABLE + 8 * i:TABLE + 8 * i + 8]) for i in range(9)]
    used = 0
    for i, (addr, n) in enumerate(blocks):
        off = addr - BASE
        if off < 0 or off + n > SIZE:
            print("radio.bin check: sector table entry %d (0x%x, 0x%x) is outside flash" % (i, addr, n))
            return 2
        data = bytearray(img[off:off + n])
        if off == HDR:
            data[0x38:0x54] = b"\0" * 0x1c
            data[0x54:0xd4] = b"\xff" * 0x80
        if i >= len(want) or (want[i] == 0 and data.count(0xFF) == n):
            continue             # an unused, empty sector
        used += 1
        got = crc16(data)
        exp = want[i] if i < len(want) else None
        if got != exp:
            pct = 100.0 * (off + n) / len(raw)      # of the file, as the update shows progress
            bad.append("0x%06x +0x%05x  CRC %04x, header says %04x (flashing stops at about %d%%)"
                       % (addr, n, got, exp, min(pct, 100)))
    total = sum(img) & 0xFFFFFFFF
    if struct.unpack("<I", h[0x38:0x3c])[0] != total:
        notes.append("byte sum %08x, header says %08x" % (total, struct.unpack("<I", h[0x38:0x3c])[0]))
    comp = struct.unpack("<%dH" % used, h[0x54:0x54 + 2 * used])
    if any(c != (~w & 0xFFFF) for c, w in zip(comp, [w for w in want if w][:used])):
        notes.append("CRC complements at 0x406054 do not match the CRCs")
    for n in notes:
        print("radio.bin check: note: %s (not seen checked by the bootloader)" % n)
    if bad:
        print("radio.bin check: the MCU bootloader would REJECT %s:" % sys.argv[1])
        for b in bad:
            print("  " + b)
        return 1
    print("radio.bin check: CRCs OK (%d sectors)" % used)
    return 0


if __name__ == "__main__":
    sys.exit(main())
