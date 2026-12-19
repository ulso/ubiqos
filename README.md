# UbiqOS

A real-time operating system for the RP2350, and since September 2026 for the
STM32H5 and STM32F4 too: programs are **position-independent modules**, one copy of the
code is shared by every process running it, and a module runs where it lies --
straight out of flash, or from wherever it was loaded off the SD card.

On the RP2350 it runs on the Cortex-M33 and on the Hazard3 RISC-V core, with a
shell on an HDMI screen and a USB keyboard, a network over the USB cable and
over WiFi, and modules written in C, C++, D, Zig or Rust -- or compiled to
WebAssembly.

## Boards

| Board | What UbiqOS uses |
|---|---|
| **Adafruit Fruit Jam** (RP2350B) | HDMI console, USB keyboard through the on-board hub, microSD over 4-bit SDIO, 8 MB PSRAM, the TLV320 audio codec, WiFi through the ESP32-C6, NeoPixels and buttons |
| **Waveshare RP2350-Touch-LCD-4.3B** | the 800x480 RGB panel, the GT911 touch controller, microSD, PSRAM; the USB-C port as device or as host |
| **iLabs Challenger+ RP2350 WiFi6/BLE5** (RP2350A) | the USB console and network (192.168.8.1 on the cable), 8 MB PSRAM, WiFi and Bluetooth LE through the ESP32-C6 -- which must run UbiqOS's ESP-Hosted build, `esp/challenger-c6/build.sh`, instead of the AT firmware it ships with. No card, so its boot script is in flash: it starts as a BLE-to-WiFi bridge that shows HibouAir sensors on a web page -- see [docs/challenger.md](docs/challenger.md) |
| **ST NUCLEO-H563ZI** (STM32H563) | Ethernet with lwIP, mDNS and NTP, `sshd`, `fetch`, the key store, the console on the ST-LINK's serial port; programs run in place from flash |
| **ST NUCLEO-H503RB** (STM32H503, 32 kB RAM) | the node profile: the scheduler, messages and driver modules, with no files and no shell; `init` starts what `inittab` names and starts it again when it fails |
| **Adafruit Feather STM32F405 Express** (Cortex-M4) | the network on the USB cable (CDC-NCM, DHCP for the computer, mDNS), `sshd`, `httpd` and `netcon` on it, `/dev/i2c` on the STEMMA QT connector and over HTTP at `/api/i2c`, the shell and the kernel's log on a serial console (USART3 on TX/RX), the key store and settings in flash, programs run in place from flash; no card yet |

## What exists

- **Kernel**: pre-emptive scheduling on both architectures, message passing with
  QNX's semantics, a TLSF heap in SRAM and a second pool in PSRAM, owners
  recorded so a process that dies returns what it held
- **Modules**: resident in flash or loaded from FAT32 on the card, a module
  directory with link counts and revisions, a relocating loader, and driver
  modules that bring their own interrupt handlers
- **Files**: FAT32 with long file names, volumes (`/sd`, `/dev`), POSIX-style
  descriptors, and the card offered to a computer as a USB disk
- **Console**: UTF-8 with ANSI escape sequences on HDMI, through a character
  generator or a framebuffer, and on USB CDC at the same time
- **Shell**: arguments, pipes, redirection with `>` and `>>`, and `&`
- **Network**: lwIP over USB CDC-NCM -- the board is 192.168.7.1 on the cable
  and hands the computer an address by DHCP -- and over WiFi through Espressif's
  ESP-Hosted; mDNS, SNTP, `ping`, a web server, `httpd`, and a TLS client:
  `fetch https://...` checks the server's certificate as a browser does.
  `mcpd` offers the board's programs to an AI agent over MCP
- **Secrets**: named keys sealed in flash with a passphrase
  (ChaCha20-Poly1305, PBKDF2), typed at a console and never readable back
