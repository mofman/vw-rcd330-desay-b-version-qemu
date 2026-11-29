#!/usr/bin/env python3
"""TCP to Unix-socket bridge for the emulator's host-side servers (emulator only).

usage: emu-bridge.py PORT UNIX_SOCKET [packets]
Each TCP connection (one per program in the emulated radio) gets its own connection to the Unix socket.
  stream mode (default): bytes both ways; for glfwd-server.
  packets: the Unix socket is SOCK_SEQPACKET and TCP carries each packet as a 16-bit big-endian length plus
           the data, as the community shim (libmib2emu, MIB2_MCU_SOCK=tcp:...) sends it; for mcu-sim.py.
Runs inside the Docker emulator image, which has Python but no socat.

Coding replay (packets mode): mcu-sim.py sends the vehicle coding and adaptation (0x7361, 0x7362, 0x7367) once,
when the radio reports ready. If canservice is not listening yet, it keeps zeros, and App-Connect then shows
"App-Connect is not supported" (VehicleCfg.AppleDio=0). The bridge remembers those messages and sends them
again at REPLAY_AFTER seconds; canservice only stores the latest copy and tells App-Connect when it changes.
"""
import socket
import sys
import threading
import time

port, path = int(sys.argv[1]), sys.argv[2]
packets = len(sys.argv) > 3 and sys.argv[3] == "packets"
CODING = {b"\x73\x61", b"\x73\x62", b"\x73\x67"}  # MCU->SoC: coding, vehicle data, adaptation
REPLAY_AFTER = (15, 30, 60, 120, 240)


def read_full(sock, n):
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise OSError("closed")
        data += chunk
    return data


def tcp_to_packets(src, dst):
    try:
        while True:
            n = int.from_bytes(read_full(src, 2), "big")
            dst.send(read_full(src, n))
    except OSError:
        pass
    finally:
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def packets_to_tcp(src, dst):
    lock = threading.Lock()  # the replay thread writes to the same TCP stream
    coding = {}

    def send(data):
        with lock:
            dst.sendall(len(data).to_bytes(2, "big") + data)

    def replay():
        start = time.time()
        for delay in REPLAY_AFTER:
            time.sleep(max(0, start + delay - time.time()))
            for key, data in list(coding.items()):
                try:
                    send(data)
                except OSError:
                    return
                print("emu-bridge: coding %s sent again (+%ds)" % (key.hex(), delay), flush=True)

    try:
        while True:
            data = src.recv(65535)
            if not data:
                break
            if len(data) > 3 and data[1:3] in CODING:
                if not coding:
                    threading.Thread(target=replay, daemon=True).start()
                coding[data[1:3]] = data
            send(data)
    except OSError:
        pass


def pump(src, dst):
    try:
        while True:
            data = src.recv(1 << 16)
            if not data:
                break
            dst.sendall(data)
    except OSError:
        pass
    finally:
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def serve(client):
    server = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET if packets else socket.SOCK_STREAM)
    try:
        server.connect(path)
    except OSError as e:
        print("emu-bridge: cannot reach %s: %s" % (path, e), flush=True)
        client.close()
        return
    client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if packets:
        threading.Thread(target=tcp_to_packets, args=(client, server), daemon=True).start()
        packets_to_tcp(server, client)
    else:
        threading.Thread(target=pump, args=(client, server), daemon=True).start()
        pump(server, client)


listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
listener.bind(("0.0.0.0", port))
listener.listen(16)
print("emu-bridge: TCP %d -> %s" % (port, path), flush=True)
while True:
    conn, peer = listener.accept()
    print("emu-bridge: app connected from %s" % peer[0], flush=True)
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
