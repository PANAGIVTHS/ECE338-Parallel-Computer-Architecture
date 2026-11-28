// DDRReadRing: the read slots (docs/memory-subsystem-spec-revJ.md §6.7.3).
//
// One slot per read burst in flight, in AR order. The AR command register
// always holds the newest slot's burst. R beats arrive in order for the
// oldest slot (head); each beat serves every member waiting in that slot for
// that group beat, and the slot pops with its last beat.
//
// A group is pushed into a slot one cycle and its address and beats arrive
// the next (DDRGroupFormer's third stage), like DDRWriteRing. The beat reaches
// the requesters one cycle after its R handshake, from DDRBackend's register,
// and so does rd_sel: the requesters always take a beat (rsp_ready is high),
// so R never waits for them.
module DDRReadRing
    import DDRBackendPkg::*;
    import MemorySubsystemPkg::*;
    import AXI4FullPkg::*;
#(
    parameter int unsigned NUM_REQ
) (
    input logic clk,
    input logic rst_n,

    // For AXI channel
    input logic ar_ready,
    input logic r_valid,
    input logic r_last,
    output logic r_ready,
    output logic rd_owed, // a burst has sent its AR and still expects beats
    output cmd_t rd_cmd, // For last accepted group (AR channel)

    // For accepting groups
    output logic free, // A slot is free, and the AR register will be when the beats arrive
    output logic slot_free, // A slot is free (the AR register aside)
    output ring_index_t rd_alloc, // Next free slot

    // Formed group: pushed into a slot, then its beats in the next cycle
    input logic push_rd, // Push new group into a slot
    input logic rd_beats, // The group pushed last cycle: its address and beats
    input ring_group_t cmd_group,
    input beat_t first_beat,
    input beat_t last_beat,

    // Held requests, members valid and ready masks, index per member
    input mem_req_t [NUM_REQ-1:0] req,
    input logic [NUM_REQ-1:0] rd_members,
    input ring_index_t[NUM_REQ-1:0] idx,
    input logic [NUM_REQ-1:0] rd_take,

    // For DDR interface: the registered beat serves this member
    output logic [NUM_REQ-1:0] rd_sel,

    // State
    output logic busy,
    output logic fatal,
    output mem_fatal_t fatal_code,

    // Performance counters: bursts whose AR is accepted and whose RLAST has
    // not arrived (the occupied slots, less the one in the AR register)
    output logic [$clog2(AXI_MAX_OUTSTANDING_READS):0] perf_owed
);

    localparam int unsigned RD_DEPTH = AXI_MAX_OUTSTANDING_READS;
    localparam int unsigned SLOT_W = $clog2(RD_DEPTH);
    typedef logic [SLOT_W:0] rd_ptr_t; // [SLOT_W-1:0] slot index, [SLOT_W] wrap bit
    typedef logic [SLOT_W-1:0] rd_slot_idx_t;

    // Pointers wrap naturally only at a power of two
    if ((RD_DEPTH & (RD_DEPTH - 1)) != 0) begin : g_depth_check
        $fatal(1, "AXI_MAX_OUTSTANDING_READS (%0d) must be a power of two", RD_DEPTH);
    end

    typedef struct packed {
        beat_t first; // first beat
        beat_t len; // last - first
    } rd_slot_t;

    //& =============================================
    //& General handshakes
    //& =============================================
    logic ar_fire, r_fire;
    assign ar_fire = ar_ready & rd_cmd.valid;
    assign r_fire = r_valid & r_ready;

    //& =============================================
    //& AR command register, empties when AR channel
    //& handshakes and fills the cycle after a group is
    //& pushed to a slot, when its beats arrive
    //& =============================================
    beat_t length;
    assign length = last_beat - first_beat;

    always_ff @(posedge clk) begin
        if (~rst_n) begin
            rd_cmd <= '0;
        end else if (rd_beats) begin
            rd_cmd <= cmd_t'{
                valid: 1'b1,
                addr: axi_addr_t'(word_of(cmd_group, first_beat)),
                len: axi_len_t'(length)
            };
        end else if (ar_fire) begin
            rd_cmd <= '0;
        end
    end

    //& =============================================
    //& Pointers
    //& =============================================
    rd_ptr_t alloc, head, head_next;
    logic empty, full, final_beat, pop;

    // Slot indices: the pointers without their wrap bit
    rd_slot_idx_t alloc_idx, cmd_idx, head_idx;
    assign alloc_idx = alloc[SLOT_W-1:0];
    // The slot pushed last cycle: no push follows one directly (see free)
    assign cmd_idx = alloc_idx - rd_slot_idx_t'(1);
    assign head_idx = head[SLOT_W-1:0];

    assign head_next = head + rd_ptr_t'(1);
    assign empty = (head == alloc);
    assign full = (head_idx == alloc_idx) & (head[SLOT_W] != alloc[SLOT_W]);
    assign pop = r_fire & final_beat;

    // Allocation pointer
    always_ff @(posedge clk) begin
        if (~rst_n) begin
            alloc <= '0;
        end else if (push_rd) begin
            alloc <= alloc + rd_ptr_t'(1);
        end
    end

    // Head: the burst R is delivering
    always_ff @(posedge clk) begin
        if (~rst_n) begin
            head <= '0;
        end else if (pop) begin
            head <= head_next;
        end
    end

    //& =============================================
    //& Counters
    //& =============================================
    beat_t beat; // beats of burst head already received

    always_ff @(posedge clk) begin
        if (~rst_n) begin
            beat <= '0;
        end else if (pop) begin
            beat <= '0;
        end else if (r_fire) begin
            beat <= beat + beat_t'(1);
        end
    end

    //& =============================================
    //& Slots
    //& =============================================
    rd_slot_t slot[RD_DEPTH];

    always_ff @(posedge clk) begin
        if (~rst_n) begin
            for (int unsigned i = 0; i < RD_DEPTH; i++) begin
                slot[i] <= '0;
            end
        end else if (rd_beats) begin
            slot[cmd_idx] <= '{first: first_beat, len: length};
        end
    end

    //& =============================================
    //& Beat delivery: every member of the head slot asking for the current
    //& group beat takes it, the cycle after its R handshake
    //& =============================================
    beat_t cur_beat;
    assign cur_beat = slot[head_idx].first + beat;
    assign final_beat = beat == slot[head_idx].len;

    logic [NUM_REQ-1:0] at_head, match, sel_q;
    for (genvar i = 0; i < NUM_REQ; i++) begin : beat_match
        assign at_head[i] = rd_members[i] & (rd_slot_idx_t'(idx[i]) == head_idx);
        assign match[i] = at_head[i] & (beat_of(req[i].addr) == cur_beat);
    end

    always_ff @(posedge clk) begin
        if (~rst_n) begin
            sel_q <= '0;
        end else begin
            sel_q <= match & {NUM_REQ{r_fire}};
        end
    end
    assign rd_sel = sel_q;

    assign r_ready = 1'b1;

    //& =============================================
    //& Outputs
    //& =============================================
    // The head's AR has gone: when the head is the newest slot, its AR is
    // neither in the AR register nor still to arrive
    assign rd_owed = ~empty & ~((rd_cmd.valid | rd_beats) & (head_next == alloc));
    assign rd_alloc = ring_index_t'(alloc_idx);
    assign busy = ~empty;
    // The AR register takes the beats in the cycle after a push, so the
    // register must be empty by then and the cycle after a push takes none
    assign free = ~full & ~rd_beats & (~rd_cmd.valid | ar_ready);
    assign slot_free = ~full;
    // The AR register holds the newest slot's burst, so at most one occupied
    // slot is not owed
    assign perf_owed = (alloc - head) - rd_ptr_t'(rd_cmd.valid) - rd_ptr_t'(rd_beats);

    // Fatal faults
    logic stray_r, wrong_last, cmd_overrun, push_full, left_behind, not_taken;
    assign stray_r = r_valid & ~rd_owed;
    assign wrong_last = r_fire & (r_last != final_beat);
    assign cmd_overrun = rd_beats & rd_cmd.valid & ~ar_ready;
    assign push_full = push_rd & full;
    // A member of the popped slot never served: neither now nor last cycle
    // (that one takes its beat now)
    assign left_behind = pop & |(at_head & ~match & ~sel_q);
    // A served member that does not take its beat
    assign not_taken = |(sel_q & ~rd_take);
    assign fatal = stray_r | wrong_last | cmd_overrun | push_full | left_behind | not_taken;
    assign fatal_code = stray_r ? FATAL_UNEXPECTED
                    : wrong_last ? FATAL_RLAST
                    : (cmd_overrun | push_full | left_behind | not_taken) ? FATAL_INTERNAL
                    : FATAL_NONE;

endmodule
