// Self-checking ABI-v3 four-queue, ring, IRQ, and exact-restore test.
// SPDX-License-Identifier: Apache-2.0
`timescale 1ns/1ps
`default_nettype none
module tb_queue_subsystem;
    reg clk = 0, rst_n = 0;
    always #5 clk = ~clk;

    reg [11:0] awaddr, araddr; reg awvalid, wvalid, arvalid;
    wire awready, wready, arready; reg [31:0] wdata; reg [3:0] wstrb;
    wire [1:0] bresp, rresp; wire bvalid, rvalid; reg bready, rready; wire [31:0] rdata;
    wire [31:0] maraddr, mawaddr; wire [7:0] marlen, mawlen; wire [2:0] marsize, mawsize;
    wire [1:0] marburst, mawburst; wire marvalid, mawvalid; reg marready, mawready;
    reg [63:0] mrdata; reg [1:0] mrresp; reg mrlast, mrvalid; wire mrready;
    wire [63:0] mwdata; wire [7:0] mwstrb; wire mwlast, mwvalid; reg mwready;
    reg [1:0] mbresp; reg mbvalid; wire mbready;
    wire cmd_valid; reg cmd_ready; wire [1:0] cmd_q; wire [63:0] cmd_id;
    wire [15:0] cmd_opcode, cmd_flags; wire [31:0] cmd_work;
    wire [63:0] cmd_src, cmd_dst; wire [127:0] cmd_params;
    reg accel_done, accel_error, accel_quiesced, accel_qfail;
    reg [31:0] accel_error_code; reg [63:0] accel_result, accel_work, accel_cycles;
    wire accel_pause, accel_abort, accel_restore; reg accel_abort_done, accel_restore_done; reg [15:0] accel_safe;
    reg [127:0] accel_ctx_o; wire [127:0] accel_ctx_i; wire irq;

    reg [63:0] memory [0:8191];
    reg rd_pending; reg [31:0] rd_addr; integer rd_delay;
    reg aw_pending, wd_pending; reg [31:0] wr_addr; reg [63:0] wr_data;
    integer cycle, checks, failures, completions;
    reg accel_active, pause_seen; reg [31:0] model_progress;
    reg [63:0] model_accum, model_id; reg [31:0] model_total;

    zs_queue_subsystem_axi #(.QUEUE_COUNT(4), .QUIESCE_TIMEOUT(32)) dut (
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
        .cmd_valid(cmd_valid), .cmd_ready(cmd_ready), .cmd_queue_id(cmd_q),
        .cmd_id(cmd_id), .cmd_opcode(cmd_opcode), .cmd_flags(cmd_flags),
        .cmd_work_count(cmd_work), .cmd_src_addr(cmd_src), .cmd_dst_addr(cmd_dst),
        .cmd_params(cmd_params), .accel_done(accel_done), .accel_error(accel_error),
        .accel_error_code(accel_error_code), .accel_result_metadata(accel_result),
        .accel_work_done(accel_work), .accel_exec_cycles(accel_cycles),
        .accel_pause(accel_pause), .accel_abort(accel_abort),
        .accel_restore(accel_restore), .accel_abort_done(accel_abort_done),
        .accel_restore_done(accel_restore_done), .accel_quiesced(accel_quiesced),
        .accel_quiesce_fail(accel_qfail), .accel_safe_point_cycles(accel_safe),
        .accel_context_o(accel_ctx_o), .accel_context_i(accel_ctx_i), .irq(irq)
    );

    task check;
        input condition; input [8*72-1:0] name;
        begin checks = checks + 1; if (!condition) begin failures = failures + 1; $display("FAIL: %0s", name); end end
    endtask
    task csr_write;
        input [11:0] addr; input [31:0] value; input integer skew;
        begin
            @(posedge clk); awaddr <= addr; awvalid <= 1;
            if (!skew) begin wdata <= value; wvalid <= 1; end
            while (!awready) @(posedge clk);
            @(posedge clk); awvalid <= 0;
            if (skew) begin repeat (skew) @(posedge clk); wdata <= value; wvalid <= 1; end
            while (!wready) @(posedge clk);
            @(posedge clk); wvalid <= 0;
            while (!bvalid) @(posedge clk);
            check(bresp == 0, "AXI-Lite write response");
            @(posedge clk);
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
            @(posedge clk);
        end
    endtask
    task put_desc;
        input integer q; input integer seq; input [63:0] id; input [31:0] work;
        integer base;
        begin
            base = ((32'h1000 + q*32'h400 + ((seq & 3) * 64)) >> 3);
            memory[base+0] = {16'h0001,16'h0002,32'h00000001};
            memory[base+1] = id;
            memory[base+2] = 64'h10000000 + id*64;
            memory[base+3] = 64'h20000000 + id*64;
            memory[base+4] = {32'd4096,work};
            memory[base+5] = {32'(id),32'd8};
            memory[base+6] = {32'd0,32'd1};
            memory[base+7] = {32'd0,32'd0};
        end
    endtask
    task configure_q;
        input integer q;
        reg [11:0] qb; reg [31:0] sq, cq;
        begin
            qb = 12'h100 + q*12'h040; sq = 32'h1000 + q*32'h400; cq = 32'h3000 + q*32'h400;
            csr_write(qb+0, sq, q & 1); csr_write(qb+4, 0, 0); csr_write(qb+8, 2, 0);
            csr_write(qb+20, cq, 0); csr_write(qb+24, 0, 0); csr_write(qb+28, 2, 0);
            csr_write(qb+36, 0, 0); csr_write(qb+40, 1, 0);
        end
    endtask
    task ring_doorbell;
        input integer q; input [31:0] prod;
        begin csr_write(12'h10c + q*12'h040, prod, q & 1); end
    endtask
    task cq_advance;
        input integer q; input [31:0] cons;
        begin csr_write(12'h124 + q*12'h040, cons, 0); end
    endtask
    task wait_cq;
        input integer q; input integer expected_prod;
        integer guard; reg [31:0] v;
        begin
            guard = 0; v = 0;
            while (v != expected_prod && guard < 3000) begin
                csr_read(12'h120 + q*12'h040, v); guard = guard + 1;
            end
            if (v != expected_prod)
                $display("CQ timeout q=%0d got=%0d expected=%0d state=%0d runq=%0d id=%0d active=%0d prog=%0d total=%0d sq=%0d/%0d fault=%0d",
                         q, v, expected_prod, dut.state, dut.running_q, dut.cmd_id,
                         accel_active, model_progress, model_total,
                         dut.sq_cons[q], dut.sq_prod[q], dut.q_fault[q]);
            check(v == expected_prod, "completion producer advanced");
        end
    endtask

    // AXI memory with deterministic latency and independent AW/W backpressure.
    always @(posedge clk) begin
        if (!rst_n) begin
            marready <= 0; mrvalid <= 0; mrdata <= 0; mrresp <= 0; mrlast <= 1;
            rd_pending <= 0; rd_addr <= 0; rd_delay <= 0;
            mawready <= 0; mwready <= 0; mbvalid <= 0; mbresp <= 0;
            aw_pending <= 0; wd_pending <= 0; wr_addr <= 0; wr_data <= 0;
        end else begin
            marready <= (cycle % 3 != 0) && !rd_pending;
            if (marvalid && marready) begin rd_pending <= 1; rd_addr <= maraddr; rd_delay <= cycle % 4; end
            if (rd_pending && rd_delay > 0) rd_delay <= rd_delay - 1;
            if (rd_pending && rd_delay == 0 && !mrvalid) begin
                mrdata <= memory[rd_addr >> 3]; mrresp <= 0; mrlast <= 1; mrvalid <= 1; rd_pending <= 0;
            end
            if (mrvalid && mrready) mrvalid <= 0;
            mawready <= !aw_pending && (cycle % 4 != 0);
            mwready <= !wd_pending && (cycle % 5 != 0);
            if (mawvalid && mawready) begin aw_pending <= 1; wr_addr <= mawaddr; end
            if (mwvalid && mwready) begin wd_pending <= 1; wr_data <= mwdata; end
            if (aw_pending && wd_pending && !mbvalid) begin
                memory[wr_addr >> 3] <= wr_data; aw_pending <= 0; wd_pending <= 0; mbvalid <= 1; mbresp <= 0;
            end
            if (mbvalid && mbready) mbvalid <= 0;
        end
    end

    // Checkpointable accelerator model. One safe-point unit is four cycles.
    always @(posedge clk) begin
        if (!rst_n) begin
            cmd_ready <= 1; accel_done <= 0; accel_error <= 0; accel_error_code <= 0;
            accel_result <= 0; accel_work <= 0; accel_cycles <= 0;
            accel_quiesced <= 0; accel_qfail <= 0; accel_safe <= 0; accel_ctx_o <= 0;
            accel_abort_done <= 0; accel_restore_done <= 0;
            accel_active <= 0; pause_seen <= 0; model_progress <= 0; model_accum <= 0;
            model_id <= 0; model_total <= 0;
        end else begin
            accel_done <= 0; accel_quiesced <= 0; accel_qfail <= 0;
            accel_abort_done <= 0; accel_restore_done <= 0;
            if (cmd_valid && cmd_ready) begin
                accel_active <= 1; model_progress <= 0; model_accum <= 0;
                model_id <= cmd_id; model_total <= cmd_work; accel_cycles <= 0;
            end
            if (accel_restore) begin
                accel_active <= 1; model_progress <= accel_ctx_i[31:0];
                model_accum <= accel_ctx_i[127:64]; model_id <= cmd_id;
                model_total <= cmd_work; pause_seen <= 0;
                accel_restore_done <= 1;
            end
            if (accel_abort) begin accel_active <= 0; pause_seen <= 0; accel_abort_done <= 1; end
            if (accel_pause) pause_seen <= 1;
            if (accel_active) begin
                if (!pause_seen || (model_progress & 3) != 0) begin
                    model_progress <= model_progress + 1;
                    model_accum <= model_accum + model_id + model_progress;
                    accel_cycles <= accel_cycles + 1;
                end
                if (pause_seen && (model_progress & 3) == 0) begin
                    accel_ctx_o <= {model_accum,32'd0,model_progress};
                    accel_safe <= 4; accel_quiesced <= 1;
                end else if (model_progress == model_total) begin
                    accel_active <= 0; accel_result <= model_accum;
                    accel_work <= model_progress; accel_done <= 1;
                end
            end
        end
    end

    always @(posedge clk) begin
        if (!rst_n) cycle <= 0; else cycle <= cycle + 1;
        if (rst_n) begin
            check(marlen == 0 && mawlen == 0 && marsize == 3 && mawsize == 3,
                  "valid single-beat AXI transfer shape");
            check(!marvalid || maraddr[2:0] == 0, "descriptor read aligned");
            check(!mawvalid || mawaddr[2:0] == 0, "completion write aligned");
        end
    end

    initial begin : test
        reg [31:0] v; integer q; integer base;
        awaddr=0; awvalid=0; wdata=0; wstrb=4'hf; wvalid=0; bready=1;
        araddr=0; arvalid=0; rready=1; checks=0; failures=0; completions=0; cycle=0;
        repeat (5) @(posedge clk); rst_n <= 1; repeat (3) @(posedge clk);
        csr_read(12'h000, v); check(v == 32'h5a530301, "ABI-v3 hardware ID");
        csr_read(12'h004, v); check(v == 3, "ABI-v3 version CSR");
        csr_write(12'h010, 32'h1f, 2);
        for (q=0; q<4; q=q+1) configure_q(q);

        // Two simultaneous queues. Preempt q0, then q1: both context slots
        // coexist while q3 executes, proving per-queue tagging/storage.
        put_desc(0,0,64'd100,32'd20); put_desc(1,0,64'd200,32'd12);
        put_desc(3,0,64'd300,32'd6); ring_doorbell(0,1); ring_doorbell(1,1); ring_doorbell(3,1);
        while (!(cmd_valid && cmd_q==0)) @(posedge clk);
        repeat (7) @(posedge clk); csr_write(12'h128,32'h2,1);
        while (!dut.ctx_valid[0]) @(posedge clk);
        check(dut.ctx_cmd_id[0] == 100, "queue-0 context command tag");
        while (!(cmd_valid && cmd_q==1)) @(posedge clk);
        repeat (5) @(posedge clk); csr_write(12'h168,32'h2,0);
        while (!dut.ctx_valid[1]) @(posedge clk);
        check(dut.ctx_cmd_id[1] == 200, "queue-1 context command tag");
        wait_cq(3,1); base=(32'h3000+3*32'h400)>>3;
        check(memory[base+1] == 300, "queue-3 completion command ID"); cq_advance(3,1);

        // Explicit enable is not restore; bit 2 is the restore authorization.
        csr_write(12'h128,32'h1,0); repeat (8) @(posedge clk);
        check(dut.ctx_valid[0], "enable alone preserves suspended context");
        csr_write(12'h128,32'h5,0); wait_cq(0,1); base=32'h3000>>3;
        check(memory[base+1] == 100, "queue-0 restored completion ID");
        check(memory[base+4] == 20, "queue-0 exact restored work count"); cq_advance(0,1);
        csr_write(12'h168,32'h5,0); wait_cq(1,1); base=(32'h3400)>>3;
        check(memory[base+1] == 200, "queue-1 restored completion ID"); cq_advance(1,1);

        // Ring wrap: five more q0 descriptors through a four-entry ring.
        put_desc(0,1,101,3); put_desc(0,2,102,4); put_desc(0,3,103,5);
        put_desc(0,4,104,6); ring_doorbell(0,4); // seq 1..3 first (prod=4)
        wait_cq(0,4); cq_advance(0,4);
        put_desc(0,4,104,6); put_desc(0,5,105,7); ring_doorbell(0,6);
        wait_cq(0,6);
        base=32'h3000>>3;
        check(memory[base+1] == 104 || memory[base+1] == 105,
              "completion ring wrapped without stale entry"); cq_advance(0,6);

        // Malformed descriptor faults its queue and raises a sticky IRQ.
        put_desc(2,0,400,4); base=(32'h1800)>>3; memory[base][31:0]=99;
        ring_doorbell(2,1); repeat (100) @(posedge clk);
        csr_read(12'h1b8,v); check(v == 2, "malformed descriptor version fault");
        csr_read(12'h00c,v); check((v & 8) != 0, "queue-error interrupt pending");
        csr_write(12'h00c,v,0); csr_read(12'h00c,v);
        check((v & 8) == 0, "IRQ W1C acknowledgement");

        check(irq == ((v & 32'h1f) != 0), "IRQ reflects masked pending events");
        if (failures == 0) $display("PASS: queue subsystem (%0d checks)", checks);
        else $display("FAIL: queue subsystem %0d/%0d", failures, checks);
        $finish(failures != 0);
    end
endmodule
`default_nettype wire
