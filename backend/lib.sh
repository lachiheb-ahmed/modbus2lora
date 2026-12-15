# shellcheck shell=bash
# Helpers shared by the backend scripts. Source this file; it must be safe under `set -euo pipefail`.

# rand N: N random characters from [A-Za-z0-9] (default 24), from the OS CSPRNG.
#
# Not implemented as `tr </dev/urandom | head -c N`: when head closes the pipe, tr is killed by SIGPIPE and, under
# `set -o pipefail`, the pipeline (and any `x=$(rand N)` assignment under `set -e`) exits with status 141, aborting the script.
# A single process producing a finite output has no such failure mode. Alphanumeric only, so the value is safe in sed
# replacements, .env files, YAML, URLs and Mosquitto password files.
rand() {
  python3 - "${1:-24}" <<'PY'
import secrets
import string
import sys

n = int(sys.argv[1])
if n < 1:
    sys.exit("rand: length must be >= 1")
alphabet = string.ascii_letters + string.digits
print("".join(secrets.choice(alphabet) for _ in range(n)), end="")
PY
}
