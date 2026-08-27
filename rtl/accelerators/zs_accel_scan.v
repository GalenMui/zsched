// zsched -- checkpointable stateful accelerator (running sum / CRC32).
// SPDX-License-Identifier: Apache-2.0
//
// This is the accelerator that makes the Lv3b claim testable. It is STATEFUL:
// its result depends on every input element having been folded into an
// accumulator exactly once, in order. Consequently:
//
//   - restarting it after preemption gives a WRONG answer
//   - dropping the partial accumulator gives a WRONG answer
//   - replaying a chunk gives a WRONG answer
//
// so a testbench that preempts it and still gets the golden result has
// demonstrated genuine context save and restore, not merely "the scheduler
// waited for it to finish". That distinction is what charter 12.4 demands.
//
// Context = {accumulator, crc, index}. Exported through the context port as
// plain registers, which is far cheaper than configuration readback: ~14 bytes
// over AXI4-Lite versus EPOCH's 62.2 us per configuration frame.
//
// Safe points are chunk boundaries. Within a chunk the accumulator is being
// updated and is NOT stable; between chunks it is.

`timescale 1ns / 1ps
`default_nettype none

module zs_accel_scan #(
    parameter integer DATA_W    = 32,
    parameter integer IDX_W     = 32,
    parameter integer CHUNK_LOG = 6    // 64 elements per chunk
) (
    input  wire                clk,
    input  wire                rst_n,

    // ---- command ----
    input  wire                start,      // pulse: begin a command
    input  wire [1:0]          opcode,     // 0=sum, 1=crc32
    input  wire [IDX_W-1:0]    total,      // element count
    output reg                 done,       // pulse: command complete
    output reg                 busy,

    // ---- preemption handshake (to zs_preempt_ctrl) ----
    input  wire                issue_en,
    output wire                at_safe_point,
    input  wire                ctx_load,
    input  wire                ctx_clear,
    output wire                ctx_ready,

    // ---- context port ----
    output wire [63:0]         ctx_accum_o,
    output wire [31:0]         ctx_crc_o,
    output wire [IDX_W-1:0]    ctx_index_o,
    input  wire [63:0]         ctx_accum_i,
    input  wire [31:0]         ctx_crc_i,
    input  wire [IDX_W-1:0]    ctx_index_i,

    // ---- streaming input ----
    input  wire [DATA_W-1:0]   s_data,
    input  wire                s_valid,
    output wire                s_ready,

    // ---- result ----
    output wire [63:0]         result_accum,
    output wire [31:0]         result_crc
);

    localparam [1:0] OP_SUM = 2'd0,
                     OP_CRC = 2'd1;

    localparam integer CHUNK = (1 << CHUNK_LOG);

    reg [63:0]      accum;
    reg [31:0]      crc;
    reg [IDX_W-1:0] index;
    reg             index_resetn;
    reg [IDX_W-1:0] limit;
    reg [1:0]       op_r;
    reg [CHUNK_LOG-1:0] chunk_cnt;
    reg             active;

    // A safe point is a chunk boundary. Asserted when idle and when the last
    // element has been consumed, so a pause against an idle or finishing
    // accelerator completes immediately instead of timing out.
    assign at_safe_point = (!active) || (index >= limit) ||
                           (chunk_cnt == {CHUNK_LOG{1'b0}});
    assign ctx_ready     = at_safe_point;

    // Draining: once issue_en drops mid-chunk the accelerator must FINISH that
    // chunk rather than freezing where it stands. Freezing mid-chunk would
    // leave the accumulator half-updated and, worse, would never reach a safe
    // point at all -- the controller would time out every time. This is the
    // "stop only at a declared safe point" rule from Attia & Betz (TRETS'20).
    wire may_consume = issue_en || (chunk_cnt != {CHUNK_LOG{1'b0}});

    assign ctx_accum_o = accum;
    assign ctx_crc_o   = crc;
    assign ctx_index_o = index;

    assign result_accum = accum;
    assign result_crc   = ~crc;   // CRC32 final inversion

    // Consume input only while issuing is enabled and work remains.
    assign s_ready = active && may_consume && (index < limit);

    // Bit-serial CRC32 step (reflected, poly 0xEDB88320) -- matches the C
    // reference in backends/sim.c so software and hardware agree bit for bit.
    function [31:0] crc32_step;
        input [31:0] c_in;
        input [31:0] v;
        integer b;
        reg [31:0] c;
        begin
            c = c_in ^ v;
            for (b = 0; b < 32; b = b + 1) begin
                c = c[0] ? ((c >> 1) ^ 32'hEDB88320) : (c >> 1);
            end
            crc32_step = c;
        end
    endfunction

    /* index directly addresses the shell BRAM, so it must not itself have an
     * asynchronous set/reset (Vivado REQP-1839).  active/busy and the
     * controller validity state still clear asynchronously; index follows on
     * the next clock through this synchronously consumed reset state. */
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            index_resetn <= 1'b0;
        else
            index_resetn <= 1'b1;
    end

    always @(posedge clk) begin
        if (ctx_clear) begin
            index <= {IDX_W{1'b0}};
        end else if (ctx_load) begin
            index <= ctx_index_i;
        end else if (start && issue_en) begin
            index <= {IDX_W{1'b0}};
        end else if (!index_resetn) begin
            index <= {IDX_W{1'b0}};
        end else if (active && (index < limit) && may_consume && s_valid) begin
            index <= index + {{(IDX_W-1){1'b0}}, 1'b1};
        end
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            accum     <= 64'd0;
            crc       <= 32'hFFFFFFFF;
            limit     <= {IDX_W{1'b0}};
            op_r      <= 2'd0;
            chunk_cnt <= {CHUNK_LOG{1'b0}};
            active    <= 1'b0;
            busy      <= 1'b0;
            done      <= 1'b0;
        end else begin
            done <= 1'b0;

            if (ctx_clear) begin
                // Abort releases the physical slot. A later restore supplies
                // both the payload context and command registers again.
                accum     <= 64'd0;
                crc       <= 32'hFFFFFFFF;
                limit     <= {IDX_W{1'b0}};
                chunk_cnt <= {CHUNK_LOG{1'b0}};
                active    <= 1'b0;
                busy      <= 1'b0;
            end else if (ctx_load) begin
                // Lv3b restore: reinstate the exact state we exported. This is
                // the single assignment that separates resumption from restart.
                accum     <= ctx_accum_i;
                crc       <= ctx_crc_i;
                limit     <= total;
                op_r      <= opcode;
                chunk_cnt <= {CHUNK_LOG{1'b0}};
                active    <= (ctx_index_i < total);
                busy      <= (ctx_index_i < total);
            end else if (start && issue_en) begin
                // Every fresh command starts from architectural reset state;
                // this is required for correct back-to-back jobs.
                accum     <= 64'd0;
                crc       <= 32'hFFFFFFFF;
                limit     <= total;
                op_r      <= opcode;
                active    <= (total != {IDX_W{1'b0}});
                busy      <= (total != {IDX_W{1'b0}});
                chunk_cnt <= {CHUNK_LOG{1'b0}};
            end else if (active) begin
                if (index >= limit) begin
                    active <= 1'b0;
                    busy   <= 1'b0;
                    done   <= 1'b1;
                end else if (may_consume && s_valid) begin
                    // The one place the context changes. Because issue_en is
                    // low whenever the controller is draining or quiesced,
                    // INV-CTX-STABLE holds by construction.
                    if (op_r == OP_SUM) begin
                        accum <= accum + {{(64-DATA_W){1'b0}}, s_data};
                    end else if (op_r == OP_CRC) begin
                        crc <= crc32_step(crc, s_data);
                    end
                    if (chunk_cnt == (CHUNK[CHUNK_LOG-1:0] - 1)) begin
                        chunk_cnt <= {CHUNK_LOG{1'b0}};
                    end else begin
                        chunk_cnt <= chunk_cnt + 1'b1;
                    end
                end
            end
        end
    end

endmodule

`default_nettype wire
