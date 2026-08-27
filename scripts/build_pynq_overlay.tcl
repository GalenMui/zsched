# zsched -- routed ABI-v3 PYNQ-Z2 PS/PL design.
# SPDX-License-Identifier: Apache-2.0
#
# Produces a bitstream and XSA entirely offline. Programming the board and
# validating Linux/DMA/IRQ behavior are separate bring-up steps.
# Usage: vivado -mode batch -source scripts/build_pynq_overlay.tcl \
#              -tclargs <outdir>
# Set ZS_VIVADO_RESUME=1 to reuse a previously generated project after a host
# interruption.  Completed synthesis runs are retained; an incomplete
# implementation run is reset and restarted from the synthesized checkpoint.

set outdir [lindex $argv 0]
if {$outdir eq ""} { set outdir "build/overlay" }
# IP OOC synthesis is memory-heavy (about 2.9 GiB per worker on Vivado 2025.2).
# Default to one worker so the flow is reliable on 12 GiB development hosts;
# larger machines may opt in with ZS_VIVADO_JOBS.
set jobs 1
if {[info exists ::env(ZS_VIVADO_JOBS)]} {
    set jobs $::env(ZS_VIVADO_JOBS)
}
set outdir [file normalize $outdir]
set project_dir [file join $outdir project]
set project_name "zsched_pynq"
set bd_name "zsched_overlay"
set part "xc7z020clg400-1"
set control_address "0x43C00000"
set control_range "4K"

file mkdir $outdir
foreach product {zsched.bit zsched.hwh zsched.xsa manifest.txt} {
    set stale_product [file join $outdir $product]
    if {[file exists $stale_product]} { file delete -force $stale_product }
}

set resume 0
if {[info exists ::env(ZS_VIVADO_RESUME)] && $::env(ZS_VIVADO_RESUME) eq "1"} {
    set resume 1
}

if {$resume} {
    set project_file [file join $project_dir ${project_name}.xpr]
    if {![file exists $project_file]} {
        error "zsched: cannot resume; project does not exist at $project_file"
    }
    open_project $project_file
} else {
create_project -force $project_name $project_dir -part $part
set_property target_language Verilog [current_project]
set_property source_mgmt_mode All [current_project]
add_files -norecurse [list \
    [file normalize rtl/shell/zs_preempt_ctrl.v] \
    [file normalize rtl/accelerators/zs_accel_scan.v] \
    [file normalize rtl/shell/zs_queue_subsystem_axi.v] \
    [file normalize rtl/shell/zs_queue_scan_top.v]]
update_compile_order -fileset sources_1

create_bd_design $bd_name
create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7:* ps7
set_property -dict [list \
    CONFIG.PCW_USE_M_AXI_GP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP0 {1} \
    CONFIG.PCW_USE_S_AXI_HP1 {1} \
    CONFIG.PCW_USE_FABRIC_INTERRUPT {1} \
    CONFIG.PCW_IRQ_F2P_INTR {1} \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ {100}] [get_bd_cells ps7]
apply_bd_automation -rule xilinx.com:bd_rule:processing_system7 \
    -config {make_external "FIXED_IO, DDR" apply_board_preset "0"} \
    [get_bd_cells ps7]

create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:* rst0
create_bd_cell -type ip -vlnv xilinx.com:ip:util_vector_logic:* reset_inv
set_property -dict [list CONFIG.C_SIZE {1} CONFIG.C_OPERATION {not}] \
    [get_bd_cells reset_inv]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect:* ctrl_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells ctrl_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect:* ring_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells ring_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect:* payload_ic
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {1}] [get_bd_cells payload_ic]
create_bd_cell -type ip -vlnv xilinx.com:ip:axi_datamover:* payload_dm
set_property -dict [list \
    CONFIG.c_enable_s2mm {0} \
    CONFIG.c_m_axi_mm2s_addr_width {32} \
    CONFIG.c_m_axi_mm2s_data_width {64} \
    CONFIG.c_m_axis_mm2s_tdata_width {32} \
    CONFIG.c_mm2s_btt_used {23} \
    CONFIG.c_mm2s_burst_size {8} \
    CONFIG.c_include_mm2s_dre {false}] [get_bd_cells payload_dm]
