#!/usr/bin/env python3
"""Validate config/devices.yaml (strict schema) and generate the C headers shared by node and gateway firmware.

Outputs
  m2l_generated.h  device/register tables, protocol limits, config + register-map hashes (no secrets)
  m2l_keys.h       per-node root keys (only with --keys; git-ignored; each firmware compiles in only what it needs)
"""
from __future__ import annotations

import argparse
import json
import math
import re
import sys
import zlib
from pathlib import Path

try:
    import yaml
except ImportError:  # pragma: no cover
    sys.exit("PyYAML is required: pip install pyyaml")

sys.path.insert(0, str(Path(__file__).resolve().parent))
from m2l import MAX_PAYLOAD, REG_WIDTH, record_size  # noqa: E402

CONFIG_VERSION = 2
SEC_OVERHEAD = 12  # ctr(4) + CCM tag(8), see lib/m2l_core/m2l_secure.h
NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,32}$")
FUNCS = {"holding": 0x03, "input": 0x04}
PARITY = {"N": 0, "E": 1, "O": 2}
AIR_RATES = {2400, 4800, 9600, 19200, 38400, 62500}
POWER_DBM = {22: 0, 17: 1, 13: 2, 10: 3}
BAUDS = {1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200}
MAX_DEVICES = 32
MAX_SECONDS = 2_592_000  # 30 days: x1000 still fits uint32_t milliseconds
MAX_ABS = 1e12

SCHEMA = {
    "top": {"config_version", "gateway", "node", "devices"},
    "gateway": {"id", "allow_legacy"},
    "node": {"id", "poll_interval_s", "jitter_s", "heartbeat_s", "aggregation_window_ms", "ack", "tx_retries",
             "modbus", "lora", "security"},
    "modbus": {"baud", "parity", "stop_bits", "timeout_ms", "retries"},
    "lora": {"air_rate", "channel", "power_dbm", "duty_cycle_pct"},
    "security": {"mode"},
    "device": {"name", "slave", "function", "start", "count", "interval_s", "registers"},
    "register": {"name", "offset", "type", "scale", "bias", "unit", "word_order"},
}


class ConfigError(ValueError):
    pass


# ------------------------------------------------------------------ strict primitives
def _int(v, what, lo=None, hi=None):
    """Strict integer: rejects booleans, None, non-integral floats and junk strings; optional inclusive range."""
    if isinstance(v, bool) or v is None:
        raise ConfigError(f"{what}: expected an integer, got {v!r}")
    if isinstance(v, float):
        if not math.isfinite(v) or not v.is_integer():
            raise ConfigError(f"{what}: expected an integer, got {v!r}")
        out = int(v)
    else:
        try:
            out = int(v.strip(), 0) if isinstance(v, str) else int(v)
        except (TypeError, ValueError, AttributeError):
            raise ConfigError(f"{what}: expected an integer, got {v!r}")
    if lo is not None and not lo <= out <= hi:
        raise ConfigError(f"{what}: {out} is outside the allowed range {lo}..{hi}")
    return out


def _float(v, what, lo, hi):
    if isinstance(v, bool) or v is None or isinstance(v, (str, list, dict)):
        raise ConfigError(f"{what}: expected a number, got {v!r}")
    try:
        f = float(v)
    except (OverflowError, ValueError):
        raise ConfigError(f"{what}: number out of range")
    if not math.isfinite(f):
        raise ConfigError(f"{what}: NaN/Infinity are not allowed")
    if not lo <= f <= hi:
        raise ConfigError(f"{what}: {f} is outside the allowed range {lo}..{hi}")
    return f


_TRUE, _FALSE = {"true", "yes", "on", "1"}, {"false", "no", "off", "0"}


def _bool(v, what):
    """Explicit booleans only: the string "false" must never become True."""
    if isinstance(v, bool):
        return v
    if isinstance(v, str) and v.strip().lower() in _TRUE:
        return True
    if isinstance(v, str) and v.strip().lower() in _FALSE:
        return False
    if isinstance(v, int) and v in (0, 1):
        return bool(v)
    raise ConfigError(f"{what}: expected true/false, got {v!r}")


def _section(raw, key, allowed, where):
    sec = raw.get(key)
    if sec is None:
        return {}
    if not isinstance(sec, dict):
        raise ConfigError(f"{where}{key}: expected a mapping")
    unknown = set(sec) - allowed
    if unknown:
        raise ConfigError(f"{where}{key}: unknown key(s) {sorted(map(str, unknown))}; allowed: {sorted(allowed)}")
    return sec


