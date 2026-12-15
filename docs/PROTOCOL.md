# M2L protocol (v1 plaintext, v2 secure)

All multi-byte header fields are **little-endian**. Register data is carried exactly as on the Modbus wire (**big-endian**), so
the node never byte-swaps and the gateway interprets it with the type declared in `config/devices.yaml`.

## Frame (both versions)

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `SOF` | `0xA5` |
| 1 | 1 | `ver\|type` | high nibble = protocol version, low nibble = type |
| 2 | 2 | `node` | node id, 1..65534 (0 and 0xFFFF reserved) |
| 4 | 2 | `seq` | per-node frame counter, wraps at 65536 |
| 6 | 1 | `flags` | bit0 `ACK_REQ`, bit1 `RETRY`; other bits reserved = 0 |
| 7 | 1 | `len` | payload length, 0..200 |
| 8 | len | payload | |
| 8+len | 2 | `crc` | CRC-16/CCITT-FALSE over bytes 1 … 7+len, LE |

The CRC is an integrity/resynchronisation check only: **it provides no authentication** (v2 adds the AES-CCM tag for that).
Maximum frame: 210 bytes (fits one E22 240-byte sub-packet).

### Types

| Value | Name | Versions | Direction | Payload |
|---|---|---|---|---|
| 0 | `DATA` | 1, 2 | node → gateway | `count` + records |
| 1 | `ACK` | 1, 2 | gateway → node | empty (v1) / sealed (v2) |
| 2 | `HEARTBEAT` | 1, 2 | node → gateway | 10 bytes, or 22 bytes (diagnostic) |
| 3 | `JOIN_REQ` | 2 | node → gateway | 16 bytes: `nn(8) \| tag(8)` |
| 4 | `JOIN_ACC` | 2 | gateway → node | 16 bytes: `gn(8) \| tag(8)` |

### Versioning and compatibility rules

- Version 1 = plaintext (legacy, migration only). Version 2 = secure sessions. Receivers accept versions **1..2**; a frame
  outside this range is counted as a *bad header* and dropped (the decoder resynchronises on the next byte).
- A v2 gateway accepts v1 frames only if built with `gateway.allow_legacy: true`; otherwise they are counted
  (`legacy_rejected`) and dropped. A v1-only (old) gateway drops v2 frames. There is no negotiation.
- JOIN types are valid only in version 2. Unknown types are rejected by validation.
- Breaking wire changes bump the version nibble. Golden vectors (`tests/golden.txt`, `tests/golden_secure.txt`) pin the encoding
  in both the C and Python implementations, and both test suites run in CI.
- Diagnostic messages report the version (`legacy_rejected`, `frames` per gateway; node `fw_major`).

## Frame validation (after CRC, and after decryption in v2)

`m2l_frame_validate()` (C) and `validate_frame()` (Python) implement the same rules, tested on both sides. A frame that fails is
counted and ignored: **not acted on and not ACKed**.

| Rule | Detail |
|---|---|
| version | 1..2 |
| node | 1..65534 |
| flags | only `ACK_REQ` and `RETRY`; ACK, HEARTBEAT and JOIN carry none |
| ACK | empty payload |
| HEARTBEAT | exactly 10 or 22 bytes |
| JOIN_REQ / JOIN_ACC | version 2, exactly 16 bytes |
| DATA | ≥ 1 record, every record: func `0x03/0x04`, qty 1..125, valid status; no trailing bytes |

ACK acceptance by a node (`m2l_ack_matches()` after authentication) additionally requires the exact node id and sequence.
The protocol has no negative acknowledgment: a refused frame is simply not ACKed (see backpressure).

### DATA payload

```
count u8
repeat count times:
  slave u8 | func u8 | start u16 LE | qty u8 | status u8 | [qty × 2 bytes register data, only if status == 0]
```

**One record per device per frame** (node rule): a frame is a snapshot. Telemetry carries no per-sample timestamp (the gateway stamps arrival), so a
second sample of the same device in the node's backlog starts the *next* frame instead of being merged. The decoder does not enforce this.

**Status codes** (`status`): `0x00` OK · `0x01…0xEF` the Modbus exception code returned by the slave, verbatim (any
structurally valid code, named or not) · `0xF0` timeout · `0xF1` CRC error · `0xF2` invalid response (wrong address/function/
length, overflow). Transport errors and slave exceptions are therefore always distinguishable and never corrupt the frame.
A record is identified by `(slave, func, start, qty)`; unknown records are published raw on `m2l/<gw>/<node>/unmapped/raw`.

### HEARTBEAT payloads

`uptime_s u32 | tx_frames u16 | mb_errors u16 | fw_major u8 | fw_minor u8` (10 bytes), optionally followed by the diagnostic
block (22 bytes total): `regmap_hash u32 | missed_polls u16 | tx_drops u16 | reset_reason u8 | radio_faults u8 | queue_hw u8 |
wd_stalls u8`. `reset_reason`: 0 power-on/other, 1 watchdog. The gateway compares `regmap_hash` with its own and publishes
`cfg_match` (false = node and gateway were built from different register maps).

## Security layer (version 2)

Keys: every node has a 128-bit **root key** `K` (provisioned out of band, never on air). Details and threat model:
[SECURITY.md](SECURITY.md).

