// ESSENT wake-set budget gate (kEssentDefaultMaxWake = 32).
//
// One pure MFFC: a 40-input xor chain in which every node has exactly one
// fan-out, all leading to the single sink.  MFFC coarsening would absorb the
// whole chain into one partition fed by 40 distinct registers; with an
// unlimited budget it does, and that comb is re-evaluated whenever any of the
// 40 registers changes.  That is the shape that turned Rocket's CSRFile read
// logic into a single 1120-line comb reading 92 of 108 registers (78% of its
// runs published nothing new).
//
// The default budget of 32 must cut the chain so no comb reads more than 32
// state sources.  The gate runs the same input three ways:
//   default budget       -> 2 combs   (chain cut: 40 > 32)
//   essent-max-wake=0    -> 1 comb    (unlimited: whole chain absorbed)
//   essent-max-wake=40   -> 1 comb    (budget admits the whole chain: 40 <= 40)
// so a budget that silently stops binding, or one that over-splits, both fail.
// Each comb's register fan-in is asserted too, so a cut that still leaves a
// 33+-register comb is caught even if the comb count happens to be right.
module attributes {pyc.top = @WakeBudget,
                 pyc.frontend.contract = "pycircuit"} {
  func.func @WakeBudget(%clk : !pyc.clock, %rst : !pyc.reset) -> i8
      attributes {arg_names = ["clk", "rst"], result_names = ["x39"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "WakeBudget",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %t = pyc.constant 1 : i1
    %c0 = pyc.constant 0 : i8
    %r00 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r01 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r02 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r03 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r04 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r05 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r06 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r07 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r08 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r09 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r10 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r11 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r12 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r13 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r14 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r15 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r16 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r17 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r18 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r19 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r20 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r21 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r22 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r23 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r24 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r25 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r26 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r27 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r28 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r29 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r30 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r31 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r32 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r33 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r34 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r35 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r36 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r37 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r38 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8
    %r39 = pyc.reg %clk, %rst, %t, %c0, %c0 : i8

    // Single-fan-out chain: every node feeds exactly the next, the last is the
    // function result.  Nothing here can be merged except along the chain.
    %x1 = pyc.xor %r00, %r01 : i8, i8 -> i8
    %x2 = pyc.xor %x1, %r02 : i8, i8 -> i8
    %x3 = pyc.xor %x2, %r03 : i8, i8 -> i8
    %x4 = pyc.xor %x3, %r04 : i8, i8 -> i8
    %x5 = pyc.xor %x4, %r05 : i8, i8 -> i8
    %x6 = pyc.xor %x5, %r06 : i8, i8 -> i8
    %x7 = pyc.xor %x6, %r07 : i8, i8 -> i8
    %x8 = pyc.xor %x7, %r08 : i8, i8 -> i8
    %x9 = pyc.xor %x8, %r09 : i8, i8 -> i8
    %x10 = pyc.xor %x9, %r10 : i8, i8 -> i8
    %x11 = pyc.xor %x10, %r11 : i8, i8 -> i8
    %x12 = pyc.xor %x11, %r12 : i8, i8 -> i8
    %x13 = pyc.xor %x12, %r13 : i8, i8 -> i8
    %x14 = pyc.xor %x13, %r14 : i8, i8 -> i8
    %x15 = pyc.xor %x14, %r15 : i8, i8 -> i8
    %x16 = pyc.xor %x15, %r16 : i8, i8 -> i8
    %x17 = pyc.xor %x16, %r17 : i8, i8 -> i8
    %x18 = pyc.xor %x17, %r18 : i8, i8 -> i8
    %x19 = pyc.xor %x18, %r19 : i8, i8 -> i8
    %x20 = pyc.xor %x19, %r20 : i8, i8 -> i8
    %x21 = pyc.xor %x20, %r21 : i8, i8 -> i8
    %x22 = pyc.xor %x21, %r22 : i8, i8 -> i8
    %x23 = pyc.xor %x22, %r23 : i8, i8 -> i8
    %x24 = pyc.xor %x23, %r24 : i8, i8 -> i8
    %x25 = pyc.xor %x24, %r25 : i8, i8 -> i8
    %x26 = pyc.xor %x25, %r26 : i8, i8 -> i8
    %x27 = pyc.xor %x26, %r27 : i8, i8 -> i8
    %x28 = pyc.xor %x27, %r28 : i8, i8 -> i8
    %x29 = pyc.xor %x28, %r29 : i8, i8 -> i8
    %x30 = pyc.xor %x29, %r30 : i8, i8 -> i8
    %x31 = pyc.xor %x30, %r31 : i8, i8 -> i8
    %x32 = pyc.xor %x31, %r32 : i8, i8 -> i8
    %x33 = pyc.xor %x32, %r33 : i8, i8 -> i8
    %x34 = pyc.xor %x33, %r34 : i8, i8 -> i8
    %x35 = pyc.xor %x34, %r35 : i8, i8 -> i8
    %x36 = pyc.xor %x35, %r36 : i8, i8 -> i8
    %x37 = pyc.xor %x36, %r37 : i8, i8 -> i8
    %x38 = pyc.xor %x37, %r38 : i8, i8 -> i8
    %x39 = pyc.xor %x38, %r39 : i8, i8 -> i8
    return %x39 : i8
  }
}
