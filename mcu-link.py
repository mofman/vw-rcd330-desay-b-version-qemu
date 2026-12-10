#!/usr/bin/env python3
"""The DRA7 side of the RCD 330's MCU link, for the samv71-lite machine running the real radio.bin.

usage: mcu-link.py --qemu SOCK [--listen PORT] [--ctl FIFO] [--log FILE] [--nm NODE] [--car FILE]

It does what the radio's kernel driver mcu_spi does (built into the 3.14 kernel; read from SW0317 with REA,
see docs/mcu-link.md), over samv71-lite's link chardev (-chardev socket,id=mculink,...):

  wire     8-byte full-duplex SPI frames [ctrl, d0..d5, d0^..^d5]. All 00: nothing to say. All FF: not ready.
  packet   FF A5 5A seq len payload[len] chk, chk = XOR of seq, len and the payload, cut into 6-byte pieces;
           ctrl = seq on every frame, | 0x20 on the first. seq = 0x80 | n (n = 1..31): ACK wanted.
  ACK      a frame [seq, 00, ...]; 10 or 11 in byte 2 ask for a resend or a slower clock.
  payload  what write() and read() on /dev/mcu_spi carry: [cmd_hi & 7, cmd_hi, cmd_lo, n + 1, 0, data[n]].

Two lines besides the SPI: the MCU pulls PC29 (the kernel's GPIO 205) low while it has a frame to send, and
the kernel clocks frames until it goes high again; the kernel drives PC25 (its GPIO 209), whose falling edge
resets and starts the MCU's side of the link (0x449c00) and whose high level holds it off. The bridge holds
PC25 high until the radio's services connect (the driver is up), then low; after a packet gets no ACK 4
times it pulses it, as the kernel does (0xc0211b34). --poll N also clocks a frame every N ms (not the
kernel's behaviour; for experiments). Each payload in either direction is logged as "SoC->MCU 5401 03 00" /
"MCU->SoC 5101 02".

The SoC side: --listen PORT takes TCP connections that carry packets as a 16-bit big-endian length plus the
payload, as the community shim (libmib2emu, MIB2_MCU_SOCK=tcp:...) sends them, so the emulated radio's
services can talk to the real MCU firmware in place of mcu-sim.py. Control lines (stdin or --ctl FIFO):
  cmd 5401 03 00     send a command with data bytes
  raw 04 54 01 ...   send a payload as it is
  soc 5101 02 00 00  a made-up MCU->SoC packet, to the radio only (e.g. power state "user on")
  pin C15 1          set an MCU input pin (port A-E, bit 0-31)
  can 0 42b 01 02    a CAN frame from the car on MCAN0 (or 1), standard ID, up to 8 data bytes

--user-on: after each "MCU->SoC 5101 01 ..." (user off) the radio also gets "5101 02 00 00" (user on), logged as FAKE.

--coding I=V,...: the MCU's vehicle coding packet (7361) reaches the radio with data byte I set to V, logged as
FAKE. The emulated MCU's stored coding is blank (in the car it is written by diagnostics), so it reports App-Connect
off: bytes 3 CarLife, 4 Android Auto, 5 CarPlay, 6 MirrorLink (canservice SVPRmtCan::MsgDecode 0x7361).

--car FILE: frames the car sends periodically, one per line "PERIOD_MS BUS ID DATA..." (# comments), from the
start; the MCU's own CAN frames are logged as "CAN0 MCU-> 42b [8] ...".
"""
import argparse
import os
import queue
import selectors
import socket
import struct
import sys
import threading
import time


def hexs(b):
    return " ".join("%02x" % x for x in b)


