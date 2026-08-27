// zsched -- preemption controller.
// SPDX-License-Identifier: Apache-2.0
//
// Implements the host-facing side of the safe-point protocol. This is the RTL
// counterpart of the backend's quiesce/checkpoint/restore hooks, and it is the
// piece that makes Lv3b (interrupt with exact resumption) possible at all.
//
// Protocol, from docs/preemption/PREEMPTION_MODEL.md:
//
//   1. host asserts pause_req
//   2. controller stops issuing new work to the datapath
//   3. datapath finishes the chunk it is on and asserts at_safe_point
//   4. controller asserts quiesced; architectural state is now STABLE
//   5. host reads the context out over AXI (ctx_valid stays high)
//   6. host deasserts pause_req; controller releases the datapath
//
// The correctness argument rests on one invariant, checked by the assertions
// in rtl/assertions/zs_preempt_ctrl_props.sv:
//
//   INV-CTX-STABLE: while quiesced is high, no datapath register that forms
//   part of the exported context may change.
//
// Design rules follow Attia & Betz (TRETS 2020): a task may only be stopped at
// a declared safe point, never at an arbitrary cycle, because stopping mid
// memory-transaction risks deadlock and data loss.

`timescale 1ns / 1ps
`default_nettype none

module zs_preempt_ctrl #(
    parameter integer QUIESCE_TIMEOUT = 4096  // cycles before giving up
) (
    input  wire        clk,
    input  wire        rst_n,

    // ---- host control (AXI4-Lite mapped) ----
    input  wire        pause_req,     // level: hold high to keep paused
    input  wire        abort_req,     // pulse: Lv3a, discard work
    input  wire        resume_req,    // pulse: reload context and continue
    output reg         quiesced,      // state is stable and exportable
    output reg         quiesce_fail,  // safe point not reached in time
    output reg  [15:0] safe_point_cycles, // measured pause_req -> quiesced
    output reg         preempted_live,    // quiesce caught work in progress

    // ---- datapath handshake ----
    output reg         issue_en,      // datapath may start a new chunk
    input  wire        at_safe_point, // datapath is between chunks
    input  wire        busy,          // datapath has work in progress
    output reg         ctx_load,      // pulse: datapath must import context
    output reg         ctx_clear,     // pulse: discard state (abort)

    // ---- context port ----
    output reg         ctx_valid,     // context registers may be read
    input  wire        ctx_ready      // datapath has presented its context
);

    localparam [2:0] S_RUN        = 3'd0,
                     S_DRAINING   = 3'd1,
                     S_QUIESCED   = 3'd2,
                     S_RESUMING   = 3'd3,
                     S_ABORTING   = 3'd4,
                     S_FAILED     = 3'd5;

    reg [2:0]  state;
    reg [15:0] timer;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state             <= S_RUN;
            timer             <= 16'd0;
            issue_en          <= 1'b1;
            quiesced          <= 1'b0;
            quiesce_fail      <= 1'b0;
            ctx_valid         <= 1'b0;
            ctx_load          <= 1'b0;
            ctx_clear         <= 1'b0;
            safe_point_cycles <= 16'd0;
            preempted_live    <= 1'b0;
        end else begin
            // Single-cycle pulses default low.
            ctx_load  <= 1'b0;
            ctx_clear <= 1'b0;

            case (state)
                S_RUN: begin
                    issue_en     <= 1'b1;
                    quiesced     <= 1'b0;
                    ctx_valid    <= 1'b0;
                    quiesce_fail <= 1'b0;
                    preempted_live <= 1'b0;
                    if (abort_req) begin
                        issue_en <= 1'b0;
                        state    <= S_ABORTING;
                    end else if (resume_req) begin
                        // Restore after the host exported and aborted a prior
                        // instance.  This path starts in RUN because ABORT has
                        // already released the physical slot.
                        ctx_load <= 1'b1;
                        issue_en <= 1'b1;
                        state    <= S_RUN;
                    end else if (pause_req) begin
                        // Stop issuing immediately, but let the current chunk
                        // run to its safe point. This is the whole difference
                        // between a safe stop and a hazardous one.
                        issue_en <= 1'b0;
                        timer    <= 16'd0;
                        state    <= S_DRAINING;
                    end
                end

                S_DRAINING: begin
                    timer <= timer + 16'd1;
                    if (abort_req) begin
                        // Reset/cancel must not be lost merely because it
                        // arrived while a partial chunk was draining.
                        issue_en <= 1'b0;
                        state    <= S_ABORTING;
                    end else if (!pause_req) begin
                        // Host changed its mind before we stopped.
                        issue_en <= 1'b1;
                        state    <= S_RUN;
                    end else if (at_safe_point) begin
                        // at_safe_point is authoritative: the datapath asserts
                        // it only when its architectural state is stable. It
                        // is NOT gated on `busy`, because a command that is
                        // still in progress is exactly the case we need to
                        // preempt -- requiring !busy would mean never
                        // preempting anything mid-command.
                        quiesced          <= 1'b1;
                        ctx_valid         <= ctx_ready;
                        safe_point_cycles <= timer;
                        // Record whether we actually interrupted work in
                        // progress, as opposed to pausing an idle engine. The
                        // host uses this to distinguish a genuine preemption
                        // from a no-op -- see invariant V-12, which forbids
                        // claiming preemption that never happened.
                        preempted_live    <= busy;
                        state             <= S_QUIESCED;
                    end else if (timer >= QUIESCE_TIMEOUT[15:0]) begin
                        // Never reached a safe point. Report it rather than
                        // capturing state we cannot vouch for -- a context
                        // sampled mid-chunk would restore to a wrong answer.
                        quiesce_fail <= 1'b1;
                        state        <= S_FAILED;
                    end
                end

                S_QUIESCED: begin
                    // Held here as long as the host keeps pause_req asserted.
                    // issue_en stays low, so nothing can perturb the context.
                    quiesced  <= 1'b1;
                    ctx_valid <= ctx_ready;
                    issue_en  <= 1'b0;
                    if (abort_req) begin
                        state <= S_ABORTING;
                    end else if (resume_req) begin
                        // A direct pause -> restore may arrive while the
                        // controller is still quiesced.  Consume it here so a
                        // one-cycle command pulse cannot be lost.
                        ctx_load <= 1'b1;
                        quiesced <= 1'b0;
                        ctx_valid <= 1'b0;
                        issue_en <= 1'b1;
                        state <= S_RUN;
                    end else if (!pause_req) begin
                        state <= S_RESUMING;
                    end
                end

                S_RESUMING: begin
                    quiesced  <= 1'b0;
                    ctx_valid <= 1'b0;
                    // resume_req distinguishes "continue from the context you
                    // already hold" from "reload a context the host wrote".
                    if (abort_req) begin
                        issue_en <= 1'b0;
                        state    <= S_ABORTING;
                    end else if (resume_req) begin
                        ctx_load <= 1'b1;
                        issue_en <= 1'b1;
                        state    <= S_RUN;
                    end else begin
                        issue_en <= 1'b1;
                        state    <= S_RUN;
                    end
                end

                S_ABORTING: begin
                    // Lv3a: throw the partial state away. Correct only for
                    // idempotent commands -- the runtime enforces that.
                    ctx_clear <= 1'b1;
                    quiesced  <= 1'b0;
                    ctx_valid <= 1'b0;
                    issue_en  <= 1'b1;
                    state     <= S_RUN;
                end

                S_FAILED: begin
                    // Latch the failure until the host clears pause_req, then
                    // fall back to running normally. Degrade, do not lie.
                    quiesce_fail <= 1'b1;
                    issue_en     <= 1'b1;
                    if (abort_req) begin
                        issue_en     <= 1'b0;
                        quiesce_fail <= 1'b0;
                        state        <= S_ABORTING;
                    end else if (!pause_req) begin
                        quiesce_fail <= 1'b0;
                        state        <= S_RUN;
                    end
                end

                default: state <= S_RUN;
            endcase
        end
    end

`ifdef FORMAL
    reg formal_past_valid = 1'b0;
    always @(posedge clk) begin
        formal_past_valid <= 1'b1;
        if (formal_past_valid && rst_n && $past(rst_n)) begin
            // A declared safe point terminates a live drain on the next cycle.
            if ($past(state) == S_DRAINING && $past(pause_req) &&
                $past(at_safe_point) && !$past(abort_req))
                assert(quiesced);
            // Failure is explicit when no safe point arrives by the bound.
            if ($past(state) == S_DRAINING && $past(pause_req) &&
                !$past(at_safe_point) &&
                !$past(abort_req) &&
                $past(timer) >= QUIESCE_TIMEOUT[15:0])
                assert(quiesce_fail);
            // Abort/reset is accepted from recovery-sensitive transient states.
            if (($past(state) == S_DRAINING ||
                 $past(state) == S_RESUMING ||
                 $past(state) == S_FAILED) && $past(abort_req))
                assert(state == S_ABORTING);
            assert(!(ctx_load && ctx_clear));
        end
    end
`endif

endmodule

`default_nettype wire
