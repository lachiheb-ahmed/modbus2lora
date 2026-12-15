"""Reference Python implementation of the M2L v1 protocol (mirror of lib/m2l_core).

Used by the simulator and by the cross-language golden-vector tests.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass
from typing import Iterable, List, Optional

SOF = 0xA5
VERSION = 1          # default (legacy plaintext) version used when encoding
VERSION_MIN, VERSION_MAX = 1, 2   # accepted by the decoder; 2 = secure session protocol (m2l_secure.py)
HDR_LEN = 8
CRC_LEN = 2
MAX_PAYLOAD = 200
MAX_FRAME = HDR_LEN + MAX_PAYLOAD + CRC_LEN

T_DATA, T_ACK, T_HEARTBEAT, T_JOIN_REQ, T_JOIN_ACC = 0, 1, 2, 3, 4
JOIN_LEN = 16
F_ACK_REQ, F_RETRY = 0x01, 0x02

ST_OK, ST_TIMEOUT, ST_CRC, ST_INVALID = 0x00, 0xF0, 0xF1, 0xF2

REG_WIDTH = {"u16": 1, "s16": 1, "u32": 2, "s32": 2, "f32": 2}

def status_str(s: int) -> str:
    return STATUS_STR.get(s, "modbus_exception" if 1 <= s <= 0xEF else "unknown")


STATUS_STR = {
    0x00: "ok", 0x01: "illegal_function", 0x02: "illegal_data_address",
    0x03: "illegal_data_value", 0x04: "slave_device_failure", 0x05: "acknowledge",
    0x06: "slave_busy", 0x08: "memory_parity_error", 0x0A: "gateway_path_unavailable",
    0x0B: "gateway_target_failed", 0xF0: "timeout", 0xF1: "crc_error", 0xF2: "invalid_response",
}


def crc16_modbus(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


@dataclass
class Frame:
    type: int
    node: int
    seq: int
    flags: int = 0
    payload: bytes = b""
    ver: int = VERSION


def encode_frame(f: Frame) -> bytes:
    if len(f.payload) > MAX_PAYLOAD:
        raise ValueError("payload too long")
    ver = f.ver or VERSION
    if not VERSION_MIN <= ver <= VERSION_MAX or not 0 <= f.type <= 0x0F:
        raise ValueError("unsupported version or type")
    body = struct.pack("<BHHBB", (ver << 4) | (f.type & 0x0F), f.node, f.seq, f.flags, len(f.payload))
    body += f.payload
    return bytes([SOF]) + body + struct.pack("<H", crc16_ccitt(body))


class FrameDecoder:
    """Byte-stream decoder with resynchronisation, same algorithm as m2l_rx_feed()."""

    def __init__(self) -> None:
        self.buf = bytearray()
        self.frames = 0
        self.crc_errors = 0
        self.bad_headers = 0

    def feed(self, byte: int) -> Optional[Frame]:
        self.buf.append(byte)
        while self.buf:
            if self.buf[0] != SOF:
                del self.buf[0]
                continue
            if len(self.buf) < HDR_LEN:
                return None
            ln = self.buf[7]
            if not VERSION_MIN <= (self.buf[1] >> 4) <= VERSION_MAX or ln > MAX_PAYLOAD:
                self.bad_headers += 1
                del self.buf[0]
                continue
            total = HDR_LEN + ln + CRC_LEN
            if len(self.buf) < total:
                return None
            calc = crc16_ccitt(bytes(self.buf[1:HDR_LEN + ln]))
            got = struct.unpack_from("<H", self.buf, HDR_LEN + ln)[0]
            if calc != got:
                self.crc_errors += 1
                del self.buf[0]
                continue
            _, typ, node, seq, flags, _ = struct.unpack_from("<BBHHBB", self.buf, 0)
            frame = Frame(typ & 0x0F, node, seq, flags, bytes(self.buf[HDR_LEN:HDR_LEN + ln]), typ >> 4)
            del self.buf[:total]
            self.frames += 1
            return frame
        return None

    def feed_bytes(self, data: Iterable[int]) -> List[Frame]:
        return [f for f in (self.feed(b) for b in data) if f is not None]


@dataclass
class Record:
    slave: int
    func: int
    start: int
    qty: int
    status: int = ST_OK
    data: bytes = b""


def record_size(qty: int, status: int) -> int:
    return 6 + (2 * qty if status == ST_OK else 0)


def encode_payload(records: List[Record]) -> bytes:
    out = bytearray([len(records)])
    for r in records:
        out += struct.pack("<BBHBB", r.slave, r.func, r.start, r.qty, r.status)
        if r.status == ST_OK:
            if len(r.data) != 2 * r.qty:
                raise ValueError("data length must be 2*qty")
            out += r.data
    if len(out) > MAX_PAYLOAD:
        raise ValueError("payload too long")
    return bytes(out)


def decode_payload(payload: bytes) -> List[Record]:
    if not payload:
        raise ValueError("empty payload")
    count, pos, recs = payload[0], 1, []
    for _ in range(count):
        if pos + 6 > len(payload):
            raise ValueError("truncated record header")
        slave, func, start, qty, status = struct.unpack_from("<BBHBB", payload, pos)
        pos += 6
        data = b""
        if status == ST_OK:
            if pos + 2 * qty > len(payload):
                raise ValueError("truncated record data")
            data = payload[pos:pos + 2 * qty]
            pos += 2 * qty
        recs.append(Record(slave, func, start, qty, status, data))
    if pos != len(payload):
        raise ValueError("trailing bytes")
    return recs


def encode_heartbeat(uptime_s: int, tx_frames: int, mb_errors: int, fw_major: int, fw_minor: int) -> bytes:
    return struct.pack("<IHHBB", uptime_s, tx_frames & 0xFFFF, mb_errors & 0xFFFF, fw_major, fw_minor)


def encode_heartbeat2(uptime_s, tx_frames, mb_errors, fw_major, fw_minor, regmap_hash, missed_polls, tx_drops,
                      reset_reason, radio_faults, queue_hw, wd_stalls) -> bytes:
    return struct.pack("<IHHBBIHHBBBB", uptime_s, tx_frames & 0xFFFF, mb_errors & 0xFFFF, fw_major, fw_minor,
                       regmap_hash, missed_polls & 0xFFFF, tx_drops & 0xFFFF, reset_reason, radio_faults, queue_hw, wd_stalls)


def decode_heartbeat2(p: bytes) -> dict:
    if len(p) != HB2_LEN:
        raise ValueError("bad heartbeat2 length")
    keys = ("uptime_s", "tx_frames", "mb_errors", "fw_major", "fw_minor", "regmap_hash", "missed_polls", "tx_drops",
            "reset_reason", "radio_faults", "queue_hw", "wd_stalls")
    return dict(zip(keys, struct.unpack("<IHHBBIHHBBBB", p), strict=True))


def decode_heartbeat(p: bytes) -> dict:
    if len(p) != 10:
        raise ValueError("bad heartbeat length")
    up, tx, err, maj, mnr = struct.unpack("<IHHBB", p)
    return {"uptime_s": up, "tx_frames": tx, "mb_errors": err, "fw_major": maj, "fw_minor": mnr}


def decode_register(reg: dict, data: bytes) -> float:
    """reg: {offset, type, word_order, scale, bias}; data: raw big-endian register bytes."""
    w = REG_WIDTH[reg["type"]]
    off = reg["offset"]
    if (off + w) * 2 > len(data):
        raise ValueError("register outside data")
    words = struct.unpack_from(f">{w}H", data, off * 2)
    if w == 1:
        raw = struct.unpack(">h", struct.pack(">H", words[0]))[0] if reg["type"] == "s16" else words[0]
    else:
        hi, lo = (words[1], words[0]) if reg.get("word_order") == "little" else (words[0], words[1])
        u = (hi << 16) | lo
        if reg["type"] == "f32":
            raw = struct.unpack(">f", struct.pack(">I", u))[0]
        elif reg["type"] == "s32":
            raw = struct.unpack(">i", struct.pack(">I", u))[0]
        else:
            raw = u
    return raw * reg.get("scale", 1.0) + reg.get("bias", 0.0)


def encode_register(reg: dict, value: float) -> List[int]:
    """Inverse of decode_register; returns the register words (simulator helper)."""
    raw = (value - reg.get("bias", 0.0)) / reg.get("scale", 1.0)
    t = reg["type"]
    if t in ("u16", "s16"):
        r = int(round(raw))
        r = max(-32768, min(32767, r)) if t == "s16" else max(0, min(65535, r))
        return [r & 0xFFFF]
    if t == "f32":
        u = struct.unpack(">I", struct.pack(">f", raw))[0]
    elif t == "s32":
        u = int(round(max(-(2**31), min(2**31 - 1, raw)))) & 0xFFFFFFFF
    else:
        u = int(round(max(0, min(2**32 - 1, raw))))
    hi, lo = (u >> 16) & 0xFFFF, u & 0xFFFF
    return [lo, hi] if reg.get("word_order") == "little" else [hi, lo]


def airtime_ms(frame_len: int, air_rate_bps: int, overhead_bytes: int = 12) -> int:
    bits = (frame_len + overhead_bytes) * 8
    return -(-bits * 1000 // air_rate_bps)


FLAGS_MASK = F_ACK_REQ | F_RETRY
VAL_OK, VAL_BAD_NODE, VAL_BAD_TYPE, VAL_BAD_FLAGS, VAL_BAD_LEN, VAL_BAD_PAYLOAD = 0, -1, -2, -3, -4, -5
HB_LEN = 10
HB2_LEN = 22
VAL_BAD_VERSION = -6


def valid_status(s: int) -> bool:
    """0 = OK, 0x01..0xEF = Modbus exception code verbatim, 0xF0..0xF2 = local errors."""
    return s <= 0xEF or s in (ST_TIMEOUT, ST_CRC, ST_INVALID)


def validate_frame(f: Frame) -> int:
    """Type-specific validation, identical rules to m2l_frame_validate() in the C core."""
    ver = f.ver or VERSION
    if not VERSION_MIN <= ver <= VERSION_MAX:
        return VAL_BAD_VERSION
    if len(f.payload) > MAX_PAYLOAD:
        return VAL_BAD_LEN
    if f.node in (0, 0xFFFF):
        return VAL_BAD_NODE
    if f.flags & ~FLAGS_MASK & 0xFF:
        return VAL_BAD_FLAGS
    if f.type in (T_JOIN_REQ, T_JOIN_ACC):
        if ver != 2:
            return VAL_BAD_TYPE
        if len(f.payload) != JOIN_LEN:
            return VAL_BAD_LEN
        return VAL_BAD_FLAGS if f.flags else VAL_OK
    if f.type == T_ACK:
        if f.payload:
            return VAL_BAD_LEN
        return VAL_BAD_FLAGS if f.flags else VAL_OK
    if f.type == T_HEARTBEAT:
        if len(f.payload) not in (HB_LEN, HB2_LEN):
            return VAL_BAD_LEN
        return VAL_BAD_FLAGS if f.flags else VAL_OK
    if f.type == T_DATA:
        if not f.payload or f.payload[0] == 0:
            return VAL_BAD_PAYLOAD
        try:
            recs = decode_payload(f.payload)
        except ValueError:
            return VAL_BAD_PAYLOAD
        for r in recs:
            if r.func not in (0x03, 0x04) or not 1 <= r.qty <= 125 or not valid_status(r.status):
                return VAL_BAD_PAYLOAD
        return VAL_OK
    return VAL_BAD_TYPE
