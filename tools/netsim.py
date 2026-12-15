#!/usr/bin/env python3
"""Discrete-event NETWORK simulation: N nodes (stop-and-wait ARQ, duty-cycle limiter) and one gateway (ACKs, dedup,
sessions, bounded MQTT queue with backpressure) sharing one pure-ALOHA LoRa channel.

EVERYTHING THIS PRODUCES IS SIMULATED. It models airtime with m2l.airtime_ms() (an estimate, not a measurement) and a
deliberately simple channel: two transmissions that overlap in time destroy each other (no capture effect, no carrier
sensing), plus an independent random loss probability. It does not model fading, interference, the E22's internal
buffering/timing or clock drift. Use it to compare designs and find qualitative limits, never as a performance claim.

Scenarios: --gw-restart-at S, --node-restart-at S, --mqtt-outage S:S (seconds).
"""
from __future__ import annotations

import argparse
import heapq
import random
import statistics
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import m2l  # noqa: E402

OVERHEAD = m2l.HDR_LEN + m2l.CRC_LEN
SEC = 12


@dataclass
class Tx:
    start: float
    end: float
    kind: str          # data | ack | join_req | join_acc
    node: int
    fid: int
    attempt: int = 0
    collided: bool = False


@dataclass
class Frame:
    fid: int
    created: float
    attempt: int = 0
    delivered_at: float | None = None
    confirmed: bool = False
    failed: bool = False
    tx_count: int = 0
    gen: int = 0       # node epoch (restart) that created it


@dataclass
class Node:
    nid: int
    credit: float = 0.0           # duty bucket, ms*10000
    last_refill: float = 0.0
    backlog: list = field(default_factory=list)
    cur: Frame | None = None
    has_session: bool = True
    joining: bool = False
    consecutive_fail: int = 0
    epoch: int = 0
    token: int = 0                # invalidates stale timers


