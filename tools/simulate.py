#!/usr/bin/env python3
"""Hardware-free simulator: behaves like node + gateway so the backend can be tried in 5 minutes.

For every device in config/devices.yaml it fabricates plausible Modbus register values,
packs them into real M2L LoRa frames (same codec as the firmware), pushes the bytes through
the stream decoder (with optional bit-error injection) and publishes the exact MQTT JSON the
ESP32 gateway would publish.
"""
from __future__ import annotations

import argparse
import json
import math
import random
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import m2l  # noqa: E402
import m2l_secure as S  # noqa: E402
from gen_config import ConfigError, load_config  # noqa: E402

RANGES = {  # name -> (centre, amplitude); anything else defaults to (50, 10)
    "voltage": (230.0, 4.0), "current": (6.0, 2.0), "power": (1400.0, 450.0), "temperature": (22.0, 4.0),
    "humidity": (48.0, 12.0), "flow_rate": (12.5, 3.0),
}


class Sim:
    def __init__(self, cfg: dict, ber: float, seed: int | None):
        self.cfg, self.ber = cfg, ber
        self.rng = random.Random(seed)
        self.seq = 0
        self.energy = 1234.0
        self.tx = 0
        self.errors = 0
        self.t0 = time.time()
        self.decoder = m2l.FrameDecoder()
        self.secure = cfg["security_mode"] == "secure"
        self.sec_dropped = 0
        if self.secure:  # in-process JOIN with an ephemeral key (the simulator never touches config/keys.yaml)
            import os
            key, nn, gn = os.urandom(16), self.rng.randbytes(8), self.rng.randbytes(8)
            S.check_join_req(key, S.make_join_req(key, cfg["node_id"], 0, nn))
            S.check_join_acc(key, S.make_join_acc(key, cfg["node_id"], 0, nn, gn), nn)
            sk = S.derive_session_key(key, cfg["node_id"], nn, gn)
            self.node_session, self.gw_session = S.Session(sk), S.Session(sk)

    def value(self, dev: dict, reg: dict, t: float) -> float:
        if reg["name"] == "energy":
            return self.energy
        centre, amp = RANGES.get(reg["name"], (50.0, 10.0))
        return centre + amp * math.sin(t / 60.0 + dev["slave"]) + self.rng.uniform(-amp, amp) * 0.05

    def poll(self, dev: dict, t: float) -> m2l.Record:
        if self.rng.random() < 0.02:  # simulated Modbus timeout
            self.errors += 1
            return m2l.Record(dev["slave"], dev["func"], dev["start"], dev["qty"], m2l.ST_TIMEOUT)
        words = [0] * dev["qty"]
        for reg in dev["registers"]:
            w = m2l.encode_register(reg, self.value(dev, reg, t))
            words[reg["offset"]:reg["offset"] + len(w)] = w
        data = b"".join(x.to_bytes(2, "big") for x in words)
        return m2l.Record(dev["slave"], dev["func"], dev["start"], dev["qty"], m2l.ST_OK, data)

    def corrupt(self, wire: bytes) -> bytes:
        if self.ber <= 0:
            return wire
        b = bytearray(wire)
        for i in range(len(b) * 8):
            if self.rng.random() < self.ber:
                b[i // 8] ^= 1 << (i % 8)
        return bytes(b)

    def cycle(self):
        """One node poll cycle -> list of (topic, payload dict) as the gateway would publish."""
        t = time.time() - self.t0
        node, gw = self.cfg["node_id"], self.cfg["gateway_id"]
        recs = [self.poll(d, t) for d in self.cfg["devices"]]
        self.energy += 0.01 * self.cfg["poll_interval_s"] / 3.6
        # Greedy aggregation into frames (same rule as the node firmware).
        groups, cur = [], []
        for r in recs:
            if cur and 1 + sum(m2l.record_size(x.qty, x.status) for x in cur + [r]) > m2l.MAX_PAYLOAD:
                groups.append(cur)
                cur = []
            cur.append(r)
        if cur:
            groups.append(cur)

        out = []
        for g in groups:
            frame = m2l.Frame(m2l.T_DATA, node, self.seq, m2l.F_ACK_REQ if self.cfg["ack"] else 0, m2l.encode_payload(g))
            self.seq = (self.seq + 1) & 0xFFFF
            wire = m2l.encode_frame(self.node_session.seal(S.DIR_UP, frame) if self.secure else frame)
            self.tx += 1
            rssi = self.rng.randint(-112, -78)
            for rx in self.decoder.feed_bytes(self.corrupt(wire)):
                if self.secure:
                    try:
                        rx = self.gw_session.open(S.DIR_UP, rx)      # authenticate, replay-check, decrypt
                    except S.SecError:
                        self.sec_dropped += 1
                        continue
                if m2l.validate_frame(rx) != m2l.VAL_OK:
                    continue
                out += self.gateway_publish(gw, rx, rssi)
        return out

    def gateway_publish(self, gw: str, fr: m2l.Frame, rssi: int):
        msgs = []
        by_key = {(d["slave"], d["func"], d["start"], d["qty"]): d for d in self.cfg["devices"]}
        for r in m2l.decode_payload(fr.payload):
            dev = by_key.get((r.slave, r.func, r.start, r.qty))
            if dev is None:
                continue
            base = f"m2l/{gw}/{fr.node}/{dev['name']}"
            if r.status != m2l.ST_OK:
                msgs.append((f"{base}/error", {"status": r.status, "reason": m2l.status_str(r.status), "seq": fr.seq}))
                continue
            values = {reg["name"]: round(m2l.decode_register(reg, r.data), 6) for reg in dev["registers"]}
            msgs.append((f"{base}/telemetry", {"node": fr.node, "seq": fr.seq, "rssi": rssi, "values": values}))
        return msgs

    def heartbeat(self):
        hb = m2l.encode_heartbeat2(int(time.time() - self.t0), self.tx, self.errors, 2, 0, self.cfg["regmap_hash"], 0, 0, 0, 0, 3, 0)
        d = m2l.decode_heartbeat2(hb)
        d["cfg_match"] = d.pop("regmap_hash") == self.cfg["regmap_hash"]
        return (f"m2l/{self.cfg['gateway_id']}/{self.cfg['node_id']}/heartbeat", {**d, "node": self.cfg["node_id"]})


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=str(root / "config" / "devices.yaml"))
    ap.add_argument("--host", default="localhost")
    ap.add_argument("--port", type=int, default=1883)
    ap.add_argument("--user", help="MQTT account (default: the gateway id from the config; the broker ACL only lets it publish under m2l/<id>/)")
    ap.add_argument("--password", default="")
    ap.add_argument("--interval", type=float, default=5.0, help="seconds between poll cycles (default 5)")
    ap.add_argument("--count", type=int, default=0, help="number of cycles (0 = forever)")
    ap.add_argument("--ber", type=float, default=0.0, help="simulated bit error rate, e.g. 1e-3")
    ap.add_argument("--seed", type=int)
    ap.add_argument("--dry-run", action="store_true", help="print messages instead of publishing")
    a = ap.parse_args()

    try:
        sim = Sim(load_config(a.config), a.ber, a.seed)
    except ConfigError as e:
        print(f"config error: {e}", file=sys.stderr)
        return 2

    client = None
    if not a.dry_run:
        try:
            import paho.mqtt.client as mqtt
        except ImportError:
            print("paho-mqtt is required (pip install paho-mqtt) or use --dry-run", file=sys.stderr)
            return 2
        try:
            client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        except AttributeError:  # paho-mqtt 1.x
            client = mqtt.Client()
        client.username_pw_set(a.user or sim.cfg["gateway_id"], a.password)
        client.connect(a.host, a.port, keepalive=30)
        client.loop_start()

    def emit(topic, payload):
        text = json.dumps(payload, separators=(",", ":"))
        if client:
            client.publish(topic, text, qos=1)
        else:
            print(topic, text)

    n = 0
    try:
        while a.count == 0 or n < a.count:
            for topic, payload in sim.cycle():
                emit(topic, payload)
            if n % 10 == 0:
                emit(*sim.heartbeat())
            n += 1
            time.sleep(a.interval)
    except KeyboardInterrupt:
        pass
    finally:
        if client:
            client.loop_stop()
            client.disconnect()
    return 0


if __name__ == "__main__":
    sys.exit(main())
