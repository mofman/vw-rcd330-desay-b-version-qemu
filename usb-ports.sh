#!/bin/bash
# Lists the USB devices on this Mac with the BUS-PORT that run.sh --usb-port takes, and their USB IDs.
# The socket is what counts: whatever is plugged into the same socket later gets the same BUS-PORT.
# Bus 0 cannot be used with --usb-port (QEMU reads bus 0 as "any bus"); plug into another socket.
# BUS-PORT comes from macOS's locationID, as libusb (and so QEMU) numbers it: bus = top byte, then one
# hex digit per hub level.
ioreg -p IOUSB -l -w0 | python3 -I -c '
import re, sys
dev = None
def show(d):
    if d:
        print("%-8s %04x:%04x  %s" % (d["port"], d.get("vid", 0), d.get("pid", 0), d["name"]))
for line in sys.stdin:
    m = re.search(r"\+-o (.*)@([0-9a-f]+) +<class IOUSBHostDevice", line)
    if m:
        show(dev)
        loc = int(m.group(2), 16)
        digits = []
        for shift in range(20, -1, -4):
            n = (loc >> shift) & 0xF
            if n == 0:
                break
            digits.append(str(n))
        dev = {"name": m.group(1), "port": "%d-%s" % (loc >> 24, ".".join(digits))}
        continue
    m = re.search(r"\"(idVendor|idProduct)\" = (\d+)", line)
    if m and dev is not None:
        dev["vid" if m.group(1) == "idVendor" else "pid"] = int(m.group(2))
show(dev)
'
