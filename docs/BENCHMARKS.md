# Benchmarks and evidence ledger

Every figure anywhere in this repository is one of three kinds. Quote a figure without its label only if it is *measured*.

| Label | Meaning | Where it lives |
|---|---|---|
| **measured** | taken on real hardware, with the setup recorded below | this file (empty until someone fills it) |
| **simulated** | output of a model/simulation; reproducible with `make test` / `make netsim` | `NETWORK_SIMULATION.md`, README simulation table |
| **estimated** | computed from a formula (e.g. `m2l_airtime_ms`) | README airtime table |

## Current ledger

| Quantity | Value | Kind | Source |
|---|---|---|---|
| Frame airtime, 61-byte secured frame, 2.4 kbps / 9.6 kbps | 244 ms / 61 ms | estimated | `m2l_airtime_ms()` |
| Exactly-once processing under 30 %/30 % loss | 0 duplicates, 99.05 % delivered (theory 99.19 %) | simulated | `tests/test_logic.c` |
| 1 node, 30 s, 2.4 kbps airtime utilisation | ≈ 1.2 % (above a 1 % budget) | simulated | `NETWORK_SIMULATION.md` |
| Real firmware under 13 fault/attack scenarios, 25-minute soak | all pass; 0 sanitizer reports, 0 duplicates, 0 drops | simulated execution | `docs/SYSTEM_TESTS.md` |
| Core flash footprint, Cortex-M4 `-Os` (all modules incl. AES-CCM + sessions) | 6.9 KB (v1-only subset 3.4 KB), static RAM 0 (state lives in caller structs) | build measurement (not hardware) | `make cross-test` |
| Core test suites on x86-64, ARM32 LE, PPC32 BE | identical results, 0 failures | executed under qemu-user | `make cross-test` |
| libFuzzer, clean start | 3.6 M executions / 121 s, 0 crashes | executed | `make fuzz FUZZ_SECONDS=120` |
| Node task stacks (Cortex-M4, compiler frame sizes + estimated printf) | all tasks ≥ 25 % margin; supervisor stack raised 1 KB → 2 KB | build measurement + estimate | `make stack-report`, HARDWARE.md |
| Nodes supported | **not claimed** | - | needs measurement (section 3 below) |
| Range, RSSI, packet loss, ACK success, current, watchdog reset time, RS485 timing | **no data** | - | fill in below |

## 1. Setup (fill in)

| Item | Value |
|---|---|
| Node / gateway boards, E22 module revision | |
| Antennas, gain, cable loss | |
| Firmware commit, `devices.yaml` hash (`M2L_CONFIG_HASH`) | |
| Environment (indoor/outdoor, interference sources) | |
| Instruments | logic analyser on AUX/UART, power profiler, spectrum/SDR if available |

## 2. Airtime (measure AUX or UART-to-air on a logic analyser)

| Frame | Bytes | Air rate | Estimated | Measured |
|---|---|---|---|---|
| DATA (secured, 3 devices) | 61 | 2.4 kbps | 244 ms | |
| DATA (secured, 3 devices) | 61 | 9.6 kbps | 61 ms | |
| ACK (sealed) | 22 | 9.6 kbps | 29 ms | |
| JOIN_REQ / JOIN_ACC | 26 | 9.6 kbps | 32 ms | |

## 3. Link and network (run for >= 24 h per row; log `m2l/<gw>/stats`)

| Nodes | Distance / setting | RSSI (dBm) | PDR % | ACK success % | First-try % | Retries/frame | Collisions | Lat. avg / max | Airtime % |
|---|---|---|---|---|---|---|---|---|---|
| 1 | | | | | | | | | |
| 5 | | | | | | | | | |
| 10 | | | | | | | | | |
| 20 | | | | | | | | | |

## 4. Resilience tests (record date, firmware commit, result)

| Test | Expected | Result |
|---|---|---|
| Stop the Modbus task (e.g. breakpoint/loop) | IWDG reset within ~20 s + limit; `reset_reason = 1` in next heartbeat | |
| Stop the uplink task | same | |
| Long Modbus timeouts on all slaves | no false watchdog reset | |
| Unplug a slave | `timeout` status, polling of others continues, `missed_polls` stays low | |
| Slave sends exception code outside the common list | published as `modbus_exception` with the code | |
| Power-cycle the node | JOIN, new session, old-session frames rejected | |
| Power-cycle the gateway | nodes re-JOIN within ~2 frame periods, no duplicate telemetry | |
| Broker down 10 min / 30 min | `backpressure` rises, no ACK for refused frames, `msgs_dropped` stays 0, recovery after reconnect | |
| WiFi router reboot | MQTT state machine reconnects, radio task unaffected (ACK latency log) | |
| AUX held low (disconnect) | E22 busy attempts skipped, `radio_faults` rises, no blind TX | |
| E22 unplugged at boot | fail-stop + reboot loop with a clear message | |
| 72 h soak | free heap, counters, uptime, no unexplained resets | |

## 5. Current / power

| State | Current | Supply |
|---|---|---|
| Idle (RTOS, UARTs) | | |
| Modbus transaction | | |
| LoRa TX @ 22 dBm | | |