class Qemu:
    """The samv71-lite link chardev: 'X' frames, 'I' input pins; 'P' output pin changes come back."""

    def __init__(self, path, log):
        self.log = log
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(200):
            try:
                self.sock.connect(path)
                break
            except OSError:
                time.sleep(0.05)
        else:
            raise SystemExit("cannot connect to %s" % path)
        self.replies = queue.Queue()
        self.nm = None          # a CAN frame hook (OsekNm.frame)
        self.nm_quiet = False
        self.pins = {}
        self.quiet = {"A3", "A4", "B4", "B5", "D27", "D28"}     # the three bit-banged I2C buses
        self.pin_event = threading.Event()
        threading.Thread(target=self.reader, daemon=True).start()

    def reader(self):
        buf = b""
        while True:
            data = self.sock.recv(4096)
            if not data:
                self.log("QEMU closed the link")
                os._exit(0)
            buf += data
            while buf:
                if buf[0] == ord("X") and len(buf) >= 2 and len(buf) >= 2 + buf[1]:
                    self.replies.put(buf[2:2 + buf[1]])
                    buf = buf[2 + buf[1]:]
                elif buf[0] == ord("P") and len(buf) >= 4:
                    name = "%c%d" % (ord("A") + buf[1], buf[2])
                    self.pins[name] = buf[3]
                    if name not in self.quiet:
                        self.log("pin %s -> %d" % (name, buf[3]))
                    self.pin_event.set()
                    buf = buf[4:]
                elif buf[0] == ord("C") and len(buf) >= 15:
                    bus, cid, dlc = buf[1], struct.unpack("<I", buf[2:6])[0], buf[6]
                    data = bytes(buf[7:7 + min(dlc, 8)])
                    if not (self.nm and 0x420 <= cid <= 0x43f and self.nm_quiet):
                        self.log("CAN%d MCU-> %03x [%d] %s" % (bus, cid & 0x1fffffff, dlc, hexs(data)))
                    if self.nm:
                        self.nm(bus, cid, data)
                    buf = buf[15:]
                elif buf[0] not in (ord("X"), ord("P"), ord("C")):
                    self.log("link: unknown byte %02x" % buf[0])
                    buf = buf[1:]
                else:
                    break

    def xfer(self, frame):
        self.sock.sendall(bytes([ord("X"), len(frame)]) + bytes(frame))
        return self.replies.get(timeout=5)

    def can(self, bus, cid, data):
        data = bytes(data)[:8]
        self.sock.sendall(b"C" + bytes([bus]) + struct.pack("<I", cid) + bytes([len(data)]) + data.ljust(8, b"\0"))

    def set_pin(self, name, level):
        port, bit = ord(name[0].upper()) - ord("A"), int(name[1:])
        self.sock.sendall(b"I" + bytes([port]) + struct.pack("<II", 1 << bit, (level & 1) << bit))


class OsekNm:
    """A second node in the radio's OSEK NM ring (IDs 0x420 + node; byte 0 the logical successor, byte 1 the
    opcode: 01 ring, 02 alive, 04 limp home, 10 sleep indication, 20 sleep acknowledge). It answers each ring
    message addressed to it after TTyp and never asks to sleep, so the bus stays awake, as with the car on."""

    def __init__(self, qemu, log, node, bus=0):
        self.q, self.log, self.node, self.bus = qemu, log, node, bus
        self.seen = {}
        self.timer = None
        self.rings = 0

    def start(self):
        self.q.can(self.bus, 0x420 + self.node, [self.node, 0x02, 0, 0, 0, 0, 0, 0])
        self.log("NM: node %02x alive" % self.node)

    def frame(self, bus, cid, data):
        if bus != self.bus or not 0x420 <= cid <= 0x43f or len(data) < 2:
            return
        src = cid - 0x420
        if src not in self.seen:
            self.log("NM: node %02x seen (opcode %02x)" % (src, data[1]))
        self.seen[src] = data[1]
        if data[1] & 0x02 and data[0] == src:   # a node alone announcing itself: tell it we are here
            self.start()
        if data[1] & 0x01 and data[0] == self.node:
            succ = min(self.seen) if all(n <= self.node for n in self.seen) else min(n for n in self.seen if n > self.node)
            if self.timer:
                self.timer.cancel()
            self.timer = threading.Timer(0.1, self.ring, args=(succ,))
            self.timer.start()

    def ring(self, succ):
        self.rings += 1
        if self.rings in (1, 10, 100) or self.rings % 1000 == 0:
            self.log("NM: ring %d, to node %02x" % (self.rings, succ))
        self.q.can(self.bus, 0x420 + self.node, [succ, 0x01, 0, 0, 0, 0, 0, 0])