class Sim:
    def __init__(self, nodes, period_s, hours, seed, air_rate=2400, payload=39, link_loss=0.02, duty_pct=1.0,
                 retries=3, gw_restart=None, node_restart=None, mqtt_outage=None, secure=True, records=3, qcap=48):
        self.rng = random.Random(seed)
        self.n, self.period, self.end_t = nodes, period_s * 1000.0, hours * 3600 * 1000.0
        self.air_rate, self.link_loss, self.retries = air_rate, link_loss, retries
        self.duty = duty_pct / 100.0
        self.data_len = payload + OVERHEAD + (SEC if secure else 0)
        self.ack_len = OVERHEAD + (SEC if secure else 0)
        self.join_len = OVERHEAD + m2l.JOIN_LEN
        self.window = 3600 * 1000.0
        self.q, self.seq = [], 0
        self.nodes = [Node(i + 1, credit=self.window * self.duty * 10000, last_refill=0.0) for i in range(nodes)]
        self.gw_credit, self.gw_last = self.window * self.duty * 10000, 0.0
        self.gw_sessions = {n.nid for n in self.nodes}
        self.last_seq = {}
        self.active: list[Tx] = []
        self.records, self.qcap, self.qlen, self.qlast, self.drain_rate = records, qcap, 0.0, 0.0, 0.02   # msgs per ms
        self.gw_restart, self.node_restart, self.mqtt_outage = gw_restart, node_restart, mqtt_outage
        self.m = dict(frames=0, delivered=0, confirmed=0, failed=0, dup_processed=0, tx=0, collided=0, lost_link=0,
                      acks_tx=0, acks_ok=0, retrans=0, airtime=0.0, duty_wait=0.0, backpressure=0, no_session=0,
                      joins=0, lat=[])
        self.processed = set()
        self.fid = 0

    # ---- event loop
    def at(self, t, fn, *a):
        self.seq += 1
        heapq.heappush(self.q, (t, self.seq, fn, a))

    def air(self, length):
        return float(m2l.airtime_ms(length, self.air_rate))

    def run(self):
        for n in self.nodes:
            self.at(self.rng.uniform(0, self.period), self.gen, n)
        if self.gw_restart:
            self.at(self.gw_restart * 1000.0, self.do_gw_restart)
        if self.node_restart:
            self.at(self.node_restart * 1000.0, self.do_node_restart, self.nodes[0])
        while self.q:
            t, _, fn, a = heapq.heappop(self.q)
            if t > self.end_t + 600000:
                break
            self.now = t
            fn(*a)
        return self.report()

    # ---- helpers
    def mqtt_ok(self, t):
        return not (self.mqtt_outage and self.mqtt_outage[0] * 1000.0 <= t < self.mqtt_outage[1] * 1000.0)

    def qdepth(self, t):
        if self.mqtt_ok(t):
            self.qlen = max(0.0, self.qlen - self.drain_rate * (t - self.qlast))
        self.qlast = t
        return self.qlen

    def refill(self, bucket_credit, last, t):
        return min(self.window * self.duty * 10000, bucket_credit + (t - last) * self.duty * 10000)

    def start_tx(self, t, kind, node, fid, attempt, length):
        dur = self.air(length)
        tx = Tx(t, t + dur, kind, node, fid, attempt)
        for o in self.active:
            if o.end > t:
                o.collided = tx.collided = True
        self.active = [o for o in self.active if o.end > t] + [tx]
        self.m["airtime"] += dur
        self.at(tx.end, self.tx_end, tx)
        return tx

    # ---- node side
    def gen(self, n):
        t = self.now
        if t < self.end_t:
            self.at(t + self.period + self.rng.uniform(-5000, 5000), self.gen, n)
            self.fid += 1
            f = Frame(self.fid, t, gen=n.epoch)
            self.m["frames"] += 1
            n.backlog.append(f)
            if n.cur is None and not n.joining:
                self.next_frame(n)

    def next_frame(self, n):
        if n.cur is not None or not n.backlog:
            return
        if not n.has_session:
            if not n.joining:
                n.joining = True
                n.token += 1
                self.node_tx(n, "join_req", Frame(-n.nid, self.now))
            return
        n.cur = n.backlog.pop(0)
        n.token += 1
        self.node_tx(n, "data", n.cur)

    def node_tx(self, n, kind, f):
        t = self.now
        length = {"data": self.data_len, "join_req": self.join_len}[kind]
        air = self.air(length)
        n.credit = self.refill(n.credit, n.last_refill, t)
        n.last_refill = t
        need = air * 10000
        if n.credit < need:                                   # duty cycle: wait for budget (never forever in practice)
            wait = (need - n.credit) / (self.duty * 10000)
            self.m["duty_wait"] += wait
            tok = n.token
            self.at(t + wait + 1, lambda: self.node_tx(n, kind, f) if n.token == tok else None)
            return
        n.credit -= need
        f.tx_count += 1 if kind == "data" else 0
        self.m["tx"] += 1
        if kind == "data" and f.attempt > 0:
            self.m["retrans"] += 1
        tx = self.start_tx(t, kind, n.nid, f.fid, f.attempt, length)
        tok = n.token
        timeout = tx.end + 2 * air + 1500 + self.rng.uniform(0, 500)
        self.at(timeout, self.ack_timeout, n, kind, f, tok)

    def ack_timeout(self, n, kind, f, tok):
        if n.token != tok:
            return
        f.attempt += 1
        if f.attempt > self.retries:
            n.token += 1
            if kind == "data":
                f.failed = True
                self.m["failed"] += 1
                n.cur = None
                n.consecutive_fail += 1
                if n.consecutive_fail >= 2:
                    n.has_session = False                      # assume the session is gone: rejoin
                    n.consecutive_fail = 0
            else:
                n.joining = False                              # join failed: try again later
                self.at(self.now + 5000 + self.rng.uniform(0, 5000), self.next_frame, n)
                return
            self.next_frame(n)
            return
        n.token += 1
        backoff = (500 + self.rng.uniform(0, 1500)) * f.attempt
        tok2 = n.token
        self.at(self.now + backoff, lambda: self.node_tx(n, kind, f) if n.token == tok2 else None)

    # ---- channel / gateway
    def tx_end(self, tx):
        t = tx.end
        if tx.collided:
            self.m["collided"] += 1
            return
        if self.rng.random() < self.link_loss:
            self.m["lost_link"] += 1
            return
        if tx.kind == "data":
            self.gw_data(tx, t)
        elif tx.kind == "join_req":
            self.m["joins"] += 1
            self.gw_ack(tx, t, "join_acc")
        elif tx.kind in ("ack", "join_acc"):
            self.node_rx(tx, t)

    def gw_data(self, tx, t):
        n = self.nodes[tx.node - 1]
        if tx.node not in self.gw_sessions:
            self.m["no_session"] += 1
            return
        f = n.cur if (n.cur and n.cur.fid == tx.fid) else None
        if self.qdepth(t) + self.records > self.qcap:          # backpressure: not accepted, not acknowledged
            self.m["backpressure"] += 1
            return
        dup = self.last_seq.get(tx.node) == tx.fid and tx.attempt > 0
        if not dup:
            self.last_seq[tx.node] = tx.fid
            if tx.fid in self.processed:
                self.m["dup_processed"] += 1
            self.processed.add(tx.fid)
            self.qlen += self.records
            self.m["delivered"] += 1
            created = f.created if f else None
            if f is not None and f.delivered_at is None:
                f.delivered_at = t
                self.m["lat"].append(t - created)
        self.gw_ack(tx, t, "ack")

    def gw_ack(self, tx, t, kind):
        length = self.ack_len if kind == "ack" else self.join_len
        air = self.air(length)
        start = t + 20
        self.gw_credit = self.refill(self.gw_credit, self.gw_last, start)
        self.gw_last = start
        need = air * 10000
        if self.gw_credit < need:
            start += (need - self.gw_credit) / (self.duty * 10000)
            self.gw_credit = need
        self.gw_credit -= need
        self.at(start, self._gw_send, kind, tx, length)

    def _gw_send(self, kind, rx_tx, length):
        self.m["acks_tx"] += 1
        self.start_tx(self.now, kind, rx_tx.node, rx_tx.fid, rx_tx.attempt, length)

    def node_rx(self, tx, t):
        n = self.nodes[tx.node - 1]
        if tx.kind == "join_acc":
            if n.joining:
                n.joining = False
                n.has_session = True
                self.gw_sessions.add(n.nid)
                n.token += 1
                self.next_frame(n)
            return
        f = n.cur
        if f is not None and f.fid == tx.fid and not f.confirmed:
            f.confirmed = True
            self.m["confirmed"] += 1
            self.m["acks_ok"] += 1
            n.consecutive_fail = 0
            n.token += 1
            n.cur = None
            self.next_frame(n)

    # ---- scenario events
    def do_gw_restart(self):
        self.gw_sessions.clear()
        self.last_seq.clear()

    def do_node_restart(self, n):
        n.token += 1
        if n.cur is not None:
            n.cur.failed = True
            self.m["failed"] += 1
        n.cur, n.backlog, n.has_session, n.joining, n.epoch = None, [], False, False, n.epoch + 1
        self.at(self.now + 3000, self.next_frame, n)

    def report(self):
        m, lat = self.m, self.m["lat"]
        gen = max(1, m["frames"])
        return {
            "nodes": self.n, "frames": m["frames"], "delivered_pct": 100.0 * m["delivered"] / gen,
            "confirmed_pct": 100.0 * m["confirmed"] / gen, "dup_processed": m["dup_processed"],
            "tx_per_frame": (m["tx"] / gen), "collision_pct": 100.0 * m["collided"] / max(1, m["tx"] + m["acks_tx"]),
            "ack_success_pct": 100.0 * m["acks_ok"] / max(1, m["delivered"]),
            "lat_avg_s": (statistics.mean(lat) / 1000 if lat else 0.0), "lat_max_s": (max(lat) / 1000 if lat else 0.0),
            "airtime_util_pct": 100.0 * m["airtime"] / self.end_t, "duty_wait_s": m["duty_wait"] / 1000,
            "backpressure": m["backpressure"], "no_session": m["no_session"], "joins": m["joins"],
            "backlog": sum(len(n.backlog) + (1 if n.cur else 0) for n in self.nodes),
        }


