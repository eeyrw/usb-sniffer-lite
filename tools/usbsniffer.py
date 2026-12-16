#!/usr/bin/env python3
"""PC-side receiver/parser for USB Sniffer Lite (RP2040, protocol v3)."""

import argparse
from collections import deque
import json
import signal
import struct
import sys
import time

VID = 0x6666
PID = 0x6610
EP_IN = 0x81
EP_OUT = 0x02

SYNC0 = 0xA5
SYNC1 = 0x5A
PROTOCOL_VERSION = 3
CMD_FRAME_SIZE = 8

DATA_PIDS = {3, 7, 11, 15}       # DATA0, DATA2, DATA1, MDATA
TOKEN_PIDS = {1, 4, 5, 9, 13}    # OUT, PING, SOF, IN, SETUP
HANDSHAKE_PIDS = {2, 6, 10, 12, 14}  # ACK, NYET, NAK, PRE/ERR, STALL
FIXED_PAYLOAD_LEN = {
    1: 2,   # OUT   (11-bit field + CRC5)
    4: 2,   # PING
    5: 2,   # SOF
    9: 2,   # IN
    13: 2,  # SETUP
    8: 3,   # SPLIT
    2: 0,   # ACK
    6: 0,   # NYET
    10: 0,  # NAK
    12: 0,  # PRE/ERR
    14: 0, 0: 0,
}

PID_NAMES = {
    1: "OUT",
    2: "ACK",
    3: "DATA0",
    4: "PING",
    5: "SOF",
    6: "NYET",
    7: "DATA2",
    8: "SPLIT",
    9: "IN",
    10: "NAK",
    11: "DATA1",
    12: "PRE/ERR",
    13: "SETUP",
    14: "STALL",
    15: "MDATA",
}

ERROR_FLAGS = ["stuff", "crc", "pid", "sync", "nbit", "size"]
EVENT_NAMES = {
    1: "waiting_trigger",
    2: "capture_started",
    3: "capture_stopped",
    4: "sync_error",
}
SPEED_NAMES = {0: "low", 1: "full"}
TRIGGER_NAMES = {0: "enabled", 1: "disabled"}
LIMIT_NAMES = ["100", "200", "500", "1000", "2000", "5000", "10000", "unlimited"]
LIMIT_VALUES = [100, 200, 500, 1000, 2000, 5000, 10000, 100000]
END_STATUS_NAMES = {
    0: "ok",
    1: "invalid",
    2: "paused",
    3: "no_dump",
    4: "eof",
}

CMD_GET_INFO = 0x01
CMD_START_CAPTURE = 0x02
CMD_STOP_CAPTURE = 0x03
CMD_DUMP_START = 0x04
CMD_DUMP_CHUNK = 0x05
CMD_DUMP_PAUSE = 0x06
CMD_DUMP_RESUME = 0x07
CMD_DUMP_ABORT = 0x08
CMD_SET_SPEED = {0: 0x81, 1: 0x82}
CMD_SET_TRIGGER = {0: 0x83, 1: 0x84}
CMD_SET_FOLD = {0: 0x86, 1: 0x85}
CMD_SET_LIMIT_BASE = 0x90

DUMP_DEFAULT_CHUNK = 4096
DUMP_MAX_CHUNK = 4096


def _make_crc16_table():
    table = []
    for i in range(256):
        crc = i
        for _ in range(8):
            crc = ((crc >> 1) ^ 0xA001) if (crc & 1) else (crc >> 1)
        table.append(crc & 0xFFFF)
    return table


CRC16_USB_TABLE = _make_crc16_table()


