// Model-level eval gate fixture: 17 combs and one register so the gate is
// emitted (>=16 combs) and post-commit state changes must invalidate it.
module attributes {pyc.top = @eval_gate_model,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @eval_gate_model(
      %clk: !pyc.clock, %rst: !pyc.reset, %a: i8, %b: i8) -> (i8, i8)
      attributes {arg_names = ["clk", "rst", "a", "b"],
                  result_names = ["sum", "state"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "eval_gate_model",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %en = pyc.constant 1 : i1
    %c1 = pyc.comb(%a, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r1 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r1 : i8
    }
    %c2 = pyc.comb(%c1, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r2 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r2 : i8
    }
    %c3 = pyc.comb(%c2, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r3 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r3 : i8
    }
    %c4 = pyc.comb(%c3, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r4 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r4 : i8
    }
    %c5 = pyc.comb(%c4, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r5 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r5 : i8
    }
    %c6 = pyc.comb(%c5, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r6 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r6 : i8
    }
    %c7 = pyc.comb(%c6, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r7 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r7 : i8
    }
    %c8 = pyc.comb(%c7, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r8 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r8 : i8
    }
    %c9 = pyc.comb(%c8, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r9 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r9 : i8
    }
    %c10 = pyc.comb(%c9, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r10 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r10 : i8
    }
    %c11 = pyc.comb(%c10, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r11 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r11 : i8
    }
    %c12 = pyc.comb(%c11, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r12 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r12 : i8
    }
    %c13 = pyc.comb(%c12, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r13 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r13 : i8
    }
    %c14 = pyc.comb(%c13, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r14 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r14 : i8
    }
    %c15 = pyc.comb(%c14, %b) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r15 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r15 : i8
    }
    %c16 = pyc.comb(%c15, %a) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r16 = pyc.xor %x, %y : i8, i8 -> i8
      pyc.yield %r16 : i8
    }
    %q = pyc.reg %clk, %rst, %en, %c16, %init : i8
    %c17 = pyc.comb(%q, %c16) : (i8, i8) -> i8 {
    ^bb0(%x: i8, %y: i8):
      %r17 = pyc.add %x, %y : i8, i8 -> i8
      pyc.yield %r17 : i8
    }
    func.return %c17, %q : i8, i8
  }
}
