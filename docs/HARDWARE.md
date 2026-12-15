# Hardware

## Node: NUCLEO-F446RE (pins in `firmware/node/include/board_config.h`)

| Signal | Pin | Connects to |
|---|---|---|
| RS485 RX (USART1) | PA10 (D2) | MAX485 RO |
| RS485 TX (USART1) | PA9 (D8) | MAX485 DI |
| RS485 DE + /RE | PA8 (D7) | MAX485 DE and /RE tied together |
| LoRa RX (USART6) | PC7 (D9) | E22 TXD |
| LoRa TX (USART6) | PC6 | E22 RXD |
| E22 M0 / M1 / AUX | PB5 / PB4 / PB6 | E22 M0 / M1 / AUX |
| Debug console | ST-Link VCP (USART2) | USB |

## Gateway: ESP32 DevKit (`firmware/gateway/include/board_config.h`)

| Signal | Pin | E22 |
|---|---|---|
| UART2 RX | GPIO16 | TXD |
| UART2 TX | GPIO17 | RXD |
| M0 / M1 / AUX | GPIO25 / 26 / 27 | M0 / M1 / AUX |

## Radio notes

- Use the **868 MHz** E22 variant for EU868 (`E22-900T22D` covers 850–930 MHz). Channel `18` = 850.125 + 18 = **868.125 MHz**.
- E22 supply: 3.3–5.5 V with ≥ 500 mA peak capacity; decouple close to the module. Fit an antenna **before** powering on.
- The firmware configures the module itself at boot (air rate, channel, power, RSSI byte). It reads the parameters first
  and only writes when they differ, so the module flash is not worn.
- Check your national regulations (power, duty cycle, allowed channels) before deploying. The default 1 % duty-cycle
  limiter matches EU868 sub-band g1; adjust `duty_cycle_pct` if your regulator or sub-band differs.

## Task stack budget (node, Cortex-M4)

`make stack-report` compiles the real `firmware/node/src/main.cpp` with `arm-none-eabi-gcc -Os -fstack-usage` and sums the compiler's
per-function frames along each task's deepest call chain. Last result (bytes; `+printf` = a **conservative estimate** of newlib's
`vsnprintf`, which is not in the compiler output; the tool demands a 25 % margin):

| Task (allocated) | Deepest path | Frames | + printf | Margin |
|---|---|---|---|---|
| modbus (4096 B) | poll / log | 476 / 544 | 0 / 1400 | 3620 / 2152 |
| uplink (5120 B) | sealed DATA / JOIN / open ACK / log | 1512 / 1456 / 1744 / 1312 | 0 / 0 / 0 / 1400 | ≥ 2408 |
| wdog (2048 B) | log after a detected stall | 128 | 1400 | 520 |

The check found that the supervisor's original 1 KB stack could not hold the logging path it takes when a stall is detected; it is now 2 KB.
**Not measured:** interrupt/context-switch frames, the real `vsnprintf` depth, and the ESP32 gateway (no Xtensa toolchain here; its two tasks
have 8 KB each, unverified). Confirm on the board with the RTOS high-water-mark API (`uxTaskGetStackHighWaterMark`) after a soak run.

## E22 configuration behaviour

The firmware configures the module itself (air rate, channel, power, RSSI byte) and verifies it:

1. enter configuration mode (M0 = M1 = 1) and wait for AUX idle (timeout = error `E22_ERR_AUX_CONFIG_ENTER`);
2. read the 9 parameter bytes (one retry), store the product-info answer raw for diagnostics (layout **not verified** against a datasheet);
3. write only if the module differs from the request, wait for AUX, **read back and compare** (mismatch = `E22_ERR_VERIFY_MISMATCH`);
4. return to normal mode, restore the working baud rate, wait for AUX (timeout = `E22_ERR_AUX_NORMAL_ENTER`).

On any failure the module is returned to normal mode and the firmware retries 5 times, then reboots (fail-stop): it never runs with a
radio in an unknown state. Counters (`aux_timeouts`, `config_failures`, `bad_responses`, `verify_mismatches`, `flash_writes`) are
published by the gateway and reported by the node as `radio_faults`.

## RF and regulatory validation checklist (all pending hardware)

Do not treat the 1 % duty-cycle setting as proof of compliance. For the country of deployment verify and record:

- [ ] actual centre frequency for the configured channel (channel 18 = 868.125 MHz on the 868 MHz variant) against the national band plan;
- [ ] transmit power at the antenna connector and antenna gain → **EIRP** against the limit for that sub-band;
- [ ] duty-cycle or listen-before-talk/AFA requirement of that sub-band; measure the real on-air time of each frame type (BENCHMARKS.md §2),
      including retries, heartbeats, JOIN and gateway ACKs, and compare with the limit per device *and* per gateway;
- [ ] UART rate vs. air rate (the E22 buffers UART data: the UART must not underrun the radio packet);
- [ ] link budget (sensitivity at the chosen air rate, path loss, margin) and measured RSSI/PDR at the planned distances;
- [ ] interference survey at the site.

## RS485

- 120 Ω termination at both ends of the bus, bias resistors at one point only.
- If your transceiver has automatic direction control, leave `PIN_RS485_DE` unconnected; the firmware keeps it driven
  correctly regardless.
- The transmit path waits for the UART shift register to empty (`flush()`) before releasing the bus, so the last byte is
  never truncated.
