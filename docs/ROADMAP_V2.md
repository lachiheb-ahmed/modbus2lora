# v2.0.0 requirement traceability

Source: the *Modbus2LoRa v2.0.0 Engineering Remediation & Development Roadmap* (external review, sections 2-17). Legend:
**Done** = implemented and verified by the named automated test here; **Done (HW pending)** = implemented, host-verified, but the
acceptance criterion needs real hardware; **Partial** = part of it is done (stated); **Pending** = needs hardware/infrastructure not
available during development; **Not done** = not implemented. Nothing below is claimed as hardware-validated.

## 2. Critical

| § | Requirement | Status | Evidence / what remains |
|---|---|---|---|
| 2.1 | Watchdog: no accumulated stale flags, per-window health, long-op tolerance, diagnostics, reset reason | **Done (HW pending)** | `m2l_wd` (age-based, per-task limits), unit tests (stalled task detected while others run, no false positive over 10 min, clock wrap). **System tests on the real firmware source:** Modbus / uplink task hang → process reset (exit 99), no reset with all slaves dead (long legitimate timeouts), reset reason reported in the next heartbeat. *Pending:* the same on the real board (real IWDG/RTOS). |
| 2.2 | ACK full validation | **Done** | `m2l_ack_matches` + authenticated open; tests: empty ACK ok, payload/flags/version/node/seq mismatches rejected; forged and replayed ACKs rejected (`test_core`, `test_secure`). No NACK exists in the protocol (documented). |
| 2.3 | Gateway: radio independent of MQTT, queue, ACK priority, bounded work, reconnect state machine, overflow policy | **Done (HW pending)** | Two tasks, `mqttQ` (static-asserted ≥ one worst-case frame), peek/publish/pop, backpressure, 128-byte budget per pass, counters. Type-checked (`make firmware-syntax`); backpressure semantics simulated (`NETWORK_SIMULATION.md`). System test of the real gateway source: 110 s MQTT outage → backpressure, every ACKed frame eventually published, `msgs_dropped` = 0, radio task keeps running. *Pending:* measured ACK latency during a real MQTT outage on the ESP32. |
| 2.4 | Fuzz CI directory/clean checkout/artifacts | **Done** | `make fuzz` creates its dirs and is independent; fixed seed, bounded time, artifacts in `build/fuzz-artifacts`, uploaded by CI on failure; `make fuzz-replay` (no clang) is part of `make test`. **Run for real from a clean state with clang 18 + libFuzzer + ASan/UBSan: 3.6 million executions in 121 s, no crash** (extended multi-hour campaigns still pending). |

## 3. Protocol

| § | Requirement | Status | Evidence / what remains |
|---|---|---|---|
| 3.1 | Session / boot ID, expiry, wraparound, restart behaviour | **Done** | JOIN-derived session keys (`m2l_secure`), pending/active sessions, 24 h idle expiry, node 12 h renewal, counter exhaustion → JOIN; tests for node restart, gateway restart, expiry, old-session frames rejected, seq wrap 65535→0. |
| 3.2 | Session-aware duplicate suppression, lifetime, restart tests | **Done** | `m2l_dedup_forget` on promotion; stop-and-wait rationale; restart scenarios in `test_secure.c`, `test_logic.c` (gateway reboot sim), `netsim` (0 duplicates processed in every run). Persistent dedup deliberately not implemented (documented). |
| 3.3 | ACK semantics documented, MQTT failure behaviour, no overstated guarantees | **Done** | `PROTOCOL.md#delivery-semantics`; ACK after stage 4 with backpressure; README states the limits. End-to-end ACK: **Not done** (needs persistent queue). |
| 3.4 | Frame validation, malformed/truncated/concatenated/corrupted-then-valid, overflow | **Done** | `m2l_frame_validate`, decoder tests, randomized 400-frame recovery, fuzz replay. (`NULL` payload pointers cannot occur: the payload is an in-struct array; `NULL` frame pointers are rejected.) |
| 3.5 | Versioning rules and tests | **Done** | accepted range 1..2, forged-version test, compatibility matrix in `ARCHITECTURE.md`, migration guide. |

## 4. Modbus RTU

| § | Requirement | Status | Evidence / what remains |
|---|---|---|---|
| 4.1 | Exception codes preserved, transport errors separate | **Done** | status 1..0xEF verbatim, 0xF0-0xF2 local; test over every code; `m2l_status_str` names unknown codes. |
| 4.2 | RS485 partial/delayed/malformed/unexpected/stale responses; flush; DE/RE timing | **Partial (HW pending)** | Classification in `pollDevice`, parser tested with random bytes and CRC-valid garbage; the real transaction code is exercised against a Modbus slave emulator (exception code, dead slave, long timeouts). Real UART timing, DE/RE turnaround and noisy-bus behaviour: **hardware pending**. |
| 4.3 | Polling overruns, slow slaves, statistics, counters | **Done / Partial** | `m2l_sched` (fixed deadlines, skipped cycles counted), per-device timing stats logged every 5 min, `missed_polls` in heartbeat. Polling is sequential: one slow slave delays the others by at most its own worst case (`timeout × (retries+1)`) per cycle; not parallel. |
| 4.4 | Device config validation | **Done** | slave 1..247, ranges, qty, function, timeouts/retries, overlap per slave+function. Several devices may share a slave id with different ranges (intended). |

