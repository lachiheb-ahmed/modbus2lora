"""Tests for the shell scripts (backend/lib.sh, backend/init.sh, backend/gen-certs.sh) under their real strict mode.

init.sh is exercised end to end with a stub `docker` on PATH (no Docker needed); gen-certs.sh needs `openssl`.
"""
import os
import re
import shutil
import stat
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASH = shutil.which("bash")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


@unittest.skipUnless(BASH, "bash required")
class RandHelper(unittest.TestCase):
    LIB = os.path.join(ROOT, "backend", "lib.sh")

    def strict(self, body):
        return run([BASH, "-c", f"set -euo pipefail; source {self.LIB}; {body}"])

    def test_assignment_under_pipefail_never_aborts(self):
        # the failure mode of `tr </dev/urandom | head -c`: exit status 141 inside `x=$(rand N)` under set -e -o pipefail
        r = self.strict('for i in $(seq 1 100); do x=$(rand 24); [[ ${#x} -eq 24 ]] || exit 3; done; echo ok')
        self.assertEqual((r.returncode, r.stdout.strip()), (0, "ok"), r.stderr)

    def test_length_and_alphabet(self):
        for n in (1, 8, 24, 48, 200):
            r = self.strict(f"rand {n}")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertRegex(r.stdout, rf"^[A-Za-z0-9]{{{n}}}$")

    def test_values_are_not_repeated(self):
        r = self.strict("for i in $(seq 1 200); do rand 24; echo; done")
        values = r.stdout.split()
        self.assertEqual(len(values), 200)
        self.assertEqual(len(set(values)), 200)

    def test_invalid_length_fails_loudly(self):
        for bad in ("0", "-3", "abc"):
            r = self.strict(f"x=$(rand {bad}); echo not-reached")
            self.assertNotEqual(r.returncode, 0, bad)
            self.assertNotIn("not-reached", r.stdout)

    def test_control_old_pipeline_really_fails(self):
        """Documents the bug being fixed: the old implementation exits 141 when used in an assignment."""
        old = "rand_old() { LC_ALL=C tr -dc 'A-Za-z0-9' </dev/urandom | head -c \"${1:-24}\"; }"
        r = run([BASH, "-c", f"set -euo pipefail; {old}; x=$(rand_old 24); echo reached"])
        self.assertEqual(r.returncode, 141)
        self.assertNotIn("reached", r.stdout)


STUB_DOCKER = r'''#!/usr/bin/env bash
# stand-in for `docker run --rm -v HOST:/mosquitto/config IMAGE mosquitto_passwd -b FILE USER PASS`
set -euo pipefail
echo "$*" >> "${STUB_LOG}"
[[ "${STUB_FAIL:-0}" == 1 ]] && exit 1
host=""; prev=""
for a in "$@"; do [[ "$prev" == "-v" ]] && host="${a%%:*}"; prev="$a"; done
args=("$@"); n=${#args[@]}
user="${args[$((n-2))]}"; pass="${args[$((n-1))]}"
printf '%s:$7$stub$%s\n' "$user" "$(printf '%s' "$pass" | sha256sum | cut -c1-16)" >> "$host/passwd"
'''


