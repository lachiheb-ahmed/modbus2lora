"""Python-side tests: golden vectors shared with the C tests, codec round-trips, config generator."""
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import gen_config  # noqa: E402
import m2l  # noqa: E402


def golden():
    out = {}
    with open(os.path.join(ROOT, "tests", "golden.txt")) as fh:
        for line in fh:
            if line.strip() and not line.startswith("#"):
                k, v = line.split()
                out[k] = v
    return out


class GoldenVectors(unittest.TestCase):
    def setUp(self):
        self.g = golden()

    def test_crc(self):
        self.assertEqual(m2l.crc16_modbus(b"123456789"), int(self.g["crc_modbus_123456789"], 16))
        self.assertEqual(m2l.crc16_ccitt(b"123456789"), int(self.g["crc_ccitt_123456789"], 16))

    def test_data_frame(self):
        payload = m2l.encode_payload([
            m2l.Record(1, 3, 0, 2, 0, bytes([0x00, 0xEB, 0x03, 0xE8])),
            m2l.Record(2, 4, 0x10, 1, m2l.ST_TIMEOUT),
        ])
        wire = m2l.encode_frame(m2l.Frame(m2l.T_DATA, 0x0102, 0x0304, m2l.F_ACK_REQ, payload))
        self.assertEqual(wire.hex(), self.g["frame_data"])

    def test_heartbeat_and_ack(self):
        hb = m2l.encode_frame(m2l.Frame(m2l.T_HEARTBEAT, 7, 9, 0, m2l.encode_heartbeat(86400, 513, 3, 1, 2)))
        self.assertEqual(hb.hex(), self.g["frame_heartbeat"])
        ack = m2l.encode_frame(m2l.Frame(m2l.T_ACK, 0x0102, 0x0304))
        self.assertEqual(ack.hex(), self.g["frame_ack"])


class Codec(unittest.TestCase):
    def test_decoder_resync(self):
        wire = bytes.fromhex(golden()["frame_data"])
        corrupt = bytearray(wire)
        corrupt[10] ^= 0x40
        stream = b"\x00\xff\xa5\xa5\x13" + bytes(corrupt) + wire + b"\xa5" + wire
        dec = m2l.FrameDecoder()
        frames = dec.feed_bytes(stream)
        self.assertEqual(len(frames), 2)
        self.assertGreaterEqual(dec.crc_errors, 1)
        recs = m2l.decode_payload(frames[0].payload)
        self.assertEqual((recs[0].slave, recs[0].qty, recs[1].status), (1, 2, m2l.ST_TIMEOUT))

    def test_payload_errors(self):
        with self.assertRaises(ValueError):
            m2l.decode_payload(bytes([1, 1, 3, 0, 0, 2, 0, 0xAA]))
        with self.assertRaises(ValueError):
            m2l.decode_payload(bytes([0, 0xEE]))
        with self.assertRaises(ValueError):
            m2l.encode_payload([m2l.Record(1, 3, 0, 2, 0, b"\x00")])

    def test_register_roundtrip(self):
        for t in ("u16", "s16", "u32", "s32", "f32"):
            for order in ("big", "little"):
                reg = {"offset": 1, "type": t, "word_order": order, "scale": 0.5, "bias": 1.0}
                value = -12.5 if t in ("s16", "s32", "f32") else 123.5
                words = [0] + m2l.encode_register(reg, value)
                data = b"".join(w.to_bytes(2, "big") for w in words)
                self.assertAlmostEqual(m2l.decode_register(reg, data), value, places=4)

    def test_register_known_values(self):
        data = bytes([0xFF, 0x38, 0x00, 0x01, 0x86, 0xA0, 0x86, 0xA0, 0x00, 0x01, 0x3F, 0x80, 0x00, 0x00])
        self.assertAlmostEqual(m2l.decode_register({"offset": 0, "type": "s16", "scale": 0.1}, data), -20.0)
        self.assertEqual(m2l.decode_register({"offset": 1, "type": "u32"}, data), 100000)
        self.assertAlmostEqual(m2l.decode_register({"offset": 3, "type": "u32", "word_order": "little", "scale": 0.01}, data), 1000.0)
        self.assertEqual(m2l.decode_register({"offset": 5, "type": "f32", "scale": 2.0, "bias": 1.0}, data), 3.0)
        with self.assertRaises(ValueError):
            m2l.decode_register({"offset": 6, "type": "u32"}, data)

    def test_airtime_matches_c(self):
        self.assertEqual(m2l.airtime_ms(40, 2400), 174)


