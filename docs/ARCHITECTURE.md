# Architecture

## Components

```mermaid
flowchart TB
  subgraph Node["Node (STM32 + FreeRTOS)"]
    MT[modbus_task<br/>fixed-deadline scheduler] -->|sample queue, drop-oldest| UT[uplink_task<br/>aggregation + ARQ + session]
    SUP[supervisor<br/>task-health check] -.refresh IWDG only if all healthy.-> MT
    SUP -.-> UT
  end
  subgraph GW["Gateway (ESP32)"]
    RT[radio_task core 1<br/>decode, open, validate, dedup, ACK] -->|mqttQ 48 msgs| QT[mqtt_task core 0<br/>WiFi/NTP/MQTT state machine]
    SUPG[loop supervisor] -.restart on stall.-> RT
  end
  UT == "LoRa (E22) M2L v2" ==> RT
  QT --> MQTT[(Mosquitto)]
```

All decisions live in `lib/m2l_core` (pure functions/state machines, time and randomness as inputs) and are unit-tested on the host;
the firmware performs the I/O they request: `m2l_sched` (polling), `m2l_arq` (retransmission), `m2l_dedup`, `m2l_ackq`,
`m2l_wd` (task health), `m2l_secure` (sessions), `m2l_duty`.

## Node state machine (uplink task)

```mermaid
stateDiagram-v2
    [*] --> Boot
    Boot --> RadioInit: configure E22 (read-compare-write-verify)
    RadioInit --> Boot: failed 5x -> reboot (fail-stop)
    RadioInit --> NoSession: ok
    NoSession --> Joining: JOIN_REQ (ARQ)
    Joining --> NoSession: retries exhausted, wait 5-10 s
    Joining --> Idle: JOIN_ACC verified
    Idle --> Aggregating: sample available
    Aggregating --> Sending: window elapsed / frame full
    Sending --> Idle: ACK (authenticated, matching seq)
    Sending --> Idle: retries exhausted (frame dropped, counted)
    Idle --> NoSession: 2 consecutive failures / 12 h / counter near exhaustion
    Idle --> Idle: heartbeat every heartbeat_s
```

## Gateway state machines

```mermaid
stateDiagram-v2
    [*] --> WIFI
    WIFI --> TIME: associated (TLS builds)
    WIFI --> CONNECT: associated (plain)
    TIME --> CONNECT: clock valid
    CONNECT --> RUN: broker connected (blocks <= 2 s, own task)
    CONNECT --> CONNECT: backoff 1..30 s
    RUN --> WIFI: connection lost
    RUN --> RUN: peek -> publish -> pop (message kept until published)
```

Radio task, per received frame: `decode → (v2) open/join → validate → backpressure check → dedup → queue ACK → queue messages`.

## DATA / ACK sequence

```mermaid
sequenceDiagram
    participant N as Node
    participant G as Gateway radio task
    participant Q as mqttQ
    participant M as MQTT task / broker
    N->>G: DATA seq=7 ACK_REQ (sealed, ctr=12)
    G->>G: open (auth + replay), validate
    G->>Q: all records fit? -> enqueue messages
    G-->>N: ACK seq=7 (sealed, ctr=5)
    Q->>M: peek, publish, pop
```

## RETRY sequence (ACK lost)

```mermaid
sequenceDiagram
    participant N as Node
    participant G as Gateway
    N->>G: DATA seq=7 ACK_REQ (ctr=12)
    G-->>N: ACK seq=7 (lost)
    Note over N: ACK timeout, randomised backoff
    N->>G: DATA seq=7 ACK_REQ|RETRY (ctr=13)
    G->>G: authentic, fresh counter; dedup: same seq + RETRY -> duplicate
    G-->>N: ACK seq=7 (no second processing)
```

Backpressure variant: if `mqttQ` cannot take the frame's records, the gateway sends **no ACK** and does not record the frame as
seen; the node retries after its backoff and eventually drops the frame (counted).

## Error code reference

