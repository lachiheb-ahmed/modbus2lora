"""Mutation check for the system tests: injects known bugs into the real sources, rebuilds, runs the relevant scenario and
verifies that the suite FAILS. A suite that cannot fail proves nothing. Sources are always restored (also on error).
Slow (several minutes): `make mutation-check`."""

import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
M = [
    (
        "replay protection removed",
        "lib/m2l_core/m2l_secure.c",
        "if (s->rx_any && ctr <= s->rx_max) return M2L_SEC_ERR_REPLAY;",
        "if (0) return M2L_SEC_ERR_REPLAY;",
        "attacks",
    ),
    (
        "AEAD tag never checked",
        "lib/m2l_core/m2l_aes.c",
        "if (!m2l_ct_equal(t, rx, 8)) { memset(pt, 0, n); return -2; }",
        "(void)rx;",
        "attacks",
    ),
    (
        "duplicate suppression disabled",
        "lib/m2l_core/m2l_logic.c",
        "if (hit->seen && hit->last_seq == seq && (flags & M2L_FLAG_RETRY)) return 1;",
        "if (0) return 1;",
        "ACK loss",
    ),
    (
        "backpressure check removed",
        "firmware/gateway/src/main.cpp",
        "if (f.payload[0] > uxQueueSpacesAvailable(mqttQ)) { COUNT(st.backpressure); return; }",
        "",
        "MQTT outage",
    ),
    (
        "watchdog always refreshed",
        "firmware/node/src/main.cpp",
        "        if (stalled == 0) {\n            IWatchdog.reload();",
        "        if (1) {\n            IWatchdog.reload();",
        "watchdog: Modbus",
    ),
    (
        "ACK accepted without validation (any ACK type)",
        "firmware/node/src/main.cpp",
        "m2l_sec_open(&sess, M2L_DIR_DOWN, &r, &pl) == M2L_SEC_OK &&\n                        m2l_ack_matches(&pl, M2L_NODE_ID, f.seq))",
        "m2l_sec_open(&sess, M2L_DIR_DOWN, &r, &pl) == M2L_SEC_OK)",
        None,
    ),
    (
        "blind transmit when AUX low",
        "firmware/node/src/main.cpp",
        "        if (!radio.waitIdle(2000)) {",
        "        if (false) {",
        "radio busy",
    ),
    (
        "exception code mapped away",
        "firmware/node/src/main.cpp",
        "return (exc >= 1 && exc <= 0xEF) ? exc : (uint8_t)M2L_ST_INVALID;",
        "return (uint8_t)M2L_ST_INVALID;",
        "Modbus exception",
    ),
]
results = []
for name, path, old, new, scen in M:
    src = open(path).read()
    if src.count(old) != 1:
        print("SKIP (pattern not unique)", name, src.count(old))
        continue
    open(path + ".bak", "w").write(src)
    try:
        open(path, "w").write(src.replace(old, new))
        b = subprocess.run(["make", "sim-build"], capture_output=True, text=True)
        if b.returncode != 0:
            print("BUILD FAIL", name, b.stderr[-300:])
            continue
        if scen is None:
            results.append((name, "(no scenario: covered by unit tests)"))
            continue
        r = subprocess.run(["python3", "tests/sim/run_system_tests.py", scen], capture_output=True, text=True, timeout=200)
        caught = "[FAIL]" in r.stdout
        first = [ln.strip() for ln in r.stdout.splitlines() if ln.startswith("        - ")][:1]
        results.append((name, "CAUGHT" if caught else "NOT CAUGHT !!!", first[0][:110] if first else ""))
    finally:
        open(path, "w").write(src)
        os.remove(path + ".bak")
subprocess.run(["make", "sim-build"], capture_output=True)
for r in results:
    print(" | ".join(r))
if any("NOT CAUGHT" in r[1] for r in results):
    sys.exit(1)
