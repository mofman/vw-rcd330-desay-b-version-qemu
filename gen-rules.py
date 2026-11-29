#!/usr/bin/env python3
"""Turn the polling loops in an annotated dra7-lite log into register rules.

usage: gen-rules.py ANNOTATED_LOG RULES_FILE
Appends a rule for every polled address not already in RULES_FILE, based on which kernel function
was polling it. Unknown pollers are printed and left for a person to decide.
"""
import re
import sys

# kernel function polling -> (rule, why). Rules use the dra7-lite rules syntax after the address.
KNOWN = {
    "_omap3_wait_dpll_status": ("dpll", "DPLL IDLEST: follows CLKMODE"),
    "omap4_cminst_wait_module_idle": ("clkctrl", "CLKCTRL: IDLEST follows MODULEMODE"),
    "_omap4_wait_target_ready": ("clkctrl", "CLKCTRL: IDLEST follows MODULEMODE"),
    # _wait_softreset_complete reads SYSSTATUS (RESETDONE must be 1) or SYSCONFIG (SOFTRESET must clear).
    # The value read tells which: SYSCONFIG polls still show the SOFTRESET bit the kernel wrote.
    "omap_i2c_reset": ("1 1", "I2C SYSS: reset done"),
    "omap_dss_reset": ("1 1", "DSS SYSSTATUS: reset done"),
    "mcspi_wait_for_reg_bit": ("7 7", "McSPI CHSTAT: transfer done"),
}

log, rules_path = sys.argv[1:3]
try:
    have = {l.split()[0].lower() for l in open(rules_path) if l.strip() and not l.startswith("#")}
except FileNotFoundError:
    have = set()

new, unknown = [], set()
for line in open(log):
    m = re.match(r"POLL ([0-9a-f]{8}) = ([0-9a-f]{8})\s+pc~\w+\((\w+)\+0x(\w+)\) lr=\w+(?:\((\w+)\+)?", line)
    if not m:
        continue
    addr, val, pcfn, pcoff, lrfn = m.groups()
    if addr in have:
        continue
    rule = None
    for fn in (lrfn, pcfn):
        if fn in KNOWN:
            rule = KNOWN[fn]
            break
    if not rule and pcfn == "_wait_softreset_complete":
        v = int(val, 16)
        rule = ("1 0", "SYSCONFIG: SOFTRESET self-clears") if v & 1 else ("1 1", "SYSSTATUS: reset done")
    if not rule:
        unknown.add((addr, pcfn, lrfn))
        continue
    have.add(addr)
    new.append("%s %-8s # %s (%s)" % (addr, rule[0], rule[1], lrfn if lrfn in KNOWN else pcfn))

with open(rules_path, "a") as f:
    for r in new:
        f.write(r + "\n")
print("%d new rules" % len(new))
for u in sorted(unknown):
    print("unhandled poll:", *u)
