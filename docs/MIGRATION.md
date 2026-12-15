# Migrating from v1.x to v2.0.0

v2 changes the radio protocol (secure sessions), the configuration schema (strict) and some MQTT fields. **Nodes and gateways
must be upgraded together**, or the gateway must be run with `allow_legacy: true` during the transition (plaintext frames are
then accepted *without authentication*: remove the flag as soon as all nodes are upgraded).

## Steps

1. **Config.** Add `config_version: 2` at the top of `devices.yaml`. Run `python3 tools/gen_config.py config/devices.yaml --check`:
   the schema is now strict (unknown keys, out-of-range values, `"false"` strings, overlapping register ranges, `start+count > 65536`
   and duty values below 0.01 % are rejected with a message naming the field).
2. **Keys.** `make keys` creates `config/keys.yaml` (one 128-bit key per node; add more with `tools/gen_keys.py --node N`).
   Never commit it. Build node *N* and the gateway from the same checkout and key file.
3. **Transition (optional).** Keep old nodes running by setting `gateway.allow_legacy: true` and flash the gateway first. Upgrade
   nodes one by one (they JOIN automatically). When none is left: `allow_legacy: false`, reflash the gateway. Watch
   `legacy_rejected` in `m2l/<gw>/stats`.
4. **Broker.** Re-run `backend/init.sh` on a *new* `.env` or add the gateway account by hand: the gateway now needs its own MQTT user
   named after `gateway.id` (the old shared user is read-only). Update `secrets.h`: `MQTT_USER` = gateway id, `MQTT_PASS` =
   `MQTT_GATEWAY_PASSWORD`. Optional TLS: [DEPLOYMENT.md](DEPLOYMENT.md).
5. **Dashboards.** `m2l_heartbeat` gains optional diagnostic fields; `m2l_gateway` and `m2l_error` are new measurements. The bundled
   dashboard is provisioned automatically; custom dashboards keep working.

## Behaviour changes to be aware of

| Area | v1 | v2 |
|---|---|---|
| Radio frames | plaintext, CRC only | AES-CCM sealed, 12 bytes overhead (max plaintext 188) |
| Default security mode | – | `secure` (needs keys) |
| Modbus exceptions | only a fixed list valid; others could make the gateway reject the frame | any code 1..0xEF is carried verbatim; 0xF0-0xF2 are local errors |
| ACK | sent for any `ACK_REQ` frame | sent only for authenticated, valid frames, after the messages are queued |
| MQTT overload | oldest message overwritten silently | frames refused (backpressure) and counted |
| Heartbeat | 10 bytes | 22-byte diagnostic heartbeat (10-byte still accepted from old nodes) |
| Node queue overflow | drop newest | drop oldest, counted (`tx_drops`) |
| Generator | lenient | strict; `--keys` required in secure mode |
| `m2l_frame_t` (C API) | no `ver` field | `ver` (0 = default v1 when encoding) |
| Simulator account | shared MQTT user | the gateway account (`--user gw01`) |

## Rollback

Reflash nodes and gateway with the v1.x tag; no persistent state is shared between versions (sessions are in RAM, keys are
only used by v2 images).
