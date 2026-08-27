// zsched -- unbounded formal harness for the checkpoint controller.
// SPDX-License-Identifier: Apache-2.0

`timescale 1ns / 1ps
`default_nettype none

module zs_preempt_ctrl_formal;
    (* gclk *) reg clk;
    reg rst_n = 1'b0;
    reg past_valid = 1'b0;

    (* anyseq *) reg pause_req;
    (* anyseq *) reg abort_req;
    (* anyseq *) reg resume_req;
    (* anyseq *) reg at_safe_point;
    (* anyseq *) reg busy;
    (* anyseq *) reg ctx_ready;

    wire quiesced;
    wire quiesce_fail;
    wire [15:0] safe_point_cycles;
    wire preempted_live;
    wire issue_en;
    wire ctx_load;
    wire ctx_clear;
    wire ctx_valid;

    zs_preempt_ctrl #(.QUIESCE_TIMEOUT(4)) dut (
        .clk(clk), .rst_n(rst_n), .pause_req(pause_req),
        .abort_req(abort_req), .resume_req(resume_req),
        .quiesced(quiesced), .quiesce_fail(quiesce_fail),
        .safe_point_cycles(safe_point_cycles),
        .preempted_live(preempted_live), .issue_en(issue_en),
        .at_safe_point(at_safe_point), .busy(busy), .ctx_load(ctx_load),
        .ctx_clear(ctx_clear), .ctx_valid(ctx_valid), .ctx_ready(ctx_ready)
    );

    always @(posedge clk) begin
        past_valid <= 1'b1;
        if (!past_valid) begin
            assume(!rst_n);
        end else begin
            rst_n <= 1'b1;
            assume(!(abort_req && resume_req));
            if (rst_n) begin
                assert(!(ctx_load && ctx_clear));
                if (quiesced) assert(!issue_en);
                if (ctx_load) assert(issue_en);
                if (ctx_valid) assert(quiesced);
            end
        end

        cover(quiesced && busy);
        cover(quiesce_fail);
        cover(ctx_load);
        cover(ctx_clear);
    end

    wire _unused = &{1'b0, safe_point_cycles, preempted_live};
endmodule

`default_nettype wire