def crc16_usb(data):
    crc = 0xFFFF
    for b in data:
        crc = CRC16_USB_TABLE[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc


class ProtocolError(Exception):
    pass


class UserInterrupt(Exception):
    pass


_interrupt_requested = False


def _sigint_handler(signum, frame):
    global _interrupt_requested
    _interrupt_requested = True


def read_uleb128(buf, pos):
    value = 0
    shift = 0
    i = pos
    while True:
        if i >= len(buf):
            return None
        b = buf[i]
        i += 1
        value |= (b & 0x7f) << shift
        if not (b & 0x80):
            return value, i
        shift += 7
        if shift > 35:
            raise ProtocolError("ULEB128 value too long")


class StreamDecoder:
    """Incremental decoder for outer protocol responses and inner dump records."""

    def __init__(self, expect_begin=True, speed=1):
        self.buf = bytearray()
        self.expect_begin = expect_begin
        self.prev_time = 0
        self.speed = speed
        self.req_id = None

    def start_body(self, speed):
        self.buf.clear()
        self.expect_begin = False
        self.prev_time = 0
        self.speed = speed
        self.req_id = None

    def feed(self, data):
        self.buf.extend(data)
        records = []
        while True:
            rec = self._try_parse()
            if rec is None:
                break
            records.append(rec)
        return records

    def _try_parse(self):
        if self.expect_begin:
            idx = self.buf.find(bytes((SYNC0, SYNC1)))
            if idx < 0:
                if len(self.buf) > 1:
                    del self.buf[:-1]
                return None
            if idx:
                del self.buf[:idx]
            if len(self.buf) < 5:
                return None
            if self.buf[2] != PROTOCOL_VERSION:
                del self.buf[0]
                return self._try_parse()
            req_id = int(self.buf[3])
            speed = int(self.buf[4])
            del self.buf[:5]
            self.prev_time = 0
            self.speed = speed
            self.req_id = req_id
            self.expect_begin = False
            return {
                "type": "begin",
                "version": PROTOCOL_VERSION,
                "req_id": req_id,
                "speed": speed,
            }

        if not self.buf:
            return None

        tag = self.buf[0]

        if tag in (0x00, 0x01):
            res = read_uleb128(self.buf, 1)
            if res is None:
                return None
            delta, pos = res
            timestamp = self.prev_time + delta
            del self.buf[:pos]
            self.prev_time = timestamp
            return {
                "type": "reset" if tag == 0x00 else "ls_sof",
                "timestamp_us": timestamp,
            }

        if tag == 0x02:
            if len(self.buf) < 2:
                return None
            event = self.buf[1]
            del self.buf[:2]
            return {"type": "event", "event": event}

        if tag == 0x03:
            if len(self.buf) < 25:
                return None
            values = struct.unpack_from("<6I", self.buf, 1)
            del self.buf[:25]
            return {
                "type": "summary",
                "records": values[0],
                "errors": values[1],
                "resets": values[2],
                "frames": values[3],
                "folded": values[4],
                "speed": values[5],
            }

        if tag == 0x04:
            if len(self.buf) < 29:
                return None
            values = struct.unpack_from("<7I", self.buf, 1)
            del self.buf[:29]
            return {
                "type": "info",
                "protocol_version": values[0],
                "speed": values[1],
                "trigger": values[2],
                "limit": values[3],
                "limit_packets": values[4],
                "buffer_size": values[5],
                "fold": values[6],
            }

        if tag == 0x05:
            res = read_uleb128(self.buf, 1)
            if res is None:
                return None
            frames, pos = res
            del self.buf[:pos]
            return {"type": "folded", "frames": frames}

        if tag == 0x06:
            if len(self.buf) < 2:
                return None
            status = int(self.buf[1])
            del self.buf[:2]
            req_id = self.req_id
            self.expect_begin = True
            return {
                "type": "end",
                "req_id": req_id,
                "status": status,
                "status_name": END_STATUS_NAMES.get(status, str(status)),
            }

        if tag == 0x07:
            res = read_uleb128(self.buf, 1)
            if res is None:
                return None
            length, pos = res
            if len(self.buf) < pos + length:
                return None
            data = bytes(self.buf[pos:pos + length])
            del self.buf[:pos + length]
            return {"type": "chunk", "data": data}

        if not (tag & 0x80):
            raise ProtocolError(f"invalid record tag 0x{tag:02x}")

        pid = tag & 0x0f
        is_error = bool(tag & 0x40)
        res = read_uleb128(self.buf, 1)
        if res is None:
            return None
        delta, pos = res

        error_mask = 0
        if is_error:
            if len(self.buf) < pos + 1:
                return None
            error_mask = self.buf[pos]
            pos += 1
            res = read_uleb128(self.buf, pos)
            if res is None:
                return None
            plen, pos = res
            if len(self.buf) < pos + plen:
                return None
            payload = bytes(self.buf[pos:pos + plen])
            pos += plen
        else:
            if pid in DATA_PIDS:
                res = read_uleb128(self.buf, pos)
                if res is None:
                    return None
                plen, pos = res
            else:
                plen = FIXED_PAYLOAD_LEN.get(pid)
                if plen is None:
                    raise ProtocolError(f"unsupported PID nibble {pid}")
            if len(self.buf) < pos + plen:
                return None
            payload = bytes(self.buf[pos:pos + plen])
            pos += plen

            if pid in DATA_PIDS:
                # DATA records omit the redundant CRC16; reconstruct it so
                # downstream records contain the complete raw packet.
                wire_crc = (~crc16_usb(payload)) & 0xffff
                payload = payload + bytes((wire_crc & 0xff, wire_crc >> 8))

        raw = payload
        if not is_error:
            sync = 0x80 if self.speed == 1 else 0x81
            pid_byte = pid | (((~pid) & 0x0f) << 4)
            raw = bytes((sync, pid_byte)) + payload

        timestamp = self.prev_time + delta
        self.prev_time = timestamp
        del self.buf[:pos]

        return {
            "type": "packet",
            "timestamp_us": timestamp,
            "pid": pid,
            "pid_name": PID_NAMES.get(pid, f"PID{pid}"),
            "error": is_error,
            "error_mask": error_mask if is_error else 0,
            "error_flags": [
                ERROR_FLAGS[i] for i in range(len(ERROR_FLAGS))
                if is_error and (error_mask & (1 << i))
            ],
            "payload": payload,
            "raw": raw,
        }


def describe_packet(rec):
    pid = rec["pid"]
    name = rec["pid_name"]
    payload = rec["payload"]

    if rec["error"]:
        flags = ", ".join(rec["error_flags"]) or "unknown"
        return f"ERROR [{flags}] {name}: {rec['raw'].hex(' ')}"

    if pid in HANDSHAKE_PIDS:
        return name

    if pid in TOKEN_PIDS:
        if len(payload) < 2:
            return f"{name}: short payload {payload.hex(' ')}"
        v = payload[0] | (payload[1] << 8)
        if pid == 5:  # SOF
            return f"{name} #{v & 0x7ff}"
        addr = v & 0x7f
        ep = (v >> 7) & 0x0f
        return f"{name}: 0x{addr:02x}/{ep}"

    if pid == 8:  # SPLIT
        if len(payload) < 3:
            return f"SPLIT: short payload {payload.hex(' ')}"
        addr = payload[0] & 0x7f
        sc = (payload[0] >> 7) & 1
        port = payload[1] & 0x7f
        s = (payload[1] >> 7) & 1
        e = payload[2] & 1
        et = (payload[2] >> 1) & 3
        return (f"SPLIT: HubAddr=0x{addr:02x}, SC={sc}, Port=0x{port:02x}, "
                f"S={s}, E={e}, ET={et}")

    if pid in DATA_PIDS:
        data = payload[:-2] if len(payload) >= 2 else b""
        if not data:
            return f"{name}: ZLP"
        return f"{name} ({len(data)}): {data.hex(' ')}"

    return f"{name}: {rec['raw'].hex(' ')}"


def format_record(rec, show_begin=False):
    typ = rec["type"]
    if typ == "begin":
        if show_begin:
            return (f"BEGIN protocol={rec['version']} req={rec['req_id']} "
                    f"speed={SPEED_NAMES.get(rec['speed'], rec['speed'])}")
        return None
    if typ == "packet":
        return f"{rec['timestamp_us']:10d} us : {describe_packet(rec)}"
    if typ == "reset":
        return f"{rec['timestamp_us']:10d} us : --- RESET ---"
    if typ == "ls_sof":
        return f"{rec['timestamp_us']:10d} us : LS SOF"
    if typ == "event":
        return f"EVENT: {EVENT_NAMES.get(rec['event'], rec['event'])}"
    if typ == "folded":
        n = rec["frames"]
        return f"   ... : Folded {n} frame" + ("" if n == 1 else "s")
    if typ == "info":
        limit_name = (LIMIT_NAMES[rec["limit"]]
                      if 0 <= rec["limit"] < len(LIMIT_NAMES) else str(rec["limit"]))
        return (
            f"CONFIG: protocol={rec['protocol_version']}, "
            f"speed={SPEED_NAMES.get(rec['speed'], rec['speed'])}, "
            f"trigger={TRIGGER_NAMES.get(rec['trigger'], rec['trigger'])}, "
            f"limit={limit_name} ({rec['limit_packets']} packets), "
            f"fold={'enabled' if rec['fold'] else 'disabled'}, "
            f"buffer={rec['buffer_size']} bytes"
        )
    if typ == "summary":
        return (
            f"Total: {rec['records']} records, {rec['errors']} errors, "
            f"{rec['resets']} resets, {rec['frames']} frames, "
            f"{rec['folded']} empty frames, speed={SPEED_NAMES.get(rec['speed'], rec['speed'])}"
        )
    if typ == "end":
        if rec["status"] == 0:
            return None
        return f"END: req={rec['req_id']} status={rec['status_name']}"
    return json.dumps(record_to_json(rec), sort_keys=True)


def record_to_json(rec):
    out = dict(rec)
    for key in ("raw", "payload", "data"):
        if key in out and isinstance(out[key], (bytes, bytearray)):
            out[key] = bytes(out[key]).hex()
    return out


def emit_record(rec, args, out_json):
    line = format_record(rec)
    if not args.no_print and line is not None:
        sys.stdout.write(line + "\n")
    if out_json is not None:
        out_json.write(json.dumps(record_to_json(rec), sort_keys=True) + "\n")


def parse_file(path, args):
    out_json = open(args.json, "w", encoding="utf-8") if args.json else None
    try:
        with open(path, "rb") as f:
            decoder = StreamDecoder()
            inner = None
            inner_speed = None
            while True:
                chunk = f.read(4096)
                if not chunk:
                    break
                for rec in decoder.feed(chunk):
                    if rec["type"] == "begin":
                        continue
                    if rec["type"] == "chunk":
                        if inner is None or inner_speed != decoder.speed:
                            inner = StreamDecoder(expect_begin=False)
                            inner_speed = decoder.speed
                            inner.start_body(inner_speed)
                        for irec in inner.feed(rec["data"]):
                            emit_record(irec, args, out_json)
                    else:
                        emit_record(rec, args, out_json)
            trailing = len(decoder.buf) + (len(inner.buf) if inner else 0)
            if trailing:
                print(f"warning: {trailing} trailing undecoded bytes",
                      file=sys.stderr)
    finally:
        if out_json:
            out_json.close()


def open_usb_device():
    try:
        import usb.core
        import usb.util
    except ImportError:
        raise SystemExit("pyusb is required for USB access: pip install pyusb")

    dev = usb.core.find(idVendor=VID, idProduct=PID)
    if dev is None:
        raise SystemExit(f"device {VID:04x}:{PID:04x} not found")

    try:
        if dev.is_kernel_driver_active(0):
            dev.detach_kernel_driver(0)
    except (NotImplementedError, usb.core.USBError):
        pass

    try:
        dev.set_configuration(1)
    except usb.core.USBError:
        pass

    try:
        usb.util.claim_interface(dev, 0)
    except usb.core.USBError as e:
        raise SystemExit(f"failed to claim interface: {e}")

    return dev


def close_usb_device(dev):
    try:
        import usb.util
        usb.util.release_interface(dev, 0)
    except Exception:
        pass


def is_timeout(exc):
    if getattr(exc, "errno", None) == 110:
        return True
    return "timeout" in str(exc).lower()


def make_command(req_id, opcode, arg=0):
    if not (0 <= req_id <= 0xff):
        raise ValueError("req_id out of range")
    if not (0 <= arg <= 0xffffff):
        raise ValueError("arg out of range")
    return bytes((
        SYNC0, SYNC1, PROTOCOL_VERSION, req_id, opcode,
        arg & 0xff, (arg >> 8) & 0xff, (arg >> 16) & 0xff,
    ))


class Device:
    def __init__(self):
        self.dev = open_usb_device()
        self.decoder = StreamDecoder()
        self.pending_records = deque()
        self.next_req_id = 1
        self.raw_file = None

    def close(self):
        close_usb_device(self.dev)

    def alloc_req_id(self):
        rid = self.next_req_id
        self.next_req_id = (self.next_req_id + 1) & 0xff
        if self.next_req_id == 0:
            self.next_req_id = 1
        return rid

    def send(self, req_id, opcode, arg=0):
        self.dev.write(EP_OUT, make_command(req_id, opcode, arg), timeout=1000)

    def _read_once(self, timeout=200):
        try:
            data = bytes(self.dev.read(EP_IN, 4096, timeout=timeout))
        except Exception as e:
            if is_timeout(e):
                return
            if getattr(e, "errno", None) == 4:  # EINTR, retry
                return
            raise
        if not data:
            return
        if self.raw_file is not None:
            self.raw_file.write(data)
        self.pending_records.extend(self.decoder.feed(data))

    def next_outer_record(self):
        while not self.pending_records:
            if _interrupt_requested:
                raise UserInterrupt()
            self._read_once(200)
        return self.pending_records.popleft()


def read_info(dev, args, out_json=None, emit=True):
    rid = dev.alloc_req_id()
    dev.send(rid, CMD_GET_INFO)
    info = None
    while True:
        rec = dev.next_outer_record()
        if rec["type"] == "begin":
            if rec["req_id"] != rid:
                raise ProtocolError("unexpected response id")
        elif rec["type"] == "end":
            if rec["req_id"] != rid:
                raise ProtocolError("unexpected response end id")
            if rec["status"] != 0:
                raise ProtocolError(
                    f"GET_INFO failed: {rec['status_name']}")
            break
        elif rec["type"] == "info":
            info = rec
            if emit:
                emit_record(rec, args, out_json)
    return info


def set_settings(dev, args, out_json=None):
    info = read_info(dev, args, out_json, emit=False)
    if info is None:
        return

    targets = []
    if args.speed is not None:
        desired = {"low": 0, "full": 1}[args.speed]
        targets.append((CMD_SET_SPEED[desired], "speed", desired))
    if args.trigger is not None:
        desired = {"enabled": 0, "disabled": 1}[args.trigger]
        targets.append((CMD_SET_TRIGGER[desired], "trigger", desired))
    if args.fold is not None:
        desired = {"disabled": 0, "enabled": 1}[args.fold]
        targets.append((CMD_SET_FOLD[desired], "fold", desired))
    if args.limit is not None:
        desired = LIMIT_NAMES.index(str(args.limit))
        targets.append((CMD_SET_LIMIT_BASE + desired, "limit", desired))

    for opcode, field, wanted in targets:
        if info[field] == wanted:
            continue
        rid = dev.alloc_req_id()
        dev.send(rid, opcode)
        new_info = None
        while True:
            rec = dev.next_outer_record()
            if rec["type"] == "begin":
                if rec["req_id"] != rid:
                    raise ProtocolError("unexpected response id")
            elif rec["type"] == "end":
                if rec["req_id"] != rid:
                    raise ProtocolError("unexpected response end id")
                if rec["status"] != 0:
                    raise ProtocolError(
                        f"SET failed: {rec['status_name']}")
                break
            elif rec["type"] == "info":
                new_info = rec
        if new_info is None or new_info[field] != wanted:
            raise SystemExit(f"failed to set {field} to {wanted}")
        info = new_info

    emit_record(info, args, out_json)


def run_capture(dev, args, raw_file, out_json):
    global _interrupt_requested
    rid = dev.alloc_req_id()
    dev.raw_file = raw_file
    dev.send(rid, CMD_START_CAPTURE)

    stopping = False
    stop_rid = None
    start_done = False
    stop_done = False

    while True:
        try:
            rec = dev.next_outer_record()
        except UserInterrupt:
            _interrupt_requested = False
            if not stopping:
                stopping = True
                stop_rid = dev.alloc_req_id()
                dev.send(stop_rid, CMD_STOP_CAPTURE)
                print("\nStopping capture...", file=sys.stderr)
                continue

        typ = rec["type"]
        if typ == "begin":
            if rec["req_id"] == rid:
                pass
            elif stop_rid is not None and rec["req_id"] == stop_rid:
                pass
            else:
                raise ProtocolError(f"unexpected response id {rec['req_id']}")
        elif typ == "end":
            if rec["req_id"] == rid:
                start_done = True
                if rec["status"] != 0:
                    raise ProtocolError(
                        f"START_CAPTURE failed: {rec['status_name']}")
            elif stop_rid is not None and rec["req_id"] == stop_rid:
                stop_done = True
            else:
                raise ProtocolError("unexpected response end id")
            if start_done and (not stopping or stop_done):
                break
        elif not stopping:
            emit_record(rec, args, out_json)


def run_dump(dev, args, raw_file, out_json):
    global _interrupt_requested
    chunk_size = args.chunk_size
    if chunk_size is None:
        chunk_size = DUMP_DEFAULT_CHUNK
    if chunk_size < 1 or chunk_size > DUMP_MAX_CHUNK:
        raise SystemExit(f"chunk-size must be 1..{DUMP_MAX_CHUNK}")
    window = max(1, min(args.window, 16))

    dev.raw_file = raw_file
    rid = dev.alloc_req_id()
    dev.send(rid, CMD_DUMP_START)

    speed = 1
    while True:
        rec = dev.next_outer_record()
        if rec["type"] == "begin":
            if rec["req_id"] != rid:
                raise ProtocolError("unexpected DUMP_START response id")
            speed = rec["speed"]
        elif rec["type"] == "end":
            if rec["req_id"] != rid:
                raise ProtocolError("unexpected DUMP_START end id")
            if rec["status"] != 0:
                raise ProtocolError(
                    f"DUMP_START failed: {rec['status_name']}")
            break
        elif rec["type"] == "chunk":
            raise ProtocolError("unexpected chunk in DUMP_START response")

    inner = StreamDecoder(expect_begin=False)
    inner.start_body(speed)

    # Pending responses in command order: (kind, req_id, [pause_done])
    pending = deque()
    done = False
    stopping = False
    pause_hold = False
    pause_after = args.pause_after
    pause_done = False
    pause_rid = None
    resume_rid = None
    abort_rid = None
    chunks_completed = 0

    def send_chunk():
        if done or stopping or pause_hold or pause_after_pending[0]:
            return
        cid = dev.alloc_req_id()
        dev.send(cid, CMD_DUMP_CHUNK, chunk_size)
        pending.append(("chunk", cid))

    # Small mutable flag so send_chunk can stop when a pause is due.
    pause_after_pending = [pause_after is not None and pause_after <= 0]

    def refill():
        while len(pending) < window and not done and not stopping \
                and not pause_hold and not pause_after_pending[0]:
            send_chunk()

    refill()

    while pending or (not done and not stopping):
        try:
            rec = dev.next_outer_record()
        except UserInterrupt:
            _interrupt_requested = False
            if not stopping:
                stopping = True
                abort_rid = dev.alloc_req_id()
                dev.send(abort_rid, CMD_DUMP_ABORT)
                pending.append(("abort", abort_rid))
                print("\nAborting dump...", file=sys.stderr)
                continue

        typ = rec["type"]
        if typ == "begin":
            if not pending:
                raise ProtocolError("response without pending command")
            if rec["req_id"] != pending[0][1]:
                raise ProtocolError(
                    f"out-of-order response {rec['req_id']} != {pending[0][1]}")
        elif typ == "chunk":
            if not pending or pending[0][0] != "chunk":
                raise ProtocolError("unexpected chunk record")
            if not stopping:
                for irec in inner.feed(rec["data"]):
                    emit_record(irec, args, out_json)
                    if irec["type"] == "summary":
                        done = True
        elif typ == "end":
            if not pending or rec["req_id"] != pending[0][1]:
                raise ProtocolError("unexpected response end")
            kind, crid = pending.popleft()
            status = rec["status"]
            if kind == "chunk":
                if status not in (0, 4):
                    raise ProtocolError(
                        f"DUMP_CHUNK failed: {rec['status_name']}")
                if not stopping:
                    chunks_completed += 1
                    if status == 0 and not done:
                        if pause_after is not None and not pause_done \
                                and chunks_completed >= pause_after:
                            pause_after_pending[0] = True
                            pause_hold = True
                            pause_rid = dev.alloc_req_id()
                            dev.send(pause_rid, CMD_DUMP_PAUSE)
                            pending.append(("pause", pause_rid))
                        else:
                            refill()
            elif kind == "pause":
                if status != 0:
                    raise ProtocolError(f"DUMP_PAUSE failed: {rec['status_name']}")
                if not stopping:
                    time.sleep(max(0, args.pause_ms) / 1000.0)
                    resume_rid = dev.alloc_req_id()
                    dev.send(resume_rid, CMD_DUMP_RESUME)
                    pending.append(("resume", resume_rid))
            elif kind == "resume":
                if status != 0:
                    raise ProtocolError(f"DUMP_RESUME failed: {rec['status_name']}")
                pause_hold = False
                pause_done = True
                pause_after_pending[0] = False
                if not done and not stopping:
                    refill()
            elif kind == "abort":
                if status not in (0, 3):
                    raise ProtocolError(f"DUMP_ABORT failed: {rec['status_name']}")
                # Leave stopping set: the abort response is the final one.
        if stopping and not pending:
            break
        if pause_after_pending[0] and not pause_hold:
            pause_after_pending[0] = False
            refill()


def run_device_command(args):
    global _interrupt_requested
    old_handler = None
    if hasattr(signal, "SIGINT"):
        old_handler = signal.getsignal(signal.SIGINT)
        signal.signal(signal.SIGINT, _sigint_handler)
    _interrupt_requested = False
    dev = Device()
    raw_file = open(args.raw, "wb") if getattr(args, "raw", None) else None
    out_json = open(args.json, "w", encoding="utf-8") if args.json else None
    try:
        if args.cmd == "capture":
            run_capture(dev, args, raw_file, out_json)
        elif args.cmd == "dump":
            run_dump(dev, args, raw_file, out_json)
        elif args.cmd == "info":
            read_info(dev, args, out_json)
        elif args.cmd == "set":
            set_settings(dev, args, out_json)
    finally:
        if raw_file:
            raw_file.close()
        if out_json:
            out_json.close()
        dev.close()
        if old_handler is not None:
            signal.signal(signal.SIGINT, old_handler)


def build_parser():
    p = argparse.ArgumentParser(
        description="USB Sniffer Lite (RP2040) PC-side binary stream receiver")
    sub = p.add_subparsers(dest="cmd", required=True)

    def add_common_opts(sp):
        sp.add_argument("--json", metavar="FILE",
                        help="save decoded records as JSON lines to FILE")
        sp.add_argument("--no-print", action="store_true",
                        help="do not print decoded records to stdout")

    def add_stream_opts(sp):
        add_common_opts(sp)
        sp.add_argument("--raw", metavar="FILE",
                        help="save raw binary protocol stream to FILE")

    sp = sub.add_parser("info", help="query device configuration")
    add_common_opts(sp)

    sp = sub.add_parser("set", help="change capture settings")
    sp.add_argument("--speed", choices=("low", "full"))
    sp.add_argument("--trigger", choices=("enabled", "disabled"))
    sp.add_argument("--fold", choices=("enabled", "disabled"))
    sp.add_argument("--limit", choices=LIMIT_NAMES)
    add_common_opts(sp)

    sp = sub.add_parser("capture", help="start capture and receive stream")
    add_stream_opts(sp)

    sp = sub.add_parser("dump", help="dump buffered capture in chunks")
    add_stream_opts(sp)
    sp.add_argument("--chunk-size", type=int, default=DUMP_DEFAULT_CHUNK,
                    metavar="N", help="maximum record bytes per chunk")
    sp.add_argument("--window", type=int, default=4, metavar="N",
                    help="number of pipelined chunk requests in flight")
    sp.add_argument("--pause-after", type=int, default=None, metavar="N",
                    help="send DUMP_PAUSE after N chunks (testing)")
    sp.add_argument("--pause-ms", type=int, default=100, metavar="MS",
                    help="pause duration for --pause-after")

    sp = sub.add_parser("parse", help="decode a saved raw protocol stream file")
    sp.add_argument("file")
    sp.add_argument("--json", metavar="FILE",
                    help="save decoded records as JSON lines to FILE")
    sp.add_argument("--no-print", action="store_true")

    return p


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        if args.cmd == "parse":
            parse_file(args.file, args)
        else:
            run_device_command(args)
    except ProtocolError as e:
        print(f"protocol error: {e}", file=sys.stderr)
        return 1
    except BrokenPipeError:
        return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
