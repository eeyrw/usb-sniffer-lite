# Usb Sniffer Lite for RP2040

This is a simple USB sniffer based on a Raspberry Pi RP2040. It supports Low Speed and
Full Speed modes.

The firmware presents itself as a vendor-specific USB device (not a CDC/VCP serial
port) with a 64-byte bulk IN endpoint (`0x81`) for the raw packet stream and a
64-byte bulk OUT endpoint (`0x02`) for single-byte commands. A compact binary
protocol is described in [doc/PROTOCOL.md](doc/PROTOCOL.md). No text formatting is
done on the device; captured USB packets are sent to the PC for analysis.

The firmware is built with official pico-sdk 2.3.1 (tracked as a git submodule at
`third_party/pico-sdk`). Boot RP2040 into the BootROM mode and copy the generated
UF2 file (`build/usb_sniffer_lite.uf2`) to the drive.

The old text-mode example logs are still in [doc/usb_fs_enumeration.txt](doc/usb_fs_enumeration.txt)
and [doc/usb_fs_data.txt](doc/usb_fs_data.txt). They document the capture behavior,
but current firmware outputs the binary stream described in
[doc/PROTOCOL.md](doc/PROTOCOL.md).

## Building

Requirements: `arm-none-eabi-gcc`, CMake, Ninja or Make, Python 3.

```sh
git submodule update --init --depth 1
cmake -S . -B build -G Ninja
cmake --build build
```

Outputs are written to `build/`:

* `usb_sniffer_lite.uf2` — flashable firmware
* `usb_sniffer_lite.elf` — ELF with debug symbols
* `usb_sniffer_lite.bin` / `usb_sniffer_lite.hex` — raw images

The system clock is intentionally kept at 120 MHz even though pico-sdk/RP2040
also supports higher clocks (133/200 MHz): the PIO capture program uses exactly
10 PIO cycles per USB bit, which requires an exact 120 MHz PIO clock.

## Hardware Connections

USB D+ and D- signals can be directly connected to the MCU pins. The default
pin assignments are shown in the following table:

| RP2040 Pin | Function | USB Cable Color |
|:-------:|:----------------:|:-----:|
| GND     | Ground           | Black |
| GPIO 10 | D+               | Green |
| GPIO 11 | D-               | White |
| GPIO 12 | Start (internal) | N/A   |
| GPIO 18 | Trigger          | N/A   |
| GPIO 25 | Status LED       | N/A   |
| GPIO 26 | Error LED        | N/A   |

The easiest way to connect the signals to the Raspberry Pi Pico board is to splice
the USB cable. It does not have to be pretty. Below is a picture of a cable that
took less than 10 minutes to make. Feel free to make it prettier.

![USB Cable](doc/cable.jpg)

[Here](doc/Hardware.md) are some pictures of a cleaner version based on the
[custom breakout board](https://github.com/ataradov/breakout-boards/tree/master/rp2040).

Trigger input is internally pulled up and the active level is low. When trigger is
enabled in the settings, the capture would pause until the trigger pin is pulled low.
Given the limited size of the capture buffer, trigger mechanism provides a way for
the debugged target to mark the part of interest.

## Dedicated Hardware

There is now a dedicated board. It integrates FE8.1 USB HUB, so you only need one
connection to the host PC. This simplifies setup a lot and eliminates wiring mess
that usually happens when working with USB sniffers.

Normally it is not advised to use the same host port for the sniffer and the target device,
but since in this case only USB Low Speed and Full Speed modes are supported, there
is plenty of bandwidth for both devices.

Schematics and Gerber files are available in the [hardware](hardware/) directory.

![USB Sniffer Lite PCB](doc/usb-sniffer-lite.jpg)

## PC-side receiver

A Python receiver/decoder is included in [`tools/usbsniffer.py`](tools/usbsniffer.py):

```sh
python3 -m venv .venv
.venv/bin/pip install -r tools/requirements.txt

sudo cp tools/99-usb-sniffer-lite.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger

.venv/bin/python tools/usbsniffer.py info
.venv/bin/python tools/usbsniffer.py set --speed full --trigger disabled --limit 1000
.venv/bin/python tools/usbsniffer.py capture --raw capture.raw --json capture.jsonl
.venv/bin/python tools/usbsniffer.py dump --raw dump.raw
.venv/bin/python tools/usbsniffer.py parse capture.raw
```

See [`tools/README.md`](tools/README.md) for details. The udev rule gives
non-root access to the VID/PID `6666:6610` device on Linux.

## Settings

The following settings are supported (binary command bytes over bulk OUT):

* Capture speed (`0x81` Low / `0x82` Full)
* Capture trigger (`0x83` Enabled / `0x84` Disabled)
* Fold empty frames in stream (`0x85` Enabled / `0x86` Disabled, default Disabled)
* Capture limit (`0x90..0x97`) -- 100/200/500/1000/2000/5000/10000 packets / Unlimited

A frame is delimited by the SOF packet in the Full Speed mode or by a keep-alive signal in
the Low Speed mode. Folding/display options are done on the PC side because the
device sends the raw packet stream.

## Commands

The following single-byte binary commands are supported over the bulk OUT endpoint:

* `0x01` (`GET_INFO`) -- returns a binary Info record
* `0x02` (`START_CAPTURE`) -- waits for trigger if enabled, captures, streams records + Summary
* `0x03` (`STOP_CAPTURE`) -- stops a pending trigger wait or an active capture
* `0x04` (`DUMP_BUFFER`) -- streams buffered records + Summary

See [doc/PROTOCOL.md](doc/PROTOCOL.md) for the protocol version 2 binary record
format, endpoint addresses and bandwidth considerations.
