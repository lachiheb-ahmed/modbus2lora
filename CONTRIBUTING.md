# Contributing

Rules (from the v2 roadmap): do not rewrite working modules without a reason; every bug fix ships a regression test (a crashing fuzz
input goes to `tests/fuzz_regressions/`); every feature ships tests; no heap in critical embedded paths; no blocking calls in the radio
path; keep C and Python protocol code in step (golden vectors); never claim hardware validation or security that is not measured or
tested; label figures *measured / simulated / estimated*; keep builds reproducible.

1. `pip install pyyaml` then `make test` (C unit tests with ASan/UBSan, generator check, Python tests) must pass.
2. Protocol changes: update `docs/PROTOCOL.md`, `lib/m2l_core`, `tools/m2l.py` **and** regenerate `tests/golden.txt`
   (the C and Python tests both verify it, so the two implementations cannot drift apart).
3. Keep `lib/m2l_core` free of Arduino/RTOS dependencies and heap allocation.
4. Firmware changes must build in CI (`pio run -d firmware/node`, `pio run -d firmware/gateway`).
