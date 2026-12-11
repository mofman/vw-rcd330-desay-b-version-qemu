# The MCU, emulated: samv71-lite and the SPI link

The RCD 330 has two processors: the TI DRA722 that runs Linux and the radio's apps (emulated by `dra7-lite`),
and a Cortex-M7 microcontroller, a Microchip ATSAMV71 or close relative, that runs `radio.bin`: power,
wake-up, CAN, the tuner and amplifier over I2C, keys. `samv71-lite` runs that firmware unmodified, and
`mcu-link.py` joins it to the emulated radio, so the radio's own services talk to the real MCU firmware.

The point: a patched `radio.bin` can be run before it is flashed, to see whether it faults, hangs or
resets, and with what reason.

```bash
./mcu-run.sh [radio.bin] --for 30          # the MCU alone; logs in out/logs/mcu-regs.log
./run.sh --hmi                              # the whole radio, with the real MCU firmware behind /dev/mcu_spi (default)
MCU_REAL=path/radio.bin ./run.sh --hmi      # the same with another radio.bin
./run.sh --hmi --faceplate                  # the same in the browser; the radio screen in about 1.5 minutes
MCU_REAL=0 ./run.sh --hmi                   # the community simulator mcu-sim.py instead of the real firmware
```

By default (`mcu-real.sh`) the bridge plays a car with the ignition on: an OSEK NM partner (`--nm 01`), the
frames in `mcu-car.txt` (ignition, and the one that starts BAP), `--user-on` and `--coding` (below). What the messages and
CAN frames mean, with a recording from a real car, is in vw-rcd330-desay-b-version-air's `docs/mcu.md`.

## The bootloader's CRC check

samv71-lite loads `radio.bin` straight into flash and so skips the MCU's bootloader, which checks each sector
as it is flashed. A file the bootloader refuses would still boot here. So `mcu-run.sh` and `mcu-real.sh` (and with
them `run.sh --hmi`) first check the file the way the bootloader does (`mcu-crc.py`) and refuse one that fails:

```
radio.bin check: the MCU bootloader would REJECT broken/radio.bin:
  0x420000 +0x20000  CRC 4976, header says a73f (flashing stops at about 65%)
MCU not started: the radio's bootloader would refuse this radio.bin (MCU_CRC=off runs it anyway)
```

The bootloader (SW0317, read with REA): sectors from the table at `0x405834` (the header at `0x406000`, 96 KB at
`0x408000`, then 128 KB each from `0x420000`); after writing one, `0x4011ec` takes CRC-16/XMODEM (`0x401354`, table
`0x4045a8`) of it padded with FF to its full length and compares it with the header's (`+0x3c`: 3 bootloader
blocks, the header sector, then one per sector). Two retries, then status `0x55a5` and no `RUN_APPLICATION`
marker, so the app is not started and the radio stays in the bootloader (`0x400ebc`, state 7). A friend's
patched `radio.bin` that kept the stock CRCs stopped at 65%, the end of its first changed sector. The byte sum at
`+0x38` and the complements at `+0x54` are reported but not seen checked. `MCU_CRC=off` runs a failing file anyway,
to see what it would do; `tools/mcu-emu/mcu_emu.py fix-crc` in vw-rcd330-desay-b-version-air writes the CRCs.

## What a crash looks like

`out/logs/mcu-regs.log` records every reset with the code address and the backup registers:

```
RESET 1: RSTC_CR PROCRST (software reset)  pc~0042e6b8 lr=004349f1  GPBR0-3 00000000 00000000 00000000 00c50101
```

