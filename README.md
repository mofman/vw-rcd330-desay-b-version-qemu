<div align="center">

<img src="assets/icon.png" alt="vw-rcd330-desay-b-version-qemu" width="128">

# vw-rcd330-desay-b-version-qemu

**The Volkswagen RCD 330 (Desay) on your desk: its own SW0317 kernel and userland, booted in QEMU, screen, USB and all.**

[![QEMU](https://img.shields.io/badge/QEMU-v11.1.3-orange.svg?logo=qemu)](https://www.qemu.org/)
[![Hosts](https://img.shields.io/badge/hosts-macOS-lightgrey.svg?logo=apple)](#setup)
[![Firmware](https://img.shields.io/badge/firmware-SW0317-red.svg)](https://github.com/mofman/vw-rcd330-desay-b-version-air/blob/main/firmware/README.md)
[![License](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-donate-yellow.svg?logo=buymeacoffee)](https://buymeacoffee.com/mofman)

</div>

`dra7-lite` is a minimal QEMU machine for the TI DRA722 inside the Volkswagen RCD 330 (Desay `6RD 035 187B`). It boots
the radio's **unmodified** 3.14.57 kernel and its own userland from a stock update, so kernel modules, udev rules,
start-up scripts and the radio's own services run exactly as they would in the car. The radio's USB port can be
passed through to a real device on the Mac, so a Wi-Fi/Bluetooth dongle or USB stick meets the radio's own USB
stack. It is the test bench for [vw-rcd330-desay-b-version-air](https://github.com/mofman/vw-rcd330-desay-b-version-air).

<p align="center">
  <img src="assets/screenshot.png" alt="The faceplate page: the radio's own FM screen inside a picture of the RCD 330, its live console, and the USB devices attached to it" width="900">
  <br>
  <em>The stock SW0317 radio app on the radio's own kernel, viewed with <code>./run.sh --hmi --faceplate</code>.</em>
</p>

## Features

- **The radio's own kernel.** No rebuilt or patched kernel: out-of-tree modules are tested against the exact
  symbol CRCs and behaviour of the one in the car.
- **USB passthrough.** QEMU's xHCI sits at the radio's USB1 address, so Mac USB devices enumerate on the
  radio's USB stack, follow a dongle through its mode switch, and can be unplugged and plugged in again.
- **The radio UI.** With `--hmi` the radio's services and Kanzi apps start and draw through GL forwarding; view
  them over VNC or inside a faceplate in the browser (`--faceplate`).
- **Scripted tests.** Dongle plug-in and SSH tests boot the machine, drive it over the QEMU monitor and console,
  and report pass/fail.
- **The MCU too.** `samv71-lite` runs the radio's own MCU firmware (`radio.bin`) and joins it to the radio over
  the real SPI protocol (the default with `--hmi`; `MCU_REAL=0` for the old simulator), with a simulated car on its
  CAN bus: test a changed `radio.bin` for crashes and resets before flashing it. A file the MCU's bootloader would
  refuse (wrong sector CRCs) is not booted.
- **Register tracing.** Every register the kernel touches is logged with the kernel function that touched it;
  polling loops become rules in `regs.txt` with a text change, not a QEMU rebuild.

## Machine

| Part | Model |
|---|---|
| CPU, interrupts, timer | Cortex-A15, GIC and generic timer at the DRA7 addresses; 6.144 MHz counter, like the radio |
| Interrupt crossbar | Modelled: the kernel routes each device's interrupt to a GIC line, as on the chip |
| Console | 16550 UART at UART3 (`0x48020000`), the radio's `ttyS2` |
| USB1 | DWC3 (xHCI host) at `0x48890000` |
| RAM | 1 GB at `0x80000000` |
| Screen | Emulator-only framebuffer at `0x4fff0000`, driven by `emufb.ko` |
| Rest of the chip | Register file with rules for clock gates, PLL status, reset done and PHY lock (`regs.txt`) |

See [docs/dra7-lite.md](docs/dra7-lite.md) for how it works and what has been tested.

## Quick start

```bash
./build.sh                       # build QEMU with dra7-lite (once)
./run.sh --modules --auto        # boot, load and unload the wireless modules, power off
./run.sh --hmi --faceplate       # the radio UI in your browser (about 5–6 minutes to the radio screen)
```

## Setup

**On the Mac**

```bash
brew install ninja meson pkg-config glib pixman libslirp dtc lzo
./build.sh                       # downloads QEMU 11.1.3 (pinned and hash-checked), adds dra7-lite, builds it
```

**Firmware.** The machine boots the stock SW0317 kernel, device tree and root file system, unpacked by
vw-rcd330-desay-b-version-air (below): put the `.bin` in its `firmware/` and run its `scripts/unpack_firmware.sh`,
which fills its `firmware/extracted/`. That is where this repo looks; see [its firmware README](https://github.com/mofman/vw-rcd330-desay-b-version-air/blob/main/firmware/README.md).

**vw-rcd330-desay-b-version-air.** The machine boots that project's payload, and some steps use its Docker images and
work volume. Clone it next to this repository and build it:

| Needed for | Run in vw-rcd330-desay-b-version-air |
|---|---|
| Every boot (`out/payload`) and `build-emufb.sh`, `build-fakecp.sh`, `build-glfwd.sh` | `./build.sh` |
| `--hmi` (`mksvpdisk.sh`, `host-servers.sh`) | `emulator/prepare.sh` |

If it lives somewhere else, set `WCP_REPO=/path/to/vw-rcd330-desay-b-version-air` (or `WCP_PAYLOAD` for just the
payload). Other settings are in [env.sh](env.sh).

**For the radio UI**

```bash
./build-glfwd.sh                 # GL forwarding client and hardware shim for the radio's libraries
./mksvpdisk.sh                   # /svp and /storage disk: stock SW0317, or --candidate for the built payload
```

## Run

```bash
./run.sh [EXTRACTED] [options] [-- QEMU options]
```

`EXTRACTED` defaults to `vw-rcd330-desay-b-version-air/firmware/extracted`. Ctrl-A X quits; with `--faceplate` the console is shared with the page, so Ctrl-C quits instead (Ctrl-C typed in the page goes to the radio).

| Option | What it does |
|---|---|
| `--modules` | Load the wireless modules the way `wcp-init` does, list them, unload them |
| `--wcp-init` | Run the real `wcp-init` after boot and print its logs |
| `--bt` | `wcp-init` and `wcpd` in the background with no screen; pairing and iAP2 run up to the MFi certificate |
| `--usb VID:PID` | Pass a Mac USB device to USB1 (`--usb VID` for any device of that vendor). Repeatable |
| `--usb-port BUS-PORT` | Pass whatever is plugged into that Mac USB socket, now or later (`./usb-ports.sh` lists them) |
| `--hotplug` | The radio's udevd and service wrapper, for the plug-in test |
| `--vnc` | Screen at `vnc://127.0.0.1:5902` (password `dongle`), USB keyboard and tablet |
| `--display` | A native Mac window |
| `--weston desktop\|ivi` | Start the radio's Weston on the screen |
| `--hmi` | The radio's services and apps (implies `--vnc --net --weston ivi`) |
| `--faceplate` | A browser page: the live screen inside a picture of the radio (touch, hard keys), the radio's console to read and type into, and status: running state, screen fps, the USB devices attached |
| `--card DIR` | A USB stick made from `DIR` (a `radio/` folder of station names and logos, or a stick's contents); macOS's `._*` files are left out |
| `--net` | USB network adapter; the Mac is `10.0.2.2` inside |
| `--auto` | Power off when done instead of opening a shell |
| `--for N` | Stop after N seconds |

**Station names and logos.** The emulator has no tuner, so with `--hmi` the radio app gets the Docker emulator's fake
tuner (`vw-rcd330-desay-b-version-air/tests/fake-tuner`; build it there with `scripts/build_radio_dev.sh`). With
`--faceplate`, tune it from the Mac:

```bash
./run.sh --hmi --faceplate --card /Volumes/CARD/radio
./tune.sh "fm 97.4 COOL FM" "fm 99.7 BBC R1"   # the first is tuned at once (RDS name after 1 s), the rest answer a preset tap
./tune.sh off
```

`/emu/fake-tuner.sh` does the same from the radio's console. A long press on a preset tile stores the station.

Logs go to `out/logs/`: `console.txt` (the radio's console), `regs.log` and `regs.ann` (register accesses
with kernel function names). `DRA7_SERIAL=tcp:127.0.0.1:5558,server,nowait` puts the console on a socket, and
`console.py 'COMMAND'` runs a command on it.

## Tests

```bash
./test-hotplug.py                # dongle plug-in: udev rule, USB sticks still mount, driver disk ejected, switches
./test-ssh.py                    # SSH: key from a USB stick, login, other keys and passwords refused, wcp-ssh-off
```

Both print `RESULT PASS` or the failed checks.

## Documentation

| Document | Contents |
|---|---|
| [docs/dra7-lite.md](docs/dra7-lite.md) | How the machine works, the device tree changes, the UI path, results and investigations |
| [docs/mcu-link.md](docs/mcu-link.md) | The MCU machine (`samv71-lite`), the SPI link, crash signs, power and the screen, CAN, BAP, debugging the firmware |
| [MCU reference](https://github.com/mofman/vw-rcd330-desay-b-version-air/blob/main/docs/mcu.md) (vw-rcd330-desay-b-version-air) | The link's messages, the car's CAN frames, BAP and the cluster, RDS, flashing risks, a real-car recording |
| [Firmware README](https://github.com/mofman/vw-rcd330-desay-b-version-air/blob/main/firmware/README.md) (vw-rcd330-desay-b-version-air) | Where the stock update goes, and unpacking it |

## Disclaimer

No firmware, file system images or other Volkswagen or Desay SV software are included in or distributed
through this repository, and none will be provided on request. Use only firmware from a radio you own. This
project is not affiliated with or endorsed by Volkswagen AG, Desay SV or Texas Instruments.

## License

[GPL-2.0](LICENSE), like QEMU. `dra7-lite.c` is GPL-2.0-or-later.