- **Programs**: about ninety modules, among them an editor (Atto emacs), a
  WAV player, `hibouair` for BLE air-quality sensors through a BleuIO dongle
  or the radio's own Bluetooth,
  and the usual `ls`, `cat`, `cp`, `mv`, `rm`, `ps`, `kill`
- **An SDK** for building a module, or a whole application image, outside
  this tree

## Getting started on a Fruit Jam

1. Hold **button 1** (BOOT), press and release **reset**, and let go of button 1
   when a drive called `RP2350` appears.
2. Copy `ubiqos.uf2` onto it, and press **reset** when the copy is done: the
   board may stay in the bootloader rather than restart by itself. Copy the
   file rather than using `picotool load`, which writes only the first of the
   file's two block families and leaves the old system in place.
3. Talk to it on the HDMI screen with a USB keyboard in one of the host ports,
   or over the USB-C cable: `screen /dev/cu.usbmodem… 115200` on a Mac, PuTTY
   on the COM port on Windows.
4. The cable is also a network: `ping ubiqos.local`.

WiFi needs the ESP32-C6 reflashed with ESP-Hosted once, and a `config.txt` on
the card naming the network. [docs/fruit-jam.md](docs/fruit-jam.md) goes
through all of it: the card, the WiFi firmware, `config.txt`, the web server,
the sensors, and having them start by themselves.

## Building

