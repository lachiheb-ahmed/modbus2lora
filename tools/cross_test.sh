#!/usr/bin/env bash
# Cross-architecture verification of the portable core (no hardware needed):
#   1. compile for Cortex-M4 (bare metal, hard-float, -Os, -Werror -Wpedantic) and report the flash/RAM footprint
#   2. run the complete C test suites + fuzz-corpus replay on 32-bit ARM (little-endian) and 32-bit PowerPC (BIG-endian)
#      under qemu-user, which exercises endianness independence, 32-bit size_t/long, and the AES/CCM golden vectors.
# Packages (Debian/Ubuntu): gcc-arm-none-eabi gcc-arm-linux-gnueabihf gcc-powerpc-linux-gnu qemu-user
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/arm

echo "== Cortex-M4 footprint (arm-none-eabi-gcc -Os) =="
FLAGS=(-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16 -Os -ffunction-sections -fdata-sections -std=c99 -Wall -Wextra -Wpedantic -Werror -Ilib/m2l_core)
rm -f build/arm/*.o
for f in lib/m2l_core/*.c; do arm-none-eabi-gcc "${FLAGS[@]}" -c "$f" -o "build/arm/$(basename "$f" .c).o"; done
arm-none-eabi-size -t build/arm/*.o | awk 'NR==1{print} NR>1{printf "%-9s %-7s %-6s %s\n",$1,$2,$3,$6}'

run_target() {
  local name=$1 cc=$2 qemu=$3
  # Do not trust compiler macros for the claim: measure the byte order of the machine that actually executes the code.
  cat > build/endian.c <<'EOC'
#include <stdint.h>
#include <stdio.h>
int main(void) { uint32_t v = 0x01020304u; printf("%s, sizeof(long)=%u, sizeof(size_t)=%u\n", *(uint8_t *)&v == 1 ? "big-endian" : "little-endian",
                                                (unsigned)sizeof(long), (unsigned)sizeof(size_t)); return 0; }
EOC
  $cc -static build/endian.c -o "build/endian.$name"
  echo "== $name: $($cc -dumpmachine), executes as: $($qemu "build/endian.$name") =="
  for t in test_core test_logic test_secure; do
    $cc -std=c99 -O1 -Wall -Wextra -Wpedantic -Werror -static -Ilib/m2l_core "tests/$t.c" lib/m2l_core/*.c -o "build/$t.$name" -lm
    # capture first, then inspect: no `cmd | grep -q` pipeline (grep exiting early can SIGPIPE the writer under pipefail)
    out="$($qemu "build/$t.$name")"
    summary="$(printf '%s\n' "$out" | tail -n 1)"
    printf '  %-12s %s\n' "$t" "$summary"
    case "$summary" in *" 0 failures") ;; *) echo "FAILED on $name"; printf '%s\n' "$out" | tail -n 20; exit 1 ;; esac
  done
  $cc -std=c99 -O1 -static -Ilib/m2l_core tests/fuzz_core.c tests/fuzz_replay_main.c lib/m2l_core/*.c -o "build/fuzz.$name" -lm
  printf '  %-12s ' fuzz-replay; $qemu "build/fuzz.$name" tests/fuzz_corpus tests/fuzz_regressions | tail -1
}
run_target arm32le arm-linux-gnueabihf-gcc qemu-arm
run_target ppc32be powerpc-linux-gnu-gcc qemu-ppc
echo "cross-test OK"
