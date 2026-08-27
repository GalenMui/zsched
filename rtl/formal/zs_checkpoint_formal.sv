// zsched -- bounded formal harness for checkpoint safety and progress.
// SPDX-License-Identifier: Apache-2.0

`timescale 1ns / 1ps
`default_nettype none

module zs_checkpoint_formal;
    (* gclk *) reg clk;
    reg rst_n = 1'b0;
    reg past_valid = 1'b0;

    (* anyseq *) reg start;
    (* anyseq *) reg [1:0] opcode;
    (* anyseq *) reg [7:0] total;
    (* anyseq *) reg pause_req;
    (* anyseq *) reg abort_req;
    (* anyseq *) reg resume_req;
    (* anyseq *) reg [31:0] s_data;
    (* anyseq *) reg s_valid;
    (* anyseq *) reg [63:0] ctx_accum_i;
    (* anyseq *) reg [31:0] ctx_crc_i;
    (* anyseq *) reg [7:0] ctx_index_i;

    wire done;
    wire busy;
    wire quiesced;
    wire quiesce_fail;
    wire [15:0] safe_point_cycles;
    wire preempted_live;
    wire issue_en;
    wire at_safe_point;
    wire ctx_load;
    wire ctx_clear;
    wire ctx_valid;
    wire ctx_ready;
    wire [63:0] ctx_accum_o;
    wire [31:0] ctx_crc_o;
    wire [7:0] ctx_index_o;
    wire s_ready;
    wire [63:0] result_accum;
    wire [31:0] result_crc;

    zs_preempt_ctrl #(.QUIESCE_TIMEOUT(4)) u_ctrl (
        .clk(clk), .rst_n(rst_n), .pause_req(pause_req),
        .abort_req(abort_req), .resume_req(resume_req),
        .quiesced(quiesced), .quiesce_fail(quiesce_fail),
        .safe_point_cycles(safe_point_cycles),
        .preempted_live(preempted_live), .issue_en(issue_en),
        .at_safe_point(at_safe_point), .busy(busy),
        .ctx_load(ctx_load), .ctx_clear(ctx_clear),
        .ctx_valid(ctx_valid), .ctx_ready(ctx_ready)
    );

    zs_accel_scan #(.IDX_W(8), .CHUNK_LOG(2)) u_accel (
        .clk(clk), .rst_n(rst_n), .start(start), .opcode(opcode),
        .total(total), .done(done), .busy(busy), .issue_en(issue_en),
        .at_safe_point(at_safe_point), .ctx_load(ctx_load),
        .ctx_clear(ctx_clear), .ctx_ready(ctx_ready),
        .ctx_accum_o(ctx_accum_o), .ctx_crc_o(ctx_crc_o),
        .ctx_index_o(ctx_index_o), .ctx_accum_i(ctx_accum_i),
        .ctx_crc_i(ctx_crc_i), .ctx_index_i(ctx_index_i),
        .s_data(s_data), .s_valid(s_valid), .s_ready(s_ready),
        .result_accum(result_accum), .result_crc(result_crc)
    );

    always @(posedge clk) begin
        past_valid <= 1'b1;
        if (!past_valid) begin
            assume(!rst_n);
        end else begin
            rst_n <= 1'b1;
            assume(!(abort_req && resume_req));
            assume(!start || !busy);

            // P-1: a continuously quiesced context is immutable.
            if ($past(quiesced) && quiesced) begin
                assert(ctx_accum_o == $past(ctx_accum_o));
                assert(ctx_crc_o == $past(ctx_crc_o));
                assert(ctx_index_o == $past(ctx_index_o));
            end
            // P-3: imported state is observable on the following cycle.
            if ($past(ctx_load)) begin
                assert(ctx_accum_o == $past(ctx_accum_i));
                assert(ctx_crc_o == $past(ctx_crc_i));
                assert(ctx_index_o == $past(ctx_index_i));
            end
            // P-4/P-5: stopped engines neither consume nor mutate state.
            if (quiesced) assert(!s_ready);
            assert(!s_ready || busy);
            assert(!(ctx_load && ctx_clear));
        end

        cover(quiesced && busy);
        cover(ctx_load);
        cover(done);
    end

    wire _unused = &{1'b0, safe_point_cycles, preempted_live,
                     result_accum, result_crc};
endmodule

`default_nettype wire
