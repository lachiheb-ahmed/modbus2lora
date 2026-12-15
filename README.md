# modbus2lora

**Open-source Modbus RTU ⇄ LoRa telemetry system.** An STM32 *node* polls RS485 Modbus devices and sends the registers
over LoRa; an ESP32 *gateway* authenticates, decodes and publishes them as JSON to MQTT; a Docker stack stores and
visualises everything (Mosquitto → Telegraf → InfluxDB → Grafana).

[![CI](https://github.com/lachiheb-ahmed/modbus2lora/actions/workflows/ci.yml/badge.svg)](https://github.com/lachiheb-ahmed/modbus2lora/actions)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

> **Status: v2.0.0 development release, software-complete, not hardware-validated.**
> Everything below is labelled *tested* (automated, reproducible here), *simulated* (model output) or *pending hardware*.
> The full requirement-by-requirement status is in [docs/ROADMAP_V2.md](docs/ROADMAP_V2.md). Do not describe this project as
> "production-ready" or "industrial-grade" until the hardware items there are closed.

```mermaid
flowchart LR
  subgraph Field
    S1[Modbus RTU<br/>meters / sensors] -- RS485 --> N[Node<br/>STM32 + FreeRTOS<br/>+ EBYTE E22]
  end
  N -. "LoRa 868 MHz<br/>M2L v2: JOIN + AES-CCM frames + ACK" .-> G[Gateway<br/>ESP32 + E22<br/>radio task / MQTT task]
  G -- "WiFi, MQTT (TLS optional, per-gateway ACL)" --> B[(Mosquitto)]
  B --> T[Telegraf] --> I[(InfluxDB 2)] --> GR[Grafana]
```

## What it does, and how each claim is backed

| Concern | Implementation | Evidence |
|---|---|---|
| **Authenticated, encrypted radio link** | JOIN handshake derives a fresh session key (AES-CMAC KDF) from a per-node root key; DATA/HEARTBEAT/ACK are AES-128-CCM sealed; strictly increasing counters reject replays | *tested*: golden vectors vs. Python `cryptography`, every single-bit tamper rejected, replay / impersonation / restart / expiry / eviction scenarios, 200 k random frames never authenticate |
| **Reliable delivery** | Stop-and-wait ARQ with randomised backoff, per-attempt fresh counter, duplicate suppression, ACK only after the gateway can queue the whole frame (backpressure) | *tested* host state machines + *simulated* lossy channel: exactly-once processing in every scenario |
| **Duty-cycle** | Token-bucket limiter on node and gateway, never consumed before the radio is idle | *tested* incl. overflow/extreme inputs; airtime figures are an *estimate* |
| **Task health** | Per-task progress age checked afresh every second; the hardware watchdog is refreshed only if every task is within its limit | *tested* (stalled task, long legitimate waits, clock wrap); *pending hardware*: reset-on-stall measurement |
| **Gateway responsiveness** | Radio task never touches WiFi/MQTT; bounded work per pass; MQTT reconnect is its own state machine; queue sized for a worst-case frame | *type-checked* (`make firmware-syntax`); latency under outage *pending hardware* |
| **Config safety** | Strict YAML schema, C-type ranges, explicit booleans, finite floats, duty precision, register-map overlap, config + register-map hashes reported by the node | *tested*, plus 60 000 random mutations: only `ConfigError` ever raised |
| **Real firmware, executed** | `make system-test` runs the *unchanged* node and gateway sources as host processes (sanitizers, emulated E22/Modbus/MQTT, a real-killing watchdog) against attacks, ACK loss, restarts, MQTT outages, hangs and a noisy channel | *tested (simulated execution)*: 13 scenarios; the suite was shown able to fail by injecting 8 known bugs ([docs/SYSTEM_TESTS.md](docs/SYSTEM_TESTS.md)); it found 3 real firmware bugs |
| **Memory safety / portability** | Heap-free C99 core, sanitizers, randomized tests, fuzz harness | *tested*: ≈19 000 host checks; libFuzzer 3.6 M executions with 0 crashes; the same suites pass identically on x86-64, 32-bit ARM and **big-endian** 32-bit PowerPC (qemu); core = 6.9 KB flash on Cortex-M4 |

## Quick start without hardware (5 minutes)

```bash
git clone https://github.com/lachiheb-ahmed/modbus2lora && cd modbus2lora
pip install pyyaml paho-mqtt cryptography

make test                  # C core + ARQ/loss simulation + secure layer (sanitizers), fuzz replay, generator, Python
./backend/init.sh          # random secrets, MQTT accounts + per-gateway ACL (prints the simulator command)
make backend-up            # Mosquitto, Telegraf, InfluxDB, Grafana
python3 tools/simulate.py --user gw01 --password "<MQTT_GATEWAY_PASSWORD from backend/.env>"
make system-test           # the REAL node + gateway firmware as host processes, 13 fault/attack scenarios (~2 min)
make netsim                # multi-node network simulation -> docs/NETWORK_SIMULATION.md (SIMULATED)
```

Open <http://localhost:3000> → dashboard **modbus2lora - Overview**.

## With hardware

| Part | Node | Gateway |
|---|---|---|
| MCU | NUCLEO-F446RE (any STM32 with 2 UARTs; edit `board_config.h`) | ESP32 DevKit |
| Radio | EBYTE E22-900T22D (868 MHz variant) | EBYTE E22-900T22D |
| Bus | MAX485 / SN65HVD72 transceiver | – |

```bash
pip install platformio pyyaml
$EDITOR config/devices.yaml            # slaves, registers, scales, polling, LoRa settings
make keys                              # per-node root keys -> config/keys.yaml (git-ignored, mode 0600)
cp firmware/gateway/include/secrets.example.h firmware/gateway/include/secrets.h && $EDITOR $_
pio run -d firmware/node    -t upload
pio run -d firmware/gateway -t upload
```

Wiring and RF notes: [docs/HARDWARE.md](docs/HARDWARE.md). Upgrading from v1: [docs/MIGRATION.md](docs/MIGRATION.md).

## Choose polling interval and air rate from the airtime budget

A secured 39-byte payload (3 devices) is a 61-byte frame. 1 % duty cycle = 36 s of airtime per hour. *Estimates* from
`m2l_airtime_ms()` (payload + 12 bytes radio overhead):

| Air rate | Frame airtime | Max frames/hour at 1 % (before ACK/retries) |
|---|---|---|
| 2.4 kbps | 244 ms | 147 |
| 9.6 kbps | 61 ms | 590 |
| 62.5 kbps | 10 ms | 3600 |

The network simulation ([docs/NETWORK_SIMULATION.md](docs/NETWORK_SIMULATION.md), *simulated*) shows that one node polling every
30 s at 2.4 kbps already exceeds a 1 % budget, and that a pure-ALOHA channel saturates quickly with many nodes. The example
config therefore uses 9.6 kbps and 60 s. **No node-count limit is claimed**; measure on real hardware first.

## Configuration

One strict YAML file drives node, gateway and simulators (`config/devices.yaml`, reference in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#configuration-reference)).

```yaml
devices:
  - name: energy_meter          # becomes the MQTT topic segment
    slave: 1
    function: holding           # holding (0x03) | input (0x04)
    start: 0
    interval_s: 60
    registers:
      - {name: voltage, offset: 0, type: u16, scale: 0.1,  unit: V}
      - {name: power,   offset: 2, type: s32, scale: 1,    unit: W}
      - {name: energy,  offset: 4, type: u32, scale: 0.01, unit: kWh, word_order: little}
```

## MQTT topics

| Topic | Payload |
|---|---|
| `m2l/<gw>/<node>/<device>/telemetry` | `{"node":1,"seq":42,"rssi":-97,"values":{"voltage":231.4,...}}` |
| `m2l/<gw>/<node>/<device>/error` | `{"status":240,"reason":"timeout","seq":42}`; `reason` is `modbus_exception` for slave exception codes 1..0xEF |
| `m2l/<gw>/<node>/heartbeat` | uptime, counters, `reset_reason`, `missed_polls`, `queue_hw`, `cfg_match` (v2 nodes) |
| `m2l/<gw>/status` | `online` / `offline` (retained, last-will) |
| `m2l/<gw>/stats` | gateway counters every 60 s: drops, backpressure, security events, queue depth, E22 faults |

## Delivery guarantees, stated precisely

The node's ACK means *"the gateway authenticated the frame, accepted it, and queued every resulting MQTT message"*. It does
**not** mean the broker or the database received it. If the gateway's MQTT queue is full (48 messages, RAM only) it refuses the
frame (no ACK, backpressure) and the node retries; after its retries a node drops the frame and counts it. A broker outage
longer than the queue can absorb (about 1.5 min at 10 nodes / 60 s in simulation) therefore loses data at the node, *counted
and reported, never silent*. See [docs/PROTOCOL.md](docs/PROTOCOL.md#delivery-semantics). A flash-backed queue is on the roadmap.

## Security summary

Radio: per-node 128-bit keys, per-session keys, AES-CCM, replay protection ([docs/SECURITY.md](docs/SECURITY.md)). MQTT: optional TLS
with a private CA, one account per gateway restricted by ACL to its own prefix, read-only backend account. **Not yet done:** secure
boot / firmware signing, key storage in protected flash, forward secrecy, a hardware RNG for the node nonce (the gateway's RNG
supplies session freshness). Keys live in flash as plain constants: use the MCU's read-out protection for anything serious.

## Repository layout

```
lib/m2l_core/     portable C99 core: modbus, framing, sessions/AES-CCM, ARQ/scheduler/dedup/watchdog logic, duty cycle
lib/e22_ebyte/    EBYTE E22 configurator (Arduino): explicit errors, AUX checks, read-back verification, diagnostics
firmware/node/    STM32 + FreeRTOS node       firmware/gateway/  ESP32 gateway (radio task + MQTT task)
config/           devices.yaml (strict schema), keys.yaml (generated, secret, git-ignored)
tools/            gen_config.py, gen_keys.py, m2l.py + m2l_secure.py (reference codec), simulate.py, netsim.py
backend/          docker-compose stack (+ TLS override), ACL, Grafana dashboard
tests/            C unit/scenario tests, Python tests, golden vectors, fuzz harness + corpus + regression dir
docs/             PROTOCOL, ARCHITECTURE, SECURITY, HARDWARE, DEPLOYMENT, MIGRATION, ROADMAP_V2, SYSTEM_TESTS, NETWORK_SIMULATION, BENCHMARKS, DECISIONS
```

## Known limitations (read before relying on it)

- Not validated on hardware: RS485 timing/DE-RE, E22 behaviour, watchdog reset, real range/airtime/current are all *pending* ([BENCHMARKS.md](docs/BENCHMARKS.md) is a template).
- No MAC layer: random jitter + ACK backoff only (pure ALOHA). Plan airtime budgets; see the simulation.
- Delay attacks (an attacker holding a frame back and delivering it later) are not prevented by the counter scheme.
- Plaintext v1 mode exists only for migration (`security.mode: legacy` + `gateway.allow_legacy: true`) and is unauthenticated.
- Firmware images contain the node root key; no secure boot or signed updates.

## License

MIT © Ahmed Lachiheb
