# Vendor USB Interface and Binary Stream Protocol

The sniffer enumerates as a vendor-specific USB Full-Speed device (not a CDC/VCP).
It uses two 64-byte bulk endpoints:

| Endpoint | Direction | Purpose |
|---|---|---|
| `0x81` (`EP1 IN`) | device -> host | Binary packet stream |
| `0x02` (`EP2 OUT`) | host -> device | Single-byte commands |

Device IDs: VID `0x6666`, PID `0x6610`.

On Linux the device can be accessed directly through `libusb`/`pyusb`. On Windows
a WinUSB/libusb driver (for example installed with Zadig) is needed.

## Commands

Commands are single binary bytes written to the bulk OUT endpoint. There is no
text output and no legacy ASCII command set (protocol version 2).

| Byte | Command | Action |
|---|---|---|
| `0x01` | `GET_INFO` | Return device/protocol info |
| `0x02` | `START_CAPTURE` | Start capture (waits for trigger if enabled, captures, then streams the buffer and a summary) |
| `0x03` | `STOP_CAPTURE` | Stop capture while waiting for trigger or while capturing |
| `0x04` | `DUMP_BUFFER` | Stream the current capture buffer and a summary |
| `0x81` | `SET_SPEED_LOW` | Set Low Speed capture |
| `0x82` | `SET_SPEED_FULL` | Set Full Speed capture |
| `0x83` | `SET_TRIGGER_ON` | Enable trigger input |
| `0x84` | `SET_TRIGGER_OFF` | Disable trigger input |
| `0x85` | `SET_FOLD_ON` | Fold/suppress empty frames in the stream |
| `0x86` | `SET_FOLD_OFF` | Send all frames (default) |
| `0x90..0x97` | `SET_LIMIT` | Set capture limit enum (`0` = 100, ..., `6` = 10000, `7` = Unlimited) |

Commands are processed in order. Do not issue another command until the current
response has been read up to its terminating `Summary` or `Info` record.

## Response Framing

Every command that produces output starts a response with four bytes:

```
A5 5A 02 <speed>
```

* `A5 5A` — response sync marker
* `02` — protocol version
* `<speed>` — `0` = Low Speed, `1` = Full Speed (for `DUMP_BUFFER` this is the speed of the captured buffer)

The response is a sequence of compact records. There is no per-record magic or
checksum: USB bulk transfers already have link-level CRC and retry, and the
response boundary is defined by the command protocol. A response ends with either
a `Summary` record (capture / buffer dump) or an `Info` record (info / settings
command).

All multi-byte integers are little-endian. `ULEB128` is the standard unsigned
little-endian base-128 variable-length integer (1 byte for values `0..127`,
2 bytes for values `<= 16383`, etc.).

