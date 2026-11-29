#!/usr/bin/env python3
"""Run one shell command on the emulator's radio console and print its output.

The emulator must have its console on a socket:
    DRA7_SERIAL=tcp:127.0.0.1:5558,server,nowait ./run.sh --bt --usb 0bda:c820
usage: console.py [--port 5558] [--timeout SECONDS] 'COMMAND'
Prints what the command wrote, up to an end marker; exit status 1 if the marker did not arrive in time.
"""
import argparse
import socket
import sys
import time
import uuid

ap = argparse.ArgumentParser()
ap.add_argument("--port", type=int, default=5558)
ap.add_argument("--timeout", type=float, default=60)
ap.add_argument("command")
a = ap.parse_args()

mark = "END-" + uuid.uuid4().hex[:8]
s = socket.create_connection(("127.0.0.1", a.port), timeout=5)
s.settimeout(0.5)
# Disable echo so the output is only the command's own; the marker is split so it never matches the echo.
line = f"stty -echo 2>/dev/null; {a.command}; echo; echo {mark[:4]}\"{mark[4:]}\"\n"
s.sendall(line.encode())
buf, end = b"", time.time() + a.timeout
while time.time() < end:
    try:
        d = s.recv(65536)
    except socket.timeout:
        continue
    if not d:
        break
    buf += d
    if mark.encode() in buf:
        break
s.close()
out = buf.decode("utf-8", "replace").replace("\r", "")
done = mark in out
out = out.split(mark)[0]
# Drop the echoed command line, if echo was still on when it arrived.
out = "\n".join(l for l in out.split("\n") if mark[:4] not in l)
sys.stdout.write(out.strip("\n") + "\n")
sys.exit(0 if done else 1)
