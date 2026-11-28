package pipeline_pkg;

    //! Forwarding select signals ForwardingUnit/StreamingProcessor
    typedef enum logic [1:0] {
        NO_DEP = 2'b00,
        MEMWB_EXALU_DEP = 2'b01,
        EXALU_MEMALU_DEP = 2'b10
    } forward_sel_t;

    //! SM -> SP ID/EX signals
    typedef struct packed {
        gpu_pkg::pc_t program_counter;
        riscv_pkg::opcode_t opcode;
        riscv_pkg::instr_type_t instr_type;
        alu_pkg::alu_op_t alu_op;
        gpu_pkg::reg_addr_t rs1;
        gpu_pkg::reg_addr_t rs2;
        gpu_pkg::reg_addr_t rd;
        logic [19:0] imm_31_12;
        logic [11:0] imm_31_20;
        logic [6:0] imm_31_25;
        logic [2:0] funct3;
        logic wen;
        logic is_ecall;
    } id_ex_t;

    typedef struct packed {
        logic valid;
        gpu_pkg::reg_addr_t rd;
    } mul_hazard_t;

    typedef struct packed {
        gpu_pkg::pc_t program_counter;
        mul_hazard_t hazard;
        logic high; // MULH, MULHSU, MULHU: the result is product[63:32]
    } mul_stage_t; 

    typedef struct packed {
        gpu_pkg::word_t alu_out;
        gpu_pkg::word_t reg_b;
        gpu_pkg::pc_t program_counter;
        riscv_pkg::opcode_t opcode;
        gpu_pkg::reg_addr_t rd;
        logic [2:0] funct3;
        logic mul_valid;
        logic wen;
        logic exit_requested;
    } ex_mem_t;

    typedef struct packed {
        gpu_pkg::reg_addr_t rd;
        logic is_mul;
        logic is_load;
        gpu_pkg::word_t alu_out;
        logic wen;
        gpu_pkg::pc_t program_counter;
        gpu_pkg::word_t rdata;
        logic exit_requested;
    } mem_wb_t;

    //! A register write in flight: forwarded to the instruction in EX
    typedef struct packed {
        gpu_pkg::reg_addr_t rd;
        logic wen;
    } writer_t;

    //! SP -> SM feedback signals
    typedef struct packed {
        logic branch_taken;
        gpu_pkg::imem_idx_t branch_target_idx;
        gpu_pkg::pc_t mem_program_counter;
        logic exit_in_ex;
        logic exit_requested;
        // The writers the instruction entering EX forwards from: the one
        // entering MEM and the one entering WB
        writer_t next_mem;
        writer_t next_wb;
        // The register file's written mask after this cycle's write
        logic [gpu_pkg::REG_COUNT-1:0] written_next;
    } sp_feedback_t;

endpackage