Timestamps are in microseconds. The first timestamped record in a response is
relative to the capture's time origin; subsequent records carry `delta = time -
previous_time` as ULEB128. This normally fits in one byte for packet deltas below
128 us and two bytes for 1 ms SOF gaps.

### Record Tags

| Tag | Record | Fields after tag |
|---|---|---|
| `0x00` | Bus reset | `time_delta` (ULEB128) |
| `0x01` | Low-Speed SOF / keep-alive | `time_delta` (ULEB128) |
| `0x02` | Event | `event_code` (1 byte) |
| `0x03` | Summary | 24-byte summary struct |
| `0x04` | Info | 28-byte info struct |
| `0x05` | Folded frames | `frame_count` (ULEB128) |
| `0x80..0x8F` | Packet, no errors | `time_delta`, optional `length`, payload |
| `0xC0..0xCF` | Packet with errors | `time_delta`, `error_mask`, `length`, raw payload |

For packet tags, bits `0..3` are the 4-bit USB PID nibble, bit 6 is the error
flag, bit 7 is always 1, and bit 5 is reserved/zero.

Event codes:

| Code | Event |
|---|---|
| `1` | Waiting for trigger |
| `2` | Capture started |
| `3` | Capture stopped |
| `4` | Synchronization/buffer decode error |

Error mask bits:

| Bit | Meaning |
|---|---|
| `0` | Bit-stuff violation |
| `1` | CRC error |
| `2` | PID check error |
| `3` | SYNC error |
| `4` | Non-byte-aligned packet (`NBIT`) |
| `5` | Invalid packet size (`SIZE`) |

### Normal Packet Payload

The PID is carried in the tag; SYNC is implicit from the response speed. The
payload contains the original decoded USB packet bytes **after** SYNC and PID:

* Token packets (`OUT`, `IN`, `SOF`, `SETUP`, `PING`): 2 bytes (11-bit field +
  CRC5), no explicit length field.
* `SPLIT`: 3 bytes, no explicit length field.
* Handshake packets (`ACK`, `NAK`, `STALL`, `NYET`, `PRE/ERR`): 0 bytes, no
  explicit length field.
* Data packets (`DATA0`, `DATA1`, `DATA2`, `MDATA`): `length` ULEB128 followed
  by `length` payload data bytes. The two CRC16 bytes are **not transmitted**:
  the device has already validated them (an error packet is sent instead if the
  CRC is bad), and the PC receiver can recompute CRC-16/USB when reconstructing
  raw wire bytes.

The original raw packet can be reconstructed as:

```
SYNC byte = speed == Full ? 0x80 : 0x81
PID byte  = pid | ((~pid & 0x0f) << 4)
then append payload bytes
```

### Error Packet Payload

For error packets the payload is the complete captured packet as decoded by the
firmware, including SYNC and PID (or the truncated bytes if the packet was too
short). The format is:

```
tag (0xC0 | pid_nibble)
time_delta (ULEB128)
error_mask (1 byte)
length (ULEB128)
raw bytes (length bytes)
```

This preserves all bytes of malformed/truncated packets for debugging.

### Info Struct (28 bytes)

```
u32 protocol_version   // 2
u32 speed              // 0 = Low, 1 = Full
u32 trigger            // 0 = Enabled, 1 = Disabled
u32 limit              // capture-limit enum index
u32 limit_packets      // actual packet limit (100000 for Unlimited)
u32 buffer_size        // capture buffer size in bytes (232 * 1024)
u32 fold               // 0 = Disabled, 1 = Enabled
```

### Summary Struct (24 bytes)

```
u32 records   // total records in the capture buffer (packets + resets + LS SOFs)
u32 errors
u32 resets
u32 frames    // FS SOF frames or LS frames
u32 folded    // empty frames marked foldable
u32 speed     // 0 = Low, 1 = Full
```

When `SET_FOLD_ON` is active, records belonging to consecutive empty frames
(IN/NAK-only frames with no errors) are replaced by `Folded` records containing
the number of omitted frames. `records` in Summary still reports the total
captured records in the buffer.

## Bandwidth Notes

Both the sniffed USB bus and the RP2040 host link are Full Speed (12 Mbit/s).
USB Full-Speed bulk IN can carry at most about 1.2 MB/s of payload, while a
saturated 12 Mbit/s sniffed bus can produce up to about 1.5 MB/s of decoded wire
bytes. The protocol therefore aims for near-1:1 size relative to decoded packets:

* No CDC/VCP tty stack, no interrupt endpoint, no line-coding/serial-state
  traffic.
* A normal token record is 4 bytes (same as the raw token including SYNC), a
  handshake is 2 bytes, and a 64-byte DATA packet is 67 bytes (3-byte overhead
  plus the 64-byte payload without redundant CRC16).
* Timestamps are delta-coded with ULEB128, so handshake/token timestamps cost one
  byte in the common case.
* The RP2040 captures into a 232 KB RAM buffer first, then streams the buffered
  capture as fast as the host pulls it. Use trigger/limit for long captures and
  optionally enable empty-frame folding (`SET_FOLD_ON`) to cut idle/polling
  traffic; a continuously saturated 12 Mbit/s bus cannot be streamed losslessly
  in real time over a 12 Mbit/s device link without buffering or dropping.
