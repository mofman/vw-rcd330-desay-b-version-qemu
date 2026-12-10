"""Local faceplate viewer: the radio's screen in a picture of the radio, its console and live status.

usage: faceplate.py DIRECTORY ARTWORK [BEFORE_RESTART]
  BEFORE_RESTART  a program run before the page restarts the radio (run.sh --hmi: host-servers.sh, as the MCU
                  simulator sends "power on" once per session)
QEMU connects to two private Unix sockets in DIRECTORY at launch: "qmp" (screen, touch input, status) and
"serial" (the radio's console, shared with the terminal through a chardev hub; see run.sh). The page is
served on 127.0.0.1 only. The guest's hmi.sh long-polls /next for app buttons over QEMU's user network.
"""
import codecs
import http.server
import json
import queue
import re
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

directory, artwork = map(Path, sys.argv[1:3])
before_restart = sys.argv[3] if len(sys.argv) > 3 else None
plate = artwork.read_bytes()
page = Path(__file__).with_suffix(".html")  # read on each request, so a page edit shows on reload
buttons = queue.Queue(maxsize=1)
monitor = socket.socket(socket.AF_UNIX)
monitor.bind(str(directory / "qmp"))
monitor.listen(1)
serial_listener = socket.socket(socket.AF_UNIX)
serial_listener.bind(str(directory / "serial"))
serial_listener.listen(1)
lock = threading.Lock()
ready = threading.Event()
frame = directory / "screen.png"
frame.touch()  # Keep the file readable by the viewer when QEMU runs under sudo.
started = None
stopped = False

# The radio's console: what it printed (the last 256 KB) and a condition that wakes the live readers.
CONSOLE_KEEP = 256 * 1024
console = {"text": "", "base": 0, "sock": None}  # base: characters dropped from the front so far
console_changed = threading.Condition()


def serial_reader():
    connection, _ = serial_listener.accept()
    console["sock"] = connection
    decode = codecs.getincrementaldecoder("utf-8")("replace")
    while True:
        try:
            data = connection.recv(65536)
        except OSError:
            data = b""
        with console_changed:
            if not data:
                console["sock"] = None
                console_changed.notify_all()
                return
            console["text"] += decode.decode(data)
            excess = len(console["text"]) - CONSOLE_KEEP
            if excess > 0:
                console["text"] = console["text"][excess:]
                console["base"] += excess
            console_changed.notify_all()


def note(text):
    """A line in the page's console (not sent to the radio), so a restart or power-off is visible there."""
    with console_changed:
        console["text"] += "\r\n--- " + text + " ---\r\n"
        console_changed.notify_all()


def command(name, arguments=None):
    """One QMP command; call with lock held. OSError once QEMU has gone."""
    global stopped
    if stopped:
        raise OSError("QEMU has stopped")
    try:
        stream.write(json.dumps(dict(execute=name, arguments=arguments or {})).encode() + b"\n")
        while True:
            line = stream.readline()
            if not line:
                raise OSError("QEMU has stopped")
            message = json.loads(line)
            if "return" in message:
                return message["return"]
            if "error" in message:
                raise ValueError(message["error"])
    except OSError:
        stopped = True
        raise


USB_LINE = re.compile(r"Device (\S+), Port (\S+), Speed (\S+) Mb/s, Product ([^,\n]*)(?:, ID: (\S+))?")


def status():
    state, usb = "stopped", []
    if ready.is_set() and not stopped:
        try:
            with lock:
                state = command("query-status")["status"]
                info = command("human-monitor-command", {"command-line": "info usb"})
            for m in USB_LINE.finditer(info):
                usb.append(dict(port=m.group(2), speed=m.group(3), product=m.group(4).strip(), id=m.group(5) or ""))
        except (OSError, ValueError):
            state = "stopped"
    elif not ready.is_set():
        state = "starting"
    return dict(state=state, uptime=int(time.time() - started) if started else 0, usb=usb,
                console=console["sock"] is not None)