class Link:
    def __init__(self, qemu, log, poll_ms, req_pin, reset_pin, deliver):
        self.q, self.log, self.poll, self.req, self.deliver = qemu, log, poll_ms / 1000.0, req_pin, deliver
        self.reset_pin = reset_pin
        self.txq = queue.Queue()
        self.tx_n = 0
        self.rx = None          # packet being received: [seq, chunks, bytes]
        self.pending_ack = None
        self.stats = {"tx": 0, "rx": 0, "ack": 0, "bad": 0, "ff": 0}

    # ---- sending ----
    def frames(self, payload):
        self.tx_n = self.tx_n % 31 + 1
        seq = 0x80 | self.tx_n
        n = len(payload)
        chk = n ^ seq
        for b in payload:
            chk ^= b
        pkt = bytes([0xFF, 0xA5, 0x5A, seq, n]) + bytes(payload) + bytes([chk])
        out = []
        for i in range(0, len(pkt), 6):
            piece = pkt[i:i + 6].ljust(6, b"\0")
            x = 0
            for b in piece:
                x ^= b
            out.append(bytes([seq | (0x20 if i == 0 else 0)]) + piece + bytes([x]))
        return seq, out

    def send(self, payload):
        self.txq.put(bytes(payload))

    def send_packet(self, payload):
        seq, frames = self.frames(payload)
        for attempt in range(4):
            if attempt:
                self.log("SoC->MCU resend seq %02x (attempt %d)" % (seq, attempt + 1))
            for f in frames:
                self.handle(self.q.xfer(f))
            self.pending_ack = seq
            deadline = time.time() + 1.0      # the kernel waits 100 jiffies
            while time.time() < deadline:
                if self.pending_ack is None:
                    self.stats["tx"] += 1
                    self.log("SoC->MCU %s" % self.describe(payload))
                    return True
                self.handle(self.q.xfer(bytes(8)))
                time.sleep(0.002)
        self.pending_ack = None
        self.log("SoC->MCU NO ACK for %s: reset pulse on %s (the kernel's GPIO 209)" % (self.describe(payload), self.reset_pin))
        self.reset_link()
        return False

    def reset_link(self):
        self.rx = None
        self.q.set_pin(self.reset_pin, 1)
        time.sleep(0.01)
        self.q.set_pin(self.reset_pin, 0)

    # ---- receiving ----
    def handle(self, r):
        if r == bytes(8):
            return
        if r == b"\xff" * 8:
            self.stats["ff"] += 1
            return
        x = 0
        for b in r[1:7]:
            x ^= b
        if x != r[7]:
            self.stats["bad"] += 1
            self.log("MCU frame bad checksum: %s" % hexs(r))
            return
        if self.pending_ack is not None and (r[0] & 0xDF) == (self.pending_ack & 0xDF) and r[1] == 0:
            if r[2] in (0x10, 0x11):
                self.log("MCU asks for %s (%s)" % ("a resend" if r[2] == 0x10 else "a slower clock", hexs(r)))
            else:
                self.stats["ack"] += 1
                self.pending_ack = None
            return
        if r[1:4] == b"\xff\xa5\x5a":
            if self.rx:
                self.log("MCU packet cut short: %s" % hexs(self.rx[2]))
            need = r[5] + 6
            self.rx = [r[4], (need + 5) // 6, bytearray()]
            if not (r[0] & 0x20):
                self.log("note: MCU first frame without 0x20 (ctrl %02x)" % r[0])
        if not self.rx:
            self.log("MCU frame outside a packet: %s" % hexs(r))
            return
        self.rx[2] += r[1:7]
        if len(self.rx[2]) // 6 < self.rx[1]:
            return
        pkt, self.rx = self.rx[2], None
        n = pkt[4]
        body = pkt[:n + 6]
        chk = 0
        for b in body[3:n + 5]:
            chk ^= b
        if len(body) < n + 6 or chk != body[n + 5]:
            self.stats["bad"] += 1
            self.log("MCU packet bad checksum: %s" % hexs(body))
            return
        seq, payload = body[3], bytes(body[5:5 + n])
        if seq & 0x80:
            self.handle(self.q.xfer(bytes([seq, 0, 0, 0, 0, 0, 0, 0])))
        self.stats["rx"] += 1
        self.log("MCU->SoC %s" % self.describe(payload))
        self.deliver(payload)

    @staticmethod
    def describe(p):
        if len(p) >= 5:
            return "%02x%02x %s" % (p[1], p[2], hexs(p[5:]))
        return "raw " + hexs(p)

    def run(self):
        last = 0
        while True:
            try:
                payload = self.txq.get_nowait()
            except queue.Empty:
                payload = None
            if payload is not None:
                self.send_packet(payload)
                continue
            requested = self.req and self.q.pins.get(self.req) == 0
            if requested or self.rx or (self.poll and time.time() - last >= self.poll):
                last = time.time()
                self.handle(self.q.xfer(bytes(8)))
                time.sleep(0.0005)
            else:
                self.q.pin_event.wait(0.002)
                self.q.pin_event.clear()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", required=True, help="samv71-lite's mculink chardev (a Unix socket)")
    ap.add_argument("--listen", type=int, help="TCP port for the emulated radio's shim (16-bit length + packet)")
    ap.add_argument("--ctl", help="control FIFO, besides stdin")
    ap.add_argument("--log", help="log file (default stdout)")
    ap.add_argument("--poll", type=float, default=0, help="also clock a frame every N ms (default 0: only on --req)")
    ap.add_argument("--req", default="C29", help="the MCU's request output pin, low: it has data (default C29)")
    ap.add_argument("--reset-pin", default="C25", help="the MCU's link reset input (default C25)")
    ap.add_argument("--up", action="store_true", help="start the link at once instead of when a SoC client connects")
    ap.add_argument("--car", help="periodic CAN frames from the car: lines PERIOD_MS BUS ID DATA...")
    ap.add_argument("--user-on", action="store_true",
                    help="answer the MCU's 'user off' power state with a made-up 'user on' to the radio, so the screen comes on")
    ap.add_argument("--coding", help="override bytes of the MCU's coding packet 7361 to the radio: I=V,... (e.g. 3=1,5=1,6=1)")
    ap.add_argument("--nm", help="join the radio's OSEK NM ring as this node (hex, e.g. 01), keeping CAN awake")
    a = ap.parse_args()

    out = open(a.log, "a", buffering=1) if a.log else sys.stdout
    t0 = time.time()
    lock = threading.Lock()

    def log(msg):
        with lock:
            out.write("%8.3f %s\n" % (time.time() - t0, msg))
            out.flush()

    clients = []

    def send_clients(payload):
        for c in list(clients):
            try:
                c.sendall(struct.pack(">H", len(payload)) + payload)
            except OSError:
                clients.remove(c)

    coding = {}
    for kv in (a.coding or "").split(","):
        if kv.strip():
            i, v = kv.split("=")
            coding[int(i)] = int(v, 16)

    def deliver(payload):
        if coding and len(payload) >= 5 and payload[1:3] == b"\x73\x61":
            p = bytearray(payload)
            for i, v in coding.items():
                if 5 + i < len(p):
                    p[5 + i] = v
            if p != payload:
                log("FAKE MCU->SoC 7361 %s (--coding %s)" % (hexs(p[5:]), a.coding))
            payload = bytes(p)
        send_clients(payload)
        # --user-on: the MCU reports "user off" (5101 type 1) until its own power state machine reaches "on",
        # which needs a car signal not yet found; the radio then keeps its screen and touch off. Answer each one
        # with a made-up "user on" to the radio only.
        if a.user_on and len(payload) >= 6 and payload[1:3] == b"\x51\x01" and payload[5] == 1:
            send_clients(bytes([1, 0x51, 0x01, 4, 0, 2, 0, 0]))
            log("FAKE MCU->SoC 5101 02 00 00 (--user-on, after the MCU's user off)")

    q = Qemu(a.qemu, log)
    link = Link(q, log, a.poll, a.req, a.reset_pin, deliver)
    q.set_pin(a.reset_pin, 1)          # the SoC is not up yet: the MCU's side of the link is held off
    link_up = threading.Event()

    def start_link(why):
        # The falling edge must come after the MCU set up its side (it drives the request pin high then),
        # as in the car, where the SoC's kernel starts seconds after the MCU powered it up.
        def go():
            while q.pins.get(a.req) != 1:
                time.sleep(0.05)
            time.sleep(0.2)
            q.set_pin(a.reset_pin, 0)
            log("link started (%s): %s low" % (why, a.reset_pin))
        if not link_up.is_set():
            link_up.set()
            threading.Thread(target=go, daemon=True).start()
    if a.up or not a.listen:
        start_link("--up" if a.up else "no --listen")

    def command(line):
        w = line.split()
        if not w:
            return
        try:
            if w[0] == "cmd":
                cmd, data = int(w[1], 16), bytes(int(x, 16) for x in w[2:])
                link.send(bytes([(cmd >> 8) & 7, cmd >> 8, cmd & 0xFF, len(data) + 1, 0]) + data)
            elif w[0] == "soc":   # a made-up MCU->SoC packet, straight to the radio (the MCU never sees it)
                cmd, data = int(w[1], 16), bytes(int(x, 16) for x in w[2:])
                deliver(bytes([(cmd >> 8) & 7, cmd >> 8, cmd & 0xFF, len(data) + 1, 0]) + data)
                log("FAKE MCU->SoC %04x %s (from the control pipe)" % (cmd, hexs(data)))
            elif w[0] == "raw":
                link.send(bytes(int(x, 16) for x in w[1:]))
            elif w[0] == "pin":
                q.set_pin(w[1], int(w[2]))
                log("set pin %s = %s" % (w[1], w[2]))
            elif w[0] == "can":
                q.can(int(w[1]), int(w[2], 16), [int(x, 16) for x in w[3:]])
                log("CAN%s car-> %s" % (w[1], " ".join(w[2:])))
            elif w[0] == "stats":
                log("stats %s, pins %s" % (link.stats, q.pins))
            else:
                log("unknown command: %s" % line.strip())
        except (ValueError, IndexError) as e:
            log("bad command %r: %s" % (line.strip(), e))

    def read_lines(f):
        for line in f:
            command(line)

    threading.Thread(target=read_lines, args=(sys.stdin,), daemon=True).start()
    if a.ctl:
        if not os.path.exists(a.ctl):
            os.mkfifo(a.ctl)

        def ctl_loop():
            while True:
                with open(a.ctl) as f:
                    read_lines(f)
        threading.Thread(target=ctl_loop, daemon=True).start()

    if a.listen:
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", a.listen))     # the radio's 10.0.2.2 (QEMU user networking)
        srv.listen(8)

        def serve(c):
            clients.append(c)
            buf = b""
            while True:
                data = c.recv(4096)
                if not data:
                    break
                buf += data
                while len(buf) >= 2 and len(buf) >= 2 + struct.unpack(">H", buf[:2])[0]:
                    n = struct.unpack(">H", buf[:2])[0]
                    link.send(buf[2:2 + n])
                    buf = buf[2 + n:]
            if c in clients:
                clients.remove(c)

        def accept():
            while True:
                c, addr = srv.accept()
                log("SoC client %s:%d" % addr)
                start_link("the radio's services connected")
                threading.Thread(target=serve, args=(c,), daemon=True).start()
        threading.Thread(target=accept, daemon=True).start()
        log("listening on TCP %d for the emulated radio's shim" % a.listen)

    if a.nm:
        nm = OsekNm(q, log, int(a.nm, 16))
        q.nm = nm.frame
        q.nm_quiet = True
        nm.start()
    if a.car:
        frames = []
        for line in open(a.car):
            w = line.split("#")[0].split()
            if len(w) >= 3:
                frames.append([float(w[0]) / 1000.0, int(w[1]), int(w[2], 16), bytes(int(x, 16) for x in w[3:]), 0.0])
        log("car: %d periodic frames from %s" % (len(frames), a.car))

        def car():
            while True:
                now = time.time()
                for f in frames:
                    if now >= f[4]:
                        q.can(f[1], f[2], f[3])
                        f[4] = now + f[0]
                time.sleep(0.005)
        threading.Thread(target=car, daemon=True).start()

    log("bridge up (request pin %s, reset pin %s, poll %s ms)" % (a.req, a.reset_pin, a.poll or "off"))
    link.run()


if __name__ == "__main__":
    main()
