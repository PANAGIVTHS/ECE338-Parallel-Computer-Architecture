//! N perf counters of which at most one counts in any cycle, and only by 1.
//! They live in LUTRAM and share one incrementer: each run cycle the counting
//! member's entry is read, incremented and written back. A second read port
//! serves the host, combinationally like a register.
//!
//! A LUTRAM cannot be cleared in one cycle, so a valid bit per member stands
//! for "counted in this run": a member not valid reads as 0.
module PerfCounterGroup
    import PerfPkg::*;
#(
    parameter int unsigned N
) (
    input logic clk,
    input logic rst_n,

    input logic i_first,           // the run's first cycle: every count restarts
    input logic i_in_run,
    input logic [N-1:0] i_inc,     // the member counting this cycle, if any

    input logic [$clog2(N)-1:0] i_raddr,
    output perf_count_t o_rdata
);

    if (N < 2) begin : g_size_check
        $fatal(1, "A counter group needs at least 2 members, got %0d", N);
    end

    //! The counting member's index (i_inc has at most one bit set)
    logic [$clog2(N)-1:0] idx;
    always_comb begin
        idx = '0;
        for (int unsigned k = 0; k < N; k++) begin
            if (i_inc[k]) idx |= k[$clog2(N)-1:0];
        end
    end

    logic [N-1:0] valid;
    logic write, keep;
    assign write = i_in_run && (i_inc != '0);
    assign keep = valid[idx] && !i_first;  // else its count starts again from 0

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            valid <= '0;
        end else if (i_first) begin
            valid <= i_inc;
        end else if (i_in_run) begin
            valid <= valid | i_inc;
        end
    end

    (* ram_style = "distributed" *) perf_count_t count [N];

    always_ff @(posedge clk) begin
        if (write) begin
            count[idx] <= (count[idx] & {PERF_COUNTER_W{keep}}) + perf_count_t'(1);
        end
    end

    assign o_rdata = valid[i_raddr] ? count[i_raddr] : '0;

`ifndef SYNTHESIS
    //! Member k's count, as the host reads it (for testbench probes)
    function automatic perf_count_t value(int unsigned k);
        return valid[k] ? count[k] : '0;
    endfunction
`endif

endmodule