class FrameValidation(unittest.TestCase):
    """Same cases as test_validate() in tests/test_core.c: the two implementations must agree."""

    def data_frame(self, **kw):
        payload = m2l.encode_payload([m2l.Record(1, 3, 0, 1, 0, bytes([0, 1]))])
        base = dict(type=m2l.T_DATA, node=5, seq=1, flags=m2l.F_ACK_REQ, payload=payload)
        base.update(kw)
        return m2l.Frame(**base)

    def test_cases(self):
        v = m2l.validate_frame
        self.assertEqual(v(self.data_frame()), m2l.VAL_OK)
        self.assertEqual(v(self.data_frame(node=0)), m2l.VAL_BAD_NODE)
        self.assertEqual(v(self.data_frame(node=0xFFFF)), m2l.VAL_BAD_NODE)
        self.assertEqual(v(self.data_frame(type=9)), m2l.VAL_BAD_TYPE)
        self.assertEqual(v(self.data_frame(flags=0x80)), m2l.VAL_BAD_FLAGS)
        good = bytearray(self.data_frame().payload)
        for idx, val in ((0, 0), (2, 0x06), (5, 0), (6, 0x77), (6, 0xF5)):
            bad = bytearray(good)
            bad[idx] = val
            self.assertEqual(v(self.data_frame(payload=bytes(bad))), m2l.VAL_BAD_PAYLOAD, (idx, val))
        self.assertEqual(v(self.data_frame(payload=bytes(good) + b"\x00")), m2l.VAL_BAD_PAYLOAD)
        self.assertEqual(v(self.data_frame(payload=b"")), m2l.VAL_BAD_PAYLOAD)
        self.assertEqual(v(m2l.Frame(m2l.T_ACK, 1, 0)), m2l.VAL_OK)
        self.assertEqual(v(m2l.Frame(m2l.T_ACK, 1, 0, 0, b"\x00")), m2l.VAL_BAD_LEN)
        self.assertEqual(v(m2l.Frame(m2l.T_ACK, 1, 0, m2l.F_RETRY)), m2l.VAL_BAD_FLAGS)
        hb = m2l.encode_heartbeat(1, 2, 3, 1, 0)
        self.assertEqual(v(m2l.Frame(m2l.T_HEARTBEAT, 1, 0, 0, hb)), m2l.VAL_OK)
        self.assertEqual(v(m2l.Frame(m2l.T_HEARTBEAT, 1, 0, 0, hb[:9])), m2l.VAL_BAD_LEN)
        hb2 = m2l.encode_heartbeat2(86400, 513, 3, 2, 0, 0xDEADBEEF, 700, 9, 1, 4, 17, 2)
        self.assertEqual(len(hb2), m2l.HB2_LEN)
        self.assertEqual(v(m2l.Frame(m2l.T_HEARTBEAT, 1, 0, 0, hb2)), m2l.VAL_OK)
        self.assertEqual(v(m2l.Frame(m2l.T_HEARTBEAT, 1, 0, 0, hb2 + b"\x00")), m2l.VAL_BAD_LEN)
        self.assertEqual(m2l.decode_heartbeat2(hb2)["regmap_hash"], 0xDEADBEEF)
        self.assertEqual(v(m2l.Frame(m2l.T_ACK, 1, 0, 0, b"", 7)), m2l.VAL_BAD_VERSION)
        self.assertEqual(v(m2l.Frame(m2l.T_JOIN_REQ, 1, 0, 0, bytes(16), 1)), m2l.VAL_BAD_TYPE)   # join only exists in v2
        self.assertEqual(v(m2l.Frame(m2l.T_JOIN_REQ, 1, 0, 0, bytes(16), 2)), m2l.VAL_OK)
        self.assertEqual(v(m2l.Frame(m2l.T_JOIN_ACC, 1, 0, 0, bytes(15), 2)), m2l.VAL_BAD_LEN)

    def test_every_modbus_exception_code_is_representable(self):
        for code in range(1, 0xF0):
            payload = m2l.encode_payload([m2l.Record(1, 3, 0, 1, code)])
            self.assertEqual(m2l.validate_frame(m2l.Frame(m2l.T_DATA, 5, 1, 0, payload)), m2l.VAL_OK, code)
        self.assertEqual(m2l.status_str(0x07), "modbus_exception")
        for code in (0xF3, 0xFF):
            payload = m2l.encode_payload([m2l.Record(1, 3, 0, 1, code)])
            self.assertEqual(m2l.validate_frame(m2l.Frame(m2l.T_DATA, 5, 1, 0, payload)), m2l.VAL_BAD_PAYLOAD)


