// Reset slow-path fixture: two reset signals feeding fused loops (comb next,
// always-marked next, comb enable), phased loops whose enable depends on
// state, and two delay lines, so every loop kind crosses a reset group.
module attributes {pyc.top = @state_reset_hoist,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @state_reset_hoist(
      %clk: !pyc.clock, %rst: !pyc.reset, %rst2: !pyc.reset, %en: i1, %en2: i1,
      %sel: i1, %a: i8, %b: i8)
      -> (i8, i8, i8, i8, i8, i1, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "rst2", "en", "en2", "sel", "a", "b"],
                  result_names = ["q_f1", "q_f2", "q_const", "q_port", "q_comb_en", "qb", "q_phased", "q_phased2", "o_f1", "o_f2", "o_const", "o_port", "o_comb_en", "o_phased", "o_phased2", "da_tap", "da3", "db_tap", "db3"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_reset_hoist",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %c7 = pyc.constant 7 : i8
    %one1 = pyc.constant 1 : i1
    %zero1 = pyc.constant 0 : i1
    %d_sum = pyc.add %a, %b : i8, i8 -> i8
    %d_xor = pyc.xor %a, %b : i8, i8 -> i8
    %en_comb = pyc.and %en, %sel : i1, i1 -> i1
    %q_f1 = pyc.reg %clk, %rst, %en, %d_sum, %init : i8
    %q_f2 = pyc.reg %clk, %rst2, %en2, %d_xor, %init : i8
    %q_const = pyc.reg %clk, %rst, %one1, %c7, %init : i8
    %q_port = pyc.reg %clk, %rst, %en, %a, %init : i8
    %q_comb_en = pyc.reg %clk, %rst, %en_comb, %d_sum, %init : i8
    %qb = pyc.reg %clk, %rst, %one1, %sel, %zero1 : i1
    %q_phased = pyc.reg %clk, %rst, %qb, %a, %init : i8
    %q_phased2 = pyc.reg %clk, %rst2, %qb, %d_sum, %init : i8
    %o_f1 = pyc.xor %q_f1, %a : i8, i8 -> i8
    %o_f2 = pyc.xor %q_f2, %b : i8, i8 -> i8
    %o_const = pyc.add %q_const, %a : i8, i8 -> i8
    %o_port = pyc.xor %q_port, %b : i8, i8 -> i8
    %o_comb_en = pyc.add %q_comb_en, %a : i8, i8 -> i8
    %o_phased = pyc.add %q_phased, %b : i8, i8 -> i8
    %o_phased2 = pyc.xor %q_phased2, %a : i8, i8 -> i8
    %da0 = pyc.reg %clk, %rst, %en, %a, %init : i8
    %da1 = pyc.reg %clk, %rst, %en, %da0, %init : i8
    %da2 = pyc.reg %clk, %rst, %en, %da1, %init : i8
    %da3 = pyc.reg %clk, %rst, %en, %da2, %init : i8
    %da_tap = pyc.add %da1, %init : i8, i8 -> i8
    %db0 = pyc.reg %clk, %rst2, %en2, %b, %init : i8
    %db1 = pyc.reg %clk, %rst2, %en2, %db0, %init : i8
    %db2 = pyc.reg %clk, %rst2, %en2, %db1, %init : i8
    %db3 = pyc.reg %clk, %rst2, %en2, %db2, %init : i8
    %db_tap = pyc.add %db1, %init : i8, i8 -> i8
    func.return %q_f1, %q_f2, %q_const, %q_port, %q_comb_en, %qb, %q_phased, %q_phased2,
      %o_f1, %o_f2, %o_const, %o_port, %o_comb_en, %o_phased, %o_phased2,
      %da_tap, %da3, %db_tap, %db3 :
      i8, i8, i8, i8, i8, i1, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8
  }
}
