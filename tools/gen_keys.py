#!/usr/bin/env python3
"""Create / extend the per-node root key file (config/keys.yaml, git-ignored, mode 0600).

  python3 tools/gen_keys.py                 # key for the node.id of config/devices.yaml, only if missing
  python3 tools/gen_keys.py --node 2 --node 3
  python3 tools/gen_keys.py --rotate 1      # new key for node 1 (reflash node AND gateway afterwards)

Existing keys are never overwritten unless --rotate is given. Keys come from the OS CSPRNG (secrets module).
"""
import argparse
import secrets
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--keys", default=str(ROOT / "config" / "keys.yaml"))
    ap.add_argument("--config", default=str(ROOT / "config" / "devices.yaml"))
    ap.add_argument("--node", type=int, action="append", default=[], help="node id to provision (repeatable)")
    ap.add_argument("--rotate", type=int, action="append", default=[], help="replace the key of this node")
    a = ap.parse_args()

    path = Path(a.keys)
    nodes = {}
    if path.exists():
        nodes = (yaml.safe_load(path.read_text()) or {}).get("nodes") or {}
        nodes = {int(k): str(v) for k, v in nodes.items()}

    wanted = list(a.node)
    if not wanted and not a.rotate:
        cfg = yaml.safe_load(Path(a.config).read_text()) or {}
        wanted = [int((cfg.get("node") or {}).get("id", 1))]
    changed = []
    for n in wanted:
        if not 1 <= n <= 0xFFFE:
            sys.exit(f"invalid node id {n}")
        if n not in nodes:
            nodes[n] = secrets.token_hex(16)
            changed.append(n)
    for n in a.rotate:
        nodes[n] = secrets.token_hex(16)
        changed.append(n)

    if changed or not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("# SECRET per-node root keys (AES-128). Never commit. Rotate with tools/gen_keys.py --rotate N.\n"
                        + yaml.safe_dump({"nodes": {k: nodes[k] for k in sorted(nodes)}}, sort_keys=True))
        path.chmod(0o600)
        print(f"wrote {path} (new/rotated keys for node(s): {changed})")
    else:
        print(f"{path}: nothing to do")
    return 0


if __name__ == "__main__":
    sys.exit(main())
