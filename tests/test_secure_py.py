"""Python tests for the M2L v2 secure layer (cross-language golden vectors + protocol scenarios)."""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import m2l  # noqa: E402
import m2l_secure as S  # noqa: E402


def golden():
    out = {}
    with open(os.path.join(ROOT, "tests", "golden_secure.txt")) as fh:
        for line in fh:
            if line.strip() and not line.startswith("#"):
                k, v = line.split()
                out[k] = v
    return out


class Golden(unittest.TestCase):
    def setUp(self):
        self.g = golden()
        self.key = bytes.fromhex(self.g["root_key"])
        self.nn, self.gn = bytes.fromhex(self.g["nn"]), bytes.fromhex(self.g["gn"])
        self.node = int(self.g["node"], 16)

    def decode(self, name):
        frames = m2l.FrameDecoder().feed_bytes(bytes.fromhex(self.g[name]))
        self.assertEqual(len(frames), 1)
        return frames[0]

    def test_vectors_reproducible(self):
        sk = S.derive_session_key(self.key, self.node, self.nn, self.gn)
        self.assertEqual(sk.hex(), self.g["session_key"])
        self.assertEqual(S.cmac(self.key, b"hello").hex(), self.g["cmac_hello"])
        self.assertEqual(m2l.encode_frame(S.make_join_req(self.key, self.node, 5, self.nn)).hex(), self.g["join_req"])
        self.assertEqual(m2l.encode_frame(S.make_join_acc(self.key, self.node, 5, self.nn, self.gn)).hex(), self.g["join_acc"])
        plain = self.decode("plain_data")
        self.assertEqual(m2l.encode_frame(S.Session(sk).seal(S.DIR_UP, plain, 0)).hex(), self.g["sealed_data_ctr0"])

    def test_open_golden_and_validate(self):
        sk = S.derive_session_key(self.key, self.node, self.nn, self.gn)
        up, down = S.Session(sk), S.Session(sk)
        plain = up.open(S.DIR_UP, self.decode("sealed_data_ctr0"))
        self.assertEqual(plain.payload, self.decode("plain_data").payload)
        self.assertEqual(m2l.validate_frame(plain), m2l.VAL_OK)
        self.assertEqual(up.open(S.DIR_UP, self.decode("sealed_hb_ctr7")).type, m2l.T_HEARTBEAT)
        ack = down.open(S.DIR_DOWN, self.decode("sealed_ack_down_ctr3"))
        self.assertEqual((ack.type, ack.seq, ack.payload), (m2l.T_ACK, 0x0304, b""))
        with self.assertRaises(S.AuthError):                       # direction bound into the nonce
            S.Session(sk).open(S.DIR_UP, self.decode("sealed_ack_down_ctr3"))


class Scenarios(unittest.TestCase):
    def setUp(self):
        self.key = bytes(range(16))
        self.nn, self.gn = bytes(8), bytes([1] * 8)
        self.sk = S.derive_session_key(self.key, 7, self.nn, self.gn)
        self.tx, self.rx = S.Session(self.sk), S.Session(self.sk)
        self.data = m2l.Frame(m2l.T_DATA, 7, 1, m2l.F_ACK_REQ, m2l.encode_payload([m2l.Record(1, 3, 0, 1, 0, b"\x00\x01")]))

    def test_roundtrip_and_replay(self):
        f = self.tx.seal(S.DIR_UP, self.data)
        self.assertEqual(self.rx.open(S.DIR_UP, f).payload, self.data.payload)
        with self.assertRaises(S.ReplayError):
            self.rx.open(S.DIR_UP, f)

    def test_tamper_every_byte(self):
        wire = bytearray(m2l.encode_frame(self.tx.seal(S.DIR_UP, self.data)))
        for i in range(1, len(wire) - 2):          # bytes covered by the AEAD (CRC is a separate, outer check)
            if i == 7:
                continue                            # length: covered by framing; changing it breaks the frame itself
            t = bytearray(wire)
            t[i] ^= 0x01
            # re-fix the outer CRC so that only the AEAD can reject the frame
            crc = m2l.crc16_ccitt(bytes(t[1:-2]))
            t[-2:] = crc.to_bytes(2, "little")
            frames = m2l.FrameDecoder().feed_bytes(bytes(t))
            for fr in frames:
                with self.assertRaises(S.SecError):
                    S.Session(self.sk).open(S.DIR_UP, fr)

    def test_other_session_cannot_open(self):
        other = S.Session(S.derive_session_key(self.key, 7, bytes([9] * 8), self.gn))
        with self.assertRaises(S.AuthError):
            other.open(S.DIR_UP, self.tx.seal(S.DIR_UP, self.data))

    def test_join_binding(self):
        req = S.make_join_req(self.key, 7, 1, self.nn)
        self.assertEqual(S.check_join_req(self.key, req), self.nn)
        with self.assertRaises(S.AuthError):
            S.check_join_req(bytes(16), req)
        acc = S.make_join_acc(self.key, 7, 1, self.nn, self.gn)
        self.assertEqual(S.check_join_acc(self.key, acc, self.nn), self.gn)
        with self.assertRaises(S.AuthError):                       # an old JOIN_ACC does not verify for a fresh node nonce
            S.check_join_acc(self.key, acc, bytes([5] * 8))


if __name__ == "__main__":
    unittest.main()