class ConfigGenerator(unittest.TestCase):
    def cfg(self, **over):
        base = {"devices": [{"name": "d1", "slave": 1, "registers": [{"name": "a", "offset": 0, "type": "u16"}]}]}
        base.update(over)
        return base

    def test_example_config_valid(self):
        cfg = gen_config.load_config(os.path.join(ROOT, "config", "devices.yaml"))
        self.assertEqual(len(cfg["devices"]), 3)
        self.assertEqual(cfg["devices"][0]["qty"], 6)  # span of voltage..energy
        header = gen_config.render_header(cfg)
        self.assertIn("#define M2L_DEVICE_COUNT      3", header)
        self.assertIn('"\\302\\260C"', header)  # UTF-8 degree sign escaped as octal

    def test_rejections(self):
        bad = [
            {"devices": []},
            {"devices": [{"name": "bad name", "slave": 1, "registers": [{"name": "a", "offset": 0}]}]},
            {"devices": [{"name": "d", "slave": 0, "registers": [{"name": "a", "offset": 0}]}]},
            {"devices": [{"name": "d", "slave": 1, "function": "coil", "registers": [{"name": "a", "offset": 0}]}]},
            {"devices": [{"name": "d", "slave": 1, "registers": [
                {"name": "a", "offset": 0, "type": "u32"}, {"name": "b", "offset": 1, "type": "u16"}]}]},
            {"devices": [{"name": "d", "slave": 1, "count": 1, "registers": [{"name": "a", "offset": 0, "type": "u32"}]}]},
            {"devices": [{"name": "d", "slave": 1, "registers": [{"name": "a", "offset": 0}]},
                         {"name": "d", "slave": 2, "registers": [{"name": "a", "offset": 0}]}]},
            {"devices": [{"name": "d", "slave": 1, "count": 120, "registers": [{"name": "a", "offset": 0}]}]},
        ]
        for raw in bad:
            with self.assertRaises(gen_config.ConfigError, msg=str(raw)):
                gen_config.normalize(raw)
        with self.assertRaises(gen_config.ConfigError):
            gen_config.normalize(self.cfg(node={"lora": {"air_rate": 1234}}))
        with self.assertRaises(gen_config.ConfigError):
            gen_config.normalize(self.cfg(node={"modbus": {"parity": "X"}}))

    def test_address_space_overlap_and_strict_ints(self):
        reg = [{"name": "a", "offset": 0, "type": "u16"}]
        dev = lambda **kw: {**{"name": "d", "slave": 1, "registers": reg}, **kw}  # noqa: E731
        with self.assertRaises(gen_config.ConfigError):      # start + count beyond 65535
            gen_config.normalize({"devices": [dev(start=65535, count=2)]})
        gen_config.normalize({"devices": [dev(start=65535)]})  # exactly the last register is fine
        with self.assertRaises(gen_config.ConfigError):      # overlapping ranges, same slave+function
            gen_config.normalize({"devices": [dev(name="a1", start=0, count=4), dev(name="b1", start=2, count=4)]})
        gen_config.normalize({"devices": [dev(name="a1", start=0, count=4), dev(name="b1", start=4, count=4)]})
        gen_config.normalize({"devices": [dev(name="a1", start=0, count=4), dev(name="b1", start=2, count=4, function="input")]})
        gen_config.normalize({"devices": [dev(name="a1", start=0, count=4), dev(name="b1", slave=2, start=2, count=4)]})
        for bad in (True, 1.5, None, "abc", [1]):
            with self.assertRaises(gen_config.ConfigError, msg=repr(bad)):
                gen_config.normalize({"devices": [dev(slave=bad)]})
        self.assertEqual(gen_config.normalize({"devices": [dev(slave="0x10", start=16.0)]})["devices"][0]["slave"], 16)
        with self.assertRaises(gen_config.ConfigError):      # too many devices
            gen_config.normalize({"devices": [dev(name=f"d{i}", slave=1 + i % 200, start=i) for i in range(33)]})

    def test_cli_generates_and_is_idempotent(self):
        import gen_keys
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "g", "m2l_generated.h")
            keys = os.path.join(tmp, "keys.yaml")
            cfgp = os.path.join(ROOT, "config", "devices.yaml")
            sys.argv = ["gen_keys", "--keys", keys, "--config", cfgp]
            self.assertEqual(gen_keys.main(), 0)
            self.assertEqual(oct(os.stat(keys).st_mode & 0o777), "0o600")
            first = open(keys).read()
            self.assertEqual(gen_keys.main(), 0)                      # never overwrites an existing key
            self.assertEqual(open(keys).read(), first)
            sys.argv = ["gen_config", cfgp, "--keys", keys, "--out", out]
            self.assertEqual(gen_config.main(), 0)
            mtime = os.stat(out).st_mtime_ns
            self.assertEqual(gen_config.main(), 0)
            self.assertEqual(os.stat(out).st_mtime_ns, mtime)         # unchanged content -> untouched file
            self.assertEqual(oct(os.stat(os.path.join(tmp, "g", "m2l_keys.h")).st_mode & 0o777), "0o600")
            sys.argv = ["gen_config", cfgp, "--out", out]
            self.assertEqual(gen_config.main(), 2)                    # secure mode without keys is refused