def load_config(path) -> dict:
    with open(path, "r", encoding="utf-8") as fh:
        raw = yaml.safe_load(fh) or {}
    return normalize(raw)


def normalize(raw: dict) -> dict:
    if not isinstance(raw, dict):
        raise ConfigError("the configuration must be a mapping")
    unknown = set(raw) - SCHEMA["top"]
    if unknown:
        raise ConfigError(f"unknown top-level key(s) {sorted(map(str, unknown))}; allowed: {sorted(SCHEMA['top'])}")
    ver = _int(raw.get("config_version", CONFIG_VERSION), "config_version")
    if ver != CONFIG_VERSION:
        raise ConfigError(f"config_version {ver} is not supported (this tool reads version {CONFIG_VERSION})")

    gw = _section(raw, "gateway", SCHEMA["gateway"], "")
    node = _section(raw, "node", SCHEMA["node"], "")
    mb = _section(node, "modbus", SCHEMA["modbus"], "node.")
    lora = _section(node, "lora", SCHEMA["lora"], "node.")
    sec = _section(node, "security", SCHEMA["security"], "node.")

    cfg = {
        "gateway_id": str(gw.get("id", "gw01")),
        "allow_legacy": _bool(gw.get("allow_legacy", False), "gateway.allow_legacy"),
        "node_id": _int(node.get("id", 1), "node.id", 1, 0xFFFE),
        "poll_interval_s": _int(node.get("poll_interval_s", 30), "node.poll_interval_s", 1, MAX_SECONDS),
        "jitter_s": _int(node.get("jitter_s", 5), "node.jitter_s", 0, 3600),
        "heartbeat_s": _int(node.get("heartbeat_s", 600), "node.heartbeat_s", 10, MAX_SECONDS),
        "agg_window_ms": _int(node.get("aggregation_window_ms", 2000), "node.aggregation_window_ms", 0, 60000),
        "ack": _bool(node.get("ack", True), "node.ack"),
        "tx_retries": _int(node.get("tx_retries", 3), "node.tx_retries", 0, 10),
        "baud": _int(mb.get("baud", 9600), "modbus.baud"),
        "parity": str(mb.get("parity", "N")).upper(),
        "stop_bits": _int(mb.get("stop_bits", 1), "modbus.stop_bits", 1, 2),
        "timeout_ms": _int(mb.get("timeout_ms", 500), "modbus.timeout_ms", 50, 10000),
        "retries": _int(mb.get("retries", 2), "modbus.retries", 0, 10),
        "air_rate": _int(lora.get("air_rate", 2400), "lora.air_rate"),
        "channel": _int(lora.get("channel", 18), "lora.channel", 0, 80),
        "power_dbm": _int(lora.get("power_dbm", 22), "lora.power_dbm"),
        "duty_pct": _float(lora.get("duty_cycle_pct", 1.0), "lora.duty_cycle_pct", 0.01, 100.0),
        "security_mode": str(sec.get("mode", "secure")).lower(),
        "devices": [],
    }

    if not NAME_RE.match(cfg["gateway_id"]):
        raise ConfigError("gateway.id must match [A-Za-z0-9_-]{1,32}")
    if cfg["baud"] not in BAUDS:
        raise ConfigError(f"modbus.baud must be one of {sorted(BAUDS)}")
    if cfg["parity"] not in PARITY:
        raise ConfigError("modbus.parity must be N, E or O")
    if cfg["air_rate"] not in AIR_RATES:
        raise ConfigError(f"lora.air_rate must be one of {sorted(AIR_RATES)}")
    if cfg["power_dbm"] not in POWER_DBM:
        raise ConfigError(f"lora.power_dbm must be one of {sorted(POWER_DBM)}")
    if cfg["security_mode"] not in ("secure", "legacy"):
        raise ConfigError("node.security.mode must be 'secure' or 'legacy'")
    pct100 = cfg["duty_pct"] * 100
    if abs(pct100 - round(pct100)) > 1e-6 or round(pct100) < 1:
        raise ConfigError("lora.duty_cycle_pct supports a precision of 0.01 % (e.g. 0.01, 0.5, 1.0): "
                          f"{cfg['duty_pct']} cannot be represented")
    if cfg["security_mode"] == "legacy" and not cfg["allow_legacy"]:
        raise ConfigError("node.security.mode 'legacy' requires gateway.allow_legacy: true (plaintext, unauthenticated)")
    payload_limit = MAX_PAYLOAD - (SEC_OVERHEAD if cfg["security_mode"] == "secure" else 0)
    cfg["payload_limit"] = payload_limit

    devices = raw.get("devices")
    if not isinstance(devices, list) or not devices:
        raise ConfigError("'devices' must be a non-empty list")
    if len(devices) > MAX_DEVICES:
        raise ConfigError(f"at most {MAX_DEVICES} devices are supported (got {len(devices)})")
    names, ranges = set(), []
    for i, d in enumerate(devices):
        if not isinstance(d, dict):
            raise ConfigError(f"devices[{i}]: expected a mapping")
        unknown = set(d) - SCHEMA["device"]
        if unknown:
            raise ConfigError(f"devices[{i}]: unknown key(s) {sorted(map(str, unknown))}; allowed: {sorted(SCHEMA['device'])}")
        name = str(d.get("name", ""))
        if not NAME_RE.match(name):
            raise ConfigError(f"devices[{i}].name must match [A-Za-z0-9_-]{{1,32}} (used in MQTT topics)")
        if name in names:
            raise ConfigError(f"duplicate device name {name!r}")
        names.add(name)
        slave = _int(d.get("slave"), f"{name}.slave", 1, 247)
        fn = d.get("function", "holding")
        if not isinstance(fn, str) or fn not in FUNCS:
            raise ConfigError(f"{name}: function must be 'holding' or 'input'")
        start = _int(d.get("start", 0), f"{name}.start", 0, 0xFFFF)
        regs = d.get("registers")
        if not isinstance(regs, list) or not regs:
            raise ConfigError(f"{name}: 'registers' must be a non-empty list")

        out_regs, used, span, rnames = [], {}, 0, set()
        for r in regs:
            if not isinstance(r, dict):
                raise ConfigError(f"{name}: each register must be a mapping")
            unknown = set(r) - SCHEMA["register"]
            if unknown:
                raise ConfigError(f"{name}: register has unknown key(s) {sorted(map(str, unknown))}; allowed: {sorted(SCHEMA['register'])}")
            rname = str(r.get("name", ""))
            if not NAME_RE.match(rname):
                raise ConfigError(f"{name}: register name {rname!r} invalid")
            if rname in rnames:
                raise ConfigError(f"{name}: duplicate register {rname!r}")
            rnames.add(rname)
            rtype = r.get("type", "u16")
            if not isinstance(rtype, str) or rtype not in REG_WIDTH:
                raise ConfigError(f"{name}.{rname}: type must be one of {sorted(REG_WIDTH)}")
            width = REG_WIDTH[rtype]
            off = _int(r.get("offset"), f"{name}.{rname}.offset", 0, 125 - width)
            for k in range(off, off + width):
                if k in used:
                    raise ConfigError(f"{name}.{rname}: overlaps register {used[k]!r}")
                used[k] = rname
            span = max(span, off + width)
            order = r.get("word_order", "big")
            if not isinstance(order, str) or order not in ("big", "little"):
                raise ConfigError(f"{name}.{rname}: word_order must be big or little")
            scale = _float(r.get("scale", 1.0), f"{name}.{rname}.scale", -MAX_ABS, MAX_ABS)
            if scale == 0:
                raise ConfigError(f"{name}.{rname}.scale must not be 0")
            unit = str(r.get("unit", ""))
            if len(unit.encode("utf-8")) > 15:
                raise ConfigError(f"{name}.{rname}.unit is longer than 15 bytes")
            out_regs.append({"name": rname, "unit": unit, "offset": off, "type": rtype, "word_order": order,
                             "scale": scale, "bias": _float(r.get("bias", 0.0), f"{name}.{rname}.bias", -MAX_ABS, MAX_ABS)})
        qty = _int(d.get("count", span), f"{name}.count", span, 125)
        if start + qty > 0x10000:
            raise ConfigError(f"{name}: start + count exceeds the Modbus address space (0..65535)")
        if 1 + record_size(qty, 0) > payload_limit:
            raise ConfigError(f"{name}: {qty} registers do not fit in one LoRa frame "
                              f"({payload_limit} payload bytes available in '{cfg['security_mode']}' mode)")
        for (o_name, o_slave, o_func, o_start, o_end) in ranges:
            if o_slave == slave and o_func == FUNCS[fn] and start < o_end and o_start < start + qty:
                raise ConfigError(
                    f"{name}: register range {start}..{start + qty - 1} overlaps {o_name!r} "
                    f"({o_start}..{o_end - 1}) on the same slave/function; merge them into one device")
        ranges.append((name, slave, FUNCS[fn], start, start + qty))
        interval = _int(d.get("interval_s", cfg["poll_interval_s"]), f"{name}.interval_s", 1, MAX_SECONDS)
        cfg["devices"].append({"name": name, "slave": slave, "func": FUNCS[fn], "start": start, "qty": qty,
                               "interval_s": interval, "registers": out_regs})

    cfg["regmap_hash"] = regmap_hash(cfg)
    cfg["config_hash"] = _crc(json.dumps({k: v for k, v in cfg.items() if k != "config_hash"}, sort_keys=True))
    return cfg


