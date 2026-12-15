# Executable system tests: the real firmware, run on the host

`make system-test` builds `firmware/node/src/main.cpp` and `firmware/gateway/src/main.cpp` **unchanged** (plus `lib/e22_ebyte`,
`lib/m2l_core`) as two ordinary processes with ASan/UBSan, against a host runtime (`tests/sim/sim_runtime.cpp`) that provides:
a time-warped clock (10×), FreeRTOS tasks/queues on pthreads, GPIO and UARTs, an **EBYTE E22 configuration-mode emulator**
(read / write / product-info commands), a **Modbus RTU slave emulator**, a **hardware-watchdog stand-in that really kills the
process** (exit 99), `NVIC_SystemReset`/`ESP.restart` (exit 98), an MQTT stand-in that prints every publish, and packet pipes to a
Python orchestrator (`tests/sim/run_system_tests.py`) that is the radio channel, the attacker, the fault injector and the judge.

## What it proves, and what it does not

| Proves (the compiled firmware logic) | Does **not** prove |
|---|---|
| JOIN, sealed DATA/ACK, retries, dedup, backpressure, restarts end to end | real RS485 timing, DE/RE, UART behaviour |
| exact register → JSON values (voltage 230.5, power 1488, energy 1234.56 with little-endian words, f32 12.5, …) | real E22 behaviour, AUX timing, air time (frames are delivered instantly here; see `tools/netsim.py`) |
| the watchdog really resets when a task hangs and does *not* on long legitimate waits | real IWDG/RTOS scheduling, interrupt latency |
| sanitizer-clean execution of the real sources under attack/fault load | stack sizes, heap fragmentation, flash/RAM footprint of the real targets |
| Modbus exception/timeout handling against an emulated slave | behaviour of real slaves (inter-character gaps, echo, noise) |

Everything here is **simulated execution**, not hardware evidence (see BENCHMARKS.md for the labelling rule).

## Scenarios (13, all passing)

| # | Scenario | Checks |
|---|---|---|
| 1 | happy path | JOIN, sealed frames, correct values for all 3 devices, RSSI byte equal to `0xA5` handled, heartbeat (`cfg_match`, `reset_reason`), every DATA frame ACKed, stats published, no duplicates |
| 2 | ACK loss | first 3 ACKs dropped → RETRY frames → frame published exactly once, `duplicates` counter ≥ 1, recovery |
| 3 | attacks | captured DATA replayed ×3, 300 bit-flipped copies **with valid CRC**, 300 forged frames, replayed JOIN_REQ and JOIN_ACC: nothing published, counters (`sec_replay`, `sec_auth`) register it, node is not forced to re-join |
| 4 | gateway restart | session table lost → node re-JOINs automatically, telemetry resumes, no duplicates |
| 5 | node restart | new session; a frame of the dead session is rejected (`sec_auth`) |
| 6 | MQTT outage (110 warped s) | gateway keeps running, queue fills (high-water 48), `backpressure` > 0, **every ACKed frame is eventually published**, `msgs_dropped` = 0, resumes after reconnect |
| 7 | Modbus faults | exception code 7 carried verbatim (`modbus_exception`), dead slave → `timeout`, healthy device unaffected |
| 8 | no false watchdog | all slaves dead (every poll waits for its timeouts) for 120 warped s: no reset, the IWDG is refreshed |
| 9, 10 | watchdog | Modbus / uplink task hung at t = 25 s → supervisor names the stalled task, **process reset (exit 99) at 25 < t < 75 s**; after a restart with the reset flag the heartbeat reports `reset_reason = 1` |
| 11 | radio busy | AUX low for 50 warped s: **no frame transmitted**, attempts skipped, recovery afterwards, `radio_faults` reported |
| 12 | E22 unavailable | configuration fails 5×, node reboots (exit 98) and never transmits |
| 13 | noisy channel (BER 4e-4) | corrupted frames dropped, all published values correct, no duplicates, channel errors counted |

## Bugs this harness found in the firmware (all fixed)

1. **Gateway stats were never published**: the 35-field JSON exceeded the 512-byte message buffer and was skipped silently. Now a
   dedicated 1 KB buffer, a 1.28 KB MQTT buffer, a compile-time check and a log line on overflow.
2. **Several samples of the same device in one frame** (backlog after a long retransmission) shared one sequence number and were
   indistinguishable. A frame is now one snapshot: at most one record per device; a repeat starts the next frame (no sample lost).
3. **Heartbeat drops were counted as telemetry drops** (`msgs_dropped`), hiding whether telemetry was lost. Separate `hb_dropped`.

## Is the suite able to fail? Mutation check

`make mutation-check` injects known bugs into the real sources, rebuilds, runs the relevant scenario and requires the suite to fail.
Result of the last run (8 mutations, all caught): replay protection removed · AEAD tag never compared · duplicate suppression
disabled · backpressure check removed (ACKed frames were never published) · hardware watchdog always refreshed · transmit while
AUX low · Modbus exception code mapped away. (A ninth mutation, accepting any ACK without matching it, is covered by the unit tests.)

## Soak

`make soak` runs 25 simulated minutes (≈ 600 frames, 900 telemetry messages) under sanitizers: no sanitizer report, no duplicate, no
wrong value, no drop, one session, queue high-water 3.

## Running

```bash
make system-test        # ~2 minutes, 13 scenarios
make system-test ARGS="watchdog attacks"   # only scenarios whose name contains one of the words
make soak               # 25 simulated minutes
make mutation-check     # several minutes; proves the tests can fail
```

Fault injection variables are documented at the top of `tests/sim/sim_runtime.cpp`.