**JOIN.** `JOIN_REQ`: node → gateway, `nn` = 8 random bytes chosen by the node, `tag = CMAC_K("JREQ" | node | nn)[0..8)`.
`JOIN_ACC`: gateway → node, `gn` = 8 bytes from the gateway's hardware RNG, `tag = CMAC_K("JACC" | node | nn | gn)[0..8)`,
`seq` echoes the request. Both sides derive `SK = CMAC_K("SKEY" | node | nn | gn)`. Because `gn` is fresh and bound to the node's
own `nn`, a recorded `JOIN_ACC` never verifies for a later join, and each session key is new even if the node reboots or the
gateway restarts.

**Sealed frames.** `DATA`, `HEARTBEAT` and `ACK` carry `payload = ctr(4, LE) | ciphertext | tag(8)` (AES-128-CCM, M = 8, L = 2).
Nonce (13 bytes) = `dir | node(2) | type | ctr(4) | 0×5` with `dir` 0 node→gateway, 1 gateway→node. AAD = the 7 header bytes
after `SOF` (version/type, node, seq, flags, len). Overhead 12 bytes: the plaintext limit is **188 bytes**, enforced by the
generator. A fresh counter is used for **every transmission attempt** (a retransmission is a new authenticated frame, never a
byte-for-byte replay). `ctr` is strictly increasing per direction and session; the receiver accepts only `ctr` greater than the
highest authentic counter seen. Counter exhaustion (2³²−1) forces a new JOIN.

**Session lifecycle** (no persistent storage required):

```mermaid
stateDiagram-v2
    [*] --> NoSession: boot / restart
    NoSession --> Joining: send JOIN_REQ (retries with backoff)
    Joining --> Pending_at_GW: JOIN_ACC verified by node
    Pending_at_GW --> Active: first authentic frame under the new key promotes it
    Active --> Active: DATA / ACK, counters increase
    Active --> NoSession: 2 consecutive frames un-ACKed (gateway restarted?), tx counter near exhaustion, 12 h renewal
    Active --> Expired: gateway idle timeout (24 h)
    Expired --> NoSession
```

- *Gateway side:* a `JOIN_REQ` creates a **pending** session; the active one keeps working until the node proves it holds the new
  key by sending an authentic frame (then the old session, and everything ever captured from it, is dead). A replayed
  `JOIN_REQ` therefore cannot knock a healthy node off the air.
- *Node restart:* new JOIN, counters restart at 0, old-session frames fail authentication (`sec_auth`).
- *Gateway restart:* session table is gone; frames of unknown sessions are counted (`sec_state`) and ignored; the node's retries
  fail, it re-JOINs within about two frame periods.
- *Idle expiry:* a session unused for 24 h expires; the node renews every 12 h.
- *Sequence wrap-around:* `seq` (16 bit) is only used for ACK matching and duplicate suppression, never for replay protection;
  wrap-around is harmless (tested at 65535 → 0).

## Reliable delivery (stop-and-wait ARQ)

1. Node sends DATA with `ACK_REQ`. The gateway ACKs **every** accepted `ACK_REQ` frame, including duplicates.
2. No (valid) ACK within `2 × airtime + 1.5 s + rand(0..0.5 s)` → retransmit with `RETRY` set after a randomised linear backoff
   (`rand(0.5..2 s) × attempt`), up to `tx_retries` times. A busy radio consumes an attempt without transmitting.
3. Duplicate suppression: same `seq` as the last accepted frame of that node **and** `RETRY` set. Exact because the node never has
   two frames outstanding. The entry is dropped when a node starts a new session. Dedup state is volatile: after a gateway
   restart a frame retransmitted *before* the node re-joined fails authentication anyway (unknown session), so it cannot be
   processed twice (tested).

## Delivery semantics

| Stage | Meaning | Who guarantees it |
|---|---|---|
| 1 | radio frame received | gateway UART |
| 2 | validated (+ authenticated and replay-checked in v2) | gateway radio task |
| 3 | accepted: not a duplicate | gateway dedup |
| 4 | every resulting MQTT message is **queued** (RAM queue, 48 messages) | gateway; **the ACK is sent here** |
| 5 | published to the MQTT broker | gateway MQTT task (QoS 0 PubSubClient publish) |
| 6 | persisted by Telegraf/InfluxDB | backend |

The ACK covers stages 1-4 only. If stage 4 is impossible the frame is refused: no ACK, not processed, not remembered as seen
(backpressure; counter `backpressure`). Messages are removed from the queue only after a successful publish, so a broker outage
fills the queue and then pushes back to the nodes. Data can still be lost (counted) at the node after its retries, if the
gateway reboots with a non-empty queue (RAM), or between stages 5 and 6. There is no end-to-end acknowledgment from the
backend; adding one needs a persistent gateway queue and an application-level ACK (roadmap).

## Stream framing and RSSI

The E22 is a transparent UART bridge, so the receiver sees a byte stream. The decoder syncs on `SOF`, validates the version and
length, then the CRC; on any failure it discards one byte and rescans the bytes it already holds, so a corrupted frame never
swallows the valid frame behind it. With RSSI reporting enabled the module appends one byte per packet
(`dBm = −(256 − byte)`) which may equal `0xA5`; the resynchronisation logic tolerates this (unit test).

## Duty cycle

Both sides use a token-bucket limiter: capacity = window × pct, refilled at pct of elapsed time, consumed by
`m2l_airtime_ms(len, rate)` = `⌈(len + 12) × 8000 / rate⌉` (an **estimate**, not a measurement). A frame that cannot be sent
within 10 minutes is dropped and counted. A 1 % setting does not by itself prove regulatory compliance (see HARDWARE.md).
