// Integrated ABI-v3 queue manager + exact-checkpoint scan accelerator.
// Payload data remains an AXI-stream boundary for vendor DMA/DataMover.
// SPDX-License-Identifier: Apache-2.0
`timescale 1ns/1ps
`default_nettype none
module zs_queue_scan_top #(
    parameter integer QUEUE_COUNT = 4,
    parameter integer ADDR_W = 32,
    parameter integer ACCEL_CHUNK_LOG = 6
) (
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME CLK, ASSOCIATED_BUSIF S_AXI_CTRL:M_AXI_RING:M_AXIS_MM2S_CMD:S_AXIS_MM2S_STS:S_AXIS_PAYLOAD, ASSOCIATED_RESET rst_n, FREQ_HZ 100000000" *)
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 CLK CLK" *) input wire clk,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME RST_N, POLARITY ACTIVE_LOW" *)
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 RST_N RST" *) input wire rst_n,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL AWADDR" *) input wire [11:0] s_awaddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL AWVALID" *) input wire s_awvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL AWREADY" *) output wire s_awready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL WDATA" *) input wire [31:0] s_wdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL WSTRB" *) input wire [3:0] s_wstrb,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL WVALID" *) input wire s_wvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL WREADY" *) output wire s_wready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL BRESP" *) output wire [1:0] s_bresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL BVALID" *) output wire s_bvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL BREADY" *) input wire s_bready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL ARADDR" *) input wire [11:0] s_araddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL ARVALID" *) input wire s_arvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL ARREADY" *) output wire s_arready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL RDATA" *) output wire [31:0] s_rdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL RRESP" *) output wire [1:0] s_rresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL RVALID" *) output wire s_rvalid,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME S_AXI_CTRL, PROTOCOL AXI4LITE, DATA_WIDTH 32, ADDR_WIDTH 12" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI_CTRL RREADY" *) input wire s_rready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARADDR" *) output wire [ADDR_W-1:0] m_araddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARLEN" *) output wire [7:0] m_arlen,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARSIZE" *) output wire [2:0] m_arsize,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARBURST" *) output wire [1:0] m_arburst,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARVALID" *) output wire m_arvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING ARREADY" *) input wire m_arready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING RDATA" *) input wire [63:0] m_rdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING RRESP" *) input wire [1:0] m_rresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING RLAST" *) input wire m_rlast,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING RVALID" *) input wire m_rvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING RREADY" *) output wire m_rready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWADDR" *) output wire [ADDR_W-1:0] m_awaddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWLEN" *) output wire [7:0] m_awlen,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWSIZE" *) output wire [2:0] m_awsize,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWBURST" *) output wire [1:0] m_awburst,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWVALID" *) output wire m_awvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING AWREADY" *) input wire m_awready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING WDATA" *) output wire [63:0] m_wdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING WSTRB" *) output wire [7:0] m_wstrb,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING WLAST" *) output wire m_wlast,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING WVALID" *) output wire m_wvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING WREADY" *) input wire m_wready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING BRESP" *) input wire [1:0] m_bresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING BVALID" *) input wire m_bvalid,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME M_AXI_RING, PROTOCOL AXI4, DATA_WIDTH 64, ADDR_WIDTH 32, READ_WRITE_MODE READ_WRITE, MAX_BURST_LENGTH 1" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 M_AXI_RING BREADY" *) output wire m_bready,

    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 M_AXIS_MM2S_CMD TDATA" *) output wire [71:0] m_axis_mm2s_cmd_tdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 M_AXIS_MM2S_CMD TVALID" *) output wire m_axis_mm2s_cmd_tvalid,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME M_AXIS_MM2S_CMD, TDATA_NUM_BYTES 9" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 M_AXIS_MM2S_CMD TREADY" *) input wire m_axis_mm2s_cmd_tready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_MM2S_STS TDATA" *) input wire [7:0] s_axis_mm2s_sts_tdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_MM2S_STS TVALID" *) input wire s_axis_mm2s_sts_tvalid,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME S_AXIS_MM2S_STS, TDATA_NUM_BYTES 1" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_MM2S_STS TREADY" *) output wire s_axis_mm2s_sts_tready,
    input wire payload_dma_error,

    // Payload path supplied by AXI DMA/DataMover in the board design.
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_PAYLOAD TDATA" *) input wire [31:0] s_axis_data,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_PAYLOAD TKEEP" *) input wire [3:0] s_axis_keep,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_PAYLOAD TLAST" *) input wire s_axis_last,
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_PAYLOAD TVALID" *) input wire s_axis_valid,
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME S_AXIS_PAYLOAD, TDATA_NUM_BYTES 4, HAS_TKEEP 1, HAS_TLAST 1" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:axis:1.0 S_AXIS_PAYLOAD TREADY" *) output wire s_axis_ready,
    output wire [63:0] result_accum, output wire [31:0] result_crc,
    output wire irq
);
    wire cmd_valid, cmd_ready;
    wire [1:0] cmd_queue_id;
    wire [63:0] cmd_id, cmd_src_addr, cmd_dst_addr;
    wire [15:0] cmd_opcode, cmd_flags;
    wire [31:0] cmd_work_count;
    wire [127:0] cmd_params;
    wire accel_done, accel_busy, accel_pause, accel_abort, accel_restore;
    wire abort_done, restore_done, quiesced, quiesce_fail;
    wire [15:0] safe_point_cycles;
    wire [127:0] context_out, context_in;
    wire issue_en, at_safe_point, ctx_load, ctx_clear, ctx_valid, ctx_ready;
    wire preempted_live;
    wire [63:0] ctx_accum;
    wire [31:0] ctx_crc, ctx_index;
    reg [63:0] running_cycles;
    reg restore_cmd_pending, payload_fault;
    reg discard_payload, discard_status;
    reg [71:0] restore_cmd_data;
    wire accel_axis_ready;
    wire payload_status_error = s_axis_mm2s_sts_tvalid &&
                                |s_axis_mm2s_sts_tdata[6:4];
    wire payload_error = payload_dma_error || payload_status_error;
    wire payload_error_active = payload_error && !discard_status;
    wire [31:0] resume_words = cmd_work_count - context_in[31:0];

    function [71:0] dm_command;
        input [31:0] address;
        input [22:0] bytes;
        input [3:0] tag;
        begin
            // AXI DataMover v5.1 command: SADDR, reserved, TAG, DRR,
            // EOF, DSA, TYPE(incrementing), BTT.
            dm_command = {address, 4'd0, tag, 1'b0, 1'b1,
                          6'd0, 1'b1, bytes};
        end
    endfunction

    function [22:0] word_bytes;
        input [20:0] words;
        begin word_bytes = {words, 2'b00}; end
    endfunction

    // DataMover commands cannot be cancelled in flight.  After checkpointing,
    // drain and discard the abandoned transfer through TLAST/status before a
    // different queue is allowed to claim the payload stream.
    wire transport_blocked = discard_payload || discard_status;
    assign cmd_ready = !accel_busy && issue_en && !transport_blocked &&
                       !restore_cmd_pending && m_axis_mm2s_cmd_tready;
    assign m_axis_mm2s_cmd_tvalid = !transport_blocked &&
        (restore_cmd_pending || (cmd_valid && !accel_busy && issue_en));
    assign m_axis_mm2s_cmd_tdata = restore_cmd_pending ? restore_cmd_data :
        dm_command(cmd_src_addr[31:0], word_bytes(cmd_work_count[20:0]),
                   {2'b00, cmd_queue_id});
    assign s_axis_mm2s_sts_tready = 1'b1;
    assign s_axis_ready = discard_payload ? 1'b1 : accel_axis_ready;
    assign context_out = {ctx_accum, ctx_crc, ctx_index};
    assign abort_done = ctx_clear;
    assign restore_done = ctx_load;

    zs_queue_subsystem_axi #(.QUEUE_COUNT(QUEUE_COUNT), .ADDR_W(ADDR_W)) u_queue (
        .clk(clk), .rst_n(rst_n),
        .s_awaddr(s_awaddr), .s_awvalid(s_awvalid), .s_awready(s_awready),
        .s_wdata(s_wdata), .s_wstrb(s_wstrb), .s_wvalid(s_wvalid), .s_wready(s_wready),
        .s_bresp(s_bresp), .s_bvalid(s_bvalid), .s_bready(s_bready),
        .s_araddr(s_araddr), .s_arvalid(s_arvalid), .s_arready(s_arready),
        .s_rdata(s_rdata), .s_rresp(s_rresp), .s_rvalid(s_rvalid), .s_rready(s_rready),
        .m_araddr(m_araddr), .m_arlen(m_arlen), .m_arsize(m_arsize),
        .m_arburst(m_arburst), .m_arvalid(m_arvalid), .m_arready(m_arready),
        .m_rdata(m_rdata), .m_rresp(m_rresp), .m_rlast(m_rlast),
        .m_rvalid(m_rvalid), .m_rready(m_rready),
        .m_awaddr(m_awaddr), .m_awlen(m_awlen), .m_awsize(m_awsize),
        .m_awburst(m_awburst), .m_awvalid(m_awvalid), .m_awready(m_awready),
        .m_wdata(m_wdata), .m_wstrb(m_wstrb), .m_wlast(m_wlast),
        .m_wvalid(m_wvalid), .m_wready(m_wready),
        .m_bresp(m_bresp), .m_bvalid(m_bvalid), .m_bready(m_bready),
        .cmd_valid(cmd_valid), .cmd_ready(cmd_ready), .cmd_queue_id(cmd_queue_id),
        .cmd_id(cmd_id), .cmd_opcode(cmd_opcode), .cmd_flags(cmd_flags),
        .cmd_work_count(cmd_work_count), .cmd_src_addr(cmd_src_addr),
        .cmd_dst_addr(cmd_dst_addr), .cmd_params(cmd_params),
        .accel_done(accel_done || payload_error_active),
        .accel_error(payload_fault || payload_error_active),
        .accel_error_code((payload_fault || payload_error_active) ? 32'd8 : 32'd0),
        .accel_result_metadata(cmd_opcode == 3 ? {32'd0,result_crc} : result_accum),
        .accel_work_done({32'd0,ctx_index}), .accel_exec_cycles(running_cycles),
        .accel_pause(accel_pause), .accel_abort(accel_abort),
        .accel_restore(accel_restore), .accel_abort_done(abort_done),
        .accel_restore_done(restore_done), .accel_quiesced(quiesced),
        .accel_quiesce_fail(quiesce_fail), .accel_safe_point_cycles(safe_point_cycles),
        .accel_context_o(context_out), .accel_context_i(context_in), .irq(irq)
    );

    zs_preempt_ctrl u_preempt (
        .clk(clk), .rst_n(rst_n), .pause_req(accel_pause),
        .abort_req(accel_abort), .resume_req(accel_restore),
        .quiesced(quiesced), .quiesce_fail(quiesce_fail),
        .safe_point_cycles(safe_point_cycles), .preempted_live(preempted_live),
        .issue_en(issue_en), .at_safe_point(at_safe_point), .busy(accel_busy),
        .ctx_load(ctx_load), .ctx_clear(ctx_clear), .ctx_valid(ctx_valid),
        .ctx_ready(ctx_ready)
    );

    zs_accel_scan #(.CHUNK_LOG(ACCEL_CHUNK_LOG)) u_accel (
        .clk(clk), .rst_n(rst_n), .start(cmd_valid && cmd_ready),
        .opcode(cmd_opcode == 3 ? 2'd1 : 2'd0), .total(cmd_work_count),
        .done(accel_done), .busy(accel_busy), .issue_en(issue_en),
        .at_safe_point(at_safe_point), .ctx_load(ctx_load), .ctx_clear(ctx_clear),
        .ctx_ready(ctx_ready), .ctx_accum_o(ctx_accum), .ctx_crc_o(ctx_crc),
        .ctx_index_o(ctx_index), .ctx_accum_i(context_in[127:64]),
        .ctx_crc_i(context_in[63:32]), .ctx_index_i(context_in[31:0]),
        .s_data(s_axis_data), .s_valid(s_axis_valid && !discard_payload),
        .s_ready(accel_axis_ready),
        .result_accum(result_accum), .result_crc(result_crc)
    );

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            running_cycles <= 0;
            restore_cmd_pending <= 0;
            restore_cmd_data <= 0;
            payload_fault <= 0;
            discard_payload <= 0;
            discard_status <= 0;
        end else begin
            if (cmd_valid && cmd_ready) begin
                running_cycles <= 0;
                payload_fault <= 0;
            end else if (accel_busy) running_cycles <= running_cycles + 1;
            if (accel_restore) begin
                restore_cmd_pending <= 1;
                restore_cmd_data <= dm_command(
                    cmd_src_addr[31:0] + (context_in[31:0] << 2),
                    word_bytes(resume_words[20:0]),
                    {2'b00, cmd_queue_id});
                payload_fault <= 0;
            end else if (restore_cmd_pending && !transport_blocked &&
                         m_axis_mm2s_cmd_tready)
                restore_cmd_pending <= 0;
            if (accel_abort) begin
                discard_payload <= 1;
                discard_status <= 1;
            end
            if (discard_payload && s_axis_valid && s_axis_last)
                discard_payload <= 0;
            if (discard_status && s_axis_mm2s_sts_tvalid)
                discard_status <= 0;
            if (payload_error_active) payload_fault <= 1;
        end
    end

    wire _unused_command_transport = &{1'b0, cmd_queue_id, cmd_id,
        cmd_flags, cmd_src_addr[63:32], cmd_dst_addr, cmd_params, ctx_valid,
        s_axis_keep, s_axis_last, s_axis_mm2s_sts_tdata[7],
        s_axis_mm2s_sts_tdata[3:0], preempted_live, resume_words[31:21]};
endmodule
`default_nettype wire
