module HazardUnit
    import gpu_pkg::*;
    import riscv_pkg::*;
    import pipeline_pkg::*;
(
    input reg_addr_t i_id_rs1,
    input reg_addr_t i_id_rs2,
    input reg_addr_t i_idex_rd,
    input logic i_ex_is_load,
    input logic i_ex_is_mul,
    input instr_type_t i_id_instr_type,
    input logic i_branch_taken,
    output logic o_data_hazard,
    output logic o_flush,
    // Which rule raised o_data_hazard (o_flush is the taken branch)
    output logic o_load_use,
    output logic o_mul_use
);

    //! A load's or a MUL's result is ready only after MEM: an instruction in
    //! ID that reads it waits one cycle, then takes it from MEM/WB forwarding.
    logic late_result, uses_late_result;
    assign late_result = (i_ex_is_load || i_ex_is_mul) && (i_idex_rd != '0);
    assign uses_late_result = (i_id_rs1 == i_idex_rd) ||
                              ((i_id_instr_type != INSTR_TYPE_I) && (i_id_rs2 == i_idex_rd));

    always_comb begin
        o_data_hazard = 1'b0;
        o_flush = 1'b0;
        o_load_use = 1'b0;
        o_mul_use = 1'b0;

        if (late_result && uses_late_result) begin
            o_data_hazard = 1'b1;
            o_load_use = i_ex_is_load;
            o_mul_use = i_ex_is_mul;
        end else if (i_branch_taken) begin
            o_data_hazard = 1'b1;
            o_flush = 1'b1;
        end
    end
endmodule