## 5. E22 driver

| § | Requirement | Status | Evidence / what remains |
|---|---|---|---|
| 5.1 | Check every AUX timeout, explicit errors, recovery | **Done (host-executed)** | `E22Err`, every `waitIdle` checked, module returned to normal mode on every error path, fail-stop + reboot policy. The real driver runs against an E22 command emulator in the system tests (write → read-back verify; no response → 5 retries → reboot, no TX; AUX low → no blind TX). Real module behaviour: hardware pending. |
| 5.2 | Read-back verification, UART errors, avoid flash writes, version | **Done (HW pending)** | read-compare-write-verify; best-effort product-info read (layout not verified against a datasheet: stored raw). |
| 5.3 | Diagnostics | **Done** | `E22Diag` (AUX timeouts, config failures, bad responses, mismatches, flash writes) published in gateway stats; node `radio_faults`. UART framing errors are not observable through the Arduino API. |

## 6. Gateway buffers

| § | Requirement | Status | Evidence / what remains |
|---|---|---|---|
| 6.1 | Queue sized for worst-case expansion, high-water, drops, no silent overwrite, recovery | **Done** | 48-message FreeRTOS queue ≥ 33 + 2 (static_assert), `queue_hw`, `msgs_dropped`, `backpressure`; drains after reconnect. RAM only. |
| 6.2 | ACK queue capacity, priority, saturation measure | **Partial** | 4 entries, JOIN_ACC before ACK, `ack_dropped` counter; saturation under many nodes not measured on hardware. |
| 6.3 | Node table configurable, LRU, expiry, occupancy | **Partial** | `M2L_DEDUP_NODES`, `M2L_GW_SESSIONS` overridable at compile time; LRU + 24 h expiry tested; eviction counter published; occupancy gauge not exported. |

## 7. Configuration generator: **Done**

Numeric boundaries per C type, explicit booleans, NaN/Inf rejection, duty precision (min 0.01 %, representable only), strict schema with
unknown-key rejection and cross-field checks, deterministic output, config/register-map hashes with a runtime check (`cfg_match`).
Tests: `StrictSchema` (incl. 60 000-mutation run in development; a 3 000-mutation version runs in `make test`).

## 8. Portable C core

| § | Status | Notes |
|---|---|---|
| 8.1 memory safety | **Done (tested)** | sanitizers, randomized tests, fuzz replay; no formal external audit. |
| 8.2 floating point | **Done** | binary32 asserted at compile time, NaN/Inf/-0 tested, endianness-independent assembly. **Whole C suites (≈19 000 checks incl. AES-CCM golden vectors) pass identically on x86-64, 32-bit ARM little-endian and 32-bit PowerPC big-endian (qemu-user)**; `make cross-test`. The core compiles clean for Cortex-M4 (`-Werror -Wpedantic`). Not run: 8/16-bit targets, non-IEEE FPUs. |
| 8.3 API consistency | **Partial** | return-code conventions are documented per module header; not unified across modules. |
| 8.4 duty cycle | **Done** | zero/overflow/clamp/wrap tests; estimate vs. measurement stated in the header. |

## 9. Security

| § | Status | Notes |
|---|---|---|
| 9.1 / 9.2 authentication, encryption, session, counter, replay, per-node keys, nonce | **Done** | `SECURITY.md`. Key storage is plain flash (RDP recommended); rotation is manual. |
| 9.3 MQTT | **Done (not tested against a broker)** | TLS override, ACL, per-gateway credentials. |
| 9.4 firmware integrity | **Not done** | evaluated in `SECURITY.md`. |
| 9.5 security tests | **Partial** | protocol-level tests done; MQTT unauthorized-access / topic escalation tests pending (need a broker). |

## 10. MAC / scalability

| § | Status | Notes |
|---|---|---|
| 10.1 collision management | **Not done (evaluated)** | randomized backoff only. `NETWORK_SIMULATION.md` shows the ALOHA collapse and quantifies the mitigation by air rate/period. TDMA/gateway scheduling/adaptive intervals not implemented. |
| 10.2 ACK capacity | **Simulated** | included in the simulation (ACK airtime, collisions, gateway duty). |
| 10.3 network load 1/5/10/20 | **Simulated only** | no hardware measurement; **no maximum node count is claimed**. |

