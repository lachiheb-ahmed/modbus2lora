# Design decisions

**Raw registers on air, interpretation on the gateway.** Names, units and scales cost bytes and change often; register
bytes are tiny and stable. The node ships `(slave, func, start, qty, status, data)` and stays unaware of semantics.

**One YAML, generated C tables.** Parsing YAML on an MCU is wasteful, and two hand-kept tables drift. `gen_config.py`
validates the file and emits a header consumed by both firmwares; the simulator reads the same file.

**Portable core, thin Arduino shells.** All protocol logic lives in `lib/m2l_core` (C99, no heap, no RTOS) so it is unit-tested
on the host under ASan/UBSan. The firmwares only glue UARTs, queues and timers around it.

**CRC-16/CCITT for LoRa frames, CRC-16/MODBUS for the bus.** Each follows the convention of its layer; both are
table-free to save flash.

**Application-level ACK instead of relying on the radio.** The E22 in transparent mode gives no delivery feedback. Explicit
ACK + sequence numbers + `RETRY` flag give at-least-once delivery with duplicate suppression at the gateway.

**Duty-cycle limiter in the library, not in the app.** The legal constraint is on airtime, so the limiter works on estimated
airtime with wrap-safe 32-bit time and is covered by tests (including counter wrap-around).

**Resynchronising decoder.** On a corrupted frame the decoder rescans buffered bytes rather than dropping the whole buffer,
so one bit error costs one frame, not two. Tested with a trailing RSSI byte equal to `0xA5`.

**Watchdog fed by a supervisor.** The IWDG is only reloaded when both the Modbus and uplink tasks reported progress within
the last second; a hung task triggers a reset instead of being masked by a healthy one.

**Telegraf + InfluxDB + Grafana.** A boring, replaceable stack: the contract is the MQTT JSON, so any consumer
(Node-RED, Home Assistant, a cloud IoT service) can replace it.

**Fixed-deadline polling.** Each device keeps a base deadline that advances by exactly one period per poll, so slow
polls do not shift the cadence; overrun cycles are skipped (not replayed) and counted. Replaying missed telemetry polls
would only create a burst of stale data.

**Drop-oldest on node queue overflow.** For continuous telemetry the latest sample is worth more than a stale one.
Drops are counted. Use a persistent buffer if every sample must survive (not implemented).

**Radio fail-stop.** A node or gateway never runs with an unconfigured radio: it retries, then reboots. A busy radio
(AUX low) skips the transmit attempt instead of writing blind, and duty budget is only consumed when the frame really goes out.

**Watchdog semantics.** Marks are atomic and accumulated by the supervisor. They detect hangs (every wait is bounded and
sliced), not functional failures: "no slave answers" or "no ACK" are reported as data and must not reboot the node.

**Review log.** An external review (Dec 2026) led to: frame/type/flags/status validation, ACK-after-validate, ACK queue,
atomic watchdog, fixed-deadline scheduler, drop-oldest policy, radio busy/failure policy, LRU node table, stricter
generator (address space, range overlap, strict integers, device cap), randomized + fuzz tests, extra Telegraf topics,
localhost-bound InfluxDB/Grafana. Deliberately not changed: bitmap replay window (stop-and-wait makes it redundant),
TDMA/MAC (out of scope for v1), Modbus inter-frame gap (already >= 2 ms, above the spec's 1.75 ms fixed minimum for
fast links), per-exception retry policy (future).

**Decision logic lives in the core.** ARQ, scheduling, duplicate suppression and the ACK queue are pure state machines
(time and randomness are inputs), so they run unchanged in the firmware, in unit tests and in a loss simulation. The
firmware only performs the I/O these machines ask for. This is also what makes the 'reliable delivery' claim testable
without hardware (while still not proving anything about the radio).

**Per-gateway MQTT identity.** Account name = gateway id, ACL by `%u` pattern: a compromised gateway can only publish
under its own prefix, and adding a gateway needs no ACL change.

**Session keys from a JOIN handshake instead of a persistent counter.** A node with only RAM cannot keep a monotonic counter across
reboots, and a reused (key, nonce) pair would break CCM. Deriving a fresh key per session from a node nonce and a gateway-RNG nonce
makes counters restart safely, kills old-session frames on restart, and needs no flash writes. Cost: one extra exchange after any
restart; the gateway's RAM session table is the single point of "forgetting" (nodes re-join automatically).

**Pending session promoted by the first authentic frame.** A replayed JOIN_REQ must not evict a working session (denial of service).

**ACK after queueing, backpressure instead of overwrite.** The old ring buffer silently discarded the oldest message. Now a frame that
cannot be queued is refused (no ACK) so the loss, if any, is at the node, counted, and visible; messages leave the queue only after a
successful publish.

**Watchdog from progress ages, not accumulated flags.** Health is recomputed from "time since last progress" per task every second;
there is no state that can carry a stale approval across windows. The marks are single 32-bit stores (no read-modify-write races).

**Exception codes are data, not protocol states.** Any Modbus exception 1..0xEF is carried verbatim, so the validator can never reject a
frame because a slave used an unusual code; transport errors live in a reserved range.

**Strict configuration.** Unknown keys, out-of-range values, string booleans and unrepresentable precisions are errors, because a
silently mis-parsed value (e.g. "false" becoming true, a 0.004 % duty cycle becoming 0) ends up in firmware.

**Simulation is labelled.** `netsim.py` exists to compare designs and show saturation, not to make claims; see BENCHMARKS.md.

**Known limitations.** Frames are authenticated only by CRC (no encryption/MAC yet, see roadmap); one node per channel is
assumed to be collision-light (random jitter, no TDMA); the node polls function codes 0x03/0x04 (write builders exist in
the core but are not wired to a downlink).
