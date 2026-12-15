"""PlatformIO pre-build hook: (re)generates build/generated/{m2l_generated.h,m2l_keys.h} from config/ before every build.

Reproducibility: the generated headers depend only on config/devices.yaml and config/keys.yaml. If keys.yaml does not
exist it is created (random keys) so a fresh checkout builds; real deployments must provision keys deliberately
(tools/gen_keys.py) and keep keys.yaml out of version control.
"""
import os
import subprocess
import sys

Import("env")  # noqa: F821  (provided by SCons/PlatformIO)

root = os.path.abspath(os.path.join(env["PROJECT_DIR"], "..", ".."))  # noqa: F821
tools = os.path.join(root, "tools")
cfg = os.path.join(root, "config", "devices.yaml")
keys = os.path.join(root, "config", "keys.yaml")
out = os.path.join(root, "build", "generated", "m2l_generated.h")


def has_modules(py):
    try:
        return subprocess.call([py, "-c", "import yaml"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0
    except OSError:
        return False


python = next((p for p in (sys.executable, "python3", "python") if has_modules(p)), None)
if python is None:
    sys.exit("modbus2lora: PyYAML not found. Run `pip install pyyaml` (system Python) and retry.")
subprocess.check_call([python, os.path.join(tools, "gen_keys.py"), "--keys", keys, "--config", cfg])
subprocess.check_call([python, os.path.join(tools, "gen_config.py"), cfg, "--keys", keys, "--out", out])
