module ALU
    import gpu_pkg::*;
    import alu_pkg::*;
(
    input word_t i_operand_a,
    input word_t i_operand_b,
    input alu_op_t i_alu_op,
    input logic i_mul_valid,
    input word_t i_mul_res,
    output word_t o_alu_out,
    output logic o_alu_zero
);
    function automatic word_t reverse(input word_t x);
        for (int i = 0; i < XLEN; i++) reverse[i] = x[XLEN-1-i];
    endfunction

    //! Decode controls for the shared units
    logic is_sub, is_sll, is_sra;
    assign is_sub = (i_alu_op == ALU_OP_SUB) || (i_alu_op == ALU_OP_SLT) || (i_alu_op == ALU_OP_SLTU);
    assign is_sll = (i_alu_op == ALU_OP_SLL);
    assign is_sra = (i_alu_op == ALU_OP_SRA);

    //! Adder
    logic add_carry;
    word_t add_result;
    assign {add_carry, add_result} = {1'b0, i_operand_a} + {1'b0, i_operand_b ^ {XLEN{is_sub}}} + (XLEN+1)'(is_sub);

    //! Less-than
    logic lt_signed, lt_unsigned;
    assign lt_unsigned = !add_carry;
    assign lt_signed = (i_operand_a[XLEN-1] != i_operand_b[XLEN-1]) ? i_operand_a[XLEN-1] : add_result[XLEN-1];

    //! Shifter
    logic shift_fill;
    word_t shift_in, shift_out;
    assign shift_fill = is_sra && i_operand_a[XLEN-1];
    assign shift_in = is_sll ? reverse(i_operand_a) : i_operand_a;
    assign shift_out = word_t'($signed({shift_fill, shift_in}) >>> i_operand_b[4:0]);

    always_comb begin
        if (i_mul_valid) begin
            o_alu_out = i_mul_res;
        end else begin
            case (i_alu_op)
                ALU_OP_ADD,
                ALU_OP_SUB: o_alu_out = add_result;
                ALU_OP_AND: o_alu_out = i_operand_a & i_operand_b;
                ALU_OP_OR:  o_alu_out = i_operand_a | i_operand_b;
                ALU_OP_XOR: o_alu_out = i_operand_a ^ i_operand_b;
                ALU_OP_SLL: o_alu_out = reverse(shift_out);
                ALU_OP_SRA,
                ALU_OP_SRL: o_alu_out = shift_out;
                ALU_OP_SLT: o_alu_out = word_t'(lt_signed);
                ALU_OP_SLTU: o_alu_out = word_t'(lt_unsigned);
                ALU_OP_LUI: o_alu_out = i_operand_b;
                default: o_alu_out = '0;
            endcase
        end
    end

    assign o_alu_zero = (o_alu_out == '0);
endmodule