def fmt(r):
    return (f"{r['nodes']:>5} {r['frames']:>7} {r['delivered_pct']:>8.2f} {r['confirmed_pct']:>8.2f} {r['dup_processed']:>5} "
            f"{r['tx_per_frame']:>6.2f} {r['collision_pct']:>7.2f} {r['ack_success_pct']:>7.2f} {r['lat_avg_s']:>7.1f} "
            f"{r['lat_max_s']:>7.1f} {r['airtime_util_pct']:>7.2f} {r['duty_wait_s']:>8.0f} {r['backlog']:>7}")


HEADER = f"{'nodes':>5} {'frames':>7} {'deliv %':>8} {'confd %':>8} {'dups':>5} {'tx/fr':>6} {'coll %':>7} {'ack ok%':>7} {'lat avg':>7} {'lat max':>7} {'air %':>7} {'dutywait':>8} {'backlog':>7}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--nodes", type=int, nargs="+", default=[1, 5, 10, 20])
    ap.add_argument("--period", type=float, default=30.0, help="seconds between frames per node")
    ap.add_argument("--hours", type=float, default=6.0)
    ap.add_argument("--air-rate", type=int, default=2400)
    ap.add_argument("--payload", type=int, default=39, help="plaintext payload bytes per frame")
    ap.add_argument("--link-loss", type=float, default=0.02)
    ap.add_argument("--duty", type=float, default=1.0, help="duty cycle, percent")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--gw-restart-at", type=float)
    ap.add_argument("--node-restart-at", type=float)
    ap.add_argument("--mqtt-outage", help="START:END in seconds")
    a = ap.parse_args()
    outage = tuple(float(x) for x in a.mqtt_outage.split(":")) if a.mqtt_outage else None
    print("SIMULATED RESULTS (pure-ALOHA channel model, see module docstring)")
    print(f"period {a.period:g}s, {a.hours:g} h, air rate {a.air_rate}, payload {a.payload} B, link loss {a.link_loss:.0%}, duty {a.duty:g}%")
    print(HEADER)
    for n in a.nodes:
        print(fmt(Sim(n, a.period, a.hours, a.seed, a.air_rate, a.payload, a.link_loss, a.duty,
                      gw_restart=a.gw_restart_at, node_restart=a.node_restart_at, mqtt_outage=outage).run()))


if __name__ == "__main__":
    main()