| Line | Meaning |
|---|---|
| `RESET n: RSTC_CR PROCRST`, GPBR3 `0x00310100` | A CPU fault (HardFault, MemManage, BusFault, UsageFault): the fault handlers record reason 5 and reset (`0x432e34`). `mcu-qemu.log` has the fault itself (`Taking exception ...`, CFSR, fault address) |
| `RESET n: RSTC_CR PROCRST`, GPBR3 `0x00c50101` | The firmware's own task monitor: one of its 9 tasks stopped reporting (`0x4346d4`, alive mask `0x1ff`, 80 ticks) |
| `WATCHDOG ran out` then `RESET n: watchdog` | Nothing kicked the hardware watchdog (WDT_MR `0x31772177`, about 1.5 s) |
| `POLL addr` | A loop reading one register over and over: a peripheral the model does not answer, or a hang |
| `STOP: 5 resets` | `SAMV71_MAX_RESETS` (5 in `mcu-run.sh`) reached: a reset loop |

The stock SW0317 `radio.bin` (md5 `2167757e445f9fde6d02f9b841ccb96f`) runs with none of these.

## The machine (samv71-lite.c)

Modelled: the Cortex-M7 (16 MPU regions), 1 MB flash at `0x400000` with its controller (EEFC: write,
erase, user signature, GPNVM), 384 KB SRAM, reset controller, watchdog, TC0-TC3 timers, AES, TRNG, the
PIO ports, XDMAC, SPI0/SPI1 as slaves, and the CAN controllers' clock-stop handshake. Everything else in the
peripheral space is a register file with rules in `mcu-regs.txt`, as in dra7-lite. Two things in QEMU itself
had to change (`qemu-v7m-mpu-misaligned.patch`): an MPU region whose base is not aligned to its size is used
aligned down, as the hardware does, instead of being ignored.

Inputs the firmware needs:

| Pin | Why |
|---|---|
| PA0 high | The wake line (ignition). Low: the app goes to backup mode at once (`0x433844`) |
| PD27/PD28, PA3/PA4, PB4/PB5 | Bit-banged I2C. Open-drain lines read 0 when nobody drives them low, which looks like a chip that ACKs |

