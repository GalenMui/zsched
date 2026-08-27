# zsched -- convenience wrapper around CMake, iverilog and Vivado.
# SPDX-License-Identifier: Apache-2.0

BUILD   ?= build
CMAKE_BUILD ?= $(BUILD)/cmake
GEN     ?= Ninja
PART    ?= xc7z020clg400-1

.PHONY: all build test check asan tsan rtl rtl-sim lint formal board-dtbo synth overlay bench clean help

all: build

build:
	cmake -S . -B $(CMAKE_BUILD) -G "$(GEN)" -DCMAKE_BUILD_TYPE=RelWithDebInfo
	cmake --build $(CMAKE_BUILD)

test: build
	cd $(CMAKE_BUILD) && ctest --output-on-failure

## Full verification sweep: tests + ASan + TSan + RTL + lint
check:
	./scripts/run_tests.sh

asan:
	cmake -S . -B $(BUILD)/pre-synth/asan -G "$(GEN)" -DCMAKE_BUILD_TYPE=Debug -DZS_SANITIZE_ADDRESS=ON
	cmake --build $(BUILD)/pre-synth/asan && cd $(BUILD)/pre-synth/asan && ctest --output-on-failure -E rtl_

tsan:
	cmake -S . -B $(BUILD)/pre-synth/tsan -G "$(GEN)" -DCMAKE_BUILD_TYPE=Debug -DZS_SANITIZE_THREAD=ON
	cmake --build $(BUILD)/pre-synth/tsan
	setarch $$(uname -m) -R env TSAN_OPTIONS=halt_on_error=1 \
	    ctest --test-dir $(BUILD)/pre-synth/tsan --output-on-failure -E rtl_

rtl-sim:
	@mkdir -p $(BUILD)/rtl
	iverilog -g2012 -o $(BUILD)/rtl/tb_preempt -s tb_preempt_equivalence \
	    rtl/shell/zs_preempt_ctrl.v rtl/accelerators/zs_accel_scan.v \
	    rtl/sim/tb_preempt_equivalence.v
	./$(BUILD)/rtl/tb_preempt
	iverilog -g2012 -o $(BUILD)/rtl/tb_axi_checkpoint -s tb_axi_checkpoint_integration \
	    rtl/shell/zs_preempt_ctrl.v rtl/accelerators/zs_accel_scan.v \
	    rtl/shell/zs_accel_shell_axi.v rtl/sim/tb_axi_checkpoint_integration.v
	./$(BUILD)/rtl/tb_axi_checkpoint
	iverilog -g2012 -o $(BUILD)/rtl/tb_queue_subsystem -s tb_queue_subsystem \
	    rtl/shell/zs_queue_subsystem_axi.v rtl/sim/tb_queue_subsystem.v
	./$(BUILD)/rtl/tb_queue_subsystem
	iverilog -g2012 -o $(BUILD)/rtl/tb_queue_scan_top -s tb_queue_scan_top \
	    rtl/shell/zs_queue_subsystem_axi.v rtl/shell/zs_preempt_ctrl.v \
	    rtl/accelerators/zs_accel_scan.v rtl/shell/zs_queue_scan_top.v \
	    rtl/sim/tb_queue_scan_top.v
	./$(BUILD)/rtl/tb_queue_scan_top

rtl: rtl-sim

lint:
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_preempt_ctrl rtl/shell/zs_preempt_ctrl.v
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_accel_scan rtl/accelerators/zs_accel_scan.v
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_accel_shell_axi \
	    rtl/shell/zs_preempt_ctrl.v rtl/accelerators/zs_accel_scan.v \
	    rtl/shell/zs_accel_shell_axi.v
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_queue_subsystem_axi \
	    rtl/shell/zs_queue_subsystem_axi.v
	verilator --lint-only -Wall -Wno-DECLFILENAME --top-module zs_queue_scan_top \
	    rtl/shell/zs_queue_subsystem_axi.v rtl/shell/zs_preempt_ctrl.v \
	    rtl/accelerators/zs_accel_scan.v rtl/shell/zs_queue_scan_top.v

formal:
	cd rtl/formal && sby -f zs_preempt_ctrl.sby prove
	cd rtl/formal && sby -f zs_preempt_ctrl.sby cover
	cd rtl/formal && sby -f zs_checkpoint.sby bmc
	cd rtl/formal && sby -f zs_checkpoint.sby cover

board-dtbo:
	@mkdir -p $(BUILD)/board
	dtc -@ -I dts -O dtb -o $(BUILD)/board/zsched.dtbo \
	    scripts/board/zsched.dts

## Experiment F-3: area and Fmax on the PYNQ-Z2 part
synth:
	vivado -mode batch -nojournal -nolog -source scripts/synth_xc7z020.tcl -tclargs $(BUILD)/synth
	@cat $(BUILD)/synth/summary.txt

overlay:
	vivado -mode batch -nojournal -nolog -source scripts/build_pynq_overlay.tcl -tclargs $(BUILD)/overlay
	@cat $(BUILD)/overlay/manifest.txt

bench: build
	./$(CMAKE_BUILD)/zsbench --seed 20260728 --csv results/bench_sim.csv

clean:
	rm -rf $(CMAKE_BUILD) $(BUILD)/pre-synth $(BUILD)/rtl $(BUILD)/board

help:
	@grep -E '^[a-z-]+:' Makefile | sed 's/:.*//' | sort | tr '\n' ' '; echo
