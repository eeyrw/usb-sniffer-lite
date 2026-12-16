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

Device nodes normally appear as `/dev/bus/usb/...`; after installing the rule
non-root access should work without `sudo`. On Windows install a WinUSB/libusb
driver for the device (for example with Zadig).

## Usage

```sh
# Query device settings
.venv/bin/python tools/usbsniffer.py info

# Configure speed/trigger/fold/limit
.venv/bin/python tools/usbsniffer.py set --speed full --trigger disabled --fold disabled --limit 1000

# Start a capture, print decoded packets, save raw stream and JSONL
.venv/bin/python tools/usbsniffer.py capture --raw capture.raw --json capture.jsonl

# Dump the current capture buffer in pipelined chunks
.venv/bin/python tools/usbsniffer.py dump --raw dump.raw --json dump.jsonl

# Dump with a custom chunk size, pipeline window, and pause/resume test
.venv/bin/python tools/usbsniffer.py dump --chunk-size 1024 --window 4 --pause-after 3 --pause-ms 100

# Decode a previously saved raw protocol stream
.venv/bin/python tools/usbsniffer.py parse capture.raw

# Only save decoded JSON lines
.venv/bin/python tools/usbsniffer.py dump --json dump.jsonl --no-print
```

Press `Ctrl+C` during `capture` to send `STOP_CAPTURE` and drain the ending
response. Press `Ctrl+C` during `dump` to send `DUMP_ABORT` and drain the
responses of already-pipelined chunks plus the abort acknowledgement.

`dump` sends `DUMP_START`, then pipelines up to `--window` `DUMP_CHUNK` commands
(`--window` defaults to 4). Responses are matched by request id and the chunk
payloads are fed into one continuous record decoder, so timestamps survive chunk
boundaries. `--chunk-size` defaults to 4096 and is clamped to 4096 by the
firmware. The optional `--pause-after`/`--pause-ms` options exercise
`DUMP_PAUSE`/`DUMP_RESUME` between chunks.