Assumptions: MCK 100 MHz (the timer tick is then exactly 1 kHz; `SAMV71_MCK_HZ`), the user signature starts
blank, AES words are little-endian (as in Microchip's examples).

## The SPI link (both sides read from the firmware)

DRA7 McSPI2 CS0, 500 kHz, is the master; the MCU's SPI1 is the slave, fed by XDMAC channel 3 (TX) and 4 (RX).

**Wire.** 8-byte full-duplex frames `[ctrl, d0..d5, d0^d1^..^d5]`. All `00`: nothing to say. All `FF`: not
ready (more than 40 and the kernel resets the link).

**Packets.** `FF A5 5A seq len payload[len] chk`, `chk` = XOR of seq, len and payload, cut into 6-byte
pieces. `ctrl` = seq on every frame of the packet, `| 0x20` on the first. `seq & 0x80`: ACK wanted. The
receiver answers `[seq, 00, 00, 00, 00, 00, 00, 00]`; `10`/`11` in byte 2 ask for a resend or a slower clock.
The kernel waits 1 s for an ACK and tries 4 times, then pulses GPIO 209 to reset the MCU's SPI.

**Payload.** What `write()`/`read()` on `/dev/mcu_spi` carry (at most 264 bytes):
`[cmd_hi & 7, cmd_hi, cmd_lo, n + 1, 0, data[n]]`, the frames the community `mcu-sim.py` documents.

**Signals.** Two lines besides the SPI:

| SoC (kernel) | MCU | |
|---|---|---|
| GPIO 205, input, IRQ | **PC29** (pin 93), output | Low while the MCU has a frame to send (`0x44a7xx`); the kernel clocks frames until it goes high |
| GPIO 209, output | **PC25** (pin 89), input, pin-change IRQ | Falling edge: the MCU resets and starts its side of the link (`0x449c00`: flush, re-arm SPI1 DMA). High: held off (`0x449c24`). The kernel pulses it 1→0 after 4 unanswered packets, a bad checksum or 40 `FF` frames (`0xc0211b34`) |

Without that falling edge the MCU takes packets and ACKs them, but never sends its own. `mcu-link.py` holds
PC25 high until the radio's services connect and the MCU has driven PC29 high, then drops it.

| | Kernel (SW0317, `kernel.decompressed`) | MCU (`radio.bin`) |
|---|---|---|
| Send a packet | `0xc0212534`, worker `0xc021273c` | `0x449e10` |
| Receive a frame | `0xc0212084` | `0x449f8c` (XDMAC callback) |
| ACK check / wait | `0xc0211f28` / `0xc0212030` | |
| GPIO 205 IRQ / read worker | `0xc0211eec` / `0xc021286c` | |
| Reset the MCU's SPI (GPIO 209) | `0xc0211b34` | |

The kernel's symbol table as `out/kallsyms.txt` gives addresses 0x28 too low around this driver
(`mcu_spi_printk_data_err` is at `0xc0211fe8`, listed as `0xc0211fc0`).

Emulator only: a frame from the bridge waits until the MCU has re-armed its RX DMA (`sam_link_process`),
because the real SoC leaves gaps between frames that the bridge's back-to-back frames do not.

## CAN and network management

MCAN0 is the car's CAN. The firmware accepts 33 IDs into dedicated RX buffers (`6DB 6DA 6D8 6D6 67C 678 65D
655 653 651 635 62D 62B 629 621 60E 5C1 575 571 56F 555 527 523 4DB 4DA 497 470 369 367 35B 359 2C1 291`) and
`(id & 0x180) == 0` into FIFO 0; everything else is rejected. MCAN1 has a single filter.

Sending is modelled as on the chip: a request written to TXBAR is taken at once (TXBAR reads 0), and the buffer
stays pending in TXBRP for one frame time (1.11 ms, an 8-byte frame at the firmware's 100 kbit/s) before it goes
out (TXBTO, then the TC interrupt). The firmware relies on both: it adds its request with a read-modify-write of
TXBAR (`0x409742`), then looks for its bit in TXBAR or TXBRP (`0x40975a`) before it counts the frame as sent.

The radio is **OSEK NM node `0x19`** (frames `0x439`: byte 0 the logical successor, byte 1 the opcode: 01 ring,
02 alive, 04 limp home, 10 sleep indication). Alone on the bus it announces itself, goes to limp home, then
sleep indication, and about 1 s later the CAN state machine powers the SoC down (`0x408b38`: CAN clock stop,
then PA18/PC13 low) - and PA0, still high, wakes it again: a power cycle every 6 s or so. `mcu-link.py --nm 01`
is a second ring node that never asks to sleep, which keeps it up, as a car with the ignition on does.
`mcu-real.sh` uses it by default. The radio also sends `0x661` about once a second (byte 0 bit 7 once awake).

| Address | |
|---|---|
| `0x413a26` / `0x413a4e` / `0x413a72` | SoC power on (PA17 pulse, PA18, PC13) / reset pulse / off |
| `0x408b14` / `0x408b38` | CAN wake (power on, timer 55, 4 s) / CAN sleep (clock stop, power off) |
| `0x408a1e` | Reacts to CAN ID `0x4DA` |

`mcu-link.py --car FILE` sends periodic frames from the car (`PERIOD_MS BUS ID DATA...`), and `can 0 ID DATA`
on its control FIFO one frame.

## Power and the screen

The MCU reports its power state with `5101 type ...`; the radio's powermgr (`SVPRmtPower::PowerAction`) turns
type 1 into **user off** (backlight and touch off, a black screen) and type 2 into **user on**. The stock MCU
reports type 1 until its own power state machine (state byte `0x20406a9c + 5` = 6; the type-2 sender is
`0x42ede0`) reaches "on". In the car that is the power knob (a press toggles user off / user on); the emulator does not
drive its input pin yet. The
radio's own request for "user on", `5501 03 01 r` ("NAVI control User On", `0x430aec`), is accepted but does not
change it. So `mcu-link.py --user-on` (on by default) answers every `5101 01` with a made-up `5101 02 00 00` to
the radio only, logged as `FAKE`; by hand: `echo "soc 5101 02 00 00" > out/mcu-link.ctl`.

## Coding and App-Connect

The MCU tells the radio its vehicle coding with `7361` (18 bytes; canservice `SVPRmtCan::MsgDecode`): 0 BT,
1 BT sniff, 2 phone book profile, 3 CarLife, 4 Android Auto (GoogleGal), 5 CarPlay (AppleDio), 6 MirrorLink, 7-9
MirrorLink country, RGB preference, speed limit. In the car the coding is written by diagnostics and kept by the
MCU; it is not a periodic CAN signal. The emulated MCU's stored coding is blank and it sends
`7361 01 00 00 00 00 00 ...`, so App-Connect is off (its button greyed out). A real car's radio reports
`BaiduCarLife(1), GoogleGal(0), AppleDio(1)` and `Mirrorlink=1`, so `mcu-real.sh` passes `--coding 3=1,5=1,6=1`:
the bridge sets those bytes in each `7361` on its way to the radio, logged as `FAKE MCU->SoC 7361 ...`. Add `4=1`
for Android Auto (`MCU_LINK_ARGS`).

## Car signals and BAP

`mcu-car.txt` sends `0x575 03` (ignition on: `7341 02` to the radio) and `0x655` every 100 ms. With both, the
MCU's BAP stack starts (state byte `0x20419ea4` goes 2 → 3; started by `0x440c7c` from `0x41e3a0`, which polls
data item `0x26`) and the radio serves BAP group `0x31` to the cluster: requests on `0x67C`, answers on `0x66C`.
`can 0 67C 1c 41` (a BAP GetAll) on the control FIFO makes it answer with everything. Which other frames change
what (found by sending each of the 33 accepted IDs; `0x575`, `0x359`/`0x2C1` speed, `0x65D` clock ...) is in
the air repo's `docs/mcu.md`, with the BAP tables and the text-on-the-cluster channel (`72DF`) that was found
here and then confirmed in a car.

## Debugging the firmware

| | |
|---|---|
| `MCU_QEMU_MONITOR=path` | A QEMU monitor on that Unix socket: `xp /4xb 0x20419ea4` reads memory, `pmemsave 0x20400000 0x60000 "file"` saves all SRAM (quote the path) |
| `MCU_QEMU_ARGS="-gdb tcp:127.0.0.1:1234"` | A debugger. macOS's lldb works: `gdb-remote 127.0.0.1:1234`, `watchpoint set expression -w write -s 4 -- ADDR`. Add `-S` to start halted. A Python callback (`watchpoint command add -F module.func`) can log each hit and continue; batch lldb swallows plain command output. Do not name the module `wp` (it clashes with lldb's callback argument) |
| `MCU_QEMU_DEBUG=in_asm,guest_errors` | QEMU logs each block of code the first time it runs. With the firmware idle, whatever new code appears after an event (a CAN frame, a link packet) is that event's handler |
| `MCU_QEMU_DEBUG` default | `guest_errors,unimp`. Not `int`: it logged 2 GB in 13 minutes, and the slowdown hid a timing bug (below) |

`mcu-run.sh` passes `MCU_QEMU_DEBUG`; `mcu-real.sh` passes the other two, and `MCU_LINK_ARGS` to the bridge.

**Unique ID and user signature reads.** The firmware reads the unique ID from a RAM routine while the flash is
in "unique identifier" mode. The model first returned the ID for every flash read; an interrupt inside that
window then fetched its vector from the ID and locked QEMU up ("Lockup: can't escalate 3 to HardFault"). Only
the first bytes of flash show the ID or signature, as on the chip; the rest stays readable.

## Still open

- Where the MCU keeps its coding (flash or an I2C EEPROM), so `--coding` can be stored coding instead of a rewrite.
- The MCU input pin of the power knob, which toggles user off / on in the car (then `--user-on` can become a
  faceplate power button).
- A tuner model (NXP Lithio TEF668x on I2C) to feed RDS, for testing a RadioText patch.
- The Car app's BAP client groups `0x0A`, `0x2D`: they need the cluster's side.
- USART2 (XDMAC channel 10): a third chip, not identified.
