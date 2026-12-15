"""Python mirror of lib/m2l_core/m2l_secure.c (M2L v2: sessions, AES-CCM, replay protection).

Uses the `cryptography` package (AES-CCM, AES-CMAC), i.e. an independent implementation: agreement with the C core is
what tests/golden_secure.txt and the differential tests prove.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass
from typing import Optional

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives.ciphers import algorithms
from cryptography.hazmat.primitives.ciphers.aead import AESCCM
from cryptography.hazmat.primitives.cmac import CMAC

import m2l

OVERHEAD = 12
MAX_PLAIN = m2l.MAX_PAYLOAD - OVERHEAD
DIR_UP, DIR_DOWN = 0, 1


class SecError(Exception):
    pass


class AuthError(SecError):
    pass


class ReplayError(SecError):
    pass


def cmac(key: bytes, msg: bytes) -> bytes:
    c = CMAC(algorithms.AES(key))
    c.update(msg)
    return c.finalize()


def derive_session_key(key: bytes, node: int, nn: bytes, gn: bytes) -> bytes:
    return cmac(key, b"SKEY" + struct.pack("<H", node) + nn + gn)


def _nonce(direction: int, node: int, typ: int, ctr: int) -> bytes:
    return struct.pack("<BHBI", direction, node, typ, ctr) + bytes(5)


def _aad(typ: int, node: int, seq: int, flags: int, length: int) -> bytes:
    return struct.pack("<BHHBB", (2 << 4) | (typ & 0x0F), node, seq, flags, length)


@dataclass
class Session:
    key: bytes                 # session key
    tx_ctr: int = 0
    rx_max: int = 0
    rx_any: bool = False

    def seal(self, direction: int, plain: m2l.Frame, ctr: Optional[int] = None) -> m2l.Frame:
        if plain.type not in (m2l.T_DATA, m2l.T_ACK, m2l.T_HEARTBEAT):
            raise SecError("type cannot be sealed")
        if len(plain.payload) > MAX_PLAIN:
            raise SecError("payload too long")
        if ctr is None:
            if self.tx_ctr == 0xFFFFFFFF:
                raise SecError("counter exhausted")
            ctr = self.tx_ctr
            self.tx_ctr += 1
        total = len(plain.payload) + OVERHEAD
        ct = AESCCM(self.key, tag_length=8).encrypt(
            _nonce(direction, plain.node, plain.type, ctr), plain.payload,
            _aad(plain.type, plain.node, plain.seq, plain.flags, total))
        return m2l.Frame(plain.type, plain.node, plain.seq, plain.flags, struct.pack("<I", ctr) + ct, 2)

    def open(self, direction: int, f: m2l.Frame) -> m2l.Frame:
        if f.ver != 2 or f.type not in (m2l.T_DATA, m2l.T_ACK, m2l.T_HEARTBEAT):
            raise SecError("not a sealed frame")
        if len(f.payload) < OVERHEAD:
            raise SecError("too short")
        ctr = struct.unpack_from("<I", f.payload)[0]
        try:
            plain = AESCCM(self.key, tag_length=8).decrypt(
                _nonce(direction, f.node, f.type, ctr), f.payload[4:],
                _aad(f.type, f.node, f.seq, f.flags, len(f.payload)))
        except InvalidTag:
            raise AuthError("authentication failed")
        if self.rx_any and ctr <= self.rx_max:
            raise ReplayError("replayed or stale counter")
        self.rx_max, self.rx_any = ctr, True
        return m2l.Frame(f.type, f.node, f.seq, f.flags, plain, 1)


def _join_tag(key: bytes, label: bytes, node: int, nn: bytes, gn: bytes = b"") -> bytes:
    return cmac(key, label + struct.pack("<H", node) + nn + gn)[:8]


def make_join_req(key: bytes, node: int, seq: int, nn: bytes) -> m2l.Frame:
    return m2l.Frame(m2l.T_JOIN_REQ, node, seq, 0, nn + _join_tag(key, b"JREQ", node, nn), 2)


def check_join_req(key: bytes, f: m2l.Frame) -> bytes:
    if f.ver != 2 or f.type != m2l.T_JOIN_REQ or len(f.payload) != m2l.JOIN_LEN or f.flags:
        raise SecError("malformed JOIN_REQ")
    nn, tag = f.payload[:8], f.payload[8:]
    if tag != _join_tag(key, b"JREQ", f.node, nn):
        raise AuthError("bad JOIN_REQ tag")
    return nn


def make_join_acc(key: bytes, node: int, seq: int, nn: bytes, gn: bytes) -> m2l.Frame:
    return m2l.Frame(m2l.T_JOIN_ACC, node, seq, 0, gn + _join_tag(key, b"JACC", node, nn, gn), 2)


def check_join_acc(key: bytes, f: m2l.Frame, nn: bytes) -> bytes:
    if f.ver != 2 or f.type != m2l.T_JOIN_ACC or len(f.payload) != m2l.JOIN_LEN or f.flags:
        raise SecError("malformed JOIN_ACC")
    gn, tag = f.payload[:8], f.payload[8:]
    if tag != _join_tag(key, b"JACC", f.node, nn, gn):
        raise AuthError("bad JOIN_ACC tag")
    return gn