def _crc(text: str) -> int:
    return zlib.crc32(text.encode("utf-8")) & 0xFFFFFFFF


def regmap_hash(cfg: dict) -> int:
    """CRC-32 of the canonical register map: node and gateway built from the same config share it, and the node
    reports it in its diagnostic heartbeat so the gateway can flag mismatched firmware/config pairs."""
    mapping = [{k: v for k, v in d.items() if k != "interval_s"} for d in cfg["devices"]]   # polling cadence is not part of the map
    return _crc(json.dumps(mapping, sort_keys=True))


# ------------------------------------------------------------------ keys
def load_keys(path) -> dict:
    with open(path, "r", encoding="utf-8") as fh:
        raw = yaml.safe_load(fh) or {}
    nodes = raw.get("nodes")
    if not isinstance(nodes, dict) or not nodes:
        raise ConfigError(f"{path}: expected a 'nodes' mapping of node id -> 32 hex digits")
    keys, seen = {}, {}
    for k, v in nodes.items():
        nid = _int(k, "key node id", 1, 0xFFFE)
        if not isinstance(v, str) or not re.fullmatch(r"[0-9a-fA-F]{32}", v.strip()):
            raise ConfigError(f"{path}: key of node {nid} must be exactly 32 hex digits")
        key = v.strip().lower()
        if int(key, 16) == 0:
            raise ConfigError(f"{path}: key of node {nid} is all zeros")
        if key in seen:
            raise ConfigError(f"{path}: nodes {seen[key]} and {nid} share the same key")
        seen[key] = nid
        keys[nid] = bytes.fromhex(key)
    return keys


