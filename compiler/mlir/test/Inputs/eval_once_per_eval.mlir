// Once-per-eval hoisting in the partial-schedule branch of the C++ emitter
// (hasFullTopo == false, blockOrder == false).
//
// The wire / assign pseudo-cycle is the shape Rocket has (see
// fuse_comb_essent_blackbox_wire_cycle.mlir). It makes the prim-inclusive
// graph cyclic (hasFullTopo == false) while the partitioner keeps the
// comb-only graph acyclic (blockOrder == false), so eval() calls
// eval_comb_pass() and then an SCC path that re-dispatches the same combs.
//
// In that branch two kinds of top-level work used to be redone on every
// dispatch although they cannot change inside one eval():
//   * %relay (in ^ %seven) reads only block arguments and a constant. Its
//     inputs are ports, which have no dirty bit, so the emitter polled it
//     unconditionally on every dispatch.
//   * %seven and %five are top-level constants. They are read by the
//     instance, an output port and the reg (never by a fused comb alone),
//     so they survive as struct members and were re-assigned on every
//     eval_comb_pass() call and every SCC part that lists them.
//
// Gate: eval_once_per_eval_smoke.sh.
module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @OncePerEval} {
  func.func @OncePerEval(%clk : !pyc.clock, %rst : !pyc.reset, %in : i8, %k : i8) -> (i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "in", "k"], pyc.base = "OncePerEval", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["relay", "o", "konst"]} {
    %w = pyc.wire : i8
    %b = pyc.xor %w, %k : i8, i8 -> i8
    // Top-level constant: read by the instance, the relay and the output.
    %seven = pyc.constant 7 : i8
    %x = pyc.instance %clk, %rst, %b, %seven {callee = @OncePerEvalBlackbox, name = "bb"} : (!pyc.clock, !pyc.reset, i8, i8) -> i8
    %a = pyc.xor %x, %in : i8, i8 -> i8
    pyc.assign %w, %a : i8
    // Port relay: only block arguments and a constant.
    %relay = pyc.xor %in, %seven : i8, i8 -> i8
    // A second top-level constant: read by a local reg as its init value.
    %five = pyc.constant 5 : i8
    %en = pyc.constant 1 : i1
    %y = pyc.reg %clk, %rst, %en, %a, %five : i8
    return %relay, %y, %seven : i8, i8, i8
  }

  func.func @OncePerEvalBlackbox(%clk : !pyc.clock, %rst : !pyc.reset, %i : i8, %bias : i8) -> i8
      attributes {arg_names = ["clk", "rst", "i", "bias"], pyc.base = "OncePerEvalBlackbox", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["y"]} {
    // Registered black box: breaks the combinational path, so the cycle
    // check accepts the wire pseudo-cycle in @OncePerEval.
    %d = pyc.add %i, %bias : i8, i8 -> i8
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i8
    %y = pyc.reg %clk, %rst, %en, %d, %zero : i8
    return %y : i8
  }
}
