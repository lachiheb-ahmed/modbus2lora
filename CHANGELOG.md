# Changelog

## 2.0.0 - secure sessions, robust gateway, strict configuration (development release, not hardware-validated)
- **Protocol v2:** JOIN handshake, per-session keys, AES-128-CCM sealed DATA/HEARTBEAT/ACK, strictly increasing counters (replay protection),
  version range 1..2, diagnostic 22-byte heartbeat with register-map hash. Plaintext v1 kept for migration (`allow_legacy`).
- **Fixes (external review):** watchdog from progress ages with atomic marks (`m2l_wd`); full ACK validation (`m2l_ack_matches`); Modbus
  exception codes 1..0xEF carried verbatim (previously an unusual code made the gateway reject the whole frame); non-finite register
  values never published; duty-cycle extremes and 0 %/overflow handled; E22 driver with explicit errors, AUX checks, read-back
  verification and diagnostics; fuzz target independent of the build directory.
- **Gateway:** radio task and MQTT task separated; bounded work per pass; MQTT state machine; sized message queue with backpressure
  (frames refused rather than silently dropped), ACK after queueing; counters for every drop/refusal/security event.
- **Node:** per-device timing statistics, reset-reason reporting, task-health supervisor, rejoin logic.
- **Generator:** strict schema, C-type ranges, explicit booleans, finite floats, duty precision, config/register-map hashes, key
  generation (`gen_keys.py`), per-image key headers. A mutation test found and fixed a TypeError on list-valued fields.
- **Tests/CI:** ≈19 000 host checks, randomized + replay fuzzing, ruff, firmware type-check, docs check, fuzz smoke with artifacts.
- **Docs/tools:** PROTOCOL v2, SECURITY, ARCHITECTURE (state machines, sequences, config reference), MIGRATION, DEPLOYMENT,
  ROADMAP_V2 traceability, NETWORK_SIMULATION (multi-node, simulated), evidence ledger (BENCHMARKS).
- **Executable system tests** (`make system-test`): the unchanged firmware sources run as host processes with emulated E22/Modbus/MQTT and a
  real-killing watchdog; 13 scenarios; mutation check; soak. They found and fixed: gateway stats never published (JSON larger than its
  buffer), several samples of one device merged into one frame (now one record per device per frame), heartbeat drops mixed into the
  telemetry-drop counter (`hb_dropped`).
- **Cross-architecture + real fuzzing:** `make cross-test` (core compiled for Cortex-M4, tests run on ARM32-LE and PPC32-BE under qemu), a real
  libFuzzer campaign (3.6 M executions, 0 crashes), `make check-all` verified from a clean copy of the tree.
- **Stack budget:** `make stack-report` (Cortex-M4 frame sizes per task); found the supervisor task's 1 KB stack too small for its logging path → 2 KB.
- **`backend/init.sh` fixes:** `rand()` used `tr </dev/urandom | head -c`, which exits 141 (SIGPIPE) in any `x=$(rand N)` under
  `set -euo pipefail`, and being inside a `sed` argument a failure would have written an EMPTY password silently. Now a single-process CSPRNG
  helper (`backend/lib.sh`), one variable per secret, `umask 077` before `.env` exists, no secret printed, dependency checks. The same
  pipeline pattern in `tools/cross_test.sh` (`| grep -q`) was removed. New tests (`tests/test_shell.py`): strict-mode helper, `init.sh`
  end to end with a docker stub, `gen-certs.sh`; shellcheck in `make lint` and CI. Reported by a reviewer, reproduced, then fixed.
- **Breaking:** radio protocol (secure by default), strict config schema, MQTT account model, `m2l_frame_t.ver`. See docs/MIGRATION.md.

## 1.2.0 - testable firmware logic, TLS, ACLs
- Core: `m2l_logic` extracted from the firmware mains: fixed-deadline scheduler, gateway dedup table (LRU), ACK queue and
  the node's stop-and-wait ARQ state machine. Both firmwares use them.
- Tests: unit tests for each module and a lossy-channel simulation (exactly-once processing, delivery ratio vs theory,
  ACK-loss and gateway-reboot cases).
- `make firmware-syntax`: type-checks node, gateway (with and without TLS) and the E22 driver with g++ against Arduino/
  FreeRTOS/WiFi stand-ins and the real ArduinoJson header. Not a replacement for `pio run`.
- Optional TLS for MQTT: `backend/gen-certs.sh`, `docker-compose.tls.yml`, `MQTT_TLS` in the gateway (CA pinning, NTP wait).
- Per-gateway MQTT accounts with topic ACL (`pattern write m2l/%u/#`), read-only backend account.
- docs/DEPLOYMENT.md.

## 1.1.0 - review fixes
- Core: `m2l_frame_validate()` / `m2l_status_valid()` (type, flags, length, node, record rules); Python mirror.
- Gateway: ACK only after validation; ACK queue instead of silent drop; LRU node table; `unmapped/raw` carries node/seq/rssi/qty;
  socket timeout so a dead broker cannot stall the radio loop; radio fail-stop; new counters.
- Node: atomic task-watchdog; fixed-deadline scheduler with skipped-cycle accounting; drop-oldest queue policy; idle-check before
  duty consumption; radio fail-stop (retry then reboot).
- Generator: `start + count <= 65536`, range-overlap detection per slave/function, strict integer parsing, 32-device cap.
- Tests: randomized noise/frame recovery, parser robustness, validation parity C/Python; libFuzzer harness (`make fuzz`).
- Backend: Telegraf ingests error and gateway-stats topics; InfluxDB and Grafana bound to localhost.

## 1.0.0
- Portable C99 core: Modbus RTU master helpers, M2L v1 framing with resynchronising decoder, duty-cycle limiter.
- STM32 node firmware (FreeRTOS): per-device scheduling, retries, aggregation, ACK/retry, heartbeat, task watchdog.
- ESP32 gateway firmware: register mapping from the shared config, MQTT with last-will, offline ring buffer, duplicate filtering.
- YAML-driven configuration with validation and C header generation.
- Docker backend (Mosquitto, Telegraf, InfluxDB 2, Grafana) with provisioned dashboard.
- Hardware-free simulator and cross-language golden-vector tests.