def render_keys(cfg: dict, keys: dict) -> str:
    if cfg["node_id"] not in keys:
        raise ConfigError(f"no key for node {cfg['node_id']} in the keys file (run: python3 tools/gen_keys.py --node {cfg['node_id']})")

    def arr(b):
        return "{" + ", ".join(f"0x{x:02x}" for x in b) + "}"

    L = ["/* AUTO-GENERATED by tools/gen_config.py from the keys file - SECRET, never commit. */",
         "#ifndef M2L_KEYS_H", "#define M2L_KEYS_H", "#include <stdint.h>", "",
         "/* Define M2L_KEYS_NODE in the node firmware, M2L_KEYS_GATEWAY in the gateway: each image only embeds what it needs. */",
         "#ifdef M2L_KEYS_NODE", f"static const uint8_t M2L_NODE_KEY[16] = {arr(keys[cfg['node_id']])};", "#endif", "",
         "#ifdef M2L_KEYS_GATEWAY", f"#define M2L_KEY_COUNT {len(keys)}",
         "static const struct { uint16_t node; uint8_t key[16]; } M2L_KEYS[M2L_KEY_COUNT] = {"]
    for nid in sorted(keys):
        L.append(f"    {{ {nid}, {arr(keys[nid])} }},")
    L += ["};", "#endif", "", "#endif /* M2L_KEYS_H */", ""]
    return "\n".join(L)


# ------------------------------------------------------------------ C rendering
def c_str(s: str) -> str:
    out = []
    for b in s.encode("utf-8"):
        ch = chr(b)
        if ch in '"\\':
            out.append("\\" + ch)
        elif 32 <= b < 127:
            out.append(ch)
        else:
            out.append(f"\\{b:03o}")
    return '"' + "".join(out) + '"'


