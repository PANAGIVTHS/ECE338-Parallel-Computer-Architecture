`timescale 1ns/1ps
`include "constants.svh"

// DDR end-to-end bench: the GPGPU through its AXI4-Lite top (as in
// tb_GPGPU_e2e) with DDR_ENABLE = 1 and the AXI4SlaveMemory model behind the
// AXI4 master. Directed kernels store to the framebuffers; the bench checks
// memory through the model's backdoor, the burst count, the handshake idle
// state and the fault report for injected AXI errors. Directed load kernels
// read seeded words and store what they read, so the same backdoor checks
// the read path. Then it runs every directed case (run_cases), DDR cases
// included.
module tb_GPGPU_ddr
    import ControlPkg::*;
    import gpu_pkg::*;
#(
    parameter int unsigned NUM_CORES,
    parameter int unsigned INTERFACE_VERSION,
    parameter int unsigned CLOCK_KHZ,
    parameter int unsigned BUILD_HASH,
    parameter int unsigned BUILD_DIRTY,
    parameter int unsigned DDR_ENABLE,
    parameter int unsigned AXI_SLAVE_LATENCY_MIN,
    parameter int unsigned AXI_SLAVE_LATENCY_MAX,
    parameter int unsigned AXI_SLAVE_READY_PCT,
    parameter int unsigned AXI_SLAVE_VALID_PCT,
    parameter int unsigned AXI_SLAVE_SEED
) ();

    `include "tb_e2e_host.svh"

    if (DDR_ENABLE == 0) begin : g_ddr_check
        $fatal(1, "tb_GPGPU_ddr needs DDR_ENABLE = 1");
    end

    localparam int unsigned GROUP_BYTES = DDRBackendPkg::GROUP_BYTES;
    localparam int unsigned LOOP_ITERATIONS = 64;

    // Bytes of one store per lane
    localparam int unsigned LANE_BYTES = NUM_CORES * 4;

    integer errors;
    string dump_file;

    // ============================================================
    // Checks
    // ============================================================

    function automatic void expect_mem(input string name, input logic [31:0] addr, input logic [31:0] want);
        logic [31:0] found;
        found = ddr_mem.read_word(addr);
        if (found !== want) begin
            $display("  [ERROR] %0s: DDR[%h] = %h, expected %h", name, addr, found, want);
            errors = errors + 1;
        end
    endfunction

    function automatic void expect_bursts(input string name, input int unsigned want);
        if (ddr_mem.aw_count != want) begin
            $display("  [ERROR] %0s: %0d write bursts, expected %0d", name, ddr_mem.aw_count, want);
            errors = errors + 1;
        end
    endfunction

    function automatic void expect_reads(input string name, input int unsigned want);
        if (ddr_mem.ar_count != want) begin
            $display("  [ERROR] %0s: %0d read bursts, expected %0d", name, ddr_mem.ar_count, want);
            errors = errors + 1;
        end
    endfunction

    // A kernel that completed without a fault leaves the device idle and the
    // AXI4 master with nothing open.
    task automatic expect_clean(input string name);
        expect_csr(REG_STATUS, STATUS_IDLE_MASK, {name, ": STATUS"});
        if (!ddr_mem.idle()) begin
            $display("  [ERROR] %0s: a DDR transaction is still open", name);
            errors = errors + 1;
        end
    endtask

    // Waits up to max_cycles for at least n read bursts (AR handshakes);
    // returns whether they came.
    task automatic wait_reads(input int unsigned n, input int unsigned max_cycles, output bit reached);
        int unsigned waited;
        waited = 0;
        while (ddr_mem.ar_count < n && waited < max_cycles) begin
            @(posedge clk_in);
            waited++;
        end
        reached = ddr_mem.ar_count >= n;
    endtask

    // Waits up to max_cycles for at least n W beats.
    task automatic wait_w_beats(input int unsigned n, input int unsigned max_cycles);
        int unsigned waited;
        waited = 0;
        while (ddr_mem.w_count < n && waited < max_cycles) begin
            @(posedge clk_in);
            waited++;
        end
        if (ddr_mem.w_count < n) begin
            $display("  [ERROR] only %0d W beats after %0d cycles, expected %0d", ddr_mem.w_count, max_cycles, n);
            errors = errors + 1;
        end
    endtask

    // Waits up to max_cycles for at least n B handshakes.
    task automatic wait_b(input int unsigned n, input int unsigned max_cycles);
        int unsigned waited;
        waited = 0;
        while (ddr_mem.b_count < n && waited < max_cycles) begin
            @(posedge clk_in);
            waited++;
        end
        if (ddr_mem.b_count < n) begin
            $display("  [ERROR] only %0d B responses after %0d cycles, expected %0d", ddr_mem.b_count, max_cycles, n);
            errors = errors + 1;
        end
    endtask

    function automatic void expect_ar_count(input string name, input int unsigned want);
        if (ddr_mem.ar_count != want) begin
            $display("  [ERROR] %0s: %0d read bursts so far, expected %0d", name, ddr_mem.ar_count, want);
            errors = errors + 1;
        end
    endfunction

    // Read burst k was issued after at least (or_after = 1) / before
    // (or_after = 0) b B responses.
    function automatic void expect_ar_order(input string name, input int unsigned k,
                                            input int unsigned b, input bit after);
        if (k >= ddr_mem.ar_b_log.size()) begin
            $display("  [ERROR] %0s: no read burst %0d", name, k);
            errors = errors + 1;
        end else if (after ? ddr_mem.ar_b_log[k] < b : ddr_mem.ar_b_log[k] >= b) begin
            $display("  [ERROR] %0s: read burst %0d went out after %0d B responses, expected %0s %0d",
                     name, k, ddr_mem.ar_b_log[k], after ? "at least" : "fewer than", b);
            errors = errors + 1;
        end
    endfunction

    function automatic logic [31:0] rv_srli(input int rd, input int rs1, input int shamt);
        return {7'd0, 5'(shamt), 5'(rs1), 3'b101, 5'(rd), 7'b0010011};
    endfunction

    // Cycles a held B is kept back while the bench checks a load stays put
    localparam int unsigned HOLD_CYCLES = 200;
    // Cycles allowed for traffic that must happen while B is held
    localparam int unsigned WAIT_CYCLES = 2000;

    // ceil(bytes / GROUP_BYTES): bursts for a contiguous, group-aligned span
    function automatic int unsigned groups(input int unsigned bytes);
        return (bytes + GROUP_BYTES - 1) / GROUP_BYTES;
    endfunction

    // ============================================================
    // Tests
    // ============================================================

    initial begin
        logic [31:0] base, src, dst;
        logic [31:0] lanes;
        int unsigned error_lane;

        host_init();
        errors = 0;
        csr_errors = 0;

        $display("[INFO] =================================================");
        $display("[INFO]  Starting GPGPU DDR E2E Test Suite");
        $display("[INFO]  NUM_CORES = %0d", NUM_CORES);
        $display("[INFO] =================================================");

        reset_device();
        ddr_mem.clear();
        expect_csr(REG_INFO_FEATURES, FEATURE_DDR_MASK, "INFO_FEATURES");

        // --------------------------------------------------------
        // Consecutive words: one group per GROUP_BYTES
        // --------------------------------------------------------
        $display("\n[INFO] ---> Consecutive words");
        ddr_mem.clear();
        base = FB0_BASE;
        run_kernel('{
            rv_lui(5, base),
            rv_slli(6, 31, 2),
            rv_add(5, 5, 6),
            rv_addi(7, 31, 1),
            rv_sw(7, 5, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("consecutive");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("consecutive", base + 4 * lane, 32'(lane + 1));
        expect_bursts("consecutive", groups(LANE_BYTES));

        // --------------------------------------------------------
        // One group per lane: more groups than write slots
        // --------------------------------------------------------
        $display("\n[INFO] ---> One group per lane");
        ddr_mem.clear();
        base = FB0_BASE + 'h1000;
        run_kernel('{
            rv_lui(5, base),
            rv_slli(6, 31, $clog2(GROUP_BYTES)),
            rv_add(5, 5, 6),
            rv_addi(7, 31, 'h100),
            rv_sw(7, 5, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("group per lane");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("group per lane", base + GROUP_BYTES * lane, 32'(lane + 'h100));
        expect_bursts("group per lane", NUM_CORES);

        // --------------------------------------------------------
        // Every other word: gaps in a burst carry WSTRB = 0
        // --------------------------------------------------------
        $display("\n[INFO] ---> Every other word");
        ddr_mem.clear();
        base = FB0_BASE + 'h2000;
        for (int lane = 0; lane < NUM_CORES; lane++)
            ddr_mem.write_word(base + 8 * lane + 4, 32'hCAFE_0000 | 32'(lane));
        run_kernel('{
            rv_lui(5, base),
            rv_slli(6, 31, 3),
            rv_add(5, 5, 6),
            rv_addi(7, 31, 'h200),
            rv_sw(7, 5, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("every other word");
        for (int lane = 0; lane < NUM_CORES; lane++) begin
            expect_mem("every other word", base + 8 * lane, 32'(lane + 'h200));
            expect_mem("every other word (gap)", base + 8 * lane + 4, 32'hCAFE_0000 | 32'(lane));
        end
        expect_bursts("every other word", groups(2 * LANE_BYTES));

        // --------------------------------------------------------
        // Same word from every lane: one of the stores wins whole
        // --------------------------------------------------------
        $display("\n[INFO] ---> Same word from every lane");
        ddr_mem.clear();
        base = FB0_BASE + 'h3000;
        run_kernel('{
            rv_lui(5, base),
            rv_addi(7, 31, 1),
            rv_sw(7, 5, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("same word");
        begin
            logic [31:0] found;
            found = ddr_mem.read_word(base);
            if (found < 1 || found > NUM_CORES) begin
                $display("  [ERROR] same word: DDR[%h] = %h is no lane's store", base, found);
                errors = errors + 1;
            end
        end
        expect_bursts("same word", 1);

        // --------------------------------------------------------
        // Sustained stores: a loop of LOOP_ITERATIONS rows into FB1
        // --------------------------------------------------------
        $display("\n[INFO] ---> Store loop");
        ddr_mem.clear();
        base = FB1_BASE;
        run_kernel('{
            rv_lui(5, base),
            rv_slli(6, 31, 2),
            rv_add(5, 5, 6),                // x5: this lane's word in row 0
            rv_addi(8, 0, LOOP_ITERATIONS), // x8: rows left
            rv_addi(9, 0, LANE_BYTES),      // x9: row stride
            rv_slli(7, 8, 8),               // loop: value = rows left << 8 | lane
            rv_add(7, 7, 31),
            rv_sw(7, 5, 0),
            rv_add(5, 5, 9),
            rv_addi(8, 8, -1),
            rv_bne(8, 0, -20),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("store loop");
        for (int row = 0; row < LOOP_ITERATIONS; row++)
            for (int lane = 0; lane < NUM_CORES; lane++)
                expect_mem("store loop", base + LANE_BYTES * row + 4 * lane,
                           32'(((LOOP_ITERATIONS - row) << 8) | lane));
        expect_bursts("store loop", LOOP_ITERATIONS * groups(LANE_BYTES));

        // --------------------------------------------------------
        // Loads from GMEM (the GPU's read-write DDR region): each
        // lane reads a seeded word and stores it plus one to its own word
        // of a framebuffer, so the backdoor checks what it read.
        // x5: source word, x10: destination word, x6: lane * 4.
        // --------------------------------------------------------
        $display("\n[INFO] ---> Consecutive loads");
        ddr_mem.clear();
        src = GMEM_BASE + 'h10000;
        dst = FB1_BASE + 'h20000;
        for (int lane = 0; lane < NUM_CORES; lane++)
            ddr_mem.write_word(src + 4 * lane, 32'hA000_0000 | 32'(lane));
        run_kernel('{
            rv_lui(5, src),
            rv_slli(6, 31, 2),
            rv_add(5, 5, 6),
            rv_lw(7, 5, 0),
            rv_addi(7, 7, 1),
            rv_lui(10, dst),
            rv_add(10, 10, 6),
            rv_sw(7, 10, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("consecutive loads");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("consecutive loads", dst + 4 * lane, (32'hA000_0000 | 32'(lane)) + 1);
        expect_reads("consecutive loads", groups(LANE_BYTES));

        $display("\n[INFO] ---> Same word loaded by every lane");
        ddr_mem.clear();
        src = GMEM_BASE + 'h11000;
        dst = FB1_BASE + 'h21000;
        ddr_mem.write_word(src, 32'h5EED_0000);
        run_kernel('{
            rv_lui(5, src),
            rv_lw(7, 5, 0),
            rv_add(7, 7, 31),
            rv_slli(6, 31, 2),
            rv_lui(10, dst),
            rv_add(10, 10, 6),
            rv_sw(7, 10, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("same word load");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("same word load", dst + 4 * lane, 32'h5EED_0000 + 32'(lane));
        expect_reads("same word load", 1);

        // More groups than read slots: the ring fills and refills
        $display("\n[INFO] ---> One read group per lane");
        ddr_mem.clear();
        src = GMEM_BASE + 'h12000;
        dst = FB1_BASE + 'h22000;
        for (int lane = 0; lane < NUM_CORES; lane++)
            ddr_mem.write_word(src + GROUP_BYTES * lane, 32'hB000_0000 | 32'(lane));
        run_kernel('{
            rv_lui(5, src),
            rv_slli(6, 31, $clog2(GROUP_BYTES)),
            rv_add(5, 5, 6),
            rv_lw(7, 5, 0),
            rv_addi(7, 7, 1),
            rv_slli(6, 31, 2),
            rv_lui(10, dst),
            rv_add(10, 10, 6),
            rv_sw(7, 10, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("group per lane load");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("group per lane load", dst + 4 * lane, (32'hB000_0000 | 32'(lane)) + 1);
        expect_reads("group per lane load", NUM_CORES);

        // Gaps: beats no lane asked for are read and discarded
        $display("\n[INFO] ---> Every other word loaded");
        ddr_mem.clear();
        src = GMEM_BASE + 'h13000;
        dst = FB1_BASE + 'h23000;
        for (int lane = 0; lane < NUM_CORES; lane++) begin
            ddr_mem.write_word(src + 8 * lane, 32'hC000_0000 | 32'(lane));
            ddr_mem.write_word(src + 8 * lane + 4, 32'hDEAD_0000 | 32'(lane));
        end
        run_kernel('{
            rv_lui(5, src),
            rv_slli(6, 31, 3),
            rv_add(5, 5, 6),
            rv_lw(7, 5, 0),
            rv_addi(7, 7, 1),
            rv_slli(6, 31, 2),
            rv_lui(10, dst),
            rv_add(10, 10, 6),
            rv_sw(7, 10, 0),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("every other word load");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("every other word load", dst + 4 * lane, (32'hC000_0000 | 32'(lane)) + 1);
        expect_reads("every other word load", groups(2 * LANE_BYTES));

        // Sustained loads and stores: copy LOOP_ITERATIONS rows, plus one
        $display("\n[INFO] ---> Copy loop");
        ddr_mem.clear();
        src = GMEM_BASE + 'h30000;
        dst = FB1_BASE + 'h40000;
        for (int row = 0; row < LOOP_ITERATIONS; row++)
            for (int lane = 0; lane < NUM_CORES; lane++)
                ddr_mem.write_word(src + LANE_BYTES * row + 4 * lane, 32'((row << 16) | lane));
        run_kernel('{
            rv_lui(5, src),
            rv_lui(10, dst),
            rv_slli(6, 31, 2),
            rv_add(5, 5, 6),                // x5: this lane's word in source row 0
            rv_add(10, 10, 6),              // x10: and in destination row 0
            rv_addi(8, 0, LOOP_ITERATIONS), // x8: rows left
            rv_addi(9, 0, LANE_BYTES),      // x9: row stride
            rv_lw(7, 5, 0),                 // loop
            rv_addi(7, 7, 1),
            rv_sw(7, 10, 0),
            rv_add(5, 5, 9),
            rv_add(10, 10, 9),
            rv_addi(8, 8, -1),
            rv_bne(8, 0, -24),
            rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
        });
        expect_clean("copy loop");
        for (int row = 0; row < LOOP_ITERATIONS; row++)
            for (int lane = 0; lane < NUM_CORES; lane++)
                expect_mem("copy loop", dst + LANE_BYTES * row + 4 * lane, 32'((row << 16) | lane) + 1);
        expect_reads("copy loop", LOOP_ITERATIONS * groups(LANE_BYTES));
        expect_bursts("copy loop", LOOP_ITERATIONS * groups(LANE_BYTES));


        // --------------------------------------------------------
        // Posted writes (docs/posted-writes-spec.md). A store's lanes go
        // on at its last W beat; a load of a group a store still owes B
        // for waits for that B. The model makes a write visible only at
        // its B, so a load that went out early would read the old data.
        // The bench withholds B (hold_b) to check what waits and what not.
        // x5: this lane's word of G, x6: lane * 4, x10: destination word.
        // --------------------------------------------------------
        $display("\n[INFO] ---> Posted write, then a load of the same group");
        ddr_mem.clear();
        base = GMEM_BASE + 'h80000;
        dst = FB1_BASE + 'h60000;
        for (int lane = 0; lane < NUM_CORES; lane++)
            ddr_mem.write_word(base + 4 * lane, 32'hDEAD_0000 | 32'(lane));
        ddr_mem.hold_b();
        fork
            run_kernel('{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_addi(7, 31, 'h300),
                rv_sw(7, 5, 0),
                rv_lw(8, 5, 0),
                rv_addi(8, 8, 1),
                rv_lui(10, dst),
                rv_add(10, 10, 6),
                rv_sw(8, 10, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            });
            begin
                wait_w_beats(groups(LANE_BYTES) * GROUP_BYTES / 8, WAIT_CYCLES);
                repeat (HOLD_CYCLES) @(posedge clk_in);
                expect_ar_count("same group, B held", 0);
                ddr_mem.free_b();
            end
        join
        expect_clean("same group");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("same group", dst + 4 * lane, 32'(lane + 'h300) + 1);
        expect_ar_order("same group", 0, 1, 1'b1);

        $display("\n[INFO] ---> Posted write, then a load of another group");
        ddr_mem.clear();
        base = GMEM_BASE + 'h81000;
        src = GMEM_BASE + 'h82000;
        dst = FB1_BASE + 'h61000;
        for (int lane = 0; lane < NUM_CORES; lane++)
            ddr_mem.write_word(src + 4 * lane, 32'hE000_0000 | 32'(lane));
        ddr_mem.hold_b();
        fork
            run_kernel('{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_addi(7, 31, 'h300),
                rv_sw(7, 5, 0),
                rv_lui(11, src),
                rv_add(11, 11, 6),
                rv_lw(8, 11, 0),
                rv_addi(8, 8, 1),
                rv_lui(10, dst),
                rv_add(10, 10, 6),
                rv_sw(8, 10, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            });
            begin
                bit reached;
                wait_reads(1, WAIT_CYCLES, reached);
                if (!reached) begin
                    $display("  [ERROR] other group: the load waited for an unrelated B");
                    errors = errors + 1;
                end
                ddr_mem.free_b();
            end
        join
        expect_clean("other group");
        for (int lane = 0; lane < NUM_CORES; lane++) begin
            expect_mem("other group", dst + 4 * lane, (32'hE000_0000 | 32'(lane)) + 1);
            expect_mem("other group (store)", base + 4 * lane, 32'(lane + 'h300));
        end
        expect_ar_order("other group", 0, 1, 1'b0);

        $display("\n[INFO] ---> Two posted writes to one group, then a load");
        ddr_mem.clear();
        base = GMEM_BASE + 'h83000;
        dst = FB1_BASE + 'h62000;
        ddr_mem.hold_b();
        fork
            run_kernel('{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_addi(7, 31, 'h300),
                rv_sw(7, 5, 0),
                rv_addi(7, 7, 'h100),
                rv_sw(7, 5, 0),
                rv_lw(8, 5, 0),
                rv_addi(8, 8, 1),
                rv_lui(10, dst),
                rv_add(10, 10, 6),
                rv_sw(8, 10, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            });
            begin
                wait_w_beats(2 * groups(LANE_BYTES) * GROUP_BYTES / 8, WAIT_CYCLES);
                repeat (HOLD_CYCLES) @(posedge clk_in);
                expect_ar_count("two writes, both B held", 0);
                ddr_mem.release_b(1);
                wait_b(1, WAIT_CYCLES);
                repeat (HOLD_CYCLES) @(posedge clk_in);
                expect_ar_count("two writes, second B held", 0);
                ddr_mem.free_b();
            end
        join
        expect_clean("two writes");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("two writes", dst + 4 * lane, 32'(lane + 'h400) + 1);
        expect_ar_order("two writes", 0, 2, 1'b1);

        // Lanes 0-15 load from G, which the store still owes B for; lanes
        // 16-31 from the next group H. G's lanes park, so H goes out first.
        // x11 = x5 + (lane >> 4) * 64: G + 4 * lane, or H + 4 * (lane - 16).
        $display("\n[INFO] ---> Posted write, then a load split over a blocked and a free group");
        ddr_mem.clear();
        base = GMEM_BASE + 'h84000;
        dst = FB1_BASE + 'h63000;
        for (int lane = NUM_CORES / 2; lane < NUM_CORES; lane++)
            ddr_mem.write_word(base + 64 + 4 * lane, 32'hB0B0_0000 | 32'(lane));
        ddr_mem.hold_b();
        fork
            run_kernel('{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_addi(7, 31, 'h300),
                rv_sw(7, 5, 0),
                rv_srli(9, 31, 4),
                rv_slli(9, 9, 6),
                rv_add(11, 5, 9),
                rv_lw(8, 11, 0),
                rv_addi(8, 8, 1),
                rv_lui(10, dst),
                rv_add(10, 10, 6),
                rv_sw(8, 10, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            });
            begin
                bit reached;
                wait_reads(1, WAIT_CYCLES, reached);
                if (!reached) begin
                    $display("  [ERROR] split load: the free group waited behind the blocked one");
                    errors = errors + 1;
                end else if (ddr_mem.ar_log[0] != base + GROUP_BYTES) begin
                    $display("  [ERROR] split load: first read burst at %h, expected %h",
                             ddr_mem.ar_log[0], base + GROUP_BYTES);
                    errors = errors + 1;
                end
                repeat (HOLD_CYCLES) @(posedge clk_in);
                expect_ar_count("split load, B held", 1);
                ddr_mem.free_b();
            end
        join
        expect_clean("split load");
        for (int lane = 0; lane < NUM_CORES; lane++)
            expect_mem("split load", dst + 4 * lane,
                       lane < NUM_CORES / 2 ? 32'(lane + 'h300) + 1 : (32'hB0B0_0000 | 32'(lane)) + 1);
        expect_ar_order("split load (free group)", 0, 1, 1'b0);
        expect_ar_order("split load (blocked group)", 1, 1, 1'b1);

        // A posted write's error comes after its lanes went on: the kernel
        // has already stored its marker to shared memory, and the fault has no lane
        // and no PC. The write leaves memory unchanged.
        ddr_mem.clear();
        base = GMEM_BASE + 'h85000;
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_SLVERR);
        ddr_mem.hold_b();
        fork
            expect_fault("SLVERR on a posted write", '{
                    rv_lui(5, base),
                    rv_slli(6, 31, 2),
                    rv_add(5, 5, 6),
                    rv_sw(31, 5, 0),
                    rv_addi(7, 31, 'h55),
                    rv_sw(7, 6, 'h100),
                    rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
                }, 32'(FAULT_POSTED_WRITE) | fault_kind(MemorySubsystemPkg::ST_SLVERR), 32'd0, 32'd0);
            begin
                repeat (HOLD_CYCLES) @(posedge clk_in);
                ddr_mem.free_b();
            end
        join
        for (int lane = 0; lane < NUM_CORES; lane++) begin
            logic [31:0] marker;
            read_smem('h40 + lane, marker);
            if (marker !== 32'(lane + 'h55)) begin
                $display("  [ERROR] SLVERR on a posted write: SMEM[%0d] = %h, the lane did not go on",
                         'h40 + lane, marker);
                errors = errors + 1;
            end
            expect_mem("SLVERR on a posted write", base + 4 * lane, 32'd0);
        end
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_OKAY);

        // --------------------------------------------------------
        // SLVERR on a burst: a posted-write fault (no lane, no PC), and
        // memory is unchanged
        // --------------------------------------------------------
        ddr_mem.clear();
        base = FB0_BASE + 'h4000;
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_SLVERR);
        expect_fault("SLVERR on a burst", '{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_sw(31, 5, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            }, 32'(FAULT_POSTED_WRITE) | fault_kind(MemorySubsystemPkg::ST_SLVERR), 32'd0, 32'd0);
        expect_mem("SLVERR on a burst", base, 32'd0);
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_OKAY);

        // --------------------------------------------------------
        // DECERR on one of several bursts: a posted-write fault, and the
        // other bursts are written
        // --------------------------------------------------------
        ddr_mem.clear();
        base = FB0_BASE + 'h5000;
        error_lane = NUM_CORES - 1;
        ddr_mem.set_error(base + GROUP_BYTES * error_lane, AXI4FullPkg::AXI_RESP_DECERR);
        expect_fault("DECERR on one burst", '{
                rv_lui(5, base),
                rv_slli(6, 31, $clog2(GROUP_BYTES)),
                rv_add(5, 5, 6),
                rv_sw(31, 5, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            }, 32'(FAULT_POSTED_WRITE) | fault_kind(MemorySubsystemPkg::ST_DECERR), 32'd0, 32'd0);
        for (int lane = 0; lane < NUM_CORES - 1; lane++)
            expect_mem("DECERR on one burst", base + GROUP_BYTES * lane, 32'(lane));
        ddr_mem.set_error(base + GROUP_BYTES * error_lane, AXI4FullPkg::AXI_RESP_OKAY);

        // --------------------------------------------------------
        // Read errors: the lanes of the failing beat fault at the load
        // --------------------------------------------------------
        ddr_mem.clear();
        base = GMEM_BASE + 'h60000;
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_SLVERR);
        // RRESP is per beat: only the lanes whose word is in the failing beat
        lanes = all_lanes() & 32'((64'd1 << (AXI4FullPkg::AXI_DATA_W / 32)) - 1);
        expect_fault("SLVERR on a read burst", '{
                rv_lui(5, base),
                rv_slli(6, 31, 2),
                rv_add(5, 5, 6),
                rv_lw(7, 5, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            }, 32'(FAULT_MEMORY) | fault_kind(MemorySubsystemPkg::ST_SLVERR), lanes, 32'd12);
        ddr_mem.set_error(base, AXI4FullPkg::AXI_RESP_OKAY);

        ddr_mem.clear();
        base = GMEM_BASE + 'h70000;
        error_lane = NUM_CORES - 1;
        ddr_mem.set_error(base + GROUP_BYTES * error_lane, AXI4FullPkg::AXI_RESP_DECERR);
        expect_fault("DECERR on one read burst", '{
                rv_lui(5, base),
                rv_slli(6, 31, $clog2(GROUP_BYTES)),
                rv_add(5, 5, 6),
                rv_lw(7, 5, 0),
                rv_addi(17, 0, 0), riscv_pkg::ECALL_INSTR
            }, 32'(FAULT_MEMORY) | fault_kind(MemorySubsystemPkg::ST_DECERR), 32'd1 << error_lane, 32'd12);
        ddr_mem.set_error(base + GROUP_BYTES * error_lane, AXI4FullPkg::AXI_RESP_OKAY);

        if (!ddr_mem.idle()) begin
            $display("  [ERROR] A DDR transaction is still open at the end");
            errors = errors + 1;
        end

        if (errors != 0 || csr_errors != 0)
            $fatal(1, "[ERROR] DDR checks failed: %0d memory errors, %0d CSR errors", errors, csr_errors);
        $display("[INFO]  DDR kernel checks passed.");

        run_cases();
    end

    initial begin
        // Waveforms are dumped only when the runner passes +DUMP_FILE.
        if ($value$plusargs("DUMP_FILE=%s", dump_file)) begin
            $dumpfile(dump_file);
            $dumpvars(0, tb_GPGPU_ddr);
        end
    end

endmodule
