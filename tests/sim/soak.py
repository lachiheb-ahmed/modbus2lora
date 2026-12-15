import os
import sys
import time

os.environ.setdefault("SIM_WARP", "20")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import run_system_tests as T

rig = T.Rig()
rig.start_gateway()
rig.start_node()
t0 = time.time()
rig.sleep_warped(1500)  # 25 simulated minutes
tel = rig.telemetry()
st = rig.stats()
frames = {p["seq"] for _, _, p in tel}
bad = [(d, p) for _, d, p in tel if not T.values_ok(d, p["values"])]
print(
    f"real {time.time() - t0:.0f}s | warped {rig.now():.0f}s | frames {len(frames)} | telemetry msgs {len(tel)} | bad values {len(bad)} | dups {len(T.no_duplicates(rig))}"
)
print("node alive:", rig.node.alive(), "gateway alive:", rig.gw.alive())
print("session established count:", sum("session established" in ln for ln in rig.node.text()))
print("sanitizer reports:", sum(("AddressSanitizer" in ln or "runtime error" in ln) for p in (rig.node, rig.gw) for ln in p.text()))
print(
    "gateway stats:",
    {
        k: st[k]
        for k in (
            "frames",
            "acks",
            "duplicates",
            "invalid",
            "sec_auth",
            "sec_replay",
            "backpressure",
            "msgs_dropped",
            "queue_hw",
            "published",
        )
    }
    if st
    else None,
)
hb = [p for _, tp, p in rig.pubs() if tp.endswith("/heartbeat")]
print("last heartbeat:", {k: hb[-1][k] for k in ("missed_polls", "tx_drops", "radio_faults", "wd_stalls", "queue_hw")} if hb else None)
rig.stop()
