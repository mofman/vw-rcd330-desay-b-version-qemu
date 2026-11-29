#!/usr/bin/env python3
"""Make the emulator's copy of the radio device tree. Changes only board wiring that dra7-lite does not
emulate; the kernel and all modules stay the radio's own.

usage: emulator-dtb.py RADIO.dtb OUT.dtb     (needs dtc: brew install dtc)

1. USB2 PHYs (phy@4a084000, phy@4a085000): drop phy-supply. The real supply is an LDO of the Palmas PMIC
   on I2C1, which is not emulated; without it the PHY waits forever. The kernel then uses a dummy supply.
2. omap_dwc3_1: drop extcon. On the radio a GPIO ID pin (extcon_usb1) tells the controller host or device;
   GPIO interrupts are not emulated.
3. usb@48890000 (USB1): dr_mode "host", the role the ID pin selects when a device such as the dongle is
   plugged in.
4. mcu_spi: disabled. There is no MCU behind McSPI2, and its driver thread would spin on the bus; the
   radio's services reach the MCU simulator through the community shim instead (run.sh --hmi).
"""
import re
import subprocess
import sys

src, out = sys.argv[1:3]
dts = subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", src], check=True, capture_output=True,
                     text=True).stdout


def edit_node(text, header, fn):
    """Apply fn to the body of the first node whose header line matches 'header {'."""
    i = text.index("\t" + header + " {")
    depth, j = 0, text.index("{", i)
    for k in range(j, len(text)):
        depth += {"{": 1, "}": -1}.get(text[k], 0)
        if depth == 0:
            break
    body = text[j:k]
    new = fn(body)
    if new == body:
        raise SystemExit("emulator-dtb: no change made in node " + header)
    return text[:j] + new + text[k:]


drop = lambda prop: lambda body: re.sub(r"\n\t*" + prop + r" = [^;]*;", "", body, count=1)
dts = edit_node(dts, "phy@4a084000", drop("phy-supply"))
dts = edit_node(dts, "phy@4a085000", drop("phy-supply"))
dts = edit_node(dts, "omap_dwc3_1@48880000", drop("extcon"))
dts = edit_node(dts, "mcu_spi", lambda b: b.replace('compatible = "mcu_spi";',
                                                     'compatible = "mcu_spi";\n\t\t\t\tstatus = "disabled";', 1))
dts = edit_node(dts, "usb@48890000", lambda b: b.replace('dr_mode = "otg";', 'dr_mode = "host";', 1))
subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb", "-o", out, "-"], input=dts, text=True, check=True)
