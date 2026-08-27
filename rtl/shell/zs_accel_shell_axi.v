// zsched -- ABI-v2 AXI4-Lite checkpoint accelerator shell.
// SPDX-License-Identifier: Apache-2.0

`timescale 1ns / 1ps
`default_nettype none

module zs_accel_shell_axi #(
    parameter integer C_S_AXI_ADDR_WIDTH = 15,
    parameter integer INPUT_WORDS = 4096,
    parameter integer FEED_GAP_CYCLES = 64,
    parameter integer QUIESCE_TIMEOUT = 65535
) (
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME S_AXI, PROTOCOL AXI4LITE, DATA_WIDTH 32, ADDR_WIDTH 15" *)
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI AWADDR" *)
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_awaddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI AWPROT" *)
    input  wire [2:0]                    s_axi_awprot,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI AWVALID" *)
    input  wire                          s_axi_awvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI AWREADY" *)
    output wire                          s_axi_awready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI WDATA" *)
    input  wire [31:0]                   s_axi_wdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI WSTRB" *)
    input  wire [3:0]                    s_axi_wstrb,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI WVALID" *)
    input  wire                          s_axi_wvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI WREADY" *)
    output wire                          s_axi_wready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI BRESP" *)
    output reg  [1:0]                    s_axi_bresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI BVALID" *)
    output reg                           s_axi_bvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI BREADY" *)
    input  wire                          s_axi_bready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI ARADDR" *)
    input  wire [C_S_AXI_ADDR_WIDTH-1:0] s_axi_araddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI ARPROT" *)
    input  wire [2:0]                    s_axi_arprot,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI ARVALID" *)
    input  wire                          s_axi_arvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI ARREADY" *)
    output wire                          s_axi_arready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI RDATA" *)
    output reg  [31:0]                   s_axi_rdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI RRESP" *)
    output reg  [1:0]                    s_axi_rresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI RVALID" *)
    output reg                           s_axi_rvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 S_AXI RREADY" *)
    input  wire                          s_axi_rready,

    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 S_AXI_ACLK CLK" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME S_AXI_ACLK, ASSOCIATED_BUSIF S_AXI, ASSOCIATED_RESET s_axi_aresetn, FREQ_HZ 100000000" *)
    input  wire                          s_axi_aclk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 s_axi_aresetn RST" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME s_axi_aresetn, POLARITY ACTIVE_LOW" *)
    input  wire                          s_axi_aresetn,
    (* X_INTERFACE_INFO = "xilinx.com:signal:interrupt:1.0 irq INTERRUPT" *)
    (* X_INTERFACE_PARAMETER = "XIL_INTERFACENAME irq, SENSITIVITY LEVEL_HIGH" *)
    output wire                          irq
);

    localparam [31:0] HW_ID = 32'h5A530201;
    localparam [31:0] REG_ID = 32'h0000;
    localparam [31:0] REG_CTRL = 32'h0004;
    localparam [31:0] REG_STATUS = 32'h0008;
    localparam [31:0] REG_IRQ_STATUS = 32'h000C;
    localparam [31:0] REG_IRQ_ENABLE = 32'h0010;
    localparam [31:0] REG_OPCODE = 32'h0014;
    localparam [31:0] REG_TOTAL = 32'h0018;
    localparam [31:0] REG_CMD_ID_LO = 32'h001C;
    localparam [31:0] REG_CMD_ID_HI = 32'h0020;
    localparam [31:0] REG_ERROR = 32'h0024;
    localparam [31:0] REG_SCRATCH = 32'h0028;
    localparam [31:0] REG_CTX_BASE = 32'h0040;
    localparam [31:0] REG_RESULT_LO = 32'h0050;
    localparam [31:0] REG_RESULT_HI = 32'h0054;
    localparam [31:0] REG_RESULT_CRC = 32'h0058;
    localparam [31:0] REG_CYCLES = 32'h0080;
    localparam [31:0] REG_SAFEPT = 32'h0084;
    localparam [31:0] REG_START_CYCLES = 32'h0088;
    localparam [31:0] REG_DONE_CYCLES = 32'h008C;
    localparam [31:0] REG_INPUT_BASE = 32'h1000;

    localparam [31:0] CTRL_START = 32'h00000001;
    localparam [31:0] CTRL_PAUSE = 32'h00000002;
    localparam [31:0] CTRL_ABORT = 32'h00000004;
    localparam [31:0] CTRL_RESUME = 32'h00000008;
    localparam [31:0] CTRL_RESET = 32'h00000010;

    localparam [31:0] STATUS_BUSY = 32'h00000001;
    localparam [31:0] STATUS_QUIESCED = 32'h00000002;
    localparam [31:0] STATUS_QFAIL = 32'h00000004;
    localparam [31:0] STATUS_DONE = 32'h00000008;
    localparam [31:0] STATUS_ERROR = 32'h00000010;
    localparam [31:0] STATUS_CTX_VALID = 32'h00000020;

    localparam [31:0] ERR_NONE = 32'd0;
    localparam [31:0] ERR_BAD_COMMAND = 32'd1;
    localparam [31:0] ERR_BUSY = 32'd2;
    localparam [31:0] ERR_BAD_OPCODE = 32'd3;
    localparam [31:0] ERR_BAD_LENGTH = 32'd4;
    localparam [31:0] ERR_CONTEXT = 32'd5;
    localparam [31:0] ERR_QUIESCE_TIMEOUT = 32'd6;

    reg [C_S_AXI_ADDR_WIDTH-1:0] awaddr_hold;
    reg [C_S_AXI_ADDR_WIDTH-1:0] araddr_hold;
    reg [31:0] wdata_hold;
    reg [3:0] wstrb_hold;
    reg aw_hold;
    reg w_hold;

    reg [31:0] opcode_reg;
    reg [31:0] total_reg;
    reg [31:0] cmd_id_lo_reg;
    reg [31:0] cmd_id_hi_reg;
    reg [31:0] scratch_reg;
    reg [31:0] irq_status_reg;
    reg [31:0] irq_enable_reg;
    reg [31:0] error_reg;
    reg [31:0] cycle_counter;
    reg [31:0] start_cycles_reg;
    reg [31:0] done_cycles_reg;
    reg done_sticky;
    reg error_sticky;

    reg start_pulse;
    reg abort_pulse;
    reg resume_pulse;
    reg pause_hold;

    reg [63:0] ctx_accum_i;
    reg [31:0] ctx_crc_i;
    reg [31:0] ctx_index_i;
    reg [3:0] ctx_written;

    (* ram_style = "block" *) reg [31:0] input_mem [0:INPUT_WORDS-1];
    reg [31:0] stream_data;
    reg stream_valid;
    integer feed_gap;

    /* The inferred BRAM ports are isolated from the asynchronously reset AXI
     * and accelerator state.  Vivado treats any asynchronous set/reset in the
     * transitive enable cone as a possible RAM corruption source
     * (REQP-1839), so both ports cross through synchronously reset request
     * registers before touching the memory primitive. */
    reg bram_write_valid;
    reg [11:0] bram_write_addr;
    reg [31:0] bram_write_data;
    reg [3:0] bram_write_strb;
    reg bram_read_pending;
    reg [11:0] bram_read_addr;
    reg bram_resetn;

    wire accel_done;
    wire accel_busy;
    wire issue_en;
    wire at_safe_point;
    wire ctx_load;
    wire ctx_clear;
    wire ctx_ready;
    wire ctx_valid;
    wire quiesced;
    wire quiesce_fail;
    wire [15:0] safe_point_cycles;
    wire preempted_live;
    wire [63:0] ctx_accum_o;
    wire [31:0] ctx_crc_o;
    wire [31:0] ctx_index_o;
    wire stream_ready;
    wire [63:0] result_accum;
    wire [31:0] result_crc;

    wire [31:0] status_word;
    wire register_write;
    wire input_address;
    wire input_write;

    assign status_word =
        (accel_busy ? STATUS_BUSY : 32'd0) |
        (quiesced ? STATUS_QUIESCED : 32'd0) |
        (quiesce_fail ? STATUS_QFAIL : 32'd0) |
        (done_sticky ? STATUS_DONE : 32'd0) |
        (error_sticky ? STATUS_ERROR : 32'd0) |
        ((ctx_valid || (&ctx_written)) ? STATUS_CTX_VALID : 32'd0);

    assign s_axi_awready = !aw_hold && !s_axi_bvalid;
    assign s_axi_wready = !w_hold && !s_axi_bvalid;
    assign s_axi_arready = !s_axi_rvalid;
    assign irq = |(irq_status_reg & irq_enable_reg);

    assign register_write = aw_hold && w_hold && !s_axi_bvalid;
    assign input_address = ({17'd0, awaddr_hold} >= REG_INPUT_BASE) &&
                           ({17'd0, awaddr_hold} <
                                REG_INPUT_BASE + INPUT_WORDS * 4);
    assign input_write = register_write && input_address &&
                         (awaddr_hold[1:0] == 2'b00) && !accel_busy;

    function [31:0] merge_wstrb;
        input [31:0] old_value;
        input [31:0] new_value;
        input [3:0] strobe;
        integer byte_index;
        begin
            merge_wstrb = old_value;
            for (byte_index = 0; byte_index < 4; byte_index = byte_index + 1)
                if (strobe[byte_index])
                    merge_wstrb[byte_index*8 +: 8] =
                        new_value[byte_index*8 +: 8];
        end
    endfunction

    /* Preserve immediate reset assertion for the AXI-facing state while the
     * RAM request stages consume reset synchronously on their next clock. */
    always @(posedge s_axi_aclk or negedge s_axi_aresetn) begin
        if (!s_axi_aresetn)
            bram_resetn <= 1'b0;
        else
            bram_resetn <= 1'b1;
    end

    /* Pipeline the AXI write before asserting a BRAM port enable.  The request
     * register uses synchronous reset; address/data are only meaningful when
     * that registered valid bit is set.  RAM contents remain intentionally
     * unspecified after reset and are populated completely before START. */
    always @(posedge s_axi_aclk) begin : input_bram_write
        if (!bram_resetn) begin
            bram_write_valid <= 1'b0;
            bram_write_addr <= 12'd0;
            bram_write_data <= 32'd0;
            bram_write_strb <= 4'd0;
        end else begin
            bram_write_valid <= input_write;
            if (input_write) begin
                bram_write_addr <= awaddr_hold[13:2] - 12'h400;
                bram_write_data <= wdata_hold;
                bram_write_strb <= wstrb_hold;
            end
        end

        /* Keep the memory assignment outside the reset branch so reset is not
         * synthesized into either BRAM enable.  A stale write cannot escape:
         * bram_write_valid is cleared on the first reset clock and software
         * fully reloads the input window before START. */
        if (bram_write_valid) begin
            if (bram_write_strb[0])
                input_mem[bram_write_addr][7:0] <= bram_write_data[7:0];
            if (bram_write_strb[1])
                input_mem[bram_write_addr][15:8] <= bram_write_data[15:8];
            if (bram_write_strb[2])
                input_mem[bram_write_addr][23:16] <= bram_write_data[23:16];
            if (bram_write_strb[3])
                input_mem[bram_write_addr][31:24] <= bram_write_data[31:24];
        end
    end

    zs_preempt_ctrl #(.QUIESCE_TIMEOUT(QUIESCE_TIMEOUT)) u_ctrl (
        .clk(s_axi_aclk), .rst_n(s_axi_aresetn),
        .pause_req(pause_hold), .abort_req(abort_pulse),
        .resume_req(resume_pulse), .quiesced(quiesced),
        .quiesce_fail(quiesce_fail),
        .safe_point_cycles(safe_point_cycles),
        .preempted_live(preempted_live), .issue_en(issue_en),
        .at_safe_point(at_safe_point), .busy(accel_busy),
        .ctx_load(ctx_load), .ctx_clear(ctx_clear),
        .ctx_valid(ctx_valid), .ctx_ready(ctx_ready)
    );

    zs_accel_scan u_accel (
        .clk(s_axi_aclk), .rst_n(s_axi_aresetn),
        .start(start_pulse),
        .opcode(opcode_reg == 32'd3 ? 2'd1 : 2'd0),
        .total(total_reg), .done(accel_done), .busy(accel_busy),
        .issue_en(issue_en), .at_safe_point(at_safe_point),
        .ctx_load(ctx_load), .ctx_clear(ctx_clear), .ctx_ready(ctx_ready),
        .ctx_accum_o(ctx_accum_o), .ctx_crc_o(ctx_crc_o),
        .ctx_index_o(ctx_index_o), .ctx_accum_i(ctx_accum_i),
        .ctx_crc_i(ctx_crc_i), .ctx_index_i(ctx_index_i),
        .s_data(stream_data), .s_valid(stream_valid),
        .s_ready(stream_ready), .result_accum(result_accum),
        .result_crc(result_crc)
    );

    /* Synchronous BRAM read port.  The registered request is the only signal
     * driving the inferred RAM enable; the returned word and valid flag become
     * visible together one clock later.  A small programmable bubble lengthens
     * jobs enough for Linux to request live preemption without changing the
     * 100 MHz clock or the safe-point definition. */
    always @(posedge s_axi_aclk) begin : input_bram_read
        if (bram_read_pending)
            stream_data <= input_mem[bram_read_addr];
    end

    always @(posedge s_axi_aclk) begin : input_stream_control
        if (!bram_resetn) begin
            stream_valid <= 1'b0;
            feed_gap <= 0;
            bram_read_pending <= 1'b0;
            bram_read_addr <= 12'd0;
        end else if (start_pulse || resume_pulse || abort_pulse) begin
            stream_valid <= 1'b0;
            feed_gap <= 0;
            bram_read_pending <= 1'b0;
        end else if (bram_read_pending) begin
            stream_valid <= 1'b1;
            bram_read_pending <= 1'b0;
        end else if (stream_valid && stream_ready) begin
            stream_valid <= 1'b0;
            feed_gap <= FEED_GAP_CYCLES;
            bram_read_pending <= 1'b0;
        end else if (!stream_valid && accel_busy) begin
            if (feed_gap > 0) begin
                feed_gap <= feed_gap - 1;
            end else if (ctx_index_o < total_reg) begin
                bram_read_addr <= ctx_index_o[11:0];
                bram_read_pending <= 1'b1;
            end
        end else begin
            bram_read_pending <= 1'b0;
        end
    end

    always @(*) begin
        s_axi_rdata = 32'd0;
        s_axi_rresp = 2'b00;
        case ({17'd0, araddr_hold})
            REG_ID: s_axi_rdata = HW_ID;
            REG_CTRL: s_axi_rdata = 32'd0;
            REG_STATUS: s_axi_rdata = status_word;
            REG_IRQ_STATUS: s_axi_rdata = irq_status_reg;
            REG_IRQ_ENABLE: s_axi_rdata = irq_enable_reg;
            REG_OPCODE: s_axi_rdata = opcode_reg;
            REG_TOTAL: s_axi_rdata = total_reg;
            REG_CMD_ID_LO: s_axi_rdata = cmd_id_lo_reg;
            REG_CMD_ID_HI: s_axi_rdata = cmd_id_hi_reg;
            REG_ERROR: s_axi_rdata = error_reg;
            REG_SCRATCH: s_axi_rdata = scratch_reg;
            REG_CTX_BASE + 0: s_axi_rdata = ctx_accum_o[31:0];
            REG_CTX_BASE + 4: s_axi_rdata = ctx_accum_o[63:32];
            REG_CTX_BASE + 8: s_axi_rdata = ctx_crc_o;
            REG_CTX_BASE + 12: s_axi_rdata = ctx_index_o;
            REG_RESULT_LO: s_axi_rdata = result_accum[31:0];
            REG_RESULT_HI: s_axi_rdata = result_accum[63:32];
            REG_RESULT_CRC: s_axi_rdata = result_crc;
            REG_CYCLES: s_axi_rdata = cycle_counter;
            REG_SAFEPT: s_axi_rdata = {16'd0, safe_point_cycles};
            REG_START_CYCLES: s_axi_rdata = start_cycles_reg;
            REG_DONE_CYCLES: s_axi_rdata = done_cycles_reg;
            default: begin
                s_axi_rdata = 32'd0;
                s_axi_rresp = 2'b10;
            end
        endcase
    end

    /* The BRAM write address must not be driven by an asynchronously reset
     * register (Vivado REQP-1839).  This latch intentionally has no reset:
     * aw_hold is asynchronously cleared and is the sole validity bit, while
     * every accepted AW transfer overwrites the address before it is used. */
    always @(posedge s_axi_aclk) begin : axi_write_address
        if (s_axi_awvalid && s_axi_awready)
            awaddr_hold <= s_axi_awaddr;
    end

    always @(posedge s_axi_aclk or negedge s_axi_aresetn) begin : axi_regs
        reg [31:0] ctrl_value;
        if (!s_axi_aresetn) begin
            araddr_hold <= {C_S_AXI_ADDR_WIDTH{1'b0}};
            wdata_hold <= 32'd0;
            wstrb_hold <= 4'd0;
            aw_hold <= 1'b0;
            w_hold <= 1'b0;
            s_axi_bresp <= 2'b00;
            s_axi_bvalid <= 1'b0;
            s_axi_rvalid <= 1'b0;
            opcode_reg <= 32'd2;
            total_reg <= 32'd0;
            cmd_id_lo_reg <= 32'd0;
            cmd_id_hi_reg <= 32'd0;
            scratch_reg <= 32'd0;
            irq_status_reg <= 32'd0;
            irq_enable_reg <= 32'd0;
            error_reg <= ERR_NONE;
            cycle_counter <= 32'd0;
            start_cycles_reg <= 32'd0;
            done_cycles_reg <= 32'd0;
            done_sticky <= 1'b0;
            error_sticky <= 1'b0;
            start_pulse <= 1'b0;
            abort_pulse <= 1'b0;
            resume_pulse <= 1'b0;
            pause_hold <= 1'b0;
            ctx_accum_i <= 64'd0;
            ctx_crc_i <= 32'hFFFFFFFF;
            ctx_index_i <= 32'd0;
            ctx_written <= 4'd0;
        end else begin
            cycle_counter <= cycle_counter + 32'd1;
            start_pulse <= 1'b0;
            abort_pulse <= 1'b0;
            resume_pulse <= 1'b0;

            if (accel_done) begin
                done_sticky <= 1'b1;
                done_cycles_reg <= cycle_counter;
                irq_status_reg <= irq_status_reg | 32'd1;
            end
            if (quiesce_fail) begin
                error_sticky <= 1'b1;
                error_reg <= ERR_QUIESCE_TIMEOUT;
                irq_status_reg <= irq_status_reg | 32'd2;
            end

            if (s_axi_awvalid && s_axi_awready) begin
                aw_hold <= 1'b1;
            end
            if (s_axi_wvalid && s_axi_wready) begin
                wdata_hold <= s_axi_wdata;
                wstrb_hold <= s_axi_wstrb;
                w_hold <= 1'b1;
            end
            if (s_axi_bvalid && s_axi_bready)
                s_axi_bvalid <= 1'b0;

            if (aw_hold && w_hold && !s_axi_bvalid) begin
                aw_hold <= 1'b0;
                w_hold <= 1'b0;
                s_axi_bvalid <= 1'b1;
                s_axi_bresp <= 2'b00;
                if (awaddr_hold[1:0] != 2'b00) begin
                    s_axi_bresp <= 2'b10;
                end else if ({17'd0, awaddr_hold} >= REG_INPUT_BASE &&
                             {17'd0, awaddr_hold} <
                                REG_INPUT_BASE + INPUT_WORDS * 4) begin
                    if (accel_busy) begin
                        s_axi_bresp <= 2'b10;
                    end
                end else begin
                    case ({17'd0, awaddr_hold})
                        REG_CTRL: begin
                            ctrl_value = merge_wstrb(32'd0, wdata_hold,
                                                     wstrb_hold);
                            case (ctrl_value)
                                CTRL_START: begin
                                    if (accel_busy || quiesced || pause_hold) begin
                                        error_sticky <= 1'b1;
                                        error_reg <= ERR_BUSY;
                                        irq_status_reg <= irq_status_reg | 32'd2;
                                    end else if (opcode_reg != 32'd2 &&
                                                 opcode_reg != 32'd3) begin
                                        error_sticky <= 1'b1;
                                        error_reg <= ERR_BAD_OPCODE;
                                        irq_status_reg <= irq_status_reg | 32'd2;
                                    end else if (total_reg == 0 ||
                                                 total_reg > INPUT_WORDS) begin
                                        error_sticky <= 1'b1;
                                        error_reg <= ERR_BAD_LENGTH;
                                        irq_status_reg <= irq_status_reg | 32'd2;
                                    end else begin
                                        start_pulse <= 1'b1;
                                        pause_hold <= 1'b0;
                                        done_sticky <= 1'b0;
                                        error_sticky <= 1'b0;
                                        error_reg <= ERR_NONE;
                                        irq_status_reg <= irq_status_reg & ~32'd1;
                                        start_cycles_reg <= cycle_counter;
                                        ctx_written <= 4'd0;
                                    end
                                end
                                CTRL_PAUSE: pause_hold <= 1'b1;
                                CTRL_ABORT: begin
                                    abort_pulse <= 1'b1;
                                    pause_hold <= 1'b0;
                                    done_sticky <= 1'b0;
                                end
                                CTRL_RESUME: begin
                                    if (quiesced && !(&ctx_written)) begin
                                        // Export failure/finish race: release
                                        // the pause and continue the intact
                                        // in-place state without importing.
                                        pause_hold <= 1'b0;
                                    end else if (accel_busy && !quiesced) begin
                                        error_sticky <= 1'b1;
                                        error_reg <= ERR_BUSY;
                                        irq_status_reg <= irq_status_reg | 32'd2;
                                    end else if (!(&ctx_written)) begin
                                        error_sticky <= 1'b1;
                                        error_reg <= ERR_CONTEXT;
                                        irq_status_reg <= irq_status_reg | 32'd2;
                                    end else begin
                                        resume_pulse <= 1'b1;
                                        pause_hold <= 1'b0;
                                        done_sticky <= 1'b0;
                                        error_sticky <= 1'b0;
                                        error_reg <= ERR_NONE;
                                        start_cycles_reg <= cycle_counter;
                                        ctx_written <= 4'd0;
                                    end
                                end
                                CTRL_RESET: begin
                                    abort_pulse <= 1'b1;
                                    pause_hold <= 1'b0;
                                    done_sticky <= 1'b0;
                                    error_sticky <= 1'b0;
                                    error_reg <= ERR_NONE;
                                    irq_status_reg <= 32'd0;
                                    ctx_written <= 4'd0;
                                end
                                default: begin
                                    error_sticky <= 1'b1;
                                    error_reg <= ERR_BAD_COMMAND;
                                    irq_status_reg <= irq_status_reg | 32'd2;
                                end
                            endcase
                        end
                        REG_IRQ_STATUS:
                            irq_status_reg <= irq_status_reg &
                                              ~merge_wstrb(32'd0, wdata_hold,
                                                           wstrb_hold);
                        REG_IRQ_ENABLE:
                            irq_enable_reg <= merge_wstrb(irq_enable_reg,
                                                          wdata_hold,
                                                          wstrb_hold) & 32'd3;
                        REG_OPCODE:
                            if (!accel_busy)
                                opcode_reg <= merge_wstrb(opcode_reg,
                                                          wdata_hold, wstrb_hold);
                            else s_axi_bresp <= 2'b10;
                        REG_TOTAL:
                            if (!accel_busy)
                                total_reg <= merge_wstrb(total_reg, wdata_hold,
                                                         wstrb_hold);
                            else s_axi_bresp <= 2'b10;
                        REG_CMD_ID_LO:
                            if (!accel_busy)
                                cmd_id_lo_reg <= merge_wstrb(cmd_id_lo_reg,
                                                             wdata_hold,
                                                             wstrb_hold);
                            else s_axi_bresp <= 2'b10;
                        REG_CMD_ID_HI:
                            if (!accel_busy)
                                cmd_id_hi_reg <= merge_wstrb(cmd_id_hi_reg,
                                                             wdata_hold,
                                                             wstrb_hold);
                            else s_axi_bresp <= 2'b10;
                        REG_SCRATCH:
                            scratch_reg <= merge_wstrb(scratch_reg, wdata_hold,
                                                       wstrb_hold);
                        REG_CTX_BASE + 0: begin
                            if ((!accel_busy || quiesced) && |wstrb_hold) begin
                                ctx_accum_i[31:0] <= merge_wstrb(
                                    ctx_accum_i[31:0], wdata_hold, wstrb_hold);
                                ctx_written[0] <= 1'b1;
                            end else s_axi_bresp <= 2'b10;
                        end
                        REG_CTX_BASE + 4: begin
                            if ((!accel_busy || quiesced) && |wstrb_hold) begin
                                ctx_accum_i[63:32] <= merge_wstrb(
                                    ctx_accum_i[63:32], wdata_hold, wstrb_hold);
                                ctx_written[1] <= 1'b1;
                            end else s_axi_bresp <= 2'b10;
                        end
                        REG_CTX_BASE + 8: begin
                            if ((!accel_busy || quiesced) && |wstrb_hold) begin
                                ctx_crc_i <= merge_wstrb(ctx_crc_i, wdata_hold,
                                                         wstrb_hold);
                                ctx_written[2] <= 1'b1;
                            end else s_axi_bresp <= 2'b10;
                        end
                        REG_CTX_BASE + 12: begin
                            if ((!accel_busy || quiesced) && |wstrb_hold) begin
                                ctx_index_i <= merge_wstrb(ctx_index_i,
                                                           wdata_hold,
                                                           wstrb_hold);
                                ctx_written[3] <= 1'b1;
                            end else s_axi_bresp <= 2'b10;
                        end
                        default: s_axi_bresp <= 2'b10;
                    endcase
                end
            end

            if (s_axi_arvalid && s_axi_arready) begin
                araddr_hold <= s_axi_araddr;
                s_axi_rvalid <= 1'b1;
            end else if (s_axi_rvalid && s_axi_rready) begin
                s_axi_rvalid <= 1'b0;
            end
        end
    end

    wire _unused = &{1'b0, s_axi_awprot, s_axi_arprot,
                     cmd_id_lo_reg[0], cmd_id_hi_reg[0], preempted_live};

endmodule

`default_nettype wire
