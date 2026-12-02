module BRAMBackend 
    import MemorySubsystemPkg::*;
    import gpu_pkg::*;
#(
    parameter int unsigned NUM_REQ = 32, // Number of requests
    parameter BRAM_INIT = "",
    localparam IDX_W = NUM_REQ > 1 ? $clog2(NUM_REQ) : 1
) (
    input clk,
    input rst_n,

    input mem_req_t [NUM_REQ-1:0] req,
    BRAMBackendInterface.responder bram_if [NUM_REQ],

    output logic o_busy,

    // Performance counters: accesses issued, and picks deferred to a later
    // cycle (port still holding data, or a write to the other pick's word)
    output logic [$clog2(BRAM_PORTS+1)-1:0] o_perf_accesses,
    output logic [$clog2(BRAM_PORTS+1)-1:0] o_perf_deferred
);
    // This backend drives the two ports A and B
    if (BRAM_PORTS != 2) begin : g_ports_check
        $fatal(1, "BRAMBackend drives two BRAM ports; BRAM_PORTS is %0d", BRAM_PORTS);
    end

    //& =============================================
    //& PORT EXPANSION
    //& =============================================
    logic [NUM_REQ-1:0] cand, take;
    for (genvar i = 0; i < NUM_REQ; i++) begin : cand_expand
        assign cand[i] = bram_if[i].cand;
        assign take[i] = bram_if[i].take;
    end

    //& =============================================
    //& BUSY PORT MANAGING
    //& =============================================
    // current port owners
    logic [1:0][IDX_W-1:0] owners; 
    // busy ports (port used for read on the previous cycle)
    logic [1:0] busy; 
    // port contains previous requested result but requester not ready
    logic [1:0] hold;
    // port contains previous requested result but can be reused on the next cycle (since requester will claim it)
    wire [1:0] available = ~hold;

    for (genvar i = 0; i < 2; i++) begin : hold_ports
        assign hold[i] = busy[i] & ~take[owners[i]];
    end

    assign o_busy = busy[0] | busy[1];

    //& =============================================
    //& PICK REQUESTS TO SERVE
    //& =============================================
    logic [1:0][NUM_REQ-1:0] win_oh; //one-hot
    logic [1:0] win_vld;
    logic [1:0][IDX_W-1:0] win_idx;

    ArbiterMLowest #(
        .N(NUM_REQ),
        .M(2)
    ) arbiterMLowest (
        .req(cand),
        .grant(),
        .win_oh(win_oh),
        .win_vld(win_vld),
        .win_idx(win_idx)
    );

    //& =============================================
    //& WRITE COLLISION DETECTION
    //& =============================================
    wire same_word = (req[win_idx[0]].addr[DMEM_AW+1:2] == req[win_idx[1]].addr[DMEM_AW+1:2]);
    wire conflict  = win_vld[0] & win_vld[1] & same_word & (req[win_idx[0]].write | req[win_idx[1]].write);

    //& =============================================
    //& MUX THE WINNERS' SIGNALS INTO THE BRAM
    //& =============================================
    logic [1:0] win_issue;
    assign win_issue[0] = (available[0] | available[1]) & win_vld[0];
    assign win_issue[1] = (available[0] & available[1]) & win_vld[1] & ~conflict;

    assign o_perf_accesses = $bits(o_perf_accesses)'($countones(win_issue));
    assign o_perf_deferred = $bits(o_perf_deferred)'($countones(win_vld & ~win_issue));

    for (genvar i = 0; i < NUM_REQ; i++) begin : accept_join
        assign bram_if[i].accept = (win_issue[0] ? win_oh[0][i] : '0) | (win_issue[1] ? win_oh[1][i] : '0);
    end

    MemoryInterface #(
        .ADDR_WIDTH(DMEM_AW)
    ) port_a();

    MemoryInterface #(
        .ADDR_WIDTH(DMEM_AW)
    ) port_b();

    MemoryDualPort #(
        .DEPTH(DMEM_ENTRIES),
        .INIT_FILE(BRAM_INIT)
    ) dataMemory (
        .clk(clk),
        .memory_a(port_a.slave),
        .memory_b(port_b.slave)
    );

    // Port B is used only if 2 winners are selected or portA is not available
    wire portA_valid = available[0] & win_issue[0];
    wire [IDX_W-1:0] portA_idx = win_idx[0];
    wire portA_load = portA_valid & ~req[portA_idx].write;
    // Port B is used only if 2 winners are selected or portA is not available
    wire portB_win1 = ~available[0] & available[1] & win_issue[0];
    wire portB_win2 = available[0] & available[1] & win_issue[1];
    wire portB_valid = portB_win1 | portB_win2;
    wire [IDX_W-1:0] portB_idx = portB_win1 ? win_idx[0] : win_idx[1];
    wire portB_load = portB_valid & ~req[portB_idx].write;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            busy[0] <= 1'b0;
            busy[1] <= 1'b0;
        end else begin
            if (portA_load) begin 
                busy[0] <= 1'b1; 
                owners[0] <= portA_idx; 
            end else if (busy[0] & take[owners[0]]) 
                busy[0] <= 1'b0;
            
            if (portB_load) begin 
                busy[1] <= 1'b1;
                owners[1] <= portB_idx; 
            end else if (busy[1] & take[owners[1]]) 
                busy[1] <= 1'b0;
        end
    end

    assign port_a.ren = portA_valid;
    assign port_a.wen = req[portA_idx].write;
    assign port_a.addr = req[portA_idx].addr[DMEM_AW+1:2];
    assign port_a.wstrb = req[portA_idx].wstrb;
    assign port_a.wdata = req[portA_idx].wdata;

    assign port_b.ren = portB_valid;
    assign port_b.wen = req[portB_idx].write;
    assign port_b.addr = req[portB_idx].addr[DMEM_AW+1:2];
    assign port_b.wstrb = req[portB_idx].wstrb;
    assign port_b.wdata = req[portB_idx].wdata;

    //& =============================================
    //& READ-DATA ROUTING
    //& =============================================

    //! Every requester sees every port's delayed output, and which port (if
    //! any) holds its load; the requester selects. The lowest port wins.
    word_t [BRAM_PORTS-1:0] port_rdata;
    assign port_rdata = {port_b.rdata, port_a.rdata};

    for (genvar g = 0; g < NUM_REQ; g = g + 1) begin : routing
        assign bram_if[g].port_rdata = port_rdata;

        always_comb begin
            bram_if[g].owns = 1'b0;
            bram_if[g].port = '0;
            for (int p = BRAM_PORTS - 1; p >= 0; p--) begin
                if (busy[p] && owners[p] == g[IDX_W-1:0]) begin
                    bram_if[g].owns = 1'b1;
                    bram_if[g].port = bram_port_t'(p);
                end
            end
        end
    end

endmodule
