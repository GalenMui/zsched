# zsched -- out-of-context synthesis + implementation for the PYNQ-Z2 part.
# SPDX-License-Identifier: Apache-2.0
#
# Experiment F-3 (docs/research/FEASIBILITY_EXPERIMENTS.md): measure the area
# and Fmax cost of the preemption machinery on XC7Z020, so the claim "Lv3b fits
# on a constrained edge SoC" is backed by numbers rather than assertion.
#
# Usage:
#   vivado -mode batch -source scripts/synth_xc7z020.tcl -tclargs <outdir>

set outdir [lindex $argv 0]
if {$outdir eq ""} { set outdir "build/synth" }
file mkdir $outdir

set part "xc7z020clg400-1"
set period 10.0  ;# 100 MHz, matching the proven PYNQ-Z2 flow (evidence E-3)

puts "zsched: synthesising for $part at [expr 1000.0/$period] MHz"

read_verilog -sv [list \
    rtl/shell/zs_preempt_ctrl.v \
    rtl/accelerators/zs_accel_scan.v \
]

# Out-of-context: no board files are installed (finding E-2), so we target the
# raw part and constrain the clock ourselves rather than relying on a preset.
synth_design -top zs_accel_scan -part $part -mode out_of_context -flatten_hierarchy none
create_clock -name clk -period $period [get_ports clk]

report_utilization -file $outdir/util_accel.rpt
report_timing_summary -file $outdir/timing_accel.rpt

opt_design
place_design
route_design

report_utilization -file $outdir/util_accel_routed.rpt
report_timing_summary -file $outdir/timing_accel_routed.rpt

# Machine-readable summary so scripts/collect_results.py can table it.
set fh [open $outdir/summary.txt w]
puts $fh "part $part"
puts $fh "target_period_ns $period"

set wns [get_property SLACK [get_timing_paths -delay_type max]]
set whs [get_property SLACK [get_timing_paths -delay_type min]]
puts $fh "wns_ns $wns"
puts $fh "whs_ns $whs"
if {$wns >= 0} {
    puts $fh "fmax_mhz [format %.2f [expr 1000.0/($period - $wns)]]"
    puts $fh "timing_met yes"
} else {
    puts $fh "timing_met no"
}

foreach {name ref} {luts LUT ffs FDRE dsps DSP48E1 brams RAMB36E1} {
    set n [llength [get_cells -hierarchical -filter "REF_NAME =~ ${ref}*" -quiet]]
    puts $fh "$name $n"
}
close $fh

puts "zsched: wrote $outdir/summary.txt"
puts "zsched: WNS = $wns ns, WHS = $whs ns"
