# Vendor USB Interface and Binary Stream Protocol (v3)

The sniffer enumerates as a vendor-specific USB Full-Speed device (not a CDC/VCP).
It uses two 64-byte bulk endpoints:

| Endpoint | Direction | Purpose |
|---|---|---|
| `0x81` (`EP1 IN`) | device -> host | Binary packet stream |
| `0x02` (`EP2 OUT`) | host -> device | 8-byte command frames |

Device IDs: VID `0x6666`, PID `0x6610`.

On Linux the device can be accessed directly through `libusb`/`pyusb`. On Windows
a WinUSB/libusb driver (for example installed with Zadig) is needed.

## Command Frames

Commands are fixed 8-byte binary frames written to the bulk OUT endpoint. There is
no text output and no legacy command compatibility (protocol version 3).

```
offset  size  field
0       1     0xA5 sync0
1       1     0x5A sync1
2       1     protocol version (3)
3       1     request id (req_id)
4       1     opcode
5       3     argument, 24-bit little-endian (0 when unused)
```

`req_id` is chosen by the host and echoed in the response header, allowing
multiple commands to be pipelined. Responses are emitted in command order.

| Opcode | Command | Argument | Action |
|---|---|---|---|
| `0x01` | `GET_INFO` | 0 | Return device/protocol info |
| `0x02` | `START_CAPTURE` | 0 | Start capture (waits for trigger if enabled, captures, then streams the buffer and summary) |
| `0x03` | `STOP_CAPTURE` | 0 | Stop capture while waiting for trigger or while capturing |
| `0x04` | `DUMP_START` | 0 | Begin a chunked dump session over the current capture buffer |
| `0x05` | `DUMP_CHUNK` | max bytes | Emit the next chunk of the active dump session |
| `0x06` | `DUMP_PAUSE` | 0 | Pause the active dump session |
| `0x07` | `DUMP_RESUME` | 0 | Resume a paused dump session |
| `0x08` | `DUMP_ABORT` | 0 | Cancel the active dump session |
| `0x81` | `SET_SPEED_LOW` | 0 | Set Low Speed capture |
| `0x82` | `SET_SPEED_FULL` | 0 | Set Full Speed capture |
| `0x83` | `SET_TRIGGER_ON` | 0 | Enable trigger input |
| `0x84` | `SET_TRIGGER_OFF` | 0 | Disable trigger input |
| `0x85` | `SET_FOLD_ON` | 0 | Fold/suppress empty frames in the stream |
| `0x86` | `SET_FOLD_OFF` | 0 | Send all frames (default) |
| `0x90..0x97` | `SET_LIMIT` | 0 | Set capture limit enum (`0` = 100, ..., `6` = 10000, `7` = Unlimited) |

Every command produces one response terminated by an `End` record. Requests may be
pipelined; responses arrive in the same order as the requests and carry the
matching `req_id`. `STOP_CAPTURE` is recognized while waiting for trigger and while
capturing. `DUMP_PAUSE`/`DUMP_RESUME`/`DUMP_ABORT` take effect in command order
between chunks.

For `DUMP_CHUNK`, `max_bytes = 0` selects the default of 4096 bytes and values are
clamped to the firmware maximum of 4096 bytes. The firmware emits whole records
until the requested budget is reached, so the last record in a chunk may take the
chunk slightly over the byte budget.

## Response Framing

Every response starts with a five-byte header:

```
A5 5A 03 <req_id> <speed>
```

* `A5 5A` — response sync marker
* `03` — protocol version
* `<req_id>` — request id copied from the command frame
* `<speed>` — `0` = Low Speed, `1` = Full Speed (for dump responses this is the
  speed of the captured buffer)

The response body is a sequence of compact records and always ends with an `End`
record. There is no per-record magic or checksum: USB bulk transfers already have
link-level CRC and retry.

All multi-byte integers are little-endian. `ULEB128` is the standard unsigned
little-endian base-128 variable-length integer (1 byte for values `0..127`,
2 bytes for values `<= 16383`, etc.).

Timestamps are in microseconds. The first timestamped record in a response is
relative to the capture's time origin; subsequent records carry
`delta = time - previous_time` as ULEB128. Dump chunk responses continue the same
timestamp sequence across chunks (the `Chunk` payload is a fragment of one
continuous record stream).

### Record Tags