class SimulatorSecure(unittest.TestCase):
    def test_secure_cycle_publishes_and_rejects_corruption(self):
        import simulate
        cfg = gen_config.load_config(os.path.join(ROOT, "config", "devices.yaml"))
        self.assertEqual(cfg["security_mode"], "secure")
        sim = simulate.Sim(cfg, ber=0.0, seed=5)
        msgs = sim.cycle()
        self.assertTrue(any(t.endswith("/telemetry") for t, _ in msgs))
        self.assertEqual(sim.sec_dropped, 0)
        topic, hb = sim.heartbeat()
        self.assertTrue(hb["cfg_match"])
        noisy = simulate.Sim(cfg, ber=5e-4, seed=5)          # bit errors: corrupted frames are dropped (CRC / AEAD), the rest is published
        total = sum(len(noisy.cycle()) for _ in range(200))
        self.assertGreater(total, 0)


class StrictSchema(unittest.TestCase):
    REG = [{"name": "a", "offset": 0, "type": "u16"}]

    def cfg(self, **node):
        return {"node": node, "devices": [{"name": "d", "slave": 1, "registers": self.REG}]}

    def bad(self, raw):
        with self.assertRaises(gen_config.ConfigError, msg=repr(raw)):
            gen_config.normalize(raw)

    def test_booleans_are_explicit(self):
        self.assertIs(gen_config.normalize(self.cfg(ack="false"))["ack"], False)    # the string "false" is not True
        self.assertIs(gen_config.normalize(self.cfg(ack="yes"))["ack"], True)
        self.assertIs(gen_config.normalize(self.cfg(ack=0))["ack"], False)
        for junk in ("maybe", "", 2, 1.5, [], None):
            self.bad(self.cfg(ack=junk))
        raw = self.cfg()
        raw["gateway"] = {"allow_legacy": "nope"}
        self.bad(raw)

    def test_numeric_ranges_follow_c_types(self):
        for key, vals in {"id": (0, 65535, -1), "poll_interval_s": (0, 2_592_001), "jitter_s": (-1, 3601),
                          "heartbeat_s": (9, 2_592_001), "tx_retries": (-1, 11), "aggregation_window_ms": (-1, 60001)}.items():
            for v in vals:
                self.bad(self.cfg(**{key: v}))
        for key, vals in {"timeout_ms": (49, 10001), "retries": (11,), "baud": (1234,), "stop_bits": (0, 3)}.items():
            for v in vals:
                self.bad(self.cfg(modbus={key: v}))
        gen_config.normalize(self.cfg(id=65534, poll_interval_s=2_592_000, tx_retries=10, modbus={"timeout_ms": 10000}))
        self.bad({"devices": [{"name": "d", "slave": 248, "registers": self.REG}]})
        self.bad({"devices": [{"name": "d", "slave": 1, "start": 65536, "registers": self.REG}]})
        self.bad({"devices": [{"name": "d", "slave": 1, "interval_s": 2_592_001, "registers": self.REG}]})

    def test_floats_must_be_finite_and_sane(self):
        for v in (float("nan"), float("inf"), float("-inf"), 1e13, "1.0", True):
            self.bad({"devices": [{"name": "d", "slave": 1, "registers": [{"name": "a", "offset": 0, "scale": v}]}]})
            self.bad({"devices": [{"name": "d", "slave": 1, "registers": [{"name": "a", "offset": 0, "bias": v}]}]})
        self.bad({"devices": [{"name": "d", "slave": 1, "registers": [{"name": "a", "offset": 0, "scale": 0}]}]})
        self.bad(self.cfg(lora={"duty_cycle_pct": float("nan")}))

    def test_duty_cycle_precision(self):
        self.assertEqual(gen_config.normalize(self.cfg(lora={"duty_cycle_pct": 0.01}))["duty_pct"], 0.01)
        gen_config.normalize(self.cfg(lora={"duty_cycle_pct": 0.5}))
        for v in (0.004, 0.0, 0.015, 100.01, -1):
            self.bad(self.cfg(lora={"duty_cycle_pct": v}))              # would round to 0 / not representable / out of range
        hdr = gen_config.render_header(gen_config.normalize(self.cfg(lora={"duty_cycle_pct": 0.01})))
        self.assertIn("#define M2L_DUTY_PCT_X100     1ul", hdr)

    def test_unknown_keys_rejected_everywhere(self):
        self.bad({"devices": self.cfg()["devices"], "nodes": {}})
        self.bad(self.cfg(pol_interval_s=5))
        self.bad(self.cfg(modbus={"bautrate": 9600}))
        self.bad(self.cfg(lora={"chanel": 1}))
        self.bad(self.cfg(security={"mod": "secure"}))
        self.bad({"devices": [{"name": "d", "slave": 1, "slaves": 2, "registers": self.REG}]})
        self.bad({"devices": [{"name": "d", "slave": 1, "registers": [{"name": "a", "offset": 0, "typ": "u16"}]}]})
        self.bad({"config_version": 1, "devices": self.cfg()["devices"]})

    def test_security_mode_and_frame_budget(self):
        legacy = self.cfg(security={"mode": "legacy"})
        self.bad(legacy)                                              # legacy needs an explicit opt-in on the gateway
        legacy["gateway"] = {"allow_legacy": True}
        self.assertEqual(gen_config.normalize(legacy)["payload_limit"], 200)
        big = {"devices": [{"name": "d", "slave": 1, "count": 90, "registers": self.REG}]}
        gen_config.normalize(big)                                     # 1 + 6 + 180 = 187 fits the 188-byte secure budget
        big["devices"][0]["count"] = 91                               # 189 does not
        self.bad(big)

    def test_hashes_track_the_register_map(self):
        a = gen_config.normalize(self.cfg())
        b = gen_config.normalize(self.cfg())
        self.assertEqual((a["regmap_hash"], a["config_hash"]), (b["regmap_hash"], b["config_hash"]))   # deterministic
        raw = self.cfg()
        raw["devices"][0]["registers"] = [{"name": "a", "offset": 0, "type": "s16"}]
        self.assertNotEqual(gen_config.normalize(raw)["regmap_hash"], a["regmap_hash"])
        self.assertNotEqual(gen_config.normalize(self.cfg(poll_interval_s=31))["config_hash"], a["config_hash"])
        self.assertEqual(gen_config.normalize(self.cfg(poll_interval_s=31))["regmap_hash"], a["regmap_hash"])

    def test_keys_file_validation(self):
        import yaml
        cfg = gen_config.normalize(self.cfg())
        with tempfile.TemporaryDirectory() as tmp:
            def write(nodes):
                p = os.path.join(tmp, "k.yaml")
                open(p, "w").write(yaml.safe_dump({"nodes": nodes}))
                return p
            keys = gen_config.load_keys(write({1: "00112233445566778899aabbccddeeff"}))
            self.assertIn("0x00, 0x11", gen_config.render_keys(cfg, keys))
            for nodes in ({1: "short"}, {1: "00" * 16}, {1: "zz" * 16}, {1: "aa" * 16, 2: "aa" * 16}, {0: "11" * 16}, {}):
                with self.assertRaises(gen_config.ConfigError, msg=repr(nodes)):
                    gen_config.load_keys(write(nodes))
            with self.assertRaises(gen_config.ConfigError):                   # key for the configured node is missing
                gen_config.render_keys(cfg, {2: bytes(range(1, 17))})

    def test_random_mutations_only_raise_config_errors(self):
        """Config 'fuzzing': whatever the input, the generator accepts it or raises ConfigError (never anything else)."""
        import copy
        import random
        import yaml
        with open(os.path.join(ROOT, "config", "devices.yaml")) as fh:
            base = yaml.safe_load(fh)
        rnd = random.Random(1234)
        junk = [None, True, False, 0, -1, 1, 255, 65536, 2**40, 1.5, float("nan"), float("inf"), "", "x", "0x10", [], {}, [1], {"a": 1}]

        def paths(o, pre=()):
            yield pre
            if isinstance(o, dict):
                for k, v in o.items():
                    yield from paths(v, pre + (k,))
            elif isinstance(o, list):
                for i, v in enumerate(o):
                    yield from paths(v, pre + (i,))
        accepted = 0
        for _ in range(3000):
            raw = copy.deepcopy(base)
            for _ in range(rnd.randint(1, 3)):
                path = rnd.choice([p for p in paths(raw) if p])
                parent = raw
                for k in path[:-1]:
                    parent = parent[k]
                parent[path[-1]] = copy.deepcopy(rnd.choice(junk))
            try:
                gen_config.normalize(raw)
                accepted += 1
            except gen_config.ConfigError:
                pass
        self.assertGreater(accepted, 0)


if __name__ == "__main__":
    unittest.main()