## 11. Python tools

11.1 **Done** (golden vectors C↔Python incl. secure layer, randomized round trips, malformed frames; no automatic C-vs-Python random differential run beyond the shared vectors). 11.2 **Done** (`netsim.py`: ACK loss/delay, retries, node/gateway restart, MQTT outage + backpressure, multi-node, collisions, duty waiting; clearly labelled simulated). 11.3 **Partial** (`pio_gen.py` error handling and key generation done; library versions pinned; PlatformIO platform versions not pinned).

## 12. Backend

12.1 **Done** (TLS, ACL, separate credentials, `.env` secrets; `init.sh` and `gen-certs.sh` tested end to end with a docker stub, shellcheck-clean; not tested against a live broker). 12.2 **Partial** (all gateway topics ingested; reconnect/malformed-JSON behaviour not tested against a running Telegraf). 12.3 **Partial** (retention set, tag cardinality note and backup in `DEPLOYMENT.md`; restore procedure untested). 12.4 **Partial** (last seen/online, RSSI, drops, security events, queue, node diagnostics; PDR/ACK-success-rate and duty-utilization panels not built).

## 13. Testing and CI/CD

13.1 **Done**. 13.2 **Partial** (harness covers decoder, encoder round trip, validate, payload, register, Modbus parser, secure open/join; Python generator mutation test; one 2-minute libFuzzer run done, extended campaigns **pending**). 13.3 **Done at host level**: the real node and gateway sources run as processes against an orchestrated channel (13 scenarios, sanitizers, 25-minute soak, mutation check proving the suite can fail; `SYSTEM_TESTS.md`). 13.4 **Pending** (real hardware-in-the-loop: UART, RS485, E22, AUX timing). 13.5 **Done**: C build + sanitizers, unit tests, Python tests, ruff lint, fuzz smoke + replay, config validation, generated-header consistency, firmware builds, firmware type-check, docker config validation, docs check, clean independent jobs.

## Verified without hardware since the first matrix (details in SYSTEM_TESTS.md, HARDWARE.md, BENCHMARKS.md)

Real firmware sources executed as host processes (13 scenarios, soak, mutation check); backend contract check (the JSON the firmware publishes
matches what Telegraf extracts, both directions); libFuzzer 3.6 M executions; core test suites identical on x86-64 / ARM32-LE / PPC32-BE;
Cortex-M4 compile + footprint; node stack budget. Bugs found this way and fixed: stats message never published, merged same-device samples,
heartbeat drops hidden in telemetry-drop counter, supervisor stack too small.

## 14-15. RF/regulatory, power and reliability: **Pending hardware**

Checklist and templates: `HARDWARE.md`, `BENCHMARKS.md`. Counters (reset reason, uptime, errors, queue, watchdog, recovery) are in place so the long-duration tests can be run and logged.

## 16. Documentation

Updated: README, PROTOCOL, HARDWARE, DECISIONS, BENCHMARKS, CHANGELOG, CONTRIBUTING. Added: ARCHITECTURE (diagrams, state machines, sequence, error codes, configuration reference, compatibility matrix), SECURITY, DEPLOYMENT, MIGRATION, NETWORK_SIMULATION. *Pending:* hardware test results, troubleshooting guide with field experience.

## 17. Release acceptance

| Requirement | Acceptance | Status |
|---|---|---|
| Watchdog | detects stalled required tasks | host-verified; **hardware pending** |
| ACK | full validation | **met** |
| Frame decoder | no memory-safety errors | **met** (sanitizers, libFuzzer 3.6 M execs, randomized, real firmware under attack); extended fuzzing pending |
| Modbus | handles valid exceptions | **met** |
| RS485 | delayed and partial responses | code present; **hardware pending** |
| E22 | documented state transitions | code present; **hardware pending** |
| Gateway | LoRa independent of MQTT blocking | architecture met; **timing pending hardware** |
| MQTT | explicit buffering and loss policy | **met** |
| Duplicate detection | session-aware | **met** |
| Replay protection | cryptographically enforced | **met** |
| Configuration | strict validation | **met** |
| C core | sanitizer-clean | **met** |
| Python | C/Python protocol compatibility | **met** (golden vectors) |
| Fuzzing | no unresolved reproducible crashes | none found: 3.6 M libFuzzer executions + 30 k mutation replays; multi-hour campaign **pending** |
| CI | clean-checkout success | `make check-all` verified from a clean copy of the tree (all hardware-free checks); the GitHub workflow itself has **not run yet** |
| RF | actual airtime measurements | **pending** |
| Multi-node | measured scalability | **pending** (simulation only) |
| Documentation | updated and consistent | **met**; `make docs-check` verifies links |

**v2.0.0 must not be called production-ready until every "pending" row is closed with evidence.**