create_bd_cell -type module -reference zs_queue_scan_top scan0

# Control is PS GP0 -> AXI interconnect -> the 4 KiB ABI-v3 CSR aperture.
connect_bd_intf_net [get_bd_intf_pins ps7/M_AXI_GP0] \
                    [get_bd_intf_pins ctrl_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins ctrl_ic/M00_AXI] \
                    [get_bd_intf_pins scan0/S_AXI_CTRL]

# Queue descriptors/completions use HP0. Payload reads use a separate vendor
# DataMover on HP1; custom RTL never implements bulk DMA.
connect_bd_intf_net [get_bd_intf_pins scan0/M_AXI_RING] \
                    [get_bd_intf_pins ring_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins ring_ic/M00_AXI] \
                    [get_bd_intf_pins ps7/S_AXI_HP0]
connect_bd_intf_net [get_bd_intf_pins payload_dm/M_AXI_MM2S] \
                    [get_bd_intf_pins payload_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins payload_ic/M00_AXI] \
                    [get_bd_intf_pins ps7/S_AXI_HP1]
connect_bd_intf_net [get_bd_intf_pins scan0/M_AXIS_MM2S_CMD] \
                    [get_bd_intf_pins payload_dm/S_AXIS_MM2S_CMD]
connect_bd_intf_net [get_bd_intf_pins payload_dm/M_AXIS_MM2S_STS] \
                    [get_bd_intf_pins scan0/S_AXIS_MM2S_STS]
connect_bd_intf_net [get_bd_intf_pins payload_dm/M_AXIS_MM2S] \
                    [get_bd_intf_pins scan0/S_AXIS_PAYLOAD]

# One 100 MHz clock domain with synchronized active-low PL reset.
connect_bd_net [get_bd_pins ps7/FCLK_CLK0] \
    [get_bd_pins ps7/M_AXI_GP0_ACLK] \
    [get_bd_pins ps7/S_AXI_HP0_ACLK] \
    [get_bd_pins ps7/S_AXI_HP1_ACLK] \
    [get_bd_pins rst0/slowest_sync_clk] \
    [get_bd_pins ctrl_ic/ACLK] [get_bd_pins ctrl_ic/S00_ACLK] \
    [get_bd_pins ctrl_ic/M00_ACLK] \
    [get_bd_pins ring_ic/ACLK] [get_bd_pins ring_ic/S00_ACLK] \
    [get_bd_pins ring_ic/M00_ACLK] \
    [get_bd_pins payload_ic/ACLK] [get_bd_pins payload_ic/S00_ACLK] \
    [get_bd_pins payload_ic/M00_ACLK] \
    [get_bd_pins payload_dm/m_axi_mm2s_aclk] \
    [get_bd_pins payload_dm/m_axis_mm2s_cmdsts_aclk] \
    [get_bd_pins scan0/clk]
connect_bd_net [get_bd_pins ps7/FCLK_RESET0_N] [get_bd_pins reset_inv/Op1]
connect_bd_net [get_bd_pins reset_inv/Res] [get_bd_pins rst0/ext_reset_in]
connect_bd_net [get_bd_pins rst0/interconnect_aresetn] \
    [get_bd_pins ctrl_ic/ARESETN] [get_bd_pins ring_ic/ARESETN] \
    [get_bd_pins payload_ic/ARESETN]
connect_bd_net [get_bd_pins rst0/peripheral_aresetn] \
    [get_bd_pins ctrl_ic/S00_ARESETN] [get_bd_pins ctrl_ic/M00_ARESETN] \
    [get_bd_pins ring_ic/S00_ARESETN] [get_bd_pins ring_ic/M00_ARESETN] \
    [get_bd_pins payload_ic/S00_ARESETN] [get_bd_pins payload_ic/M00_ARESETN] \
    [get_bd_pins payload_dm/m_axi_mm2s_aresetn] \
    [get_bd_pins payload_dm/m_axis_mm2s_cmdsts_aresetn] \
    [get_bd_pins scan0/rst_n]
