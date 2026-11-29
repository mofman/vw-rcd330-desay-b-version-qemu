#!/usr/bin/env python3
"""Emulator test of the dongle plug-in rule: the radio's own kernel, udevd, udev rules and mount scripts.

usage: ./test-hotplug.py [EXTRACTED]
  EXTRACTED  the unpacked stock update (os/, rootfs/), as for run.sh (default vw-rcd330-desay-b-version-air/firmware/extracted);
             needs ./build.sh here and ./build.sh in vw-rcd330-desay-b-version-air first

Boots the emulator twice (run.sh --hotplug), plugs virtual USB disks in and out through the QEMU monitor
and checks what the radio does with each. The dongle's driver disk is a small FAT12 disk labelled REALTEK
that reports the dongle's USB ID 0bda:1a2b (QEMU patched with qemu-usb-storage-ids.patch). Disks are FAT,
mounted by the radio's own mount.sh with its Tuxera FAT driver, as on the radio.

Boot 1, feature on:
  1. the rule is written to udev's runtime folder (RAM) and wcp-init keeps watching after start-up
  2. a normal USB stick still mounts and still sends "usb storage" (the stock behaviour)
  3. with ejecting disabled, so the disk stays: udev runs only wcp-hotplug for the driver disk, nothing
     mounts and no "usb storage" message is sent
  4. with ejecting enabled: the same, and the disk is ejected
  5. disks with no USB parent (the SD slot's case) still get the radio's mount script
  6. the dongle coming back with its Wi-Fi ID (0bda:c820) after start-up is picked up
  7. a card with wcp-hotplug-off removes the rule at once
  8. after that, the driver disk is mounted again as stock does
  9. a card with wcp-hotplug-on clears the switch
Boot 2, wcp-off on /storage:
 10. no rule is written, and the driver disk is mounted as stock does

The SD slot itself cannot be tested here: the emulator has no SD controller. Check 5 covers it by rule
matching: the SD card is mmcblk1, a disk with no USB parent, like the disks checked there.
Nothing here touches a radio, an SD card or a USB device on this Mac.
"""
import os
import re
import signal
import socket
import subprocess
import sys
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = HERE
OUT = os.path.join(TOP, "out", "hotplug")
WCP_REPO = os.environ.get("WCP_REPO", os.path.join(TOP, "..", "vw-rcd330-desay-b-version-air"))  # as env.sh
EXTRACTED = os.environ.get("EXTRACTED", os.path.join(WCP_REPO, "firmware", "extracted"))
SERIAL, MONITOR = 5558, 5559
RULE = "/var/run/udev/rules.d/zz-wcp-dongle-disk.rules"
DRIVES = {"dongle-a": "dongle", "dongle-b": "dongle", "dongle-c": "dongle", "stick": "stick",
          "stick-off": "stick-off", "stick-on": "stick-on", "wifi": "wifi"}
DONGLE = ",vendorid=0x0bda,productid=0x1a2b"
# The radio's traces of a USB disk: usb-if1.sh's log and message file, and mount.sh's marker files.
TRACES = "grep -c udisk /tmp/usb-if.log; ls /tmp/.automount-* 2>/dev/null"
fails = []


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + ("" if ok or not detail else "\n     " + str(detail).replace("\n", "\n     ")))
    if not ok:
        fails.append(name)


def images():
    """FAT disks made in a throwaway Alpine container; nothing on this Mac is formatted."""
    os.makedirs(OUT, exist_ok=True)
    script = r"""
set -e
apk add -q --no-cache dosfstools mtools >/dev/null
cd /o
mk() { # name size_mb label fat files...
    n=$1 s=$2 l=$3 f=$4; shift 4
    rm -f $n.img; dd if=/dev/zero of=$n.img bs=1M count=$s 2>/dev/null
    mkfs.vfat -F $f -n $l $n.img >/dev/null
    for x in "$@"; do echo test > /tmp/$x; mcopy -i $n.img /tmp/$x ::/$x; done
}
mk dongle 4 REALTEK 12 Setup.exe autorun.inf
mk stick 64 STICK 32 song.mp3
mk stick-off 64 STICKOFF 32 wcp-hotplug-off
mk stick-on 64 STICKON 32 wcp-hotplug-on
rm -f wifi.img; dd if=/dev/zero of=wifi.img bs=1M count=1 2>/dev/null
"""
    subprocess.run(["docker", "run", "--rm", "-v", OUT + ":/o", "alpine:3.20", "sh", "-c", script], check=True)


