// Fused commit walk across the module hierarchy: parent and child each own a
// fused loop enabled by the same comb expression, and the parent also holds a
// register fed by the instance output (phased loop, ordered after the child's
// commit). The walk of one module must not depend on the other's visits.
module attributes {pyc.top = @state_fused_pending_hier,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @state_fused_pending_leaf(
      %clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8, %b: i8) -> (i8, i8)
      attributes {arg_names = ["clk", "rst", "en", "a", "b"],
                  result_names = ["q", "o"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_fused_pending_leaf",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %d = pyc.xor %a, %b : i8, i8 -> i8
    %q_d = pyc.wire : i8
    %q = pyc.reg %clk, %rst, %q_d, %init : i8
    %o = pyc.xor %q, %a : i8, i8 -> i8
    %q_h = pyc.mux %en, %d, %q : i1, i8, i8 -> i8
    pyc.assign %q_d, %q_h : i8
    func.return %q, %o : i8, i8
  }

  func.func @state_fused_pending_hier(
      %clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %sel: i1, %a: i8, %b: i8)
      -> (i8, i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "en", "sel", "a", "b"],
                  result_names = ["q", "q2", "o", "cq"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_fused_pending_hier",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":1,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %en_comb = pyc.and %en, %sel : i1, i1 -> i1
    %cq, %co = pyc.instance %clk, %rst, %en_comb, %a, %b
        {callee = @state_fused_pending_leaf, name = "u"}
        : (!pyc.clock, !pyc.reset, i1, i8, i8) -> (i8, i8)
    %d = pyc.add %co, %a : i8, i8 -> i8
    %q_d = pyc.wire : i8
    %q = pyc.reg %clk, %rst, %q_d, %init : i8
    %d2 = pyc.xor %a, %b : i8, i8 -> i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %init : i8
    %o = pyc.xor %q, %q2 : i8, i8 -> i8
    %q_h = pyc.mux %en, %d, %q : i1, i8, i8 -> i8
    pyc.assign %q_d, %q_h : i8
    %q2_h = pyc.mux %en_comb, %d2, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    func.return %q, %q2, %o, %cq : i8, i8, i8, i8
  }
}