class Viewer(http.server.BaseHTTPRequestHandler):
    def log_request(self, *args):
        pass

    def reply(self, data=b"", mime="text/plain", status=200):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path == "/next":
            try:
                self.reply(buttons.get(timeout=5))
            except queue.Empty:
                self.reply()
            return
        if self.headers.get("Host") != address:
            return self.send_error(403)
        if self.path == "/":
            self.reply(page.read_bytes(), "text/html")
        elif self.path == "/plate":
            self.reply(plate, "image/png")
        elif self.path == "/screen" and ready.is_set() and not stopped:
            try:
                with lock:
                    command("screendump", {"filename": str(frame), "format": "png"})
                    data = frame.read_bytes()
            except (OSError, ValueError):
                return self.send_error(503)
            self.reply(data, "image/png")
        elif self.path == "/status":
            self.reply(json.dumps(status()).encode(), "application/json")
        elif self.path == "/console":
            self.stream_console()
        else:
            self.send_error(503 if self.path == "/screen" else 404)

    def stream_console(self):
        """Server-sent events: the kept console text first, then whatever the radio prints."""
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        sent = None
        try:
            while True:
                with console_changed:
                    end = console["base"] + len(console["text"])
                    if sent == end:
                        console_changed.wait(15)
                        end = console["base"] + len(console["text"])
                    start = console["base"] if sent is None or sent < console["base"] else sent
                    chunk = console["text"][start - console["base"]:end - console["base"]]
                    first, sent = sent is None, end
                if chunk or first:
                    event = dict(text=chunk, reset=first, live=console["sock"] is not None)
                    self.wfile.write(b"data: " + json.dumps(event).encode() + b"\n\n")
                else:
                    self.wfile.write(b": keep-alive\n\n")
                self.wfile.flush()
        except OSError:
            pass

    def do_POST(self):
        if self.headers.get("Origin") != "http://" + address or self.headers.get("Host") != address:
            return self.send_error(403)
        parts = self.path.strip("/").split("/")
        if len(parts) == 2 and parts[0] == "app" and parts[1] in ("62", "151", "66", "154", "41", "152", "153", "47", "48", "155"):
            try:
                buttons.put_nowait(parts[1].encode())
            except queue.Full:
                return self.send_error(409)
        elif len(parts) == 4 and parts[0] == "touch" and parts[3] in ("down", "move", "up"):
            if not ready.is_set() or stopped:
                return self.send_error(503)
            if not all(v.isdecimal() and len(v) <= 5 and int(v) <= 32767 for v in parts[1:3]):
                return self.send_error(400)
            events = [dict(type="abs", data=dict(axis=axis, value=int(value)))
                      for axis, value in zip(("x", "y"), parts[1:3])]
            if parts[3] != "move":
                events.append(dict(type="btn", data=dict(button="left", down=parts[3] == "down")))
            try:
                with lock:
                    if parts[3] == "down":
                        # The position in a report of its own first: in one report the radio's kernel passes the button on
                        # before the position, and the press lands where the last click was.
                        command("input-send-event", {"events": events[:2]})
                    command("input-send-event", {"events": events})
            except (OSError, ValueError):
                return self.send_error(503)
        elif parts == ["console"]:
            # Keystrokes for the radio's console, as the bytes a terminal would send.
            length = int(self.headers.get("Content-Length") or 0)
            if not 0 < length <= 4096:
                return self.send_error(400)
            data = self.rfile.read(length)
            sock = console["sock"]
            if sock is None:
                return self.send_error(503)
            try:
                sock.sendall(data)
            except OSError:
                return self.send_error(503)
        elif parts == ["power", "restart"]:
            if not ready.is_set() or stopped:
                return self.send_error(503)
            note("restart requested from the faceplate page")
            if before_restart:
                subprocess.run([before_restart], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                with lock:
                    # run.sh starts QEMU with -no-reboot, so a reset would end it. Reset this once, then put the
                    # action back, so a reboot from inside the radio still ends the emulator as before.
                    command("set-action", {"reboot": "reset"})
                    try:
                        command("system_reset")
                    finally:
                        command("set-action", {"reboot": "shutdown"})
            except (OSError, ValueError):
                return self.send_error(503)
            global started
            started = time.time()
        elif parts == ["power", "off"]:
            if not ready.is_set() or stopped:
                return self.send_error(503)
            note("power off requested from the faceplate page")
            try:
                with lock:
                    command("quit")
            except (OSError, ValueError):
                pass  # QEMU is gone, which is the point
        else:
            return self.send_error(404)
        self.reply()


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Viewer)
server.daemon_threads = True
address = "127.0.0.1:" + str(server.server_port)
(directory / "port").write_text(str(server.server_port))
threading.Thread(target=serial_reader, daemon=True).start()
connection, _ = monitor.accept()
stream = connection.makefile("rwb", buffering=0)
json.loads(stream.readline())
command("qmp_capabilities")
started = time.time()
ready.set()
print("Faceplate: http://" + address, flush=True)
subprocess.Popen(["open", "http://" + address])
server.serve_forever()