| Where | Code | Meaning |
|---|---|---|
| record `status` | 0 | OK |
| record `status` | 0x01..0xEF | Modbus exception code from the slave, verbatim (1 illegal function, 2 illegal address, 3 illegal value, 4 device failure, 5 acknowledge, 6 busy, 8 parity, 0x0A/0x0B gateway errors) |
| record `status` | 0xF0 / 0xF1 / 0xF2 | timeout / CRC error / invalid response (wrong slave or function, bad length, overflow) |
| `m2l_frame_validate` | -1..-6 | bad node, type, flags, length, payload, version |
| `m2l_sec_*` | -1..-7 | arg, version/type, length, **auth**, **replay**, counter exhausted, no session |
| E22 driver | `E22Err` | AUX timeout (config/normal), no/bad response, write failed, verify mismatch, invalid config |

Gateway counters (`m2l/<gw>/stats`): `frames, invalid, legacy_rejected, unknown_node, sec_auth, sec_replay, sec_state,
join_requests, join_accepts, sessions_promoted, session_evictions, session_expired, duplicates, backpressure, msgs_dropped, hb_dropped,
nonfinite, cfg_mismatch, published, publish_fail, queue_depth, queue_hw, acks, ack_send_fail, ack_dropped, crc_errors,
bad_headers, e22_aux_timeouts, e22_config_failures`.

## Configuration reference

Strict schema: unknown keys are errors. Ranges are enforced against the destination C types.

| Key | Default | Range / values |
|---|---|---|
| `config_version` | 2 | must be 2 |
| `gateway.id` | `gw01` | `[A-Za-z0-9_-]{1,32}` (also the MQTT account name) |
| `gateway.allow_legacy` | false | true/false (accept plaintext v1 frames) |
| `node.id` | 1 | 1..65534 |
| `node.poll_interval_s` | 30 | 1..2 592 000 |
| `node.jitter_s` | 5 | 0..3600 |
| `node.heartbeat_s` | 600 | 10..2 592 000 |
| `node.aggregation_window_ms` | 2000 | 0..60 000 |
| `node.ack` | true | true/false (explicit; the string "false" is false) |
| `node.tx_retries` | 3 | 0..10 |
| `node.security.mode` | `secure` | `secure` (needs keys) / `legacy` (needs `allow_legacy`) |
| `modbus.baud` | 9600 | 1200 … 115200 (standard set) |
| `modbus.parity`, `stop_bits` | N, 1 | N/E/O, 1/2 |
| `modbus.timeout_ms`, `retries` | 500, 2 | 50..10 000, 0..10 |
| `lora.air_rate` | 2400 | 2400, 4800, 9600, 19200, 38400, 62500 |
| `lora.channel` | 18 | 0..80 (850.125 + CH MHz) |
| `lora.power_dbm` | 22 | 22, 17, 13, 10 |
| `lora.duty_cycle_pct` | 1.0 | 0.01..100, multiples of 0.01 |
| `devices` | – | 1..32; `name` `[A-Za-z0-9_-]{1,32}`, `slave` 1..247, `function` holding/input, `start` 0..65535, `count` ≤ 125, `start+count ≤ 65536`, `interval_s` 1..2 592 000, no overlapping ranges per slave+function, a device's record must fit one frame (188 payload bytes in secure mode) |
| register | – | `name`, `offset` 0..124, `type` u16/s16/u32/s32/f32, finite non-zero `scale`, finite `bias` (|x| ≤ 1e12), `unit` ≤ 15 bytes, `word_order` big/little |

The generator emits `M2L_CONFIG_HASH` (everything) and `M2L_REGMAP_HASH` (register mapping only, CRC-32 of the canonical map).
The node reports `regmap_hash` in its diagnostic heartbeat; the gateway publishes `cfg_match`.

## Compatibility matrix

| Node firmware | Gateway v1.x | Gateway v2.0 (`allow_legacy: false`) | Gateway v2.0 (`allow_legacy: true`) |
|---|---|---|---|
| v1.x (plaintext) | works | **frames dropped** (`legacy_rejected`) | works (unauthenticated) |
| v2.0 secure | **frames dropped** | works | works |
| v2.0 `legacy` mode | works | dropped | works |

Both ends must be built from the same `devices.yaml` (check `cfg_match`).