class Emu:
    def __init__(self, extracted, extra):
        for port in (SERIAL, MONITOR):
            with socket.socket() as s:
                if s.connect_ex(("127.0.0.1", port)) == 0:
                    sys.exit("port %d is in use: another emulator is running; stop it first" % port)
        drives = []
        for drive, img in DRIVES.items():
            drives += ["-drive", "if=none,id=%s,file=%s,format=raw,snapshot=on" % (drive, os.path.join(OUT, img + ".img"))]
        env = dict(os.environ, DRA7_SERIAL="tcp:127.0.0.1:%d,server,nowait" % SERIAL,
                   DRA7_MONITOR="tcp:127.0.0.1:%d,server,nowait" % MONITOR)
        self.p = subprocess.Popen([os.path.join(HERE, "run.sh"), extracted, "--hotplug", "--for", "900"] + extra
                                  + ["--"] + drives, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  start_new_session=True)

    def sh(self, cmd, timeout=60):
        mark = "END-" + uuid.uuid4().hex[:8]
        s = socket.create_connection(("127.0.0.1", SERIAL), timeout=5)
        s.settimeout(0.5)
        s.sendall(("stty -echo 2>/dev/null; dmesg -n 1 2>/dev/null; export PATH=/svp/wcp/bin:/sbin:/usr/sbin:/bin:/usr/bin; %s; echo; echo %s\"%s\"\n"
                   % (cmd, mark[:4], mark[4:])).encode())
        buf, end = b"", time.time() + timeout
        while time.time() < end and mark.encode() not in buf:
            try:
                d = s.recv(65536)
            except socket.timeout:
                continue
            if not d:
                break
            buf += d
        s.close()
        out = buf.decode("utf-8", "replace").replace("\r", "").split(mark)[0]
        # Without the prompt, and without kernel messages that reached the console before dmesg -n 1 took hold.
        lines = [re.sub(r"^(root@[^#]*# )+", "", l) for l in out.split("\n")
                 if mark[:4] not in l and not re.match(r"^(root@[^#]*# )*\[ *\d+\.\d{6}\] ", l)]
        return "\n".join(lines).strip()

    def mon(self, cmd):
        s = socket.create_connection(("127.0.0.1", MONITOR), timeout=5)
        s.settimeout(1)
        s.sendall((cmd + "\n").encode())
        time.sleep(1)
        try:
            out = s.recv(65536).decode("utf-8", "replace")
        except socket.timeout:
            out = ""
        s.close()
        return out

    def wait_ready(self):
        end = time.time() + 300
        while time.time() < end:
            try:
                if "ready" in self.sh("[ -d /tmp/run/wcp ] && echo ready", timeout=10):
                    return True
            except OSError:
                pass
            time.sleep(5)
        return False

    def plug(self, drive, ids=""):
        self.mon("device_add usb-storage,id=%s,drive=%s,removable=on%s" % (drive, drive, ids))

    def unplug(self, drive):
        self.mon("device_del " + drive)
        time.sleep(4)

    def disks(self):
        """sdX -> vvvv:pppp of its USB parent, for every SCSI disk the radio has."""
        out = self.sh('for b in /sys/block/sd*; do [ -e "$b" ] || continue; d=$(readlink -f "$b"); '
                      'while [ "$d" != /sys ] && [ ! -r "$d/idVendor" ]; do d=${d%/*}; done; '
                      'echo "${b##*/} $(cat $d/idVendor 2>/dev/null):$(cat $d/idProduct 2>/dev/null)"; done')
        return dict(l.split() for l in out.splitlines() if len(l.split()) == 2)

    def disk_of(self, usb_id, tries=20):
        for _ in range(tries):
            for k, v in self.disks().items():
                if v == usb_id:
                    return k
            time.sleep(1)
        return None

    def mounted(self, sd):
        return self.sh("grep '^/dev/%s' /proc/mounts" % sd) if sd else ""

    def usb_msg(self):
        return self.sh("cat /storage/data/usb-msg/usb-msg 2>/dev/null")

    def clear_usb_msg(self):
        self.sh(": > /storage/data/usb-msg/usb-msg 2>/dev/null")

    def run_list(self, sysblock):
        """The RUN programs udev would start for an add event on this device (udevadm test runs none)."""
        return self.sh("udevadm test --action=add %s 2>&1 | grep -E \"^run: |zz-wcp\"" % sysblock, timeout=90)

    def log(self):
        return self.sh("cat /storage/data/wcp/wcp.log")

    def stop(self):
        try:
            self.sh("sync; /sbin/reboot -f", timeout=5)   # QEMU runs with -no-reboot, so this ends it
        except OSError:
            pass
        try:
            self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            pass
        # timeout(1) puts QEMU in its own process group, so stop this test's QEMU by its command line.
        subprocess.run(["pkill", "-f", "wcptest=hotplug"])
        for _ in range(30):   # until QEMU has exited and released its ports
            if subprocess.run(["pgrep", "-f", "wcptest=hotplug"], stdout=subprocess.DEVNULL).returncode:
                break
            time.sleep(1)
        try:
            os.killpg(self.p.pid, signal.SIGTERM)
        except OSError:   # already gone (macOS reports EPERM for an exited group)
            pass
        self.p.wait()