| Tag | Record | Fields after tag |
|---|---|---|
| `0x00` | Bus reset | `time_delta` (ULEB128) |
| `0x01` | Low-Speed SOF / keep-alive | `time_delta` (ULEB128) |
| `0x02` | Event | `event_code` (1 byte) |
| `0x03` | Summary | 24-byte summary struct |
| `0x04` | Info | 28-byte info struct |
| `0x05` | Folded frames | `frame_count` (ULEB128) |
| `0x06` | End / completion status | `status` (1 byte) |
| `0x07` | Dump chunk payload | `length` (ULEB128), then `length` bytes |
| `0x80..0x8F` | Packet, no errors | `time_delta`, optional `length`, payload |
| `0xC0..0xCF` | Packet with errors | `time_delta`, `error_mask`, `length`, raw payload |

For packet tags, bits `0..3` are the 4-bit USB PID nibble, bit 6 is the error
flag, bit 7 is always 1, and bit 5 is reserved/zero.

`End` status codes:

| Status | Meaning |
|---|---|
| `0` | OK |
| `1` | Invalid command/opcode |
| `2` | Dump is paused (`DUMP_CHUNK` while paused) |
| `3` | No active dump (`DUMP_CHUNK` after abort or before `DUMP_START`) |
| `4` | Dump already complete (`DUMP_CHUNK` after the final chunk) |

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

### Chunked Dump Sessions

`DUMP_START` resets the dump position to the start of the capture buffer and
returns a header + `End(OK)`. Each `DUMP_CHUNK` response has this shape:

```
header(req_id, buffer_speed)
Chunk record   // tag 0x07, ULEB length, inner record bytes
End(OK)
```

The inner bytes are the same record format described in this document, without a
response header. The host feeds the concatenated `Chunk` payloads from successive
chunks into one stream decoder so timestamps and folded-frame state remain
continuous. The final chunk contains the `Summary` record. If chunk requests were
pipelined beyond the final chunk, the remaining requests receive header +
`End(EOF, status=4)`.

`DUMP_PAUSE` makes subsequent `DUMP_CHUNK` requests return header + `End(Paused,
status=2)` until `DUMP_RESUME`. `DUMP_ABORT` clears the session; subsequent chunks
return `End(NoDump, status=3)`. All three return `End(OK)` when applied to an
active session and `End(NoDump)` when there is no active dump session.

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
u32 protocol_version   // 3
u32 speed              // 0 = Low, 1 = Full
u32 trigger            // 0 = Enabled, 1 = Disabled
u32 limit              // capture-limit enum index
u32 limit_packets      // actual packet limit (100000 for Unlimited)
u32 buffer_size        // capture buffer size in bytes (237568 = 232 KiB)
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
bytes. The firmware therefore batches bytes through the inter-core SIO FIFO
(three bytes per 32-bit FIFO word) and keeps both bulk IN endpoint buffers in
flight (double buffering) while streaming. The protocol also aims for near-1:1
size relative to decoded packets:

* No CDC/VCP tty stack, no interrupt endpoint, no line-coding/serial-state
  traffic.
* A normal token record is 4 bytes (same as the raw token including SYNC), a
  handshake is 2 bytes, and a 64-byte DATA packet is 67 bytes (3-byte overhead
  plus the 64-byte payload without redundant CRC16).
* Timestamps are delta-coded with ULEB128, so handshake/token timestamps cost one
  byte in the common case.
* The RP2040 captures into a 232 KiB RAM buffer first, then streams the buffered
  capture in chunks as fast as the host pulls it. Use trigger/limit for long
  captures and optionally enable empty-frame folding (`SET_FOLD_ON`) to cut
  idle/polling traffic; a continuously saturated 12 Mbit/s bus cannot be streamed
  losslessly in real time over a 12 Mbit/s device link without buffering or
  dropping.

Measured throughput on real RP2040 hardware with the protocol v3 firmware and the
Python receiver, dumping 2000 synthetic 64-byte DATA0 records (134,025 encoded
stream bytes): 0.80 MB/s protocol payload (0.804 MB/s raw USB bytes) at
`chunk=2048, window=4` (167.5 ms median), versus 0.57 MB/s at `window=1`. After
subtracting ~26 ms of host Python decoding per run, the firmware + USB path
sustains about 0.93 MB/s of USB payload, roughly 76% of the 1.216 MB/s
Full-Speed bulk theoretical limit. The dump/stream path is the output bottleneck
after capture; the PIO capture input path was not measured with a target USB
device attached.
