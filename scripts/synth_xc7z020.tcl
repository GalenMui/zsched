# zsched -- out-of-context synthesis + implementation for the PYNQ-Z2 part.
# SPDX-License-Identifier: Apache-2.0
#
# Integrated queue-control OOC implementation. Payload DMA is deliberately
# outside this RTL and is represented by the command/transport boundary.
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
    rtl/shell/zs_queue_subsystem_axi.v \
]

# Out-of-context: no board files are installed (finding E-2), so we target the
# raw part and constrain the clock ourselves rather than relying on a preset.
synth_design -top zs_queue_subsystem_axi -part $part -mode out_of_context -flatten_hierarchy rebuilt
create_clock -name clk -period $period [get_ports clk]

report_utilization -file $outdir/util_shell.rpt
report_timing_summary -file $outdir/timing_shell.rpt

opt_design
place_design
route_design

report_utilization -file $outdir/util_shell_routed.rpt
set util_fh [open $outdir/util_shell_routed.rpt r]
set util_report [read $util_fh]
close $util_fh
report_timing_summary -file $outdir/timing_shell_routed.rpt
report_timing -delay_type max -max_paths 20 -path_type full_clock_expanded \
    -file $outdir/critical_paths_routed.rpt
report_route_status -file $outdir/route_status_routed.rpt

proc utilization_used {report label} {
    # Vivado marks some aggregate rows (for example "Slice LUTs*") with a
    # footnote asterisk.  Accept that marker while keeping the label match
    # exact so similarly named sub-rows cannot populate the summary.
    set pattern [format {\|[[:space:]]+%s[*]?[[:space:]]+\|[[:space:]]*([0-9]+)[[:space:]]*\|} $label]
    if {[regexp -- $pattern $report match used]} { return $used }
    return "unavailable"
}

# Machine-readable summary so scripts/collect_results.py can table it.
set fh [open $outdir/summary.txt w]
puts $fh "part $part"
puts $fh "target_period_ns $period"

set wns [get_property SLACK [get_timing_paths -delay_type max]]
set whs [get_property SLACK [get_timing_paths -delay_type min]]
set failing_setup [get_timing_paths -quiet -delay_type max -slack_lesser_than 0]
set failing_hold [get_timing_paths -quiet -delay_type min -slack_lesser_than 0]
set tns 0.0
foreach path $failing_setup { set tns [expr {$tns + [get_property SLACK $path]}] }
set ths 0.0
foreach path $failing_hold { set ths [expr {$ths + [get_property SLACK $path]}] }
puts $fh "wns_ns $wns"
puts $fh "tns_ns [format %.3f $tns]"
puts $fh "whs_ns $whs"
puts $fh "ths_ns [format %.3f $ths]"
puts $fh "failing_setup_paths [llength $failing_setup]"
puts $fh "failing_hold_paths [llength $failing_hold]"
if {$wns >= 0} {
    puts $fh "estimated_fmax_mhz [format %.2f [expr 1000.0/($period - $wns)]]"
    puts $fh "timing_met yes"
} else {
    puts $fh "timing_met no"
}
puts $fh "slice_luts [utilization_used $util_report {Slice LUTs}]"
puts $fh "slice_registers [utilization_used $util_report {Slice Registers}]"
puts $fh "bram_tiles [utilization_used $util_report {Block RAM Tile}]"
puts $fh "dsps [utilization_used $util_report {DSPs}]"
close $fh

puts "zsched: wrote $outdir/summary.txt"
puts "zsched: WNS/TNS = $wns/[format %.3f $tns] ns, WHS/THS = $whs/[format %.3f $ths] ns"
if {$wns < 0 || $whs < 0 || [llength $failing_setup] || [llength $failing_hold]} {
    error "zsched: routed shell does not meet the 100 MHz timing contract"
}