def boot1(extracted):
    e = Emu(extracted, [])
    try:
        check("emulator booted and the wrapper started", e.wait_ready())
        time.sleep(15)  # start-up window (WCP_USB_WAIT=5 for the test) and the first card-watcher pass
        rule = e.sh("cat %s" % RULE)
        check("1a. rule written, matching only 0bda:1a2b disks, RUN= wcp-hotplug",
              'ATTRS{idVendor}=="0bda", ATTRS{idProduct}=="1a2b", RUN="/bin/sh /svp/wcp/wcp-hotplug"' in rule
              and rule.count("ACTION==") == 1, rule)
        check("1b. rule is in RAM (/var/run -> /run, tmpfs)",
              e.sh("readlink /var/run") == "/run" and "tmpfs" in e.sh("grep ' /run ' /proc/mounts"))
        log = e.log()
        check("1c. wcp-init keeps watching after the start-up window", "watching for one to be plugged in" in log, log)

        e.plug("stick")
        sd = e.disk_of("46f4:0001")
        time.sleep(6)
        check("2a. normal USB stick mounted (stock)", bool(e.mounted(sd)), "disk %s\n%s" % (sd, e.sh("cat /proc/mounts")))
        check("2b. normal USB stick sent 'usb storage' (stock)", e.usb_msg() == "usb storage", e.usb_msg())
        r = e.run_list("/sys/block/%s" % sd)
        check("2c. udev runs mount.sh and usb-if.sh for the stick, not wcp-hotplug",
              "mount.sh" in r and "usb-if.sh udisk" in r and "wcp-hotplug" not in r, r)
        e.unplug("stick")

        # 3: the rule alone, with the disk left in place (wcp-eject moved away; emulator only).
        e.sh("mv /svp/wcp/bin/wcp-eject /svp/wcp/bin/wcp-eject.off")
        e.clear_usb_msg()
        before = e.sh(TRACES)
        e.plug("dongle-a", DONGLE)
        sd = e.disk_of("0bda:1a2b")
        time.sleep(8)
        check("3a. driver disk present as a USB disk", bool(sd), e.disks())
        r = e.run_list("/sys/block/%s" % sd)
        check("3b. udev runs only wcp-hotplug for the driver disk", r.count("run: ") == 1 and "wcp-hotplug" in r, r)
        check("3c. driver disk not mounted", not e.mounted(sd), e.sh("cat /proc/mounts"))
        check("3d. no 'usb storage' message, no trace of the radio's USB scripts",
              e.usb_msg() == "" and e.sh(TRACES) == before, "usb-msg %r\nbefore %r\nafter %r" % (e.usb_msg(), before, e.sh(TRACES)))
        # wcp-init's own 3-second check for the driver disk shares wcp-hotplug's lock; either may come first.
        check("3e. an eject was tried (wcp-hotplug or wcp-init)", "eject failed" in e.log() or "did not eject" in e.log(), e.log())
        e.unplug("dongle-a")
        e.sh("mv /svp/wcp/bin/wcp-eject.off /svp/wcp/bin/wcp-eject")

        # 4: as on the radio.
        before = e.sh(TRACES)
        e.plug("dongle-b", DONGLE)
        sd = e.disk_of("0bda:1a2b")
        time.sleep(8)
        log = e.log()
        check("4a. driver disk not mounted, no 'usb storage', no trace of the radio's USB scripts",
              not e.mounted(sd) and e.usb_msg() == "" and e.sh(TRACES) == before,
              "usb-msg %r\nbefore %r\nafter %r" % (e.usb_msg(), before, e.sh(TRACES)))
        who = "wcp-hotplug" if "kept from the radio and ejected" in log else "wcp-init" if "virtual CD 0bda:1a2b" in log else ""
        check("4b. driver disk ejected (by %s)" % (who or "nobody"), bool(who), log)
        check("4c. driver disk released by the radio after the eject", "0bda:1a2b" not in e.disks().values(), e.disks())

        nonusb = e.sh('for b in /sys/block/*; do case "$(readlink -f $b)" in *usb*) ;; *) echo "${b##*/}"; break ;; esac; done')
        r = e.run_list("/sys/block/%s" % nonusb) if nonusb else ""
        check("5. disk with no USB parent (%s, like the SD card's mmcblk1) still gets mount.sh" % nonusb,
              bool(nonusb) and "mount.sh" in r and "wcp-hotplug" not in r, r)

        e.unplug("dongle-b")                    # the real dongle disconnects by itself after the eject ...
        e.plug("wifi", ",vendorid=0x0bda,productid=0xc820")   # ... and comes back as Wi-Fi and Bluetooth
        time.sleep(12)
        log = e.log()
        check("6. dongle plugged in after start-up is found (0bda:c820)", "dongle 0bda:c820" in log, log)

        e.plug("stick-off")
        time.sleep(10)
        log = e.log()
        check("7a. wcp-hotplug-off: rule removed at once", e.sh("[ -e %s ] && echo present || echo gone" % RULE) == "gone")
        check("7b. wcp-hotplug-off: switch kept on /storage", e.sh("[ -e /storage/data/wcp/hotplug-off ] && echo y") == "y")
        check("7c. wcp-hotplug-off: logged", "driver-disk rule removed (wcp-hotplug-off)" in log, log)
        e.unplug("stick-off")

        e.clear_usb_msg()
        e.plug("dongle-c", DONGLE)
        sd = e.disk_of("0bda:1a2b")
        time.sleep(8)
        check("8. with the rule off the driver disk is mounted and announced, as stock",
              bool(e.mounted(sd)) and e.usb_msg() == "usb storage", "disk %s, usb-msg %r\n%s" % (sd, e.usb_msg(), e.sh("cat /proc/mounts")))
        e.unplug("dongle-c")

        e.plug("stick-on")
        time.sleep(10)
        check("9. wcp-hotplug-on clears the switch (rule back from the next start)",
              e.sh("[ -e /storage/data/wcp/hotplug-off ] && echo present || echo gone") == "gone")
        print("---- wcp.log (boot 1)\n" + e.log())
    finally:
        e.stop()


def boot2(extracted):
    e = Emu(extracted, ["--wcp-off"])
    try:
        check("boot 2 (wcp-off) booted", e.wait_ready())
        time.sleep(10)
        check("10a. wcp-off: no rule written", e.sh("[ -e %s ] && echo present || echo gone" % RULE) == "gone")
        e.plug("dongle-a", DONGLE)
        sd = e.disk_of("0bda:1a2b")
        time.sleep(8)
        check("10b. wcp-off: driver disk mounted and announced, as stock", bool(e.mounted(sd)) and e.usb_msg() == "usb storage",
              "disk %s, usb-msg %r" % (sd, e.usb_msg()))
    finally:
        e.stop()


if __name__ == "__main__":
    if len(sys.argv) > 2:
        sys.exit(__doc__)
    x = sys.argv[1] if len(sys.argv) == 2 else EXTRACTED
    images()
    boot1(x)
    boot2(x)
    print("RESULT", "PASS" if not fails else "FAIL (%d): %s" % (len(fails), ", ".join(fails)))
    sys.exit(bool(fails))
