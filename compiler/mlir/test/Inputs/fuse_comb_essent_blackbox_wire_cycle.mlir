// ESSENT pseudo-cycle through a wire that crosses a run boundary.
//
// This is the shape Rocket CoreMark actually has after pycc's pre-fusion
// pyc-eliminate-wires: every run of fusable ops is partitioned on its own
// (splitRuns cuts the block at each instance / register / assign), and the
// wires that survive elimination are those pyc-eliminate-wires cannot remove
// because a module instance sits on the path -- a black box.  Its input
// depends on a wire reader while its output (through logic) drives that wire,
// so the stable topological sort sees a cycle, keeps the block order, and
// moves the assign to the end of the block.  The partitioner then faces:
//
//     %w = wire
//     %b = xor %w, %k                  <- run 1: reads the wire
//     %x = instance %b -> Blackbox     <- run boundary (registered inside)
//     %a = xor %x, %in                 <- run 2: drives the wire ...
//     %c = and %a, %b                  <- ... and reads the reader b
//     assign %w, %a
//
// Reference (the stable fixpoint of the wire):   w = x ^ in,  b = w ^ k,
// c = w & b,  x' = rst ? 0 : b.  With in / k varying every cycle the wire
// never settles, so a schedule that evaluates the reader b before its driver
// a on the only scheduler pass computes b from the stale wire and the
// mismatch shows up on c in that same cycle.
//
// In run 2 alone, a's only fanout is c, so MFFC coarsening folds a into c's
// partition.  Each run is locally acyclic, but the C++ emitter's global
// schedule is   comb{b} -> comb{a,c} -> assign(w) -> comb{b}:  a cycle, and
// the emitter falls back to a fixpoint loop.  With the comb ops of other runs
// modelled as excluded nodes (EXTERNAL_FANOUT_FIX_D) the partitioner sees
// a -> [b] -> c, refuses the merge, keeps the driver its own partition, and
// the schedule is a single pass.
//
// The black box is a register, so there is no true combinational loop and
// pyc-check-comb-cycles accepts the design.
//
// Gate: fuse_comb_essent_wire_cycle_smoke.sh (part B).
module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @EssentBlackboxWireCycle} {
  func.func @EssentBlackboxWireCycle(%clk : !pyc.clock, %rst : !pyc.reset, %in : i8, %k : i8) -> i8
      attributes {arg_names = ["clk", "rst", "in", "k"], pyc.base = "EssentBlackboxWireCycle", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["o"]} {
    %w = pyc.wire : i8
    %b = pyc.xor %w, %k : i8, i8 -> i8
    %x = pyc.instance %clk, %rst, %b {callee = @EssentBlackbox, name = "bb"} : (!pyc.clock, !pyc.reset, i8) -> i8
    %a = pyc.xor %x, %in : i8, i8 -> i8
    %c = pyc.and %a, %b : i8, i8 -> i8
    pyc.assign %w, %a : i8
    return %c : i8
  }

  // The black box: a register the partitioner must keep as its own boundary.
  func.func @EssentBlackbox(%clk : !pyc.clock, %rst : !pyc.reset, %i : i8) -> i8
      attributes {arg_names = ["clk", "rst", "i"], pyc.base = "EssentBlackbox", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["y"]} {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i8
    %y = pyc.reg %clk, %rst, %en, %i, %zero : i8
    return %y : i8
  }
}