connect_bd_net [get_bd_pins payload_dm/mm2s_err] \
               [get_bd_pins scan0/payload_dma_error]
connect_bd_net [get_bd_pins scan0/irq] [get_bd_pins ps7/IRQ_F2P]

assign_bd_address
set control_seg [get_bd_addr_segs -quiet scan0/S_AXI_CTRL/*]
if {[llength $control_seg] != 1} {
    error "zsched: expected one control slave segment, found [llength $control_seg]"
}
assign_bd_address -offset $control_address -range $control_range -force \
    -target_address_space [get_bd_addr_spaces ps7/Data] $control_seg

validate_bd_design
save_bd_design
write_bd_tcl -force [file join $outdir zsched_block_design.tcl]
set address_map [open [file join $outdir address_map.txt] w]
foreach address_space [get_bd_addr_spaces] {
    puts $address_map "address_space [get_property NAME $address_space]"
    foreach segment [get_bd_addr_segs -quiet -of_objects $address_space] {
        puts $address_map [format "  %-56s offset=%s range=%s" \
            [get_property NAME $segment] [get_property OFFSET $segment] \
            [get_property RANGE $segment]]
    }
}
close $address_map
set wrapper [make_wrapper -files [get_files ${bd_name}.bd] -top]
add_files -norecurse $wrapper
set_property top ${bd_name}_wrapper [current_fileset]
update_compile_order -fileset sources_1

}

set synth_status [get_property STATUS [get_runs synth_1]]
if {![string match "*Complete*" $synth_status]} {
    launch_runs synth_1 -jobs $jobs
    wait_on_run synth_1
    set synth_status [get_property STATUS [get_runs synth_1]]
}
if {![string match "*Complete*" $synth_status]} {
    error "zsched: overlay synthesis failed: $synth_status"
}
set route_status [get_property STATUS [get_runs impl_1]]
if {![string match "*Complete*" $route_status]} {
    if {$resume} { reset_run impl_1 }
    launch_runs impl_1 -to_step route_design -jobs $jobs
    wait_on_run impl_1
    set route_status [get_property STATUS [get_runs impl_1]]
}
if {![string match "*Complete*" $route_status]} {
    error "zsched: overlay route failed: $route_status"
}

open_run impl_1
report_utilization -file [file join $outdir utilization_routed.rpt]
set timing_report_path [file join $outdir timing_routed.rpt]
report_timing_summary -check_timing_verbose -file $timing_report_path
report_timing -delay_type max -max_paths 20 -path_type full_clock_expanded \
    -file [file join $outdir critical_paths_routed.rpt]
report_clock_utilization -file [file join $outdir clock_utilization.rpt]
report_route_status -file [file join $outdir route_status.rpt]
report_drc -file [file join $outdir drc_routed.rpt]
set serious_drc [get_drc_violations -quiet -filter \
    {SEVERITY == Error || SEVERITY == {Critical Warning}}]
set warning_drc [get_drc_violations -quiet -filter {SEVERITY == Warning}]
set advisory_drc [get_drc_violations -quiet -filter {SEVERITY == Advisory}]
report_methodology -file [file join $outdir methodology_routed.rpt]

set setup_path [get_timing_paths -quiet -delay_type max -max_paths 1]
set hold_path [get_timing_paths -quiet -delay_type min -max_paths 1]
set wns [expr {[llength $setup_path] ? [get_property SLACK $setup_path] : 0.0}]
set whs [expr {[llength $hold_path] ? [get_property SLACK $hold_path] : 0.0}]
set failing_setup [get_timing_paths -quiet -delay_type max -slack_lesser_than 0]
set failing_hold [get_timing_paths -quiet -delay_type min -slack_lesser_than 0]
# Vivado 2025.2 supports -unconstrained on report_timing, but not on
# get_timing_paths.  The verbose timing summary already runs check_timing;
# extract its no-clock and unconstrained-internal-endpoint counts so this gate
# remains machine-readable without depending on an unsupported query option.
set timing_report_handle [open $timing_report_path r]
set timing_report_text [read $timing_report_handle]
close $timing_report_handle
if {![regexp {checking no_clock \(([0-9]+)\)} $timing_report_text match no_clock_count] ||
    ![regexp {checking unconstrained_internal_endpoints \(([0-9]+)\)} \
        $timing_report_text match unconstrained_endpoint_count]} {
    error "zsched: could not parse check_timing coverage from $timing_report_path"
}
set unconstrained [expr {$no_clock_count + $unconstrained_endpoint_count}]
if {$wns < 0 || $whs < 0 || [llength $failing_setup] || [llength $failing_hold]} {
    error "zsched: routed overlay does not meet the 100 MHz setup/hold contract"
}
if {$unconstrained != 0} {
    error "zsched: routed overlay has $unconstrained unclocked/unconstrained endpoint(s)"
}
if {[llength $serious_drc]} {
    error "zsched: routed overlay has [llength $serious_drc] serious DRC violation(s)"
}

# Generate offline-loadable artifacts only after routed signoff passes.  A
# resumed flow may already have a valid bitstream from an earlier invocation.
set bit_src [file join $project_dir ${project_name}.runs impl_1 ${bd_name}_wrapper.bit]
if {!$resume || ![file exists $bit_src]} {
    launch_runs impl_1 -to_step write_bitstream -jobs $jobs
    wait_on_run impl_1
}
set bit_status [get_property STATUS [get_runs impl_1]]
if {![string match "*Complete*" $bit_status]} {
    error "zsched: bitstream generation failed: $bit_status"
}
set hwh_src [file join $project_dir ${project_name}.gen sources_1 bd $bd_name \
                 hw_handoff ${bd_name}.hwh]
if {![file exists $bit_src] || ![file exists $hwh_src]} {
    error "zsched: expected bit/HWH products were not generated"
}
file copy -force $bit_src [file join $outdir zsched.bit]
file copy -force $hwh_src [file join $outdir zsched.hwh]
write_hw_platform -fixed -include_bit -force [file join $outdir zsched.xsa]

set util_report [report_utilization -return_string]
proc utilization_used {report label} {
    set pattern [format {\|[[:space:]]+%s[*]?[[:space:]]+\|[[:space:]]*([0-9]+(?:\.[0-9]+)?)[[:space:]]*\|} $label]
    if {[regexp -- $pattern $report match used]} { return $used }
    return "unavailable"
}
set git_hash "unknown"
set git_dirty "unknown"
if {![catch {exec git rev-parse HEAD} git_output]} { set git_hash [string trim $git_output] }
if {![catch {exec git status --porcelain} status_output]} {
    set git_dirty [expr {[string trim $status_output] eq "" ? "no" : "yes"}]
}
set manifest [open [file join $outdir manifest.txt] w]
puts $manifest "abi_version 3"
puts $manifest "pynq_image_assumed 3.0.1"
puts $manifest "part $part"
puts $manifest "clock_hz 100000000"
puts $manifest "control_address $control_address"
puts $manifest "control_range_bytes 4096"
puts $manifest "ring_memory_port S_AXI_HP0"
puts $manifest "payload_memory_port S_AXI_HP1"
puts $manifest "payload_engine axi_datamover_5_1_mm2s"
puts $manifest "vivado_jobs $jobs"
puts $manifest "vivado [version -short]"
puts $manifest "git_commit $git_hash"
puts $manifest "git_dirty $git_dirty"
puts $manifest "wns_ns $wns"
puts $manifest "tns_ns 0.000"
puts $manifest "whs_ns $whs"
puts $manifest "ths_ns 0.000"
puts $manifest "unconstrained_paths $unconstrained"
puts $manifest "serious_drc_violations [llength $serious_drc]"
puts $manifest "drc_warnings [llength $warning_drc]"
puts $manifest "drc_advisories [llength $advisory_drc]"
puts $manifest "slice_luts [utilization_used $util_report {Slice LUTs}]"
puts $manifest "slice_registers [utilization_used $util_report {Slice Registers}]"
puts $manifest "bram_tiles [utilization_used $util_report {Block RAM Tile}]"
puts $manifest "dsps [utilization_used $util_report {DSPs}]"
close $manifest

puts "zsched: offline overlay products written to $outdir"
puts "zsched: routed WNS=$wns ns, WHS=$whs ns, TNS/THS=0"
