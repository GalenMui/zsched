// Self-checking queue + DataMover boundary + checkpoint/resume integration.
// SPDX-License-Identifier: Apache-2.0
`timescale 1ns/1ps
`default_nettype none
module tb_queue_scan_top;
    reg clk = 0, rst_n = 0;
    always #5 clk = ~clk;

    reg [11:0] awaddr, araddr; reg awvalid, wvalid, arvalid;
    wire awready, wready, arready; reg [31:0] wdata; reg [3:0] wstrb;
    wire [1:0] bresp, rresp; wire bvalid, rvalid; reg bready, rready;
    wire [31:0] rdata;
    wire [31:0] maraddr, mawaddr; wire [7:0] marlen, mawlen;
    wire [2:0] marsize, mawsize; wire [1:0] marburst, mawburst;
    wire marvalid, mawvalid; reg marready, mawready;
    reg [63:0] mrdata; reg [1:0] mrresp; reg mrlast, mrvalid;
    wire mrready; wire [63:0] mwdata; wire [7:0] mwstrb;
    wire mwlast, mwvalid; reg mwready; reg [1:0] mbresp;
    reg mbvalid; wire mbready;
    wire [71:0] dm_cmd; wire dm_cmd_valid; reg dm_cmd_ready;
    reg [7:0] dm_status; reg dm_status_valid; wire dm_status_ready;
    reg dma_error;
    wire [31:0] axis_data; wire [3:0] axis_keep; wire axis_last, axis_valid;
    wire axis_ready; wire [63:0] result_accum; wire [31:0] result_crc;
    wire irq;

    reg [63:0] ring_mem [0:4095];
    reg rd_pending; reg [31:0] rd_addr;
    reg aw_pending, wd_pending; reg [31:0] wr_addr; reg [63:0] wr_data;
    reg transfer_active, payload_hold, status_pending;
    reg inject_next_error, transfer_error;
    reg [31:0] transfer_addr; reg [20:0] transfer_words;
    integer checks, failures, cycle, command_count;
    reg [31:0] command_addr [0:7];
    reg [22:0] command_bytes [0:7];

    zs_queue_scan_top #(.QUEUE_COUNT(4), .ACCEL_CHUNK_LOG(2)) dut (
        .clk(clk), .rst_n(rst_n),
        .s_awaddr(awaddr), .s_awvalid(awvalid), .s_awready(awready),
        .s_wdata(wdata), .s_wstrb(wstrb), .s_wvalid(wvalid), .s_wready(wready),
        .s_bresp(bresp), .s_bvalid(bvalid), .s_bready(bready),
        .s_araddr(araddr), .s_arvalid(arvalid), .s_arready(arready),
        .s_rdata(rdata), .s_rresp(rresp), .s_rvalid(rvalid), .s_rready(rready),
        .m_araddr(maraddr), .m_arlen(marlen), .m_arsize(marsize),
        .m_arburst(marburst), .m_arvalid(marvalid), .m_arready(marready),
        .m_rdata(mrdata), .m_rresp(mrresp), .m_rlast(mrlast),
        .m_rvalid(mrvalid), .m_rready(mrready),
        .m_awaddr(mawaddr), .m_awlen(mawlen), .m_awsize(mawsize),
        .m_awburst(mawburst), .m_awvalid(mawvalid), .m_awready(mawready),
        .m_wdata(mwdata), .m_wstrb(mwstrb), .m_wlast(mwlast),
        .m_wvalid(mwvalid), .m_wready(mwready),
        .m_bresp(mbresp), .m_bvalid(mbvalid), .m_bready(mbready),
        .m_axis_mm2s_cmd_tdata(dm_cmd), .m_axis_mm2s_cmd_tvalid(dm_cmd_valid),
        .m_axis_mm2s_cmd_tready(dm_cmd_ready),
        .s_axis_mm2s_sts_tdata(dm_status),
        .s_axis_mm2s_sts_tvalid(dm_status_valid),
        .s_axis_mm2s_sts_tready(dm_status_ready), .payload_dma_error(dma_error),
        .s_axis_data(axis_data), .s_axis_keep(axis_keep),
        .s_axis_last(axis_last), .s_axis_valid(axis_valid),
        .s_axis_ready(axis_ready), .result_accum(result_accum),
        .result_crc(result_crc), .irq(irq)
    );

    task automatic check;
        input condition; input [8*72-1:0] name;
        begin
            checks = checks + 1;
            if (!condition) begin failures = failures + 1; $display("FAIL: %0s", name); end
        end
    endtask
    task csr_write;
        input [11:0] addr; input [31:0] value;
        begin
            @(posedge clk); awaddr <= addr; wdata <= value;
            awvalid <= 1; wvalid <= 1;
            while (!(awready && wready)) @(posedge clk);
            @(posedge clk); awvalid <= 0; wvalid <= 0;
            while (!bvalid) @(posedge clk);
            check(bresp == 0, "AXI-Lite write response");
        end
    endtask
    task csr_read;
        input [11:0] addr; output [31:0] value;
        begin
            @(posedge clk); araddr <= addr; arvalid <= 1;
            while (!arready) @(posedge clk);
            @(posedge clk); arvalid <= 0;
            while (!rvalid) @(posedge clk);
            value = rdata; check(rresp == 0, "AXI-Lite read response");
        end
    endtask
    task configure_q;
        input integer q;
        reg [11:0] qb; reg [31:0] sq, cq;
        begin
            qb = 12'h100 + q*12'h040;
            sq = 32'h1000 + q*32'h400; cq = 32'h3000 + q*32'h400;
            csr_write(qb+0, sq); csr_write(qb+4, 0); csr_write(qb+8, 2);
            csr_write(qb+20, cq); csr_write(qb+24, 0); csr_write(qb+28, 2);
            csr_write(qb+36, 0); csr_write(qb+40, 1);
        end
    endtask
    task put_desc;
        input integer q; input integer seq; input [63:0] id; input [31:0] work;
        input [31:0] src;
        integer base;
        begin
            base = (32'h1000 + q*32'h400 + ((seq & 3)*64)) >> 3;
            ring_mem[base+0] = {16'h0001,16'h0002,32'h00000001};
            ring_mem[base+1] = id;
            ring_mem[base+2] = {32'd0,src};
            ring_mem[base+3] = 64'h0000000020000000 + id*8;
            ring_mem[base+4] = {32'd8,work};
            ring_mem[base+5] = 0; ring_mem[base+6] = 0; ring_mem[base+7] = 0;
        end
    endtask
    task wait_cq;
        input integer q; input [31:0] expected;
        integer guard; reg [31:0] value;
        begin
            guard = 0; value = 0;
            while (value != expected && guard < 2000) begin
                csr_read(12'h120 + q*12'h040, value); guard = guard + 1;
            end
            check(value == expected, "completion producer advanced");
        end
    endtask

    // Single-beat AXI memory model for the coherent SQ/CQ region.
    always @(posedge clk) begin
        if (!rst_n) begin
            marready <= 0; mrvalid <= 0; mrdata <= 0; mrresp <= 0; mrlast <= 1;
            rd_pending <= 0; rd_addr <= 0;
            mawready <= 0; mwready <= 0; mbvalid <= 0; mbresp <= 0;
            aw_pending <= 0; wd_pending <= 0; wr_addr <= 0; wr_data <= 0;
        end else begin
            marready <= !rd_pending && !mrvalid && (cycle[1:0] != 0);
            if (marvalid && marready) begin rd_pending <= 1; rd_addr <= maraddr; end
            if (rd_pending && !mrvalid) begin
                mrdata <= ring_mem[rd_addr >> 3]; mrresp <= 0;
                mrlast <= 1; mrvalid <= 1; rd_pending <= 0;
            end
            if (mrvalid && mrready) mrvalid <= 0;
            mawready <= !aw_pending && (cycle[1:0] != 1);
            mwready <= !wd_pending && (cycle[2:0] != 2);
            if (mawvalid && mawready) begin aw_pending <= 1; wr_addr <= mawaddr; end
            if (mwvalid && mwready) begin wd_pending <= 1; wr_data <= mwdata; end
            if (aw_pending && wd_pending && !mbvalid) begin
                ring_mem[wr_addr >> 3] <= wr_data;
                aw_pending <= 0; wd_pending <= 0; mbvalid <= 1; mbresp <= 0;
            end
            if (mbvalid && mbready) mbvalid <= 0;
        end
    end

    function [31:0] payload_word;
        input [31:0] address;
        begin
            if (address >= 32'h9000) payload_word = 100 + ((address-32'h9000)>>2)*100;
            else payload_word = ((address-32'h8000)>>2) + 1;
        end
    endfunction

    assign axis_valid = transfer_active && !payload_hold;
    assign axis_data = payload_word(transfer_addr);
    assign axis_keep = 4'hf;
    assign axis_last = transfer_words == 1;

    // Behavioral MM2S transport.  Status follows TLAST by one cycle.
    always @(posedge clk) begin
        if (!rst_n) begin
            transfer_active <= 0; transfer_addr <= 0; transfer_words <= 0;
            dm_status_valid <= 0; dm_status <= 0; status_pending <= 0;
            command_count <= 0; transfer_error <= 0; inject_next_error <= 0;
        end else begin
            dm_status_valid <= status_pending;
            if (status_pending) dm_status <= transfer_error ? 8'h10 : 8'h00;
            status_pending <= 0;
            if (dm_status_valid && dm_status_ready) dm_status_valid <= 0;
            if (dm_cmd_valid && dm_cmd_ready) begin
                check(!transfer_active, "DataMover command not overlapped");
                command_addr[command_count] <= dm_cmd[71:40];
                command_bytes[command_count] <= dm_cmd[22:0];
                command_count <= command_count + 1;
                transfer_addr <= dm_cmd[71:40];
                transfer_words <= dm_cmd[22:2];
                transfer_active <= 1;
                transfer_error <= inject_next_error;
                inject_next_error <= 0;
            end
            if (axis_valid && axis_ready) begin
                transfer_addr <= transfer_addr + 4;
                transfer_words <= transfer_words - 1;
                if (axis_last) begin
                    transfer_active <= 0; status_pending <= 1;
                end
            end
        end
    end

    always @(posedge clk) begin
        if (!rst_n) cycle <= 0; else cycle <= cycle + 1;
        if (rst_n) begin
            check(marlen == 0 && mawlen == 0 && marsize == 3 && mawsize == 3,
                  "ring master uses aligned single beats");
            check(!dm_cmd_valid || dm_cmd[22:0] != 0, "no zero-length DMA command");
        end
    end

    initial begin : test
        integer base0, base1; reg [31:0] value;
        awaddr=0; araddr=0; awvalid=0; wvalid=0; arvalid=0; wdata=0;
        wstrb=4'hf; bready=1; rready=1; dm_cmd_ready=1; dma_error=0;
        dm_status=0; dm_status_valid=0; checks=0; failures=0; cycle=0;
        payload_hold=0; command_count=0; inject_next_error=0; transfer_error=0;
        repeat (5) @(posedge clk); rst_n <= 1; repeat (3) @(posedge clk);
        csr_write(12'h010, 32'h1f);
        configure_q(0); configure_q(1);

        put_desc(0, 0, 64'd10, 8, 32'h8000);
        put_desc(1, 0, 64'd20, 2, 32'h9000);
        csr_write(12'h10c, 1); csr_write(12'h14c, 1);
        while (dut.u_accel.ctx_index_o < 2) @(posedge clk);
        payload_hold = 1;
        csr_write(12'h128, 32'h2); // disable + request checkpoint
        payload_hold = 0;
        while (!dut.discard_payload) @(posedge clk);
        check(dut.u_queue.ctx_valid[0], "queue-0 context captured before discard");
        check(dut.u_queue.ctx_payload[0][31:0] == 4,
              "checkpoint captured exact chunk boundary");

        wait_cq(1, 1);
        base1 = 32'h3400 >> 3;
        check(ring_mem[base1+1] == 20, "queue-1 completion command ID");
        check(ring_mem[base1+2] == 300, "queue-1 result after switch");
        csr_write(12'h128, 32'h5); // enable + explicit restore
        wait_cq(0, 1);
        base0 = 32'h3000 >> 3;
        check(ring_mem[base0+1] == 10, "restored completion command ID");
        check(ring_mem[base0+2] == 36, "restored result equals uninterrupted sum");
        check(ring_mem[base0+4] == 8, "restored completion work count");

        check(command_count == 3, "fresh/switch/restore DMA command count");
        check(command_addr[0] == 32'h8000 && command_bytes[0] == 32,
              "fresh command address and BTT");
        check(command_addr[1] == 32'h9000 && command_bytes[1] == 8,
              "switched queue command waits for discarded tail");
        check(command_addr[2] == 32'h8010 && command_bytes[2] == 16,
              "restore command resumes at checkpoint offset");

        // DataMover status faults become an error CQ entry and accelerator IRQ.
        inject_next_error = 1;
        put_desc(1, 1, 64'd21, 2, 32'h9000);
        csr_write(12'h14c, 2);
        wait_cq(1, 2);
        base1 = (32'h3400 >> 3) + 8;
        check(ring_mem[base1+1] == 21, "DMA-error completion command ID");
        check(ring_mem[base1+0][63:48] == 1, "DMA-error completion status");
        check(ring_mem[base1+6][63:32] == 8, "DMA-error completion fault code");
        csr_read(12'h00c, value);
        check((value & 32'h17) == 32'h17,
              "completion/preempt/restore/fault IRQ events retained");
        check(irq, "masked pending event asserts IRQ");

        if (failures == 0)
            $display("PASS: integrated queue/DataMover checkpoint (%0d checks)", checks);
        else $display("FAIL: integrated queue/DataMover checkpoint %0d/%0d", failures, checks);
        $finish(failures != 0);
    end
endmodule
`default_nettype wire