You need the [Pico SDK](https://github.com/raspberrypi/pico-sdk) 2.3.1, CMake,
Ninja, Python 3, and the Arm toolchain -- plus the RISC-V toolchain for a RISC-V
build. The installer of the Pico VS Code extension puts all of them under
`~/.pico-sdk`.

```bash
git clone --recursive https://github.com/ulso/ubiqos.git
cd ubiqos
export PICO_SDK_PATH=$HOME/.pico-sdk/sdk/2.3.1
cmake -S . -B build -G Ninja
ninja -C build
```

That is the Fruit Jam on Arm with the character console, and the result is
`build/ubiqos.uf2`: the kernel and every resident module in one file. The other
configurations are chosen when configuring:

| Configuration | Add to `cmake` |
|---|---|
| Fruit Jam, Arm, character console | (the default) |
| Fruit Jam, Arm, framebuffer | `-DUBIQOS_VIDEO=framebuffer` |
| Fruit Jam, RISC-V | `-DUBIQOS_ARCH=riscv -DPICO_TOOLCHAIN_PATH=$HOME/.pico-sdk/toolchain/RISCV_ZCB_RPI_2_3_0_0` |
| Waveshare 4.3B | `-DUBIQOS_BOARD=ws43b` |
| Waveshare 4.3B, USB-C as host | `-DUBIQOS_BOARD=ws43b -DUBIQOS_NATIVE_USB=host` |
| Challenger+ RP2350 | `-DUBIQOS_BOARD=challenger` |

**The framebuffer builds do not work at present**, on Arm or RISC-V: they boot
to a shell on the HDMI screen, but the 300 kB framebuffer leaves too little
SRAM for the rest, so there is no USB console, no SD card and no WiFi. They
still build, and are left out of releases until that is fixed.

Use a separate build directory for each. Only Release builds fit in RAM, and
that is forced. clang, `ldc2`, `zig` and `rustc` are used for modules in those
languages when they are found, and skipped when they are not.

### STM32

The STM32 boards have a build of their own in `port/stm32`, with what every
STM32 shares in `common/` and what one family needs in `h5/` or `f4/`. It needs no Pico
SDK -- only the Arm toolchain and lwIP, both taken from where the SDK's
installer put them:

```bash
cmake -G Ninja -S port/stm32 -B build-h5
ninja -C build-h5
```

That is the NUCLEO-H563ZI; add `-DUBIQOS_STM32_BOARD=nucleo-h503rb` for the
H503 or `-DUBIQOS_STM32_BOARD=feather-f405` for the Feather. The result is the
kernel, `build-h5/ubiqos_stm32.elf`. The programs are the same modules an
RP2350 Arm build makes -- a module is the same bytes on both chips -- put into
an image of their own with `make_flash_image.py`. The Feather's Cortex-M4 runs
them too, except what uses an FPv5 instruction the M4 does not have: of the
modules today, only `wasm`.

```bash
# NUCLEO-H563ZI: programs at 0x08040000, their data in a fixed 64 kB of SRAM
python3 make_flash_image.py --base 0x08040000 --data-base 0x20090000 \
    --data-size 0x10000 h5-modules.bin build/sh.mod build/ls.mod ...
# NUCLEO-H503RB: at 0x08010000, 48 kB at most
python3 make_flash_image.py --base 0x08010000 h503-modules.bin build/init.mod build/inittab.mod ...
# Feather STM32F405: at 0x08040000, 768 kB at most
python3 make_flash_image.py --base 0x08040000 f405-modules.bin build/sh.mod build/ls.mod ...
```

The NUCLEO boards' go on with the ST-LINK, for example with probe-rs: the ELF
as it is, and the image with `--binary-format bin --base-address` set to the
same address. The Feather has no debugger of its own; a J-Link on its SWD pads
does the same, with `loadfile` for the ELF and `loadbin` for the image.

## Documentation

| | |
|---|---|
| [docs/fruit-jam.md](docs/fruit-jam.md) | setting up a Fruit Jam, step by step, as far as WiFi and the sensor page |
| [docs/challenger.md](docs/challenger.md) | the Challenger+ RP2350 as a BLE-to-WiFi bridge: building, the C6's firmware, WiFi, and the board's quirks |
| [docs/design.md](docs/design.md) | the long account: modules, display, console, shell, system calls, audio, pins, interrupts, scheduling |
| [docs/writing-modules.md](docs/writing-modules.md) | writing a module |
| [docs/the-sdk.md](docs/the-sdk.md) | building a module or an application outside this tree |
| [docs/ssh.md](docs/ssh.md) | `sshd`: a shell and the files over SSH -- `ssh`, `sftp`, `scp`, `sshfs` -- and what it cost to get the signature right |
| [docs/netcon.md](docs/netcon.md) | `netcon`: the shell over TCP, and the kernel bug it found |
| [docs/mcp.md](docs/mcp.md) | `mcpd`: the board's programs as tools for an AI agent, setting it up and what to ask |
| [docs/config.md](docs/config.md) | `/sd/config.txt` and `/sd/wificfg.txt`: name, WiFi, time zone, the cable's address |
| [docs/esp-hosted](docs/esp-hosted/README.md) | the WiFi co-processor and how its firmware gets there |
| [docs/tls.md](docs/tls.md) | https: what is checked, the roots, and using it from a module |
| [docs/keys.md](docs/keys.md) | the key store: secrets sealed in flash, and what that does and does not protect |
| [docs/usb-sleep.md](docs/usb-sleep.md) | the USB network after the computer sleeps |
| [docs/the-board-stopped.md](docs/the-board-stopped.md) | a hang with the picture still on the screen, and what it was |

## What it is not

There is no memory protection: no MPU, no user mode, and any module can write
anywhere. Position independence is what makes sharing code possible, not a
guard rail.

## Licence

Copyright 2026 Ulf Söderberg.

UbiqOS is released under the [Apache License, Version 2.0](LICENSE). Its patent
clause is the reason: every contributor grants a patent licence for what they
contribute, and anyone who sues claiming UbiqOS infringes a patent loses that
licence. Releases up to and including v0.1.31 were published under the MIT
License, and stay under it.

The third-party code it includes keeps its own licence, as below.

## Third-party code

UbiqOS is built on the Pico SDK, TinyUSB, Pico-PIO-USB, lwIP, Mbed TLS, wasm3,
Atto and the Terminus font. What each one is, where it lives and its licence
are in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md), which should travel
with any UF2 passed on.
