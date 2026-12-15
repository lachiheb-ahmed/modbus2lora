#!/usr/bin/env python3
"""Worst-case task stack depth of the NODE firmware on Cortex-M4, from the compiler's own per-function frame sizes.

Compiles firmware/node/src/main.cpp and lib/m2l_core with arm-none-eabi-gcc -Os -fstack-usage against the host shim headers
(declarations only: nothing is linked), then sums the frames along the deepest call chain of every task and compares with the
stack the task is created with. LIMITS: library code (newlib vsnprintf, FreeRTOS context frame, interrupt frames) is not in
the .su files: vsnprintf is ESTIMATED (1400 B, conservative for newlib-nano without float) and a 25 % margin is demanded.
Inlined functions are folded into their callers. This is an engineering estimate, not a measurement on the board.
"""
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "arm", "su")
os.makedirs(OUT, exist_ok=True)
for f in glob.glob(os.path.join(OUT, "*")):
    os.remove(f)
cpu = ["-mcpu=cortex-m4", "-mthumb", "-mfloat-abi=hard", "-mfpu=fpv4-sp-d16", "-Os", "-fstack-usage"]
inc = [f"-I{ROOT}/tests/shim", f"-I{ROOT}/lib/m2l_core", f"-I{ROOT}/lib/e22_ebyte", f"-I{ROOT}/build/generated", f"-I{ROOT}/firmware/node/include"]
subprocess.check_call(["arm-none-eabi-g++", *cpu, "-std=gnu++17", "-fno-exceptions", "-fno-rtti", "-DSERIAL_RX_BUFFER_SIZE=256", *inc,
                       "-c", f"{ROOT}/firmware/node/src/main.cpp", "-o", f"{OUT}/node_main.o"])
for f in glob.glob(f"{ROOT}/lib/m2l_core/*.c"):
    subprocess.check_call(["arm-none-eabi-gcc", *cpu, "-std=c99", f"-I{ROOT}/lib/m2l_core", "-c", f, "-o", f"{OUT}/{os.path.basename(f)[:-2]}.o"])

su = {}
for f in glob.glob(os.path.join(OUT, "*.su")):
    for line in open(f):
        m = re.match(r".*?:\d+:\d+:(.*?)\t(\d+)\t(\w+)", line)
        if m:
            name = re.sub(r"\(.*", "", m.group(1)).split()[-1].split("::")[-1]
            su[name] = max(su.get(name, 0), int(m.group(2)))

PRINTF = 1400   # estimate, see module docstring
src = open(f"{ROOT}/firmware/node/src/main.cpp").read()
alloc = {}
for task, label in (("modbusTask", "modbus"), ("uplinkTask", "uplink"), ("supervisorTask", "wdog")):
    m = re.search(rf'xTaskCreate\({task}, "{label}", (\d+)', src)
    alloc[task] = int(m.group(1)) * 4
CHAINS = {
    "modbusTask / poll": ["modbusTask", "pollDevice", "rs485Transact", "m2l_mb_parse_response", "m2l_crc16_modbus"],
    "modbusTask / log": ["modbusTask", "logLine"],
    "uplinkTask / sealed DATA": ["uplinkTask", "sendData", "transmit", "m2l_sec_seal", "m2l_ccm_seal", "ccm_mac", "m2l_aes128_encrypt"],
    "uplinkTask / JOIN": ["uplinkTask", "joinSession", "transmit", "m2l_join_check_acc", "m2l_cmac", "m2l_aes128_encrypt"],
    "uplinkTask / open ACK": ["uplinkTask", "sendData", "transmit", "m2l_sec_open", "m2l_ccm_open", "ccm_mac", "m2l_aes128_encrypt"],
    "uplinkTask / log": ["uplinkTask", "sendData", "transmit", "logLine"],
    "supervisorTask / log": ["supervisorTask", "logLine"],
}
bad = 0
print(f"{'path':28} {'frames':>7} {'+printf':>8} {'allocated':>10} {'margin':>8}")
for k, chain in CHAINS.items():
    frames = sum(su.get(n, 0) for n in chain)
    extra = PRINTF if chain[-1] == "logLine" or "log" in k else 0
    if chain[-1] == "logLine":
        frames += 112   # logLine's local buffer (inlined, so it is not listed separately)
    a = alloc[chain[0]]
    margin = a - frames - extra
    ok = margin >= 0.25 * a
    bad += not ok
    print(f"{k:28} {frames:>7} {extra:>8} {a:>9}B {margin:>8}  {'OK' if ok else 'TOO TIGHT'}")
sys.exit(1 if bad else 0)
