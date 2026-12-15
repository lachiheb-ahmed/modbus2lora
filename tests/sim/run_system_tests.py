#!/usr/bin/env python3
"""System tests that run the REAL node and gateway firmware sources as two host processes (see sim_runtime.cpp).

This script is the radio channel, the attacker, the fault injector and the judge. Everything runs on a warped clock
(SIM_WARP); the channel delivers frames instantly (airtime is NOT modelled here: see tools/netsim.py for that). What
this proves: the firmware logic as compiled from firmware/*/src/main.cpp behaves as specified end to end (JOIN, sealed
DATA/ACK, retries, dedup, replay/forgery rejection, restarts, MQTT outage/backpressure, Modbus faults, watchdog resets,
busy radio). What it does NOT prove: anything about real RS485/E22/WiFi hardware or real timing.
"""
import json
import os
import tomllib
import random
import signal
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "tools"))
WARP = float(os.environ.get("SIM_WARP", "10"))
NODE_BIN, GW_BIN = ROOT / "build" / "sim_node", ROOT / "build" / "sim_gateway"
RSSI_BYTE = 0xA5            # deliberately equals the SOF byte: -91 dBm
EXPECTED = {
    "energy_meter": {"voltage": 230.5, "current": 6.123, "power": 1488.0, "energy": 1234.56},
    "climate_probe": {"temperature": 22.5, "humidity": 48.1},
    "flow_meter": {"flow_rate": 12.5},
}


def pkt_info(p):
    return {"ver": p[1] >> 4, "type": p[1] & 0x0F, "node": p[2] | (p[3] << 8), "seq": p[4] | (p[5] << 8), "flags": p[6], "len": p[7]}


