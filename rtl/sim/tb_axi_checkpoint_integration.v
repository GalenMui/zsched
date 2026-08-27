// zsched -- AXI-Lite shell/accelerator checkpoint integration test.
// SPDX-License-Identifier: Apache-2.0

`timescale 1ns / 1ps
`default_nettype none

module tb_axi_checkpoint_integration;
    localparam integer N = 512;
    localparam [14:0] REG_ID = 15'h0000;
    localparam [14:0] REG_CTRL = 15'h0004;
    localparam [14:0] REG_STATUS = 15'h0008;
    localparam [14:0] REG_IRQ_STATUS = 15'h000C;
    localparam [14:0] REG_IRQ_ENABLE = 15'h0010;
    localparam [14:0] REG_OPCODE = 15'h0014;
    localparam [14:0] REG_TOTAL = 15'h0018;
    localparam [14:0] REG_ERROR = 15'h0024;
    localparam [14:0] REG_SCRATCH = 15'h0028;
    localparam [14:0] REG_CTX = 15'h0040;
    localparam [14:0] REG_RESULT_LO = 15'h0050;
    localparam [14:0] REG_RESULT_HI = 15'h0054;
    localparam [14:0] REG_RESULT_CRC = 15'h0058;
    localparam [14:0] REG_INPUT = 15'h1000;

    localparam [31:0] CTRL_START = 32'h1;
    localparam [31:0] CTRL_PAUSE = 32'h2;
    localparam [31:0] CTRL_ABORT = 32'h4;
    localparam [31:0] CTRL_RESUME = 32'h8;
    localparam [31:0] CTRL_RESET = 32'h10;
    localparam [31:0] ST_BUSY = 32'h1;
    localparam [31:0] ST_QUIESCED = 32'h2;
    localparam [31:0] ST_DONE = 32'h8;
    localparam [31:0] ST_ERROR = 32'h10;

    reg clk = 1'b0;
    reg rst_n = 1'b0;
    always #5 clk = ~clk;

    reg [14:0] awaddr = 15'd0;
    reg [2:0] awprot = 3'd0;
    reg awvalid = 1'b0;
    wire awready;
    reg [31:0] wdata = 32'd0;
    reg [3:0] wstrb = 4'hF;
    reg wvalid = 1'b0;
    wire wready;
    wire [1:0] bresp;
    wire bvalid;
    reg bready = 1'b0;
    reg [14:0] araddr = 15'd0;
    reg [2:0] arprot = 3'd0;
    reg arvalid = 1'b0;
    wire arready;
    wire [31:0] rdata;
    wire [1:0] rresp;
    wire rvalid;
    reg rready = 1'b0;
    wire irq;

    integer errors = 0;
    integer checks = 0;
    integer i;
    integer guard;
    reg [31:0] words [0:N-1];
    reg [63:0] golden_sum;
    reg [31:0] golden_crc;
    reg [31:0] rd;
    reg [31:0] status;
    reg [31:0] saved [0:3];
    reg [63:0] result_sum;
    integer target;
    integer random_case;
    reg [15:0] checkpoint_lfsr;

    zs_accel_shell_axi #(
        .INPUT_WORDS(4096), .FEED_GAP_CYCLES(2), .QUIESCE_TIMEOUT(4096)
    ) dut (
        .s_axi_awaddr(awaddr), .s_axi_awprot(awprot),
        .s_axi_awvalid(awvalid), .s_axi_awready(awready),
        .s_axi_wdata(wdata), .s_axi_wstrb(wstrb),
        .s_axi_wvalid(wvalid), .s_axi_wready(wready),
        .s_axi_bresp(bresp), .s_axi_bvalid(bvalid), .s_axi_bready(bready),
        .s_axi_araddr(araddr), .s_axi_arprot(arprot),
        .s_axi_arvalid(arvalid), .s_axi_arready(arready),
        .s_axi_rdata(rdata), .s_axi_rresp(rresp),
        .s_axi_rvalid(rvalid), .s_axi_rready(rready),
        .s_axi_aclk(clk), .s_axi_aresetn(rst_n), .irq(irq)
    );

    function [31:0] crc32_step;
        input [31:0] crc_in;
        input [31:0] value;
        integer bit_index;
        reg [31:0] crc;
        begin
            crc = crc_in ^ value;
            for (bit_index = 0; bit_index < 32; bit_index = bit_index + 1)
                crc = crc[0] ? ((crc >> 1) ^ 32'hEDB88320) : crc >> 1;
            crc32_step = crc;
        end
    endfunction

    task axi_write;
        input [14:0] address;
        input [31:0] value;
        begin
            @(negedge clk);
            awaddr = address;
            wdata = value;
            wstrb = 4'hF;
            awvalid = 1'b1;
            wvalid = 1'b1;
            while (!awready || !wready) @(negedge clk);
            @(negedge clk);
            awvalid = 1'b0;
            wvalid = 1'b0;
            bready = 1'b1;
            while (!bvalid) @(negedge clk);
            if (bresp !== 2'b00) begin
                $display("FAIL AXI write response addr=%h resp=%b", address,
                         bresp);
                errors = errors + 1;
            end
            @(negedge clk);
            bready = 1'b0;
        end
    endtask

    task axi_write_split;
        input [14:0] address;
        input [31:0] value;
        begin
            @(negedge clk);
            awaddr = address;
            awvalid = 1'b1;
            while (!awready) @(negedge clk);
            @(negedge clk);
            awvalid = 1'b0;
            repeat (2) @(negedge clk);
            wdata = value;
            wstrb = 4'hF;
            wvalid = 1'b1;
            while (!wready) @(negedge clk);
            @(negedge clk);
            wvalid = 1'b0;
            bready = 1'b1;
            while (!bvalid) @(negedge clk);
            if (bresp !== 2'b00) errors = errors + 1;
            @(negedge clk);
            bready = 1'b0;
        end
    endtask

    task axi_read;
        input [14:0] address;
        output [31:0] value;
        begin
            @(negedge clk);
            araddr = address;
            arvalid = 1'b1;
            while (!arready) @(negedge clk);
            @(negedge clk);
            arvalid = 1'b0;
            rready = 1'b1;
            while (!rvalid) @(negedge clk);
            value = rdata;
            if (rresp !== 2'b00) begin
                $display("FAIL AXI read response addr=%h resp=%b", address,
                         rresp);
                errors = errors + 1;
            end
            @(negedge clk);
            rready = 1'b0;
        end
    endtask

    task wait_status;
        input [31:0] mask;
        input [31:0] value;
        begin
            guard = 0;
            status = 0;
            while ((status & mask) != value && guard < 20000) begin
                axi_read(REG_STATUS, status);
                guard = guard + 1;
            end
            if (guard >= 20000) begin
                $display("FAIL status timeout mask=%h value=%h got=%h", mask,
                         value, status);
                errors = errors + 1;
            end
        end
    endtask

    task start_job;
        input [31:0] opcode;
        begin
            axi_write(REG_OPCODE, opcode);
            axi_write(REG_TOTAL, N);
            axi_write(REG_CTRL, CTRL_START);
        end
    endtask

    task read_sum;
        begin
            axi_read(REG_RESULT_LO, rd);
            result_sum[31:0] = rd;
            axi_read(REG_RESULT_HI, rd);
            result_sum[63:32] = rd;
        end
    endtask

    task run_preempted_sum;
        input integer pause_target;
        begin
            start_job(32'd2);
            saved[3] = 0;
            guard = 0;
            while (saved[3] < pause_target && guard < 10000) begin
                axi_read(REG_CTX + 12, saved[3]);
                guard = guard + 1;
            end
            axi_write(REG_CTRL, CTRL_PAUSE);
            wait_status(ST_QUIESCED, ST_QUIESCED);
            for (i = 0; i < 4; i = i + 1)
                axi_read(REG_CTX + i * 4, saved[i]);
            checks = checks + 1;
            if (saved[3] == 0 || saved[3] >= N ||
                (saved[3] & 32'h3F) != 0) begin
                $display("FAIL illegal checkpoint index %0d", saved[3]);
                errors = errors + 1;
            end
            repeat (10) @(posedge clk);
            axi_read(REG_CTX + 12, rd);
            checks = checks + 1;
            if (rd !== saved[3]) begin
                $display("FAIL context moved while quiesced %0d -> %0d",
                         saved[3], rd);
                errors = errors + 1;
            end
            axi_write(REG_CTRL, CTRL_ABORT);
            wait_status(ST_BUSY, 32'd0);
            for (i = 0; i < 4; i = i + 1)
                axi_write(REG_CTX + i * 4, saved[i]);
            axi_write(REG_CTRL, CTRL_RESUME);
            wait_status(ST_DONE, ST_DONE);
            read_sum();
            checks = checks + 1;
            if (result_sum !== golden_sum) begin
                $display("FAIL preempted sum target=%0d got=%h want=%h",
                         pause_target, result_sum, golden_sum);
                errors = errors + 1;
            end
            axi_write(REG_IRQ_STATUS, 32'hFFFFFFFF);
        end
    endtask

    initial begin
        golden_sum = 64'd0;
        golden_crc = 32'hFFFFFFFF;
        for (i = 0; i < N; i = i + 1) begin
            words[i] = i * 32'd2654435761 + 32'd17;
            golden_sum = golden_sum + words[i];
            golden_crc = crc32_step(golden_crc, words[i]);
        end
        golden_crc = ~golden_crc;

        repeat (5) @(posedge clk);
        rst_n = 1'b1;
        repeat (3) @(posedge clk);

        axi_read(REG_ID, rd);
        checks = checks + 1;
        if (rd !== 32'h5A530201) begin
            $display("FAIL hardware id %h", rd);
            errors = errors + 1;
        end
        axi_write_split(REG_SCRATCH, 32'hA55A1234);
        axi_read(REG_SCRATCH, rd);
        checks = checks + 1;
        if (rd !== 32'hA55A1234) errors = errors + 1;

        for (i = 0; i < N; i = i + 1)
            axi_write(REG_INPUT + i * 4, words[i]);
        axi_write(REG_IRQ_ENABLE, 32'd3);

        // Clean reference and a second fresh command prove back-to-back reset.
        start_job(32'd2);
        wait_status(ST_DONE, ST_DONE);
        read_sum();
        checks = checks + 1;
        if (result_sum !== golden_sum) errors = errors + 1;

        // A reset issued while a partial chunk is draining must not be lost.
        start_job(32'd2);
        wait_status(ST_BUSY, ST_BUSY);
        saved[3] = 0;
        guard = 0;
        while (saved[3] < 1 && guard < 10000) begin
            axi_read(REG_CTX + 12, saved[3]);
            guard = guard + 1;
        end
        axi_write(REG_CTRL, CTRL_PAUSE);
        axi_write(REG_CTRL, CTRL_RESET);
        wait_status(ST_BUSY | ST_QUIESCED, 32'd0);
        start_job(32'd2);
        wait_status(ST_DONE, ST_DONE);
        read_sum();
        checks = checks + 1;
        if (result_sum !== golden_sum) errors = errors + 1;
        checks = checks + 1;
        if (!irq) errors = errors + 1;
        axi_write(REG_IRQ_STATUS, 32'hFFFFFFFF);
        start_job(32'd2);
        wait_status(ST_DONE, ST_DONE);
        read_sum();
        checks = checks + 1;
        if (result_sum !== golden_sum) errors = errors + 1;

        for (target = 23; target <= 279; target = target + 128)
            run_preempted_sum(target);

        // Fixed-seed pseudorandom live points supplement the directed cases
        // while keeping CI and failure replay deterministic.
        checkpoint_lfsr = 16'h1ACE;
        for (random_case = 0; random_case < 5;
             random_case = random_case + 1) begin
            checkpoint_lfsr = {checkpoint_lfsr[14:0],
                               checkpoint_lfsr[15] ^ checkpoint_lfsr[13] ^
                               checkpoint_lfsr[12] ^ checkpoint_lfsr[10]};
            target = 1 + (checkpoint_lfsr % (N - 64));
            $display("random checkpoint seed=1ACE case=%0d target=%0d",
                     random_case, target);
            run_preempted_sum(target);
        end

        // CRC exercises the order-sensitive datapath through the integrated shell.
        start_job(32'd3);
        wait_status(ST_DONE, ST_DONE);
        axi_read(REG_RESULT_CRC, rd);
        checks = checks + 1;
        if (rd !== golden_crc) begin
            $display("FAIL CRC got=%h want=%h", rd, golden_crc);
            errors = errors + 1;
        end

        // Active reset must release the engine and permit a correct next job.
        start_job(32'd2);
        wait_status(ST_BUSY, ST_BUSY);
        repeat (20) @(posedge clk);
        axi_write(REG_CTRL, CTRL_RESET);
        wait_status(ST_BUSY, 32'd0);
        start_job(32'd2);
        wait_status(ST_DONE, ST_DONE);
        read_sum();
        checks = checks + 1;
        if (result_sum !== golden_sum) errors = errors + 1;

        // Illegal command is rejected in-band and raises the error interrupt.
        axi_write(REG_CTRL, 32'h20);
        wait_status(ST_ERROR, ST_ERROR);
        axi_read(REG_ERROR, rd);
        checks = checks + 1;
        if (rd !== 32'd1 || !irq) errors = errors + 1;

        $display("=== zsched AXI checkpoint integration: %0d checks, %0d error(s) ===",
                 checks, errors);
        if (errors == 0) begin
            $display("PASS");
            $finish;
        end else begin
            $fatal(1, "FAILED");
        end
    end
endmodule

`default_nettype wire
