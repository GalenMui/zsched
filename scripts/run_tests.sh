#!/usr/bin/env bash
# zsched -- full verification sweep.
# SPDX-License-Identifier: Apache-2.0
#
# Runs every gate that can be run without the board. Exits non-zero if any fail.
set -uo pipefail
cd "$(dirname "$0")/.."

fail=0
run() { echo; echo "=== $1 ==="; shift; "$@" || fail=1; }

run "build + unit/integration tests" bash -c '
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null &&
  ninja -C build >/dev/null && (cd build && ctest --output-on-failure -E rtl_)'

run "AddressSanitizer + UBSan" bash -c '
  cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DZS_SANITIZE_ADDRESS=ON >/dev/null &&
  ninja -C build-asan >/dev/null &&
  (cd build-asan && ctest --output-on-failure -E rtl_)'

# TSan aborts with "unexpected memory mapping" under this host kernel's ASLR
# entropy (WSL2 6.18). That is a known TSan/kernel interaction, not a defect
# here, so disable ASLR for the run.
run "ThreadSanitizer" bash -c '
  cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DZS_SANITIZE_THREAD=ON >/dev/null &&
  ninja -C build-tsan >/dev/null &&
  for t in test_state test_policy test_container test_runtime \
           test_preemption test_concurrency test_faults; do
    printf "  %-18s " "$t"
    if setarch -R "./build-tsan/$t" >/dev/null 2>&1; then echo ok
    else echo FAIL; exit 1; fi
  done'

run "RTL preemption equivalence" bash -c '
  mkdir -p build/rtl &&
  iverilog -g2012 -o build/rtl/tb_preempt -s tb_preempt_equivalence \
      rtl/shell/zs_preempt_ctrl.v rtl/accelerators/zs_accel_scan.v \
      rtl/sim/tb_preempt_equivalence.v &&
  ./build/rtl/tb_preempt | tail -4 | grep -q PASS'

if command -v verilator >/dev/null 2>&1; then
  run "Verilator lint" bash -c '
    verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_preempt_ctrl \
        rtl/shell/zs_preempt_ctrl.v &&
    verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_accel_scan \
        rtl/accelerators/zs_accel_scan.v'
fi

if command -v cppcheck >/dev/null 2>&1; then
  run "cppcheck" cppcheck --quiet --error-exitcode=1 --std=c11 \
      --suppress=missingIncludeSystem -Iinclude -I. \
      runtime policies backends
fi

echo
if [ "$fail" -eq 0 ]; then echo "ALL GATES PASSED"; else echo "SOME GATES FAILED"; fi
exit "$fail"