class Proc:
    def __init__(self, role, exe, medium, env_extra=None):
        self.role, self.medium = role, medium
        pins = {"node": ("21", "20", "22"), "gateway": ("25", "26", "27")}[role]
        a_r, a_w = os.pipe()    # process -> us
        b_r, b_w = os.pipe()    # us -> process
        env = dict(os.environ, SIM_WARP=str(WARP), SIM_LORA_TX_FD=str(a_w), SIM_LORA_RX_FD=str(b_r), SIM_M0=pins[0], SIM_M1=pins[1],
                   SIM_AUX=pins[2], ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:halt_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        env.update({k: str(v) for k, v in (env_extra or {}).items()})
        self.proc = subprocess.Popen([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, pass_fds=(a_w, b_r), bufsize=0)
        os.close(a_w)
        os.close(b_r)
        self.rx_fd, self.tx_fd = a_r, b_w
        self.lines, self.t0, self.lock = [], time.time(), threading.Lock()
        threading.Thread(target=self._read_stdout, daemon=True).start()
        threading.Thread(target=self._read_packets, daemon=True).start()

    def now(self):
        return (time.time() - self.t0) * WARP          # warped seconds since start

    def _read_stdout(self):
        buf = b""
        while True:
            chunk = self.proc.stdout.read(4096)
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                with self.lock:
                    self.lines.append((self.now(), line.decode("utf-8", "replace")))
        if buf:
            with self.lock:
                self.lines.append((self.now(), buf.decode("utf-8", "replace")))

    def _read_packets(self):
        try:
            while True:
                h = os.read(self.rx_fd, 2)
                if len(h) < 2:
                    return
                n = struct.unpack(">H", h)[0]
                data = b""
                while len(data) < n:
                    c = os.read(self.rx_fd, n - len(data))
                    if not c:
                        return
                    data += c
                self.medium.on_packet(self, data)
        except OSError:
            return

    def send_packet(self, data):
        try:
            os.write(self.tx_fd, struct.pack(">H", len(data)) + data)
        except OSError:
            pass

    def text(self):
        with self.lock:
            return [ln for _, ln in self.lines]

    def alive(self):
        return self.proc.poll() is None

    def kill(self):
        if self.alive():
            self.proc.send_signal(signal.SIGKILL)
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        for fd in (self.rx_fd, self.tx_fd):
            try:
                os.close(fd)
            except OSError:
                pass


class Rig:
    """Two firmware processes + the channel between them."""

    def __init__(self):
        self.node = self.gw = None
        self.up, self.down = [], []                  # every packet seen: (warped time since rig start, bytes)
        self.t0 = time.time()
        self.up_filter = lambda p: [p]
        self.down_filter = lambda p: [p]
        self.lock = threading.Lock()

    def now(self):
        return (time.time() - self.t0) * WARP

    def on_packet(self, src, data):
        if len(data) < 10:
            return
        if src.role == "node":
            with self.lock:
                self.up.append((self.now(), data))
            for p in self.up_filter(data):
                if self.gw:
                    self.gw.send_packet(p + bytes([RSSI_BYTE]))
        else:
            with self.lock:
                self.down.append((self.now(), data))
            for p in self.down_filter(data):
                if self.node:
                    self.node.send_packet(p)

    def start_gateway(self, **env):
        self.gw = Proc("gateway", GW_BIN, self, env)

    def start_node(self, **env):
        self.node = Proc("node", NODE_BIN, self, env)

    def stop(self):
        for p in (self.node, self.gw):
            if p:
                p.kill()

    # --- observations
    def pubs(self, proc=None):
        out = []
        for t, ln in (proc or self.gw).lines[:]:
            if ln.startswith("PUB "):
                try:
                    _, topic, payload = ln.split(" ", 2)
                    out.append((t, topic, json.loads(payload)))
                except ValueError:
                    pass
        return out

    def telemetry(self):
        return [(t, tp.split("/")[3], p) for t, tp, p in self.pubs() if tp.endswith("/telemetry")]

    def stats(self):
        s = [p for _, tp, p in self.pubs() if tp.endswith("/stats")]
        return s[-1] if s else None

    def wait(self, pred, timeout_s):
        end = time.time() + timeout_s
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def sleep_warped(self, s):
        time.sleep(s / WARP)


class Checker:
    def __init__(self, name):
        self.name, self.fails = name, []

    def ok(self, cond, msg):
        if not cond:
            self.fails.append(msg)
        return cond


def values_ok(dev, vals):
    exp = EXPECTED[dev]
    return set(vals) == set(exp) and all(abs(vals[k] - exp[k]) < 1e-3 for k in exp)


def no_duplicates(rig):
    seen, dups = set(), []
    for _, dev, p in rig.telemetry():
        k = (p["seq"], dev)
        if k in seen:
            dups.append(k)
        seen.add(k)
    return dups


def acked_seqs(rig):
    return {pkt_info(d)["seq"] for _, d in rig.down if pkt_info(d)["type"] == 1 and pkt_info(d)["ver"] == 2}


# ----------------------------------------------------------------------------------------------- scenarios
def telegraf_contract():
    """What backend/telegraf/telegraf.conf extracts from each topic, so the REAL firmware's JSON can be checked against it."""
    conf = tomllib.loads((ROOT / "backend" / "telegraf" / "telegraf.conf").read_text())
    out = {}
    for inp in conf["inputs"]["mqtt_consumer"]:
        j = inp["json_v2"][0]
        fields = {f["path"]: f.get("optional", False) for f in j.get("field", [])}
        obj = j.get("object", [{}])[0]
        out[j["measurement_name"]] = {"topic": inp["topics"][0], "fields": fields, "object_path": obj.get("path"),
                                      "included": set(obj.get("included_keys", []))}
    return out


def check_backend_contract(c, rig):
    contract = telegraf_contract()
    tel = [p for _, tp, p in rig.pubs() if tp.endswith("/telemetry")]
    c.ok(bool(tel) and all("values" in p and "seq" in p for p in tel), "telemetry JSON lacks values/seq expected by Telegraf")
    c.ok(set(contract["m2l"]["fields"]) == {"rssi", "seq"} and contract["m2l"]["object_path"] == "values", f"telemetry mapping {contract['m2l']}")
    hb = [p for _, tp, p in rig.pubs() if tp.endswith("/heartbeat")]
    if hb:
        want = {k for k, opt in contract["m2l_heartbeat"]["fields"].items()}
        c.ok(want <= set(hb[-1]), f"heartbeat fields Telegraf extracts but the firmware does not publish: {sorted(want - set(hb[-1]))}")
        c.ok(isinstance(hb[-1].get("cfg_match"), bool), "cfg_match must be a JSON boolean (Telegraf type = bool)")
    st = rig.stats()
    if st:
        inc = contract["m2l_gateway"]["included"]
        c.ok(inc <= set(st), f"stats keys in telegraf.conf but not published by the gateway: {sorted(inc - set(st))}")
        c.ok(set(st) <= inc, f"stats keys published by the gateway but not ingested by Telegraf: {sorted(set(st) - inc)}")
    errs = [p for _, tp, p in rig.pubs() if tp.endswith("/error")]
    for e in errs:
        c.ok(set(contract["m2l_error"]["fields"]) <= set(e), f"error message lacks fields {contract['m2l_error']['fields']}: {e}")


def s_happy_path(c, rig):
    rig.start_gateway()
    rig.start_node()
    c.ok(rig.wait(lambda: {d for _, d, _ in rig.telemetry()} >= set(EXPECTED), 8), "telemetry for all three devices")
    rig.sleep_warped(60)
    for _, dev, p in rig.telemetry():
        c.ok(values_ok(dev, p["values"]), f"{dev} values {p['values']}")
        c.ok(p["node"] == 1 and p["rssi"] == -91, f"node/rssi fields {p}")
    c.ok(not no_duplicates(rig), f"duplicates published: {no_duplicates(rig)}")
    n_frames = len({p["seq"] for _, _, p in rig.telemetry()})
    c.ok(n_frames >= 8, f"expected >= 8 data frames in 60 s of warped time, got {n_frames}")
    hb = [p for _, tp, p in rig.pubs() if tp.endswith("/heartbeat")]
    c.ok(bool(hb), "no heartbeat published")
    if hb:
        c.ok(hb[-1].get("cfg_match") is True and hb[-1]["fw_major"] == 2 and hb[-1]["reset_reason"] == 0, f"heartbeat {hb[-1]}")
    c.ok(any("session established" in ln for ln in rig.node.text()), "node never logged a session")
    c.ok(rig.node.alive() and rig.gw.alive(), "a process died (sanitizer error?)")
    c.ok(not any("watchdog" in ln.lower() and "reset" in ln.lower() for ln in rig.node.text()), "false watchdog reset")
    c.ok(any(ln.startswith("PUBR m2l/gw01/status online") for ln in rig.gw.text()), "retained 'online' status not published")
    # every frame got an ACK
    sent = {pkt_info(d)["seq"] for _, d in rig.up if pkt_info(d)["type"] == 0}
    c.ok(sent <= acked_seqs(rig), f"data frames without ACK: {sorted(sent - acked_seqs(rig))}")
    # stats are published every 60 s (warped)
    rig.wait(lambda: rig.stats() is not None, 8)
    st = rig.stats()
    c.ok(st is not None and st["sec_auth"] == 0 and st["sec_replay"] == 0 and st["msgs_dropped"] == 0 and st["invalid"] == 0, f"stats {st}")
    check_backend_contract(c, rig)


def s_ack_loss(c, rig):
    dropped = []

    def drop_first_acks(p):
        i = pkt_info(p)
        if i["type"] == 1 and i["ver"] == 2 and len(dropped) < 3:
            dropped.append(i["seq"])
            return []
        return [p]
    rig.down_filter = drop_first_acks
    rig.start_gateway()
    rig.start_node()
    c.ok(rig.wait(lambda: len(dropped) >= 3, 10), "channel never dropped 3 ACKs")
    rig.sleep_warped(75)
    retries = [pkt_info(d) for _, d in rig.up if pkt_info(d)["type"] == 0 and pkt_info(d)["flags"] & 2]
    c.ok(len(retries) >= 1, "node did not retransmit with the RETRY flag")
    c.ok(not no_duplicates(rig), f"retransmissions processed twice: {no_duplicates(rig)}")
    first = sorted(set(dropped))[0] if dropped else None
    c.ok(first is not None and any(p["seq"] == first for _, _, p in rig.telemetry()), "frame whose ACK was lost was never published")
    c.ok(len({p["seq"] for _, _, p in rig.telemetry()}) >= 8, "system did not recover after ACK loss")
    st = rig.stats()
    c.ok(st is not None and st["duplicates"] >= 1, f"gateway counted no duplicates: {st}")


def s_attacks(c, rig):
    rig.start_gateway()
    rig.start_node()
    c.ok(rig.wait(lambda: len({p["seq"] for _, _, p in rig.telemetry()}) >= 3, 8), "no traffic")
    with rig.lock:
        data_frames = [d for _, d in rig.up if pkt_info(d)["type"] == 0]
        join_req = [d for _, d in rig.up if pkt_info(d)["type"] == 3][0]
        join_acc = [d for _, d in rig.down if pkt_info(d)["type"] == 4][0]
    old = data_frames[0]
    old_seq = pkt_info(old)["seq"]
    copies_before = [p["seq"] for _, _, p in rig.telemetry()].count(old_seq)
    before = len(rig.telemetry())
    rig.sleep_warped(10)                                                   # let newer frames pass first
    rnd = random.Random(7)
    for _ in range(3):                                                    # replay of a captured, authentic DATA frame
        rig.gw.send_packet(old + bytes([RSSI_BYTE]))
    for i in range(300):                                                  # bit-flipped copies and pure forgeries
        base = bytearray(data_frames[-1])
        base[8 + rnd.randrange(len(base) - 10)] ^= 1 << rnd.randrange(8)
        crc = __import__("m2l").crc16_ccitt(bytes(base[1:-2]))
        base[-2:] = crc.to_bytes(2, "little")                             # valid CRC: only the AEAD can reject these
        rig.gw.send_packet(bytes(base) + bytes([RSSI_BYTE]))
        forged = bytearray([0xA5, 0x20 | (i % 3), 1, 0, i & 255, 0, 2, 40]) + bytearray(rnd.randrange(256) for _ in range(40))
        forged += (__import__("m2l").crc16_ccitt(bytes(forged[1:]))).to_bytes(2, "little")
        rig.gw.send_packet(bytes(forged) + bytes([RSSI_BYTE]))
    rig.gw.send_packet(join_req + bytes([RSSI_BYTE]))                     # replayed JOIN_REQ: must not evict the live session
    rig.node.send_packet(join_acc)                                        # replayed JOIN_ACC towards the node: ignored
    rig.sleep_warped(75)
    seqs = [p["seq"] for _, _, p in rig.telemetry()]
    c.ok(copies_before >= 1 and seqs.count(old_seq) == copies_before,
         f"replayed frame published again (seq {old_seq}: {copies_before} before, {seqs.count(old_seq)} after)")
    c.ok(not no_duplicates(rig), f"duplicates: {no_duplicates(rig)}")
    c.ok(len(rig.telemetry()) > before + 6, "legitimate traffic stalled during the attack")
    for _, dev, p in rig.telemetry():
        c.ok(values_ok(dev, p["values"]), f"corrupt telemetry accepted: {dev} {p}")
    st = rig.stats()
    c.ok(st is not None and st["sec_replay"] >= 3 and st["sec_auth"] >= 300, f"security counters did not register the attack: {st}")
    c.ok(sum("session established" in ln for ln in rig.node.text()) == 1, "node was forced to re-join by the attacker")


def s_gateway_restart(c, rig):
    rig.start_gateway()
    rig.start_node()
    c.ok(rig.wait(lambda: len({p["seq"] for _, _, p in rig.telemetry()}) >= 3, 8), "no traffic")
    rig.gw.kill()
    old_pubs = len(rig.telemetry())
    rig.sleep_warped(5)
    rig.start_gateway()                                                     # fresh process: session table gone
    c.ok(rig.wait(lambda: len(rig.telemetry()) >= 6, 20), "telemetry did not resume after the gateway restart")
    c.ok(sum("session established" in ln for ln in rig.node.text()) >= 2, "node did not re-join")
    st_wait = rig.wait(lambda: rig.stats() is not None, 8)
    st = rig.stats()
    c.ok(st_wait and st["join_accepts"] >= 1 and st["sec_state"] >= 1, f"restart not visible in counters: {st}")
    c.ok(not no_duplicates(rig), f"duplicates after restart: {no_duplicates(rig)}")
    c.ok(old_pubs >= 3 and rig.node.alive(), "node died")


def s_node_restart(c, rig):
    rig.start_gateway()
    rig.start_node()
    c.ok(rig.wait(lambda: len({p["seq"] for _, _, p in rig.telemetry()}) >= 4, 8), "no traffic")
    with rig.lock:
        old_data = [d for _, d in rig.up if pkt_info(d)["type"] == 0][-1]
    max_old = max(p["seq"] for _, _, p in rig.telemetry())
    n_old = len(rig.telemetry())
    rig.node.kill()
    rig.sleep_warped(3)
    rig.start_node()
    c.ok(rig.wait(lambda: len(rig.telemetry()) >= n_old + 6, 20), "no telemetry from the restarted node")
    rig.gw.send_packet(old_data + bytes([RSSI_BYTE]))                      # frame of the dead session
    rig.sleep_warped(20)
    c.ok(any(pkt_info(d)["type"] == 3 for _, d in rig.up[-40:]), "restarted node did not send a JOIN_REQ")
    new = [p["seq"] for _, _, p in rig.telemetry()][n_old:]
    c.ok(min(new) <= max_old, "sequence numbers did not restart (node not really restarted?)")
    st_wait = rig.wait(lambda: rig.stats() is not None, 8)
    st = rig.stats()
    c.ok(st_wait and st["sec_auth"] >= 1, f"old-session frame not rejected: {st}")


def s_mqtt_outage(c, rig):
    rig.start_gateway(SIM_MQTT_DOWN="20:130")
    rig.start_node()
    c.ok(rig.wait(lambda: len(rig.telemetry()) >= 3, 8), "no traffic before the outage")
    rig.sleep_warped(175)
    c.ok(rig.gw.alive() and rig.node.alive(), "a process died")
    c.ok(any("MQTT: connection lost" in ln for ln in rig.gw.text()), "outage did not take effect")
    c.ok(not no_duplicates(rig), f"duplicates: {no_duplicates(rig)}")
    after = [t for t, _, _ in rig.telemetry() if t > 140]
    c.ok(len(after) >= 3, "telemetry did not resume after the broker came back")
    published = {p["seq"] for _, _, p in rig.telemetry()}
    acked = acked_seqs(rig)
    lost = sorted(s for s in acked if s not in published and s in {pkt_info(d)["seq"] for _, d in rig.up if pkt_info(d)["type"] == 0})
    c.ok(not lost, f"ACKed frames never published (ACK promised more than queueing): {lost}")
    rig.wait(lambda: rig.stats() is not None and rig.stats()["uptime_s"] > 150, 8)
    st = rig.stats()
    c.ok(st is not None and st["backpressure"] >= 1, f"queue never pushed back: {st}")
    c.ok(st is not None and st["msgs_dropped"] == 0, f"telemetry messages were dropped: {st}")
    c.ok(st is not None and st["hb_dropped"] >= 0, "hb_dropped counter missing")
    c.ok(st is not None and st["queue_hw"] >= 40, f"queue high-water suspiciously low: {st}")


def s_modbus_faults(c, rig):
    rig.start_gateway()
    rig.start_node(SIM_EXC="3:7", SIM_DEAD="2")
    c.ok(rig.wait(lambda: len([1 for _, tp, _ in rig.pubs() if tp.endswith("/error")]) >= 4, 10), "no error records")
    rig.sleep_warped(15)
    errs = {(tp.split("/")[3]): p for _, tp, p in rig.pubs() if tp.endswith("/error")}
    c.ok(errs.get("flow_meter", {}).get("status") == 7 and errs["flow_meter"]["reason"] == "modbus_exception", f"exception code not carried: {errs.get('flow_meter')}")
    c.ok(errs.get("climate_probe", {}).get("status") == 0xF0 and errs["climate_probe"]["reason"] == "timeout", f"timeout not reported: {errs.get('climate_probe')}")
    good = [(d, p) for _, d, p in rig.telemetry()]
    c.ok(good and all(d == "energy_meter" and values_ok(d, p["values"]) for d, p in good), "healthy device affected by the faulty ones")
    c.ok(len(good) >= 3, "healthy device not polled regularly")
    c.ok(rig.node.alive(), "node died")
    check_backend_contract(c, rig)


def s_no_false_watchdog(c, rig):
    rig.start_gateway()
    rig.start_node(SIM_DEAD="1,2,3")                 # every poll waits for its timeouts: long legitimate operations
    rig.sleep_warped(120)
    c.ok(rig.node.alive(), f"node reset although every task made progress: {rig.node.text()[-3:]}")
    c.ok(not any("WATCHDOG" in ln for ln in rig.node.text()), "supervisor reported a stall without a stall")
    c.ok(any("WDG_RELOAD" in ln for ln in rig.node.text()), "hardware watchdog was never refreshed")


def s_watchdog_stall(c, rig, task, mask):
    rig.start_gateway()
    rig.start_node(SIM_FREEZE=f"{task}:25")
    c.ok(rig.wait(lambda: not rig.node.alive(), 12), f"node did not reset after the {task} task hung")
    c.ok(rig.node.proc.poll() == 99, f"exit code {rig.node.proc.poll()} (99 = watchdog reset)")
    txt = "\n".join(rig.node.text())
    c.ok(f"task mask 0x{mask:02x} stalled" in txt, f"supervisor did not name the stalled task (expected mask {mask:#04x})")
    t_reset = [t for t, ln in rig.node.lines if "WATCHDOG RESET" in ln]
    c.ok(t_reset and 25 < t_reset[0] < 75, f"reset time {t_reset} (warped s) outside the expected window")
    # restart with the reset-reason flag: it must be reported in the heartbeat
    rig.node = None
    rig.start_node(SIM_WAS_WDG=1)
    c.ok(rig.wait(lambda: any(tp.endswith("/heartbeat") and p.get("reset_reason") == 1 for _, tp, p in rig.pubs()), 8), "reset reason not reported")


def s_radio_busy(c, rig):
    rig.start_gateway()
    rig.start_node(SIM_AUX_LOW="30:80")
    c.ok(rig.wait(lambda: len(rig.telemetry()) >= 3, 8), "no traffic before the busy window")
    rig.sleep_warped(115)
    busy_up = [t for t, d in rig.up if 33 < t < 78 and pkt_info(d)["type"] in (0, 2)]
    c.ok(not busy_up, f"node transmitted while AUX was low: {len(busy_up)} frames")
    c.ok(any("E22 busy" in ln for ln in rig.node.text()), "no busy attempt logged")
    c.ok(any(t > 90 for t, _, _ in rig.telemetry()), "no recovery after the module became idle")
    c.ok(rig.wait(lambda: any(tp.endswith("/heartbeat") and p.get("radio_faults", 0) >= 1 for _, tp, p in rig.pubs()), 6), "radio_faults not reported")


def s_e22_failure(c, rig):
    rig.start_gateway()
    rig.start_node(SIM_E22_FAIL=1)
    c.ok(rig.wait(lambda: not rig.node.alive(), 15), "node kept running without a configured radio")
    c.ok(rig.node.proc.poll() == 98, f"exit code {rig.node.proc.poll()} (98 = reboot)")
    txt = "\n".join(rig.node.text())
    c.ok("E22 configuration failed" in txt and "rebooting" in txt, "failure not reported")
    with rig.lock:
        c.ok(not rig.up, "node transmitted without a configured radio")


def s_bit_errors(c, rig):
    rnd = random.Random(3)

    def noisy(p):
        b = bytearray(p)
        for i in range(len(b) * 8):
            if rnd.random() < 4e-4:
                b[i // 8] ^= 1 << (i % 8)
        return [bytes(b)]
    rig.up_filter = noisy
    rig.down_filter = noisy
    rig.start_gateway()
    rig.start_node()
    rig.sleep_warped(120)
    c.ok(len(rig.telemetry()) >= 6, f"too little telemetry through a noisy channel: {len(rig.telemetry())}")
    for _, dev, p in rig.telemetry():
        c.ok(values_ok(dev, p["values"]), f"corrupted data accepted: {dev} {p}")
    c.ok(not no_duplicates(rig), f"duplicates: {no_duplicates(rig)}")
    rig.wait(lambda: rig.stats() is not None, 8)
    st = rig.stats()
    c.ok(st is not None and st["crc_errors"] + st["bad_headers"] >= 1, f"channel errors not counted: {st}")
    c.ok(rig.node.alive() and rig.gw.alive(), "a process died")


SCENARIOS = [
    ("happy path (JOIN, sealed DATA/ACK, JSON values, heartbeat, stats)", s_happy_path),
    ("ACK loss -> RETRY -> exactly-once publication", s_ack_loss),
    ("attacks: replay, bit-flip with valid CRC, forgery flood, replayed JOIN_REQ/JOIN_ACC", s_attacks),
    ("gateway restart -> automatic re-JOIN", s_gateway_restart),
    ("node restart -> new session, old-session frame rejected", s_node_restart),
    ("MQTT outage -> backpressure, no silent loss, ACK only after queueing", s_mqtt_outage),
    ("Modbus exception code + dead slave", s_modbus_faults),
    ("no false watchdog reset with long legitimate timeouts", s_no_false_watchdog),
    ("watchdog: Modbus task hang -> reset (exit 99) + reset reason reported", lambda c, r: s_watchdog_stall(c, r, "modbus", 0x01)),
    ("watchdog: uplink task hang -> reset (exit 99)", lambda c, r: s_watchdog_stall(c, r, "uplink", 0x02)),
    ("radio busy (AUX low): no blind TX, recovery, fault counter", s_radio_busy),
    ("E22 unavailable at boot: fail-stop and reboot", s_e22_failure),
    ("noisy channel: corrupted frames dropped, data intact", s_bit_errors),
]


def main():
    for b in (NODE_BIN, GW_BIN):
        if not b.exists():
            sys.exit(f"{b} missing: run `make sim-build`")
    only = sys.argv[1:]
    failed = 0
    t_all = time.time()
    for name, fn in SCENARIOS:
        if only and not any(o in name for o in only):
            continue
        c, rig = Checker(name), Rig()
        t0 = time.time()
        try:
            fn(c, rig)
        except Exception as e:  # noqa: BLE001
            c.fails.append(f"exception: {type(e).__name__}: {e}")
        finally:
            crashed = [p.role for p in (rig.node, rig.gw) if p and not p.alive() and p.proc.poll() not in (0, 98, 99, -9)]
            for p in (rig.node, rig.gw):
                if p and any(("ERROR: AddressSanitizer" in ln or "runtime error" in ln) for ln in p.text()):
                    c.fails.append(f"sanitizer report from {p.role}: " + next(ln for ln in p.text() if "ERROR: AddressSanitizer" in ln or "runtime error" in ln))
            if crashed:
                c.fails.append(f"process crashed: {crashed}")
            logs = {p.role: p.text()[-12:] for p in (rig.node, rig.gw) if p}
            rig.stop()
        status = "PASS" if not c.fails else "FAIL"
        print(f"[{status}] {name}  ({time.time() - t0:.1f}s)")
        for f in c.fails:
            print(f"        - {f}")
        if c.fails:
            failed += 1
            for role, ls in logs.items():
                print(f"        last {role} output:")
                for ln in ls:
                    print(f"          | {ln[:160]}")
    print(f"{len(SCENARIOS) if not only else 'selected'} scenario(s), {failed} failed, {time.time() - t_all:.0f}s")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
