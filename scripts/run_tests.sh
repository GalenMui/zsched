#!/usr/bin/env bash
# zsched -- all board-independent, pre-synthesis verification gates.
# SPDX-License-Identifier: Apache-2.0
set -uo pipefail

cd "$(dirname "$0")/.."
mkdir -p build/evidence
fail=0

run_logged() {
    name=$1
    logfile=$2
    shift 2
    printf '\n=== %s ===\n' "$name"
    if "$@" 2>&1 | tee "build/evidence/$logfile"; then
        printf '=== PASS: %s ===\n' "$name"
    else
        printf '=== FAIL: %s ===\n' "$name"
        fail=1
    fi
}

run_logged "native strict build + 8 software suites" native.log bash -c '
  cmake -S . -B build/pre-synth/native -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo &&
  cmake --build build/pre-synth/native &&
  ctest --test-dir build/pre-synth/native --output-on-failure -E rtl_'

run_logged "simulator-only compatibility build + 7 software suites" sim-only.log \
    bash -c '
      cmake -S . -B build/pre-synth/sim-only -G Ninja \
            -DCMAKE_BUILD_TYPE=RelWithDebInfo -DZS_WITH_MMIO=OFF &&
      cmake --build build/pre-synth/sim-only &&
      ctest --test-dir build/pre-synth/sim-only --output-on-failure -E rtl_
    '

# LeakSanitizer cannot operate under this WSL host's ptrace restrictions.
# ASan and UBSan remain enabled; set ZS_ENABLE_LSAN=1 on a native Linux host.
asan_options=halt_on_error=1
if test "${ZS_ENABLE_LSAN:-0}" = 1; then
    asan_options=detect_leaks=1:halt_on_error=1
else
    asan_options=detect_leaks=0:halt_on_error=1
fi
run_logged "ASan + UBSan (LSan opt-in: ${ZS_ENABLE_LSAN:-0})" asan-ubsan.log \
    bash -c '
      cmake -S . -B build/pre-synth/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
            -DZS_SANITIZE_ADDRESS=ON &&
      cmake --build build/pre-synth/asan &&
      ASAN_OPTIONS="$1" UBSAN_OPTIONS=halt_on_error=1 \
        ctest --test-dir build/pre-synth/asan --output-on-failure -E rtl_
    ' bash "$asan_options"

# This WSL2 kernel needs ASLR disabled for TSan shadow-memory placement. The
# complete, unsuppressed log is retained so a runtime diagnostic cannot be
# mistaken for an environment skip or a pass.
machine_arch=$(uname -m)
run_logged "ThreadSanitizer under setarch -R" tsan.log bash -c '
  cmake -S . -B build/pre-synth/tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DZS_SANITIZE_THREAD=ON &&
  cmake --build build/pre-synth/tsan &&
  setarch "$1" -R env TSAN_OPTIONS=halt_on_error=1 \
    ctest --test-dir build/pre-synth/tsan --output-on-failure -E rtl_
' bash "$machine_arch"

run_logged "directed RTL integration" rtl.log make rtl
run_logged "Verilator protocol/datapath lint" verilator.log make lint
run_logged "formal controller proof + checkpoint BMC" formal.log make formal

if command -v cppcheck >/dev/null 2>&1; then
    run_logged "cppcheck" cppcheck.log cppcheck --quiet --error-exitcode=1 \
        --std=c11 --enable=warning,performance,portability \
        --suppress=missingIncludeSystem -Iinclude -I. \
        runtime policies backends tools driver/zsched_drv.c driver/zsched_abi.h
else
    printf '\n=== SKIP: cppcheck is not installed ===\n'
fi

run_logged "board script syntax + device-tree overlay" board-preflight.log \
    bash -c '
      bash -n scripts/board/build_host.sh scripts/board/build_driver.sh \
              scripts/board/load_board.sh scripts/board/deploy_pynq.sh &&
      make board-dtbo
    '

kernel_build=/lib/modules/$(uname -r)/build
if test -f "$kernel_build/Makefile"; then
    run_logged "kernel module against running kernel" kernel-module.log \
        make -C "$kernel_build" M="$(pwd)/driver" modules
else
    printf '\n=== SKIP: kernel module (no %s) ===\n' "$kernel_build"
    printf 'target compilation must run on the PYNQ 3.0.1 kernel build tree\n' \
        | tee build/evidence/kernel-module.log
fi

printf '\n'
if test "$fail" -eq 0; then
    echo "ALL PRE-SYNTHESIS GATES PASSED"
else
    echo "ONE OR MORE PRE-SYNTHESIS GATES FAILED"
fi
exit "$fail"
