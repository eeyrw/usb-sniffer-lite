# PC-side receiver

`usbsniffer.py` talks to the USB Sniffer Lite vendor device (VID `0x6666`,
PID `0x6610`) over bulk endpoints `0x81` IN and `0x02` OUT, decodes the binary
stream described in [../doc/PROTOCOL.md](../doc/PROTOCOL.md), and can save the
raw protocol stream or decoded JSON lines for further analysis.

## Install dependencies and udev rule

Create a project-local virtual environment (do not install into system Python):

```sh
python3 -m venv .venv
.venv/bin/pip install -r tools/requirements.txt

sudo cp tools/99-usb-sniffer-lite.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger
```

On Windows install a WinUSB/libusb driver for the device (for example with
Zadig).

## Usage

```sh
# Query device settings
.venv/bin/python tools/usbsniffer.py info

# Configure speed/trigger/fold/limit
.venv/bin/python tools/usbsniffer.py set --speed full --trigger disabled --fold disabled --limit 1000

# Start a capture, print decoded packets, save raw stream and JSONL
.venv/bin/python tools/usbsniffer.py capture --raw capture.raw --json capture.jsonl

# Dump the current capture buffer
.venv/bin/python tools/usbsniffer.py dump --raw dump.raw

# Decode a previously saved raw protocol stream
.venv/bin/python tools/usbsniffer.py parse capture.raw

# Only save decoded JSON lines
.venv/bin/python tools/usbsniffer.py dump --json dump.jsonl --no-print
```

Press `Ctrl+C` during `capture` to send the stop command (`p`) and drain the
ending summary from the device.
