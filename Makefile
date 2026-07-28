# zsched -- convenience wrapper around CMake, iverilog and Vivado.
# SPDX-License-Identifier: Apache-2.0

BUILD   ?= build
GEN     ?= Ninja
PART    ?= xc7z020clg400-1

.PHONY: all build test asan tsan rtl-sim lint synth bench clean help

all: build

build:
	cmake -S . -B $(BUILD) -G "$(GEN)" -DCMAKE_BUILD_TYPE=RelWithDebInfo
	cmake --build $(BUILD)

test: build
	cd $(BUILD) && ctest --output-on-failure

## Full verification sweep: tests + ASan + TSan + RTL + lint
check:
	./scripts/run_tests.sh

asan:
	cmake -S . -B build-asan -G "$(GEN)" -DCMAKE_BUILD_TYPE=Debug -DZS_SANITIZE_ADDRESS=ON
	cmake --build build-asan && cd build-asan && ctest --output-on-failure -E rtl_

tsan:
	cmake -S . -B build-tsan -G "$(GEN)" -DCMAKE_BUILD_TYPE=Debug -DZS_SANITIZE_THREAD=ON
	cmake --build build-tsan
	@for t in test_state test_policy test_container test_runtime test_preemption test_concurrency test_faults; do \
	  printf "  %-18s " $$t; setarch -R ./build-tsan/$$t >/dev/null 2>&1 && echo ok || echo FAIL; done

rtl-sim:
	@mkdir -p $(BUILD)/rtl
	iverilog -g2012 -o $(BUILD)/rtl/tb_preempt -s tb_preempt_equivalence \
	    rtl/shell/zs_preempt_ctrl.v rtl/accelerators/zs_accel_scan.v \
	    rtl/sim/tb_preempt_equivalence.v
	./$(BUILD)/rtl/tb_preempt

lint:
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_preempt_ctrl rtl/shell/zs_preempt_ctrl.v
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_accel_scan rtl/accelerators/zs_accel_scan.v

## Experiment F-3: area and Fmax on the PYNQ-Z2 part
synth:
	vivado -mode batch -nojournal -nolog -source scripts/synth_xc7z020.tcl -tclargs $(BUILD)/synth
	@cat $(BUILD)/synth/summary.txt

bench: build
	./$(BUILD)/zsbench --seed 20260728 --csv results/bench_sim.csv

clean:
	rm -rf $(BUILD) build-asan build-tsan

help:
	@grep -E '^[a-z-]+:' Makefile | sed 's/:.*//' | sort | tr '\n' ' '; echo
