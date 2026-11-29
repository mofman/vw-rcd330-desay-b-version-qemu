#!/usr/bin/env python3
"""Emulator test of SSH into the radio: our dropbear on the radio's own kernel and userland.

usage: ./test-ssh.py [EXTRACTED]
  EXTRACTED  the unpacked stock update (os/, rootfs/), as for run.sh (default vw-rcd330-desay-b-version-air/firmware/extracted);
             needs ./build.sh here and ./build.sh in vw-rcd330-desay-b-version-air first

The emulator has no Wi-Fi access point, so SSH listens on the emulator's USB network address (10.0.2.15)
instead of the access point's, reached from this Mac on 127.0.0.1:2222. Everything else is as on the
radio: the card watcher installs the key from wcp-ssh-key.pub on a virtual USB stick, "wcp-init ssh"
starts dropbear exactly as start-up does, and wcp-ssh-off on a stick stops it.

Checks:
  1. the key on the stick is installed to /storage/data/wcp/ssh/authorized_keys
  2. wcp-logs/wifi.txt on the stick has the access point's name and password
  3. login as root with that key works and runs commands
  4. a different key is refused; password login is refused
  5. a stick with wcp-ssh-off stops the server
A throwaway key pair is made in out/ssh-test; nothing in ~/.ssh is touched.
"""
import importlib.util
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("hp", os.path.join(HERE, "test-hotplug.py"))
hp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hp)
check = hp.check
OUT = os.path.join(hp.TOP, "out", "ssh-test")
PORT = 2222


def keys_and_images():
    os.makedirs(OUT, exist_ok=True)
    for name in ("good", "other"):
        k = os.path.join(OUT, name)
        if not os.path.exists(k):
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "rcd330-test-" + name, "-f", k], check=True)
    script = r"""
set -e
apk add -q --no-cache dosfstools mtools >/dev/null
cd /o
mk() { n=$1; l=$2; shift 2
    rm -f $n.img; dd if=/dev/zero of=$n.img bs=1M count=64 2>/dev/null; mkfs.vfat -F 32 -n $l $n.img >/dev/null
    mmd -i $n.img ::/wcp-logs
    for x in "$@"; do mcopy -i $n.img $x ::/$(basename $x); done
}
# As a Windows editor might save it: CRLF line ends, plus a line that is not a key (must be dropped).
mkdir -p /tmp/k; { printf 'not a key\r\n'; sed 's/$/\r/' good.pub; } > /tmp/k/wcp-ssh-key.pub
mk stick-ssh SSHKEY /tmp/k/wcp-ssh-key.pub
: > /tmp/wcp-ssh-off; mk stick-ssh-off SSHOFF /tmp/wcp-ssh-off
"""
    subprocess.run(["docker", "run", "--rm", "-v", OUT + ":/o", "alpine:3.20", "sh", "-c", script], check=True)


def ssh(key, cmd, extra=()):
    return subprocess.run(["ssh", "-p", str(PORT), "-i", os.path.join(OUT, key), "-o", "IdentitiesOnly=yes",
                           "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
                           "-o", "ConnectTimeout=10", *extra, "root@127.0.0.1", cmd],
                          capture_output=True, text=True, timeout=60)


def main(extracted):
    keys_and_images()
    hp.DRIVES.clear()
    hp.DRIVES.update({"stick-ssh": "../ssh-test/stick-ssh", "stick-ssh-off": "../ssh-test/stick-ssh-off"})
    os.environ["DRA7_HOSTFWD"] = "hostfwd=tcp:127.0.0.1:%d-10.0.2.15:22" % PORT
    e = hp.Emu(extracted, ["--net"])
    try:
        check("emulator booted", e.wait_ready())
        e.sh("echo WCP_IP=10.0.2.15 >> /storage/data/wcp/wcp.conf")   # the emulator's address, see above
        e.plug("stick-ssh")
        time.sleep(25)   # mount, then the card watcher's 10-second pass
        good = open(os.path.join(OUT, "good.pub")).read().strip()
        inst = e.sh("cat /storage/data/wcp/ssh/authorized_keys")
        check("1a. key from wcp-ssh-key.pub installed", inst == good, inst)
        check("1b. authorized_keys is mode 600 in a 700 folder",
              e.sh("stat -c %a /storage/data/wcp/ssh /storage/data/wcp/ssh/authorized_keys") == "700\n600")
        wifi = e.sh("cat /media/usbstorage1/wcp-logs/wifi.txt")
        psk = e.sh(". /storage/data/wcp/ap.secret; echo $WCP_PSK")
        check("2. wifi.txt on the stick has the network name and password", "Wi-Fi password: " + psk in wifi and len(psk) == 32, wifi)

        out = e.sh("sh /svp/wcp/wcp-init ssh; sleep 3; tail -3 /storage/data/wcp/wcp.log; cat /storage/data/wcp/ssh.log")
        print(out)
        r = ssh("good", "id; uname -r; echo $PATH; ls /svp/wcp")
        check("3. root login with the installed key", r.returncode == 0 and "uid=0(root)" in r.stdout and "3.14.57" in r.stdout,
              r.stdout + r.stderr)
        r = ssh("other", "id")
        check("4a. a different key is refused", r.returncode != 0 and "uid=0" not in r.stdout, r.stdout + r.stderr)
        r = ssh("good", "id", ("-o", "PreferredAuthentications=password,keyboard-interactive", "-o", "PubkeyAuthentication=no"))
        check("4b. password login is refused", r.returncode != 0 and "uid=0" not in r.stdout, r.stdout + r.stderr)
        r = ssh("good", "cat /etc/udev/udev.conf | grep udev_run")
        check("3b. commands run on the radio's userland", "/var/run/udev" in r.stdout, r.stdout + r.stderr)

        e.unplug("stick-ssh")
        e.plug("stick-ssh-off")
        time.sleep(15)
        r = ssh("good", "id")
        check("5. wcp-ssh-off stops the server", r.returncode != 0, r.stdout + r.stderr)
        print("---- wcp.log\n" + e.log() + "\n---- ssh.log\n" + e.sh("cat /storage/data/wcp/ssh.log"))
    finally:
        e.stop()
    print("RESULT", "PASS" if not hp.fails else "FAIL (%d): %s" % (len(hp.fails), ", ".join(hp.fails)))
    sys.exit(bool(hp.fails))


if __name__ == "__main__":
    if len(sys.argv) > 2:
        sys.exit(__doc__)
    main(sys.argv[1] if len(sys.argv) == 2 else hp.EXTRACTED)
