// zsched ABI-v3 queue manager and focused AXI descriptor/completion engine.
// SPDX-License-Identifier: Apache-2.0
`timescale 1ns/1ps
`default_nettype none

module zs_queue_subsystem_axi #(
    parameter integer QUEUE_COUNT = 4,
    parameter integer ADDR_W = 32,
    parameter integer QUIESCE_TIMEOUT = 4096
) (
    input  wire                 clk,
    input  wire                 rst_n,

    // AXI4-Lite control slave (32-bit data, 12-bit address).
    input  wire [11:0]          s_awaddr,
    input  wire                 s_awvalid,
    output wire                 s_awready,
    input  wire [31:0]          s_wdata,
    input  wire [3:0]           s_wstrb,
    input  wire                 s_wvalid,
    output wire                 s_wready,
    output reg  [1:0]           s_bresp,
    output reg                  s_bvalid,
    input  wire                 s_bready,
    input  wire [11:0]          s_araddr,
    input  wire                 s_arvalid,
    output wire                 s_arready,
    output reg  [31:0]          s_rdata,
    output reg  [1:0]           s_rresp,
    output reg                  s_rvalid,
    input  wire                 s_rready,

    // Focused AXI4 memory master. All transfers are aligned single beats.
    output reg  [ADDR_W-1:0]    m_araddr,
    output wire [7:0]           m_arlen,
    output wire [2:0]           m_arsize,
    output wire [1:0]           m_arburst,
    output reg                  m_arvalid,
    input  wire                 m_arready,
    input  wire [63:0]          m_rdata,
    input  wire [1:0]           m_rresp,
    input  wire                 m_rlast,
    input  wire                 m_rvalid,
    output wire                 m_rready,
    output reg  [ADDR_W-1:0]    m_awaddr,
    output wire [7:0]           m_awlen,
    output wire [2:0]           m_awsize,
    output wire [1:0]           m_awburst,
    output reg                  m_awvalid,
    input  wire                 m_awready,
    output reg  [63:0]          m_wdata,
    output wire [7:0]           m_wstrb,
    output wire                 m_wlast,
    output reg                  m_wvalid,
    input  wire                 m_wready,
    input  wire [1:0]           m_bresp,
    input  wire                 m_bvalid,
    output wire                 m_bready,

    // Payload transport / accelerator command boundary. The queue manager
    // fetches only descriptors; AXI DMA/DataMover owns payload movement.
    output reg                  cmd_valid,
    input  wire                 cmd_ready,
    output reg  [1:0]           cmd_queue_id,
    output reg  [63:0]          cmd_id,
    output reg  [15:0]          cmd_opcode,
    output reg  [15:0]          cmd_flags,
    output reg  [31:0]          cmd_work_count,
    output reg  [63:0]          cmd_src_addr,
    output reg  [63:0]          cmd_dst_addr,
    output reg  [127:0]         cmd_params,

    input  wire                 accel_done,
    input  wire                 accel_error,
    input  wire [31:0]          accel_error_code,
    input  wire [63:0]          accel_result_metadata,
    input  wire [63:0]          accel_work_done,
    input  wire [63:0]          accel_exec_cycles,
    output reg                  accel_pause,
    output reg                  accel_abort,
    output reg                  accel_restore,
    input  wire                 accel_abort_done,
    input  wire                 accel_restore_done,
    input  wire                 accel_quiesced,
    input  wire                 accel_quiesce_fail,
    input  wire [15:0]          accel_safe_point_cycles,
    input  wire [127:0]         accel_context_o,
    output reg  [127:0]         accel_context_i,

    output wire                 irq
);
    localparam [31:0] HW_ID = 32'h5a530301;
    localparam [31:0] ABI_VERSION = 3;
    localparam [31:0] DESC_VERSION = 1;
    localparam [31:0] CPL_VERSION = 1;
    localparam [31:0] ACCEL_ID = 1;
    localparam [4:0] IRQ_COMPLETION = 5'b00001,
                     IRQ_PREEMPTED  = 5'b00010,
                     IRQ_RESTORED   = 5'b00100,
                     IRQ_QERROR     = 5'b01000,
                     IRQ_ACCEL      = 5'b10000;
    localparam [31:0] ERR_BAD_DESC = 1, ERR_BAD_VERSION = 2,
                      ERR_BAD_OPCODE = 3, ERR_BAD_LENGTH = 4,
                      ERR_CTX_TAG = 5, ERR_QUIESCE = 6,
                      ERR_CQ_FULL = 7, ERR_AXI_READ = 8,
                      ERR_AXI_WRITE = 9;
    localparam [3:0] ST_IDLE = 0, ST_AR = 1, ST_R = 2, ST_DISPATCH = 3,
                     ST_RUNNING = 4, ST_QUIESCE = 5, ST_CQ_WAIT = 6,
                     ST_AW_W = 7, ST_B = 8, ST_ABORT_WAIT = 9,
                     ST_RESTORE_WAIT = 10, ST_SELECT = 11,
                     ST_SQ_OFFSET = 12, ST_SQ_ADDR = 13,
                     ST_CQ_OFFSET = 14, ST_CQ_ADDR = 15;
    localparam [15:0] QUIESCE_LIMIT = QUIESCE_TIMEOUT[15:0];
    localparam [2:0] QCOUNT = QUEUE_COUNT[2:0];

    reg [3:0] state;
    reg [1:0] selected_q, running_q, rr_next;
    reg [2:0] word_index;
    reg [511:0] desc_bits, cpl_bits;
    reg [15:0] quiesce_timer;
    reg aw_seen, w_seen;

    reg [63:0] sq_base [0:QUEUE_COUNT-1];
    reg [63:0] cq_base [0:QUEUE_COUNT-1];
    reg [7:0] ring_order [0:QUEUE_COUNT-1];
    reg [31:0] ring_mask_q [0:QUEUE_COUNT-1];
    reg [31:0] ring_capacity [0:QUEUE_COUNT-1];
    reg [31:0] sq_prod [0:QUEUE_COUNT-1];
    reg [31:0] sq_cons [0:QUEUE_COUNT-1];
    reg [31:0] cq_prod [0:QUEUE_COUNT-1];
    reg [31:0] cq_cons [0:QUEUE_COUNT-1];
    reg q_enable [0:QUEUE_COUNT-1];
    reg q_preempt [0:QUEUE_COUNT-1];
    reg q_resume [0:QUEUE_COUNT-1];
    reg [31:0] q_fault [0:QUEUE_COUNT-1];
    reg [31:0] q_hwm [0:QUEUE_COUNT-1];

    // One local exact-checkpoint slot per hardware queue, tagged so stale
    // context can never be restored to a different queue/command.
    reg ctx_valid [0:QUEUE_COUNT-1];
    reg [31:0] ctx_version [0:QUEUE_COUNT-1];
    reg [31:0] ctx_accel_id [0:QUEUE_COUNT-1];
    reg [63:0] ctx_cmd_id [0:QUEUE_COUNT-1];
    reg [127:0] ctx_payload [0:QUEUE_COUNT-1];
    reg [15:0] ctx_opcode [0:QUEUE_COUNT-1];
    reg [15:0] ctx_flags [0:QUEUE_COUNT-1];
    reg [31:0] ctx_work [0:QUEUE_COUNT-1];
    reg [63:0] ctx_src [0:QUEUE_COUNT-1];
    reg [63:0] ctx_dst [0:QUEUE_COUNT-1];
    reg [127:0] ctx_params [0:QUEUE_COUNT-1];
    reg [31:0] ctx_safe_cycles [0:QUEUE_COUNT-1];
    reg [31:0] ctx_preemptions [0:QUEUE_COUNT-1];
    reg [31:0] ctx_restores [0:QUEUE_COUNT-1];

    reg [4:0] irq_status, irq_enable;
    reg [63:0] cycle_counter, count_submitted, count_completed,
               count_stalls, count_preempts, count_restores,
               count_quiesce_fail;
    reg [31:0] current_safe_cycles, current_preempts, current_restores;
    reg [ADDR_W-1:0] ring_offset;
    reg [31:0] staged_occupancy, staged_capacity;

    reg aw_hold, w_hold;
    reg [11:0] awaddr_hold, araddr_hold;
    reg [31:0] wdata_hold;
    reg [3:0] wstrb_hold;
    integer i;
    wire [3:0] queue_runnable;
    reg choose_valid_comb;
    reg [1:0] choose_q_comb;

    // QUEUE_COUNT is intentionally bounded by the two-bit ABI queue id.  Use
    // a small rotating priority encoder instead of an integer loop: the latter
    // synthesized into a 32-bit add/carry and dynamic-array mux on the launch
    // path.  Constant generate branches retain parameterized 1..4 queue builds.
    genvar qg;
    generate
        for (qg = 0; qg < 4; qg = qg + 1) begin : runnable_gen
            if (qg < QUEUE_COUNT) begin : present
                assign queue_runnable[qg] = q_enable[qg] && q_fault[qg] == 0 &&
                    ((ctx_valid[qg] && q_resume[qg]) ||
                     sq_cons[qg] != sq_prod[qg]);
            end else begin : absent
                assign queue_runnable[qg] = 1'b0;
            end
        end
    endgenerate

    always @(*) begin : rr_priority
        choose_valid_comb = 1'b1;
        choose_q_comb = rr_next;
        case (rr_next)
            2'd0: if (queue_runnable[0]) choose_q_comb = 2'd0;
                  else if (queue_runnable[1]) choose_q_comb = 2'd1;
                  else if (queue_runnable[2]) choose_q_comb = 2'd2;
                  else if (queue_runnable[3]) choose_q_comb = 2'd3;
                  else choose_valid_comb = 1'b0;
            2'd1: if (queue_runnable[1]) choose_q_comb = 2'd1;
                  else if (queue_runnable[2]) choose_q_comb = 2'd2;
                  else if (queue_runnable[3]) choose_q_comb = 2'd3;
                  else if (queue_runnable[0]) choose_q_comb = 2'd0;
                  else choose_valid_comb = 1'b0;
            2'd2: if (queue_runnable[2]) choose_q_comb = 2'd2;
                  else if (queue_runnable[3]) choose_q_comb = 2'd3;
                  else if (queue_runnable[0]) choose_q_comb = 2'd0;
                  else if (queue_runnable[1]) choose_q_comb = 2'd1;
                  else choose_valid_comb = 1'b0;
            default: if (queue_runnable[3]) choose_q_comb = 2'd3;
                     else if (queue_runnable[0]) choose_q_comb = 2'd0;
                     else if (queue_runnable[1]) choose_q_comb = 2'd1;
                     else if (queue_runnable[2]) choose_q_comb = 2'd2;
                     else choose_valid_comb = 1'b0;
        endcase
    end

    assign m_arlen = 0;
    assign m_arsize = 3; // 8 bytes
    assign m_arburst = 2'b01;
    assign m_rready = (state == ST_R);
    assign m_awlen = 0;
    assign m_awsize = 3;
    assign m_awburst = 2'b01;
    assign m_wstrb = 8'hff;
    assign m_wlast = 1'b1;
    assign m_bready = (state == ST_B);
    assign s_awready = !aw_hold && !s_bvalid;
    assign s_wready = !w_hold && !s_bvalid;
    assign s_arready = !s_rvalid;
    assign irq = |(irq_status & irq_enable);

    function [31:0] merge_wstrb;
        input [31:0] oldv, newv;
        input [3:0] strb;
        integer b;
        begin
            merge_wstrb = oldv;
            for (b = 0; b < 4; b = b + 1)
                if (strb[b]) merge_wstrb[b*8 +: 8] = newv[b*8 +: 8];
        end
    endfunction

    function [31:0] ring_mask;
        input [7:0] order;
        begin ring_mask = (32'd1 << order) - 1; end
    endfunction

    // Software-visible CSR reads.
    always @(*) begin : csr_read_mux
        reg [1:0] rqid;
        reg [5:0] qoff;
        s_rdata = 0;
        s_rresp = 2'b00;
        rqid = 0;
        qoff = 0;
        if (araddr_hold < 12'h100) begin
            case (araddr_hold)
                12'h000: s_rdata = HW_ID;
                12'h004: s_rdata = ABI_VERSION;
                12'h008: s_rdata = {16'd0, 8'd8, 6'd0, QUEUE_COUNT[1:0]};
                12'h00c: s_rdata = {27'd0, irq_status};
                12'h010: s_rdata = {27'd0, irq_enable};
                12'h014: s_rdata = cycle_counter[31:0];
                12'h018: s_rdata = cycle_counter[63:32];
                12'h020: s_rdata = count_submitted[31:0];
                12'h024: s_rdata = count_submitted[63:32];
                12'h028: s_rdata = count_completed[31:0];
                12'h02c: s_rdata = count_completed[63:32];
                12'h030: s_rdata = count_stalls[31:0];
                12'h034: s_rdata = count_stalls[63:32];
                12'h038: s_rdata = count_preempts[31:0];
                12'h03c: s_rdata = count_preempts[63:32];
                12'h040: s_rdata = count_restores[31:0];
                12'h044: s_rdata = count_restores[63:32];
                12'h048: s_rdata = count_quiesce_fail[31:0];
                12'h04c: s_rdata = count_quiesce_fail[63:32];
                default: s_rresp = 2'b10;
            endcase
        end else begin
            rqid = araddr_hold[7:6];
            qoff = araddr_hold[5:0];
            if (araddr_hold[11:8] != 4'h1 || {1'b0, rqid} >= QCOUNT) s_rresp = 2'b10;
            else case (qoff)
                6'h00: s_rdata = sq_base[rqid][31:0];
                6'h04: s_rdata = sq_base[rqid][63:32];
                6'h08: s_rdata = {24'd0, ring_order[rqid]};
                6'h0c: s_rdata = sq_prod[rqid];
                6'h10: s_rdata = sq_cons[rqid];
                6'h14: s_rdata = cq_base[rqid][31:0];
                6'h18: s_rdata = cq_base[rqid][63:32];
                6'h1c: s_rdata = {24'd0, ring_order[rqid]};
                6'h20: s_rdata = cq_prod[rqid];
                6'h24: s_rdata = cq_cons[rqid];
                6'h28: s_rdata = {27'd0, q_resume[rqid], 1'b0, q_preempt[rqid], 1'b0, q_enable[rqid]};
                6'h2c: s_rdata = {27'd0, |q_fault[rqid], ctx_valid[rqid],
                                   (state == ST_QUIESCE && running_q == rqid[1:0]),
                                   ((state == ST_RUNNING || state == ST_QUIESCE) && running_q == rqid[1:0]),
                                   q_enable[rqid]};
                6'h30: s_rdata = (running_q == rqid[1:0]) ? cmd_id[31:0] : ctx_cmd_id[rqid][31:0];
                6'h34: s_rdata = (running_q == rqid[1:0]) ? cmd_id[63:32] : ctx_cmd_id[rqid][63:32];
                6'h38: s_rdata = q_fault[rqid];
                6'h3c: s_rdata = q_hwm[rqid];
                default: s_rresp = 2'b10;
            endcase
        end
    end

    // The memory engine and accelerator scheduler. Round robin is mechanism
    // only: software policy controls q_enable and therefore the candidate set.
    /* verilator lint_off BLKSEQ */
    always @(posedge clk or negedge rst_n) begin : engine
        if (!rst_n) begin
            state <= ST_IDLE;
            selected_q <= 0; running_q <= 0; rr_next <= 0; word_index <= 0;
            desc_bits <= 0; cpl_bits <= 0; quiesce_timer <= 0;
            m_araddr <= 0; m_arvalid <= 0; m_awaddr <= 0; m_awvalid <= 0;
            m_wdata <= 0; m_wvalid <= 0; aw_seen <= 0; w_seen <= 0;
            cmd_valid <= 0; cmd_queue_id <= 0; cmd_id <= 0; cmd_opcode <= 0;
            cmd_flags <= 0; cmd_work_count <= 0; cmd_src_addr <= 0;
            cmd_dst_addr <= 0; cmd_params <= 0;
            accel_pause <= 0; accel_abort <= 0; accel_restore <= 0;
            accel_context_i <= 0; irq_status <= 0; irq_enable <= 0;
            cycle_counter <= 0; count_submitted <= 0; count_completed <= 0;
            count_stalls <= 0; count_preempts <= 0; count_restores <= 0;
            count_quiesce_fail <= 0; current_safe_cycles <= 0;
            current_preempts <= 0; current_restores <= 0;
            ring_offset <= 0;
            staged_occupancy <= 0; staged_capacity <= 0;
            aw_hold <= 0; w_hold <= 0; awaddr_hold <= 0; araddr_hold <= 0;
            wdata_hold <= 0; wstrb_hold <= 0; s_bresp <= 0; s_bvalid <= 0;
            s_rvalid <= 0;
            for (i = 0; i < QUEUE_COUNT; i = i + 1) begin
                sq_base[i] <= 0; cq_base[i] <= 0; ring_order[i] <= 6;
                ring_mask_q[i] <= 32'h0000003f;
                ring_capacity[i] <= 32'd64;
                sq_prod[i] <= 0; sq_cons[i] <= 0; cq_prod[i] <= 0; cq_cons[i] <= 0;
                q_enable[i] <= 0; q_preempt[i] <= 0; q_resume[i] <= 0;
                q_fault[i] <= 0; q_hwm[i] <= 0;
                ctx_valid[i] <= 0; ctx_version[i] <= 0; ctx_accel_id[i] <= 0;
                ctx_cmd_id[i] <= 0; ctx_payload[i] <= 0; ctx_opcode[i] <= 0;
                ctx_flags[i] <= 0; ctx_work[i] <= 0; ctx_src[i] <= 0;
                ctx_dst[i] <= 0; ctx_params[i] <= 0;
                ctx_safe_cycles[i] <= 0; ctx_preemptions[i] <= 0;
                ctx_restores[i] <= 0;
            end
        end else begin
            cycle_counter <= cycle_counter + 1;
            accel_abort <= 0;
            accel_restore <= 0;

            // AXI-Lite request capture. Address and data channels are
            // independent; a write commits only after both have arrived.
            if (s_awvalid && s_awready) begin aw_hold <= 1; awaddr_hold <= s_awaddr; end
            if (s_wvalid && s_wready) begin w_hold <= 1; wdata_hold <= s_wdata; wstrb_hold <= s_wstrb; end
            if (s_bvalid && s_bready) s_bvalid <= 0;
            if (aw_hold && w_hold && !s_bvalid) begin : csr_commit
                reg [1:0] cqid;
                reg [5:0] coff;
                reg [31:0] value;
                aw_hold <= 0; w_hold <= 0; s_bvalid <= 1; s_bresp <= 0;
                value = merge_wstrb(0, wdata_hold, wstrb_hold);
                if (awaddr_hold == 12'h00c) irq_status <= irq_status & ~value[4:0];
                else if (awaddr_hold == 12'h010) irq_enable <= value[4:0];
                else if (awaddr_hold >= 12'h100) begin
                    cqid = awaddr_hold[7:6]; coff = awaddr_hold[5:0];
                    if (awaddr_hold[11:8] != 4'h1 || {1'b0, cqid} >= QCOUNT) s_bresp <= 2'b10;
                    else case (coff)
                        6'h00: sq_base[cqid][31:0] <= merge_wstrb(sq_base[cqid][31:0], wdata_hold, wstrb_hold);
                        6'h04: sq_base[cqid][63:32] <= merge_wstrb(sq_base[cqid][63:32], wdata_hold, wstrb_hold);
                        6'h08: if (value >= 2 && value <= 8) begin
                            ring_order[cqid] <= value[7:0];
                            ring_mask_q[cqid] <= ring_mask(value[7:0]);
                            ring_capacity[cqid] <= 32'd1 << value[7:0];
                        end else s_bresp <= 2'b10;
                        6'h0c: sq_prod[cqid] <= value;
                        6'h14: cq_base[cqid][31:0] <= merge_wstrb(cq_base[cqid][31:0], wdata_hold, wstrb_hold);
                        6'h18: cq_base[cqid][63:32] <= merge_wstrb(cq_base[cqid][63:32], wdata_hold, wstrb_hold);
                        6'h1c: if (value >= 2 && value <= 8) begin
                            ring_order[cqid] <= value[7:0];
                            ring_mask_q[cqid] <= ring_mask(value[7:0]);
                            ring_capacity[cqid] <= 32'd1 << value[7:0];
                        end else s_bresp <= 2'b10;
                        6'h24: cq_cons[cqid] <= value;
                        6'h28: begin
                            q_enable[cqid] <= value[0];
                            if (value[1]) q_preempt[cqid] <= 1;
                            if (value[2]) q_resume[cqid] <= 1;
                            if (value[3]) begin
                                sq_cons[cqid] <= 0; cq_prod[cqid] <= 0;
                                ctx_valid[cqid] <= 0; q_fault[cqid] <= 0;
                                q_preempt[cqid] <= 0; q_resume[cqid] <= 0;
                            end
                            if (value[4] && running_q == cqid) begin
                                accel_abort <= 1;
                                cpl_bits <= 0; cpl_bits[31:0] <= CPL_VERSION;
                                cpl_bits[47:32] <= {14'd0, cqid}; cpl_bits[63:48] <= 16'd2;
                                cpl_bits[127:64] <= cmd_id;
                                cpl_bits[479:448] <= cq_prod[cqid]; state <= ST_CQ_WAIT;
                            end
                        end
                        default: s_bresp <= 2'b10;
                    endcase
                end else s_bresp <= 2'b10;
            end
            if (s_arvalid && s_arready) begin araddr_hold <= s_araddr; s_rvalid <= 1; end
            else if (s_rvalid && s_rready) s_rvalid <= 0;

            // Occupancy counters and bounds are monotonic-pointer based.
            for (i = 0; i < QUEUE_COUNT; i = i + 1) begin
                if ((sq_prod[i] - sq_cons[i]) > q_hwm[i])
                    q_hwm[i] <= sq_prod[i] - sq_cons[i];
                if ((sq_prod[i] - sq_cons[i]) > ring_capacity[i]) begin
                    q_fault[i] <= ERR_BAD_DESC;
                    irq_status <= irq_status | IRQ_QERROR;
                end
            end

            case (state)
                ST_IDLE: begin
                    cmd_valid <= 0; accel_pause <= 0;
                    if (choose_valid_comb) begin
                        selected_q <= choose_q_comb;
                        rr_next <= choose_q_comb + 1'b1;
                        state <= ST_SELECT;
                    end
                end
                // Selection is intentionally isolated from queue state muxing.
                // This register boundary removes arbitration from both the
                // descriptor-address and context-restore timing cones.
                ST_SELECT: begin
                        if (ctx_valid[selected_q] && q_resume[selected_q]) begin
                            if (ctx_version[selected_q] != 1 ||
                                ctx_accel_id[selected_q] != ACCEL_ID) begin
                                q_fault[selected_q] <= ERR_CTX_TAG;
                                irq_status <= irq_status | IRQ_QERROR;
                                state <= ST_IDLE;
                            end else begin
                                running_q <= selected_q;
                                cmd_queue_id <= selected_q;
                                cmd_id <= ctx_cmd_id[selected_q];
                                cmd_opcode <= ctx_opcode[selected_q];
                                cmd_flags <= ctx_flags[selected_q];
                                cmd_work_count <= ctx_work[selected_q];
                                cmd_src_addr <= ctx_src[selected_q];
                                cmd_dst_addr <= ctx_dst[selected_q];
                                cmd_params <= ctx_params[selected_q];
                                current_safe_cycles <= ctx_safe_cycles[selected_q];
                                current_preempts <= ctx_preemptions[selected_q];
                                current_restores <= ctx_restores[selected_q];
                                accel_context_i <= ctx_payload[selected_q];
                                accel_restore <= 1;
                                ctx_valid[selected_q] <= 0;
                                q_resume[selected_q] <= 0;
                                state <= ST_RESTORE_WAIT;
                            end
                        end else begin
                            word_index <= 0; desc_bits <= 0;
                            staged_occupancy <= cq_prod[selected_q] -
                                                cq_cons[selected_q];
                            staged_capacity <= ring_capacity[selected_q];
                            state <= ST_SQ_OFFSET;
                        end
                end
                // Pointer masking and base addition occupy separate cycles.
                ST_SQ_OFFSET: begin
                    if (staged_occupancy >= staged_capacity) begin
                        count_stalls <= count_stalls + 1;
                        q_fault[selected_q] <= ERR_CQ_FULL;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else begin
                        ring_offset <= (sq_cons[selected_q] &
                                        ring_mask_q[selected_q]) << 6;
                        state <= ST_SQ_ADDR;
                    end
                end
                ST_SQ_ADDR: begin
                    m_araddr <= sq_base[selected_q][ADDR_W-1:0] + ring_offset;
                    m_arvalid <= 1;
                    state <= ST_AR;
                end
                ST_AR: if (m_arvalid && m_arready) begin
                    m_arvalid <= 0; state <= ST_R;
                end
                ST_R: if (m_rvalid) begin
                    if (m_rresp != 0 || !m_rlast) begin
                        q_fault[selected_q] <= ERR_AXI_READ;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else begin
                        desc_bits[word_index*64 +: 64] <= m_rdata;
                        if (word_index == 7) begin
                            sq_cons[selected_q] <= sq_cons[selected_q] + 1;
                            count_submitted <= count_submitted + 1;
                            state <= ST_DISPATCH;
                        end else begin
                            word_index <= word_index + 1;
                            m_araddr <= m_araddr + 8;
                            m_arvalid <= 1; state <= ST_AR;
                        end
                    end
                end
                ST_DISPATCH: begin
                    if (desc_bits[31:0] != DESC_VERSION) begin
                        q_fault[selected_q] <= ERR_BAD_VERSION;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else if (desc_bits[47:32] != 2 && desc_bits[47:32] != 3) begin
                        q_fault[selected_q] <= ERR_BAD_OPCODE;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else if (desc_bits[287:256] == 0) begin
                        q_fault[selected_q] <= ERR_BAD_LENGTH;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else begin
                        running_q <= selected_q; cmd_queue_id <= selected_q;
                        cmd_opcode <= desc_bits[47:32]; cmd_flags <= desc_bits[63:48];
                        cmd_id <= desc_bits[127:64]; cmd_src_addr <= desc_bits[191:128];
                        cmd_dst_addr <= desc_bits[255:192]; cmd_work_count <= desc_bits[287:256];
                        cmd_params <= desc_bits[479:352];
                        current_safe_cycles <= 0; current_preempts <= 0; current_restores <= 0;
                        if (desc_bits[49]) begin // CANCELLED flag
                            cpl_bits <= 0;
                            cpl_bits[31:0] <= CPL_VERSION;
                            cpl_bits[47:32] <= {14'd0, selected_q};
                            cpl_bits[63:48] <= 16'd2;
                            cpl_bits[127:64] <= desc_bits[127:64];
                            cpl_bits[479:448] <= cq_prod[selected_q];
                            state <= ST_CQ_WAIT;
                        end else begin
                            cmd_valid <= 1; state <= ST_DISPATCH;
                            if (cmd_valid && cmd_ready) begin cmd_valid <= 0; state <= ST_RUNNING; end
                        end
                    end
                end
                ST_RUNNING: begin
                    if (!q_enable[running_q] && q_preempt[running_q]) begin
                        accel_pause <= 1; quiesce_timer <= 0; state <= ST_QUIESCE;
                    end else if (q_preempt[running_q]) begin
                        accel_pause <= 1; quiesce_timer <= 0; state <= ST_QUIESCE;
                    end else if (accel_done) begin
                        cpl_bits <= 0;
                        cpl_bits[31:0] <= CPL_VERSION;
                        cpl_bits[47:32] <= {14'd0, running_q};
                        cpl_bits[63:48] <= accel_error ? 16'd1 : 16'd0;
                        cpl_bits[127:64] <= cmd_id;
                        cpl_bits[191:128] <= accel_result_metadata;
                        cpl_bits[255:192] <= accel_exec_cycles;
                        cpl_bits[319:256] <= accel_work_done;
                        cpl_bits[351:320] <= current_safe_cycles;
                        cpl_bits[383:352] <= current_preempts;
                        cpl_bits[415:384] <= current_restores;
                        cpl_bits[447:416] <= accel_error_code;
                        cpl_bits[479:448] <= cq_prod[running_q];
                        if (accel_error) irq_status <= irq_status | IRQ_ACCEL;
                        state <= ST_CQ_WAIT;
                    end
                end
                ST_QUIESCE: begin
                    quiesce_timer <= quiesce_timer + 1;
                    // A pause can coincide with the terminal safe point.  A
                    // completed command must retire normally; saving an
                    // index==work_count context would later restore an idle
                    // accelerator that can never produce another done pulse.
                    if (accel_done) begin
                        accel_pause <= 0; q_preempt[running_q] <= 0;
                        cpl_bits <= 0;
                        cpl_bits[31:0] <= CPL_VERSION;
                        cpl_bits[47:32] <= {14'd0, running_q};
                        cpl_bits[63:48] <= accel_error ? 16'd1 : 16'd0;
                        cpl_bits[127:64] <= cmd_id;
                        cpl_bits[191:128] <= accel_result_metadata;
                        cpl_bits[255:192] <= accel_exec_cycles;
                        cpl_bits[319:256] <= accel_work_done;
                        cpl_bits[351:320] <= current_safe_cycles;
                        cpl_bits[383:352] <= current_preempts;
                        cpl_bits[415:384] <= current_restores;
                        cpl_bits[447:416] <= accel_error_code;
                        cpl_bits[479:448] <= cq_prod[running_q];
                        if (accel_error) irq_status <= irq_status | IRQ_ACCEL;
                        state <= ST_CQ_WAIT;
                    end else if (accel_quiesced) begin
                        // Capture tags and payload atomically before aborting.
                        ctx_valid[running_q] <= 1; ctx_version[running_q] <= 1;
                        ctx_accel_id[running_q] <= ACCEL_ID;
                        ctx_cmd_id[running_q] <= cmd_id;
                        ctx_payload[running_q] <= accel_context_o;
                        ctx_opcode[running_q] <= cmd_opcode; ctx_flags[running_q] <= cmd_flags;
                        ctx_work[running_q] <= cmd_work_count; ctx_src[running_q] <= cmd_src_addr;
                        ctx_dst[running_q] <= cmd_dst_addr; ctx_params[running_q] <= cmd_params;
                        ctx_safe_cycles[running_q] <= {16'd0, accel_safe_point_cycles};
                        ctx_preemptions[running_q] <= current_preempts + 1;
                        ctx_restores[running_q] <= current_restores;
                        current_safe_cycles <= {16'd0, accel_safe_point_cycles};
                        current_preempts <= current_preempts + 1;
                        count_preempts <= count_preempts + 1;
                        accel_abort <= 1; accel_pause <= 0; q_preempt[running_q] <= 0;
                        q_resume[running_q] <= 0;
                        state <= ST_ABORT_WAIT;
                    end else if (accel_quiesce_fail || quiesce_timer >= QUIESCE_LIMIT) begin
                        accel_pause <= 0; q_preempt[running_q] <= 0;
                        q_fault[running_q] <= ERR_QUIESCE;
                        count_quiesce_fail <= count_quiesce_fail + 1;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_RUNNING;
                    end
                end
                ST_ABORT_WAIT: if (accel_abort_done) begin
                    irq_status <= irq_status | IRQ_PREEMPTED;
                    state <= ST_IDLE;
                end
                ST_RESTORE_WAIT: if (accel_restore_done) begin
                    current_restores <= current_restores + 1;
                    count_restores <= count_restores + 1;
                    irq_status <= irq_status | IRQ_RESTORED;
                    state <= ST_RUNNING;
                end
                ST_CQ_WAIT: begin
                    staged_occupancy <= cq_prod[running_q] - cq_cons[running_q];
                    staged_capacity <= ring_capacity[running_q];
                    state <= ST_CQ_OFFSET;
                end
                ST_CQ_OFFSET: begin
                    if (staged_occupancy >= staged_capacity) begin
                        count_stalls <= count_stalls + 1;
                        q_fault[running_q] <= ERR_CQ_FULL;
                        irq_status <= irq_status | IRQ_QERROR;
                        state <= ST_IDLE;
                    end else begin
                        word_index <= 0; aw_seen <= 0; w_seen <= 0;
                        ring_offset <= (cq_prod[running_q] &
                                        ring_mask_q[running_q]) << 6;
                        state <= ST_CQ_ADDR;
                    end
                end
                ST_CQ_ADDR: begin
                    m_awaddr <= cq_base[running_q][ADDR_W-1:0] + ring_offset;
                    m_wdata <= cpl_bits[63:0];
                    m_awvalid <= 1; m_wvalid <= 1; state <= ST_AW_W;
                end
                ST_AW_W: begin
                    if (m_awvalid && m_awready) begin m_awvalid <= 0; aw_seen <= 1; end
                    if (m_wvalid && m_wready) begin m_wvalid <= 0; w_seen <= 1; end
                    if ((aw_seen || (m_awvalid && m_awready)) &&
                        (w_seen || (m_wvalid && m_wready))) state <= ST_B;
                end
                ST_B: if (m_bvalid) begin
                    if (m_bresp != 0) begin
                        q_fault[running_q] <= ERR_AXI_WRITE;
                        irq_status <= irq_status | IRQ_QERROR; state <= ST_IDLE;
                    end else if (word_index == 7) begin
                        cq_prod[running_q] <= cq_prod[running_q] + 1;
                        count_completed <= count_completed + 1;
                        irq_status <= irq_status | IRQ_COMPLETION;
                        state <= ST_IDLE;
                    end else begin
                        word_index <= word_index + 1; aw_seen <= 0; w_seen <= 0;
                        m_awaddr <= m_awaddr + 8;
                        case (word_index)
                            0: m_wdata <= cpl_bits[127:64];
                            1: m_wdata <= cpl_bits[191:128];
                            2: m_wdata <= cpl_bits[255:192];
                            3: m_wdata <= cpl_bits[319:256];
                            4: m_wdata <= cpl_bits[383:320];
                            5: m_wdata <= cpl_bits[447:384];
                            default: m_wdata <= cpl_bits[511:448];
                        endcase
                        m_awvalid <= 1; m_wvalid <= 1; state <= ST_AW_W;
                    end
                end
                default: state <= ST_IDLE;
            endcase
        end
    end
    /* verilator lint_on BLKSEQ */

    wire _unused_descriptor_fields = &{1'b0, desc_bits[511:480],
                                        desc_bits[351:288]};

`ifdef FORMAL
    always @(posedge clk) if (rst_n) begin
        assert(m_arlen == 0 && m_awlen == 0);
        assert(!m_arvalid || m_araddr[2:0] == 0);
        assert(!m_awvalid || m_awaddr[2:0] == 0);
        if (state == ST_RUNNING || state == ST_QUIESCE) assert(q_enable[running_q] || q_preempt[running_q]);
        for (i = 0; i < QUEUE_COUNT; i = i + 1)
            assert((sq_cons[i] & ~32'hffffffff) == 0);
    end
`endif
endmodule
`default_nettype wire
