// Early-out gate at the top of eval_comb_pass() in the partial-schedule
// branch of the C++ emitter (hasFullTopo == false, blockOrder == false).
//
// Same wire / assign pseudo-cycle as eval_once_per_eval.mlir: the
// prim-inclusive graph is cyclic (hasFullTopo == false) while the comb-only
// graph stays acyclic (blockOrder == false), so eval() calls
// eval_comb_pass() once at entry and again from the SCC path.
//
// Every comb this pass dispatches is a guarded one in dirty word 0, and the
// pass emits nothing else. That is the Rocket shape (35 guarded combs, the
// word clean on 62.5% of the 5.4 calls per cycle), and the emitter opens
// the pass with
//     if (_pyc_comb_dirty.wordClean(0u)) return;
// so one probe replaces walking every guard.
//
// How each op stays out of the gate's way:
//   * %relay (port relay) has a polled boundary input but reads only ports
//     and a constant, so it is hoisted to eval() entry
//     (eval_once_per_eval.mlir) and emits nothing in the pass. It must not
//     block the gate.
//   * %b reads the wire (single comb driver) and %relay; %a reads the black
//     box and %in's relay comb. Every input is a change-schedule result or a
//     wire with a single comb driver, so each is woken by its producer's
//     publish and dispatched under its own dirty bit. (In
//     eval_once_per_eval.mlir %b reads the bare port %k, which makes it
//     polled inside the pass; here it reads the relay instead.)
//   * constants are default member initialisers; the instance is a
//     registered black box evaluated by the SCC path.
//
// Reference (stable fixpoint of the wire, see the driver):
//   relay = in ^ 7,  w = x ^ in,  b = w ^ relay,  x' = rst ? 0 : b + 7,
//   y' = rst ? 5 : w.
//
// Gate: eval_comb_pass_gate_smoke.sh.
module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @CombPassGate} {
  func.func @CombPassGate(%clk : !pyc.clock, %rst : !pyc.reset, %in : i8) -> (i8, i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "in"], pyc.base = "CombPassGate", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["relay", "o", "b", "konst"]} {
    %w = pyc.wire : i8
    // Top-level constant: read by the relay, the instance and the output.
    %seven = pyc.constant 7 : i8
    // Port relay: only block arguments and a constant. Polled, but hoisted
    // to eval() entry, so it emits nothing inside eval_comb_pass().
    %relay = pyc.xor %in, %seven : i8, i8 -> i8
    // The wire pseudo-cycle through the registered black box. %b reads the
    // wire and the relay, both dirty-driven.
    %b = pyc.xor %w, %relay : i8, i8 -> i8
    %x = pyc.instance %clk, %rst, %b {callee = @CombPassGateBlackbox, name = "bb"} : (!pyc.clock, !pyc.reset, i8) -> i8
    // The driver: black box output through the relay (not the bare port:
    // that would leave it polled inside the pass).
    %a = pyc.xor %x, %relay : i8, i8 -> i8
    pyc.assign %w, %a : i8
    // A second top-level constant: read by a local reg as its init value.
    %five = pyc.constant 5 : i8
    %en = pyc.constant 1 : i1
    %y = pyc.reg %clk, %rst, %en, %a, %five : i8
    return %relay, %y, %b, %seven : i8, i8, i8, i8
  }

  func.func @CombPassGateBlackbox(%clk : !pyc.clock, %rst : !pyc.reset, %i : i8) -> i8
      attributes {arg_names = ["clk", "rst", "i"], pyc.base = "CombPassGateBlackbox", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["y"]} {
    // Registered black box: breaks the combinational path, so the cycle
    // check accepts the wire pseudo-cycle in @CombPassGate.
    %seven = pyc.constant 7 : i8
    %d = pyc.add %i, %seven : i8, i8 -> i8
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i8
    %y = pyc.reg %clk, %rst, %en, %d, %zero : i8
    return %y : i8
  }
}
