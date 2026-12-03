//! MUL, MULH, MULHSU, MULHU over two pipeline stages, like a load: the
//! operands enter in EX, the result word leaves in MEM.
//!
//! The product is registered at the EX -> MEM boundary (with only an enable,
//! no reset, so Vivado can place it inside the DSP cascade), and MEM selects
//! the word. At 40 MHz the whole multiply fits in EX. For a faster clock, split
//! it here: operand and M registers in EX, the cascade sum in MEM. The ports
//! and the pipeline around them stay the same.
module Multiplier
    import gpu_pkg::*;
    import riscv_pkg::*;
(
    input logic clk,

    //! EX: the operands, taken when i_advance (EX moves to MEM this cycle)
    input logic i_advance,
    input word_t i_operand_a,
    input word_t i_operand_b,
    input logic [2:0] i_funct3, // FUNCT3_MUL, FUNCT3_MULH, FUNCT3_MULHSU or FUNCT3_MULHU

    //! MEM: the result word
    output word_t o_result
);
    typedef logic [2*$bits(word_t)-1:0] product_t;

    //! Signed operands get one sign bit more: 33 x 33 bits covers every variant
    logic a_signed, b_signed;
    assign a_signed = (i_funct3 == FUNCT3_MULH) || (i_funct3 == FUNCT3_MULHSU);
    assign b_signed = (i_funct3 == FUNCT3_MULH);

    logic signed [$bits(word_t):0] a_ext, b_ext;
    assign a_ext = {a_signed & i_operand_a[$bits(word_t)-1], i_operand_a};
    assign b_ext = {b_signed & i_operand_b[$bits(word_t)-1], i_operand_b};

    logic signed [2*$bits(word_t)+1:0] product;
    assign product = a_ext * b_ext;

    //! EX -> MEM
    (* use_dsp = "yes" *) product_t product_q;
    logic high_q; // MULH, MULHSU, MULHU: the result is product[63:32]

    always_ff @(posedge clk) begin
        if (i_advance) begin
            product_q <= product[$bits(product_t)-1:0];
            high_q <= (i_funct3 != FUNCT3_MUL);
        end
    end

    //! MEM
    assign o_result = high_q ? product_q[$bits(product_t)-1 -: $bits(word_t)]
                             : product_q[$bits(word_t)-1:0];
endmodule
