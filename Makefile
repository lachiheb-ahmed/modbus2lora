CC      ?= gcc
CFLAGS  ?= -std=c99 -Wall -Wextra -Wpedantic -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CORE    := $(wildcard lib/m2l_core/*.c)
GEN     := build/generated/m2l_generated.h
PY      ?= python3
MAKEFLAGS += --no-print-directory

.PHONY: stack-report cross-test check-all soak mutation-check sim-build system-test docs-check lint netsim fuzz-replay keys firmware-syntax fuzz all gen test test-c test-py gen-check sim backend-init backend-up backend-down clean

all: test

gen: $(GEN)
# Tests and syntax checks use a throw-away key file under build/ so the real config/keys.yaml is never touched.
build/test-keys.yaml:
	@mkdir -p build
	$(PY) tools/gen_keys.py --keys $@ --config config/devices.yaml
$(GEN): config/devices.yaml tools/gen_config.py tools/m2l.py build/test-keys.yaml
	$(PY) tools/gen_config.py config/devices.yaml --keys build/test-keys.yaml --out $(GEN)

# Provision the real keys for firmware builds (config/keys.yaml is git-ignored)
keys:
	$(PY) tools/gen_keys.py

build/test_core: tests/test_core.c $(CORE) $(wildcard lib/m2l_core/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -Ilib/m2l_core $< $(CORE) -o $@ -lm

build/test_logic: tests/test_logic.c $(CORE) $(wildcard lib/m2l_core/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -Ilib/m2l_core $< $(CORE) -o $@ -lm

build/test_secure: tests/test_secure.c $(CORE) $(wildcard lib/m2l_core/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -Ilib/m2l_core $< $(CORE) -o $@ -lm

test-c: build/test_core build/test_logic build/test_secure
	./build/test_core
	./build/test_logic
	./build/test_secure

# Compiles the generated header with the strictest flags to catch generator regressions.
gen-check: $(GEN)
	@mkdir -p build
	printf '#include "m2l_generated.h"\nint main(void){return M2L_DEVICE_COUNT==3 && M2L_DEVICES[0].reg_count==4 ? 0 : 1;}\n' > build/gen_check.c
	$(CC) -std=c99 -Wall -Wextra -Werror -Ilib/m2l_core -Ibuild/generated build/gen_check.c -o build/gen_check && ./build/gen_check

test-py:
	$(PY) -m unittest discover -s tests -p 'test_*.py' -v

# Type-check the firmware sources with g++ against minimal Arduino/FreeRTOS/WiFi stand-ins (real ArduinoJson header,
# downloaded once into build/shim). Catches typos and API misuse; it is NOT a substitute for `pio run`.
build/shim/ArduinoJson.h:
	@mkdir -p build/shim
	curl -fsSL -o $@ https://github.com/bblanchon/ArduinoJson/releases/download/v7.0.4/ArduinoJson-v7.0.4.h

firmware-syntax: $(GEN) build/shim/ArduinoJson.h
	g++ -std=gnu++17 -fsyntax-only -Wall -Wextra -DSERIAL_RX_BUFFER_SIZE=256 -Itests/shim -Ibuild/shim -Ilib/m2l_core -Ilib/e22_ebyte \
	    -Ibuild/generated -Ifirmware/node/include firmware/node/src/main.cpp
	g++ -std=gnu++17 -fsyntax-only -Wall -Wextra -Itests/shim -Ibuild/shim -Ilib/m2l_core -Ilib/e22_ebyte \
	    -Ibuild/generated -Ifirmware/gateway/include firmware/gateway/src/main.cpp
	g++ -std=gnu++17 -fsyntax-only -Wall -Wextra -DMQTT_TLS=1 -Itests/shim -Ibuild/shim -Ilib/m2l_core -Ilib/e22_ebyte \
	    -Ibuild/generated -Ifirmware/gateway/include firmware/gateway/src/main.cpp
	g++ -std=gnu++17 -fsyntax-only -Wall -Wextra -Itests/shim -Ilib/e22_ebyte lib/e22_ebyte/e22.cpp

test: test-c fuzz-replay gen-check test-py docs-check

# Coverage-guided fuzzing of the stream decoder, validator, payload and Modbus parsers, secure open/join (needs clang).
# Independent of every other target: creates its own directories, uses a fixed seed and a bounded run time, keeps
# crash artifacts in build/fuzz-artifacts/ (CI uploads them on failure) and always starts from tests/fuzz_corpus/.
FUZZ_SECONDS ?= 60
fuzz: build/fuzz_core
	@mkdir -p build/fuzz-corpus build/fuzz-artifacts
	cp -n tests/fuzz_corpus/* build/fuzz-corpus/ 2>/dev/null || true
	./build/fuzz_core build/fuzz-corpus -seed=1 -max_total_time=$(FUZZ_SECONDS) -max_len=300 -artifact_prefix=build/fuzz-artifacts/

build/fuzz_core: tests/fuzz_core.c $(CORE) $(wildcard lib/m2l_core/*.h)
	@mkdir -p build
	clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -Ilib/m2l_core tests/fuzz_core.c $(CORE) -o $@

# Replays the committed corpus and any saved crash inputs through the harness WITHOUT clang (plain gcc + sanitizers):
# regression test for every input that ever crashed something.
build/fuzz_replay: tests/fuzz_core.c tests/fuzz_replay_main.c $(CORE) $(wildcard lib/m2l_core/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -Ilib/m2l_core tests/fuzz_core.c tests/fuzz_replay_main.c $(CORE) -o $@ -lm

fuzz-replay: build/fuzz_replay
	./build/fuzz_replay tests/fuzz_corpus tests/fuzz_regressions

# ---- executable system tests: the REAL firmware sources run as two host processes (see tests/sim/sim_runtime.cpp) ----
SIMGEN := build/sim/gen
SIMCORE := $(patsubst lib/m2l_core/%.c,build/sim/core/%.o,$(CORE))
SIMFLAGS := -std=gnu++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -pthread -Wall -Wextra \
    -Itests/shim -Ibuild/shim -Ilib/m2l_core -Ilib/e22_ebyte -I$(SIMGEN)

$(SIMGEN)/m2l_generated.h: tests/sim/devices_sim.yaml tools/gen_config.py tools/m2l.py build/test-keys.yaml
	$(PY) tools/gen_config.py tests/sim/devices_sim.yaml --keys build/test-keys.yaml --out $@

build/sim/core/%.o: lib/m2l_core/%.c $(wildcard lib/m2l_core/*.h)
	@mkdir -p build/sim/core
	$(CC) -std=c99 -O1 -g -fsanitize=address,undefined -Ilib/m2l_core -c $< -o $@

build/sim_node: firmware/node/src/main.cpp lib/e22_ebyte/e22.cpp tests/sim/sim_runtime.cpp $(SIMCORE) $(SIMGEN)/m2l_generated.h build/shim/ArduinoJson.h
	g++ $(SIMFLAGS) -DSERIAL_RX_BUFFER_SIZE=256 -Ifirmware/node/include firmware/node/src/main.cpp lib/e22_ebyte/e22.cpp tests/sim/sim_runtime.cpp $(SIMCORE) -o $@

build/sim_gateway: firmware/gateway/src/main.cpp lib/e22_ebyte/e22.cpp tests/sim/sim_runtime.cpp $(SIMCORE) $(SIMGEN)/m2l_generated.h build/shim/ArduinoJson.h
	g++ $(SIMFLAGS) -Ifirmware/gateway/include firmware/gateway/src/main.cpp lib/e22_ebyte/e22.cpp tests/sim/sim_runtime.cpp $(SIMCORE) -o $@

sim-build: build/sim_node build/sim_gateway

system-test: sim-build
	$(PY) tests/sim/run_system_tests.py $(ARGS)

# Slow extras: 25 simulated minutes of the real firmware; and injection of known bugs to prove the suite can fail
soak: sim-build
	$(PY) tests/sim/soak.py

mutation-check: sim-build
	$(PY) tests/sim/mutation_check.py

# everything that does not need hardware, in one command
check-all: test firmware-syntax lint system-test

# needs gcc-arm-none-eabi gcc-arm-linux-gnueabihf gcc-powerpc-linux-gnu qemu-user (see tools/cross_test.sh)
cross-test:
	./tools/cross_test.sh

stack-report: $(GEN)
	python3 tools/stack_report.py

docs-check:
	$(PY) tools/check_docs.py

lint:
	ruff check tools tests
	shellcheck -x backend/init.sh backend/lib.sh backend/gen-certs.sh tools/cross_test.sh

netsim:
	$(PY) tools/gen_netsim_doc.py

sim:
	$(PY) tools/simulate.py --dry-run --count 3 --interval 0

backend-init:
	./backend/init.sh

backend-up:
	cd backend && docker compose up -d

backend-down:
	cd backend && docker compose down

clean:
	rm -rf build/test_core build/test_logic build/test_secure build/gen_check* build/generated