@unittest.skipUnless(BASH, "bash required")
class InitScript(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        shutil.copytree(os.path.join(ROOT, "backend"), os.path.join(self.tmp, "backend"),
                        ignore=shutil.ignore_patterns(".env", "passwd", "acl", "certs"))
        os.makedirs(os.path.join(self.tmp, "config"))
        shutil.copy(os.path.join(ROOT, "config", "devices.yaml"), os.path.join(self.tmp, "config"))
        self.bin = os.path.join(self.tmp, "bin")
        os.makedirs(self.bin)
        stub = os.path.join(self.bin, "docker")
        with open(stub, "w") as fh:
            fh.write(STUB_DOCKER)
        os.chmod(stub, 0o755)
        self.log = os.path.join(self.tmp, "docker.log")
        self.env = dict(os.environ, PATH=f"{self.bin}:{os.environ['PATH']}", STUB_LOG=self.log)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def init(self, **extra):
        return run([BASH, os.path.join(self.tmp, "backend", "init.sh")], env={**self.env, **extra})

    def dotenv(self):
        out = {}
        with open(os.path.join(self.tmp, "backend", ".env")) as fh:
            for line in fh:
                if "=" in line and not line.startswith("#"):
                    k, v = line.rstrip("\n").split("=", 1)
                    out[k] = v
        return out

    def test_generates_secrets_accounts_and_acl(self):
        r = self.init()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        env = self.dotenv()
        for key, n in (("MQTT_PASSWORD", 24), ("MQTT_GATEWAY_PASSWORD", 24), ("INFLUX_PASSWORD", 24), ("INFLUX_TOKEN", 48),
                       ("GRAFANA_PASSWORD", 24)):
            self.assertRegex(env[key], rf"^[A-Za-z0-9]{{{n}}}$", key)
        self.assertEqual(env["MQTT_GATEWAY_USER"], "gw01")            # taken from config/devices.yaml
        self.assertEqual(len({env[k] for k in ("MQTT_PASSWORD", "MQTT_GATEWAY_PASSWORD", "INFLUX_PASSWORD", "GRAFANA_PASSWORD")}), 4)
        mode = stat.S_IMODE(os.stat(os.path.join(self.tmp, "backend", ".env")).st_mode)
        self.assertEqual(mode, 0o600)
        with open(os.path.join(self.tmp, "backend", "mosquitto", "passwd")) as fh:
            users = [ln.split(":")[0] for ln in fh]
        self.assertEqual(users, [env["MQTT_USER"], "gw01"])
        with open(os.path.join(self.tmp, "backend", "mosquitto", "acl")) as fh:
            acl = fh.read()
        self.assertIn("pattern write m2l/%u/#", acl)
        self.assertIn(f"user {env['MQTT_USER']}", acl)
        self.assertIn("topic read $SYS/#", acl)
        for secret in (env["MQTT_PASSWORD"], env["MQTT_GATEWAY_PASSWORD"], env["INFLUX_TOKEN"]):
            self.assertNotIn(secret, r.stdout + r.stderr, "a secret was printed")
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "backend", ".env.tmp")))

    def test_second_run_keeps_existing_secrets(self):
        self.assertEqual(self.init().returncode, 0)
        first = self.dotenv()
        r = self.init()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("already exists", r.stdout)
        self.assertEqual(self.dotenv(), first)

    def test_failing_docker_stops_the_script(self):
        r = self.init(STUB_FAIL="1")
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn("MQTT accounts:", r.stdout)

    def test_missing_python_or_docker_is_reported(self):
        os.remove(os.path.join(self.bin, "docker"))
        # a PATH that has bash and coreutils but no docker
        minimal = os.path.join(self.tmp, "minimal")
        os.makedirs(minimal)
        for tool in ("bash", "dirname", "cat", "sed", "mv", "rm", "touch", "chmod", "python3", "env"):
            path = shutil.which(tool)
            if path:
                os.symlink(path, os.path.join(minimal, tool))
        r = run([BASH, os.path.join(self.tmp, "backend", "init.sh")], env={"PATH": minimal, "STUB_LOG": self.log})
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("'docker' is required", r.stderr)


@unittest.skipUnless(BASH and shutil.which("openssl"), "bash and openssl required")
class CertScript(unittest.TestCase):
    def test_generates_verifiable_certificates_and_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            shutil.copytree(os.path.join(ROOT, "backend"), os.path.join(tmp, "backend"),
                            ignore=shutil.ignore_patterns(".env", "passwd", "acl", "certs"))
            os.makedirs(os.path.join(tmp, "firmware", "gateway", "include"))
            with open(os.path.join(tmp, "backend", ".env"), "w") as fh:
                fh.write("MQTT_USER=m2l\n")
            r = run([BASH, os.path.join(tmp, "backend", "gen-certs.sh"), "192.168.1.10"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            certs = os.path.join(tmp, "backend", "mosquitto", "certs")
            v = run(["openssl", "verify", "-CAfile", os.path.join(certs, "ca.crt"), os.path.join(certs, "server.crt")])
            self.assertIn("OK", v.stdout)
            san = run(["openssl", "x509", "-in", os.path.join(certs, "server.crt"), "-noout", "-ext", "subjectAltName"])
            self.assertIn("IP Address:192.168.1.10", san.stdout)
            self.assertEqual(stat.S_IMODE(os.stat(os.path.join(certs, "ca.key")).st_mode), 0o600)
            with open(os.path.join(tmp, "firmware", "gateway", "include", "ca_cert.h")) as fh:
                header = fh.read()
            self.assertIn("static const char CA_CERT[]", header)
            self.assertNotIn("PRIVATE KEY", header)
            with open(os.path.join(tmp, "backend", ".env")) as fh:
                self.assertIn("MQTT_PLAIN_BIND=127.0.0.1", fh.read())
            self.assertTrue(re.search(r"BEGIN CERTIFICATE", header))
            r2 = run([BASH, os.path.join(tmp, "backend", "gen-certs.sh")])        # no argument: must fail with usage
            self.assertNotEqual(r2.returncode, 0)


if __name__ == "__main__":
    unittest.main()