def render_header(cfg: dict) -> str:
    serial = f"SERIAL_8{cfg['parity']}{cfg['stop_bits']}"
    L = [
        "/* AUTO-GENERATED by tools/gen_config.py from config/devices.yaml - DO NOT EDIT. */",
        "#ifndef M2L_GENERATED_H",
        "#define M2L_GENERATED_H",
        "#include \"m2l_values.h\"",
        "",
        f"#define M2L_CONFIG_VERSION    {CONFIG_VERSION}",
        f"#define M2L_CONFIG_HASH       0x{cfg['config_hash']:08x}ul",
        f"#define M2L_REGMAP_HASH       0x{cfg['regmap_hash']:08x}ul",
        f"#define M2L_GATEWAY_ID        {c_str(cfg['gateway_id'])}",
        f"#define M2L_NODE_ID           {cfg['node_id']}u",
        f"#define M2L_SECURE            {1 if cfg['security_mode'] == 'secure' else 0}",
        f"#define M2L_ALLOW_LEGACY      {1 if cfg['allow_legacy'] else 0}",
        f"#define M2L_PAYLOAD_LIMIT     {cfg['payload_limit']}",
        f"#define M2L_POLL_JITTER_S     {cfg['jitter_s']}u",
        f"#define M2L_HEARTBEAT_S       {cfg['heartbeat_s']}u",
        f"#define M2L_AGG_WINDOW_MS     {cfg['agg_window_ms']}u",
        f"#define M2L_ACK_ENABLED       {1 if cfg['ack'] else 0}",
        f"#define M2L_TX_RETRIES        {cfg['tx_retries']}",
        f"#define M2L_MB_BAUD           {cfg['baud']}ul",
        f"#define M2L_MB_SERIAL_CFG     {serial} /* Arduino HardwareSerial config constant */",
        f"#define M2L_MB_TIMEOUT_MS     {cfg['timeout_ms']}u",
        f"#define M2L_MB_RETRIES        {cfg['retries']}",
        f"#define M2L_LORA_AIR_RATE     {cfg['air_rate']}ul",
        f"#define M2L_LORA_CHANNEL      {cfg['channel']}",
        f"#define M2L_LORA_POWER_IDX    {POWER_DBM[cfg['power_dbm']]}",
        f"#define M2L_DUTY_PCT_X100     {int(round(cfg['duty_pct'] * 100))}ul",
        f"#define M2L_DEVICE_COUNT      {len(cfg['devices'])}",
        f"#define M2L_MAX_DEV_QTY       {max(d['qty'] for d in cfg['devices'])}",
        "",
    ]
    for i, d in enumerate(cfg["devices"]):
        L.append(f"static const m2l_reg_t m2l_regs_{i}[] = {{")
        for r in d["registers"]:
            L.append("    {{ {n}, {u}, {o}, M2L_REG_{t}, {w}, {s!r}, {b!r} }},".format(
                n=c_str(r["name"]), u=c_str(r["unit"]), o=r["offset"], t=r["type"].upper(),
                w=1 if r["word_order"] == "little" else 0, s=r["scale"], b=r["bias"]))
        L.append("};")
    L.append("")
    L.append("static const m2l_device_t M2L_DEVICES[M2L_DEVICE_COUNT] = {")
    for i, d in enumerate(cfg["devices"]):
        L.append("    {{ {n}, {sl}, 0x{f:02X}, {st}, {q}, {iv}, {rc}, m2l_regs_{i} }},".format(
            n=c_str(d["name"]), sl=d["slave"], f=d["func"], st=d["start"], q=d["qty"],
            iv=d["interval_s"], rc=len(d["registers"]), i=i))
    L += ["};", "", "#endif /* M2L_GENERATED_H */", ""]
    return "\n".join(L)


def _write_if_changed(path: Path, text: str, mode=None):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text() != text:  # keep mtime stable -> no needless rebuilds
        path.write_text(text)
    if mode is not None:
        path.chmod(mode)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("config")
    ap.add_argument("--out", help="output header path (omit with --check)")
    ap.add_argument("--keys", help="keys file (see tools/gen_keys.py); also writes m2l_keys.h next to --out")
    ap.add_argument("--check", action="store_true", help="validate only")
    a = ap.parse_args()
    try:
        cfg = load_config(a.config)
        keys_text = None
        if a.keys:
            keys = load_keys(a.keys)
            keys_text = render_keys(cfg, keys)
        elif cfg["security_mode"] == "secure" and not a.check:
            raise ConfigError("security mode 'secure' needs --keys (python3 tools/gen_keys.py creates config/keys.yaml)")
    except (ConfigError, OSError, yaml.YAMLError) as e:
        print(f"config error: {e}", file=sys.stderr)
        return 2
    if a.check:
        print(f"OK: {len(cfg['devices'])} device(s), regmap hash {cfg['regmap_hash']:08x}, config hash {cfg['config_hash']:08x}")
        return 0
    if not a.out:
        ap.error("--out is required unless --check is given")
    out = Path(a.out)
    _write_if_changed(out, render_header(cfg))
    if keys_text:
        _write_if_changed(out.parent / "m2l_keys.h", keys_text, 0o600)
    print(f"generated {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
