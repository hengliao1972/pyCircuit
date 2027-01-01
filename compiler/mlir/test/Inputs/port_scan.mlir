// Input ports read by several combs. x reads a, y reads x and b, and z reads
// a and a wire that a later comb drives from y, so z needs both the eval()
// entry scan (a) and the repeated pass (the wire). Reference:
//   x = a ^ 7, y = x ^ b, z = y ^ a.
module attributes {pyc.top = @PortScan, pyc.frontend.contract = "pycircuit"} {
  func.func @PortScan(%clk : !pyc.clock, %rst : !pyc.reset, %a : i8, %b : i8) -> (i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "a", "b"], result_names = ["x", "y", "z"], pyc.kind = "module", pyc.inline = "false", pyc.params = "{}", pyc.base = "PortScan", pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}", pyc.struct.collections = "[]", pyc.value_params = [], pyc.value_param_types = []} {
    %w = pyc.wire : i8
    %seven = pyc.constant 7 : i8
    %x = pyc.comb(%a, %seven) : (i8, i8) -> i8 {
    ^bb0(%pa : i8, %seven_c : i8):
      %t = pyc.xor %pa, %seven_c : i8, i8 -> i8
      pyc.yield %t : i8
    }
    %y = pyc.comb(%x, %b) : (i8, i8) -> i8 {
    ^bb0(%px : i8, %pb : i8):
      %u = pyc.xor %px, %pb : i8, i8 -> i8
      pyc.yield %u : i8
    }
    %z = pyc.comb(%w, %a) : (i8, i8) -> i8 {
    ^bb0(%pw : i8, %pa2 : i8):
      %v = pyc.xor %pw, %pa2 : i8, i8 -> i8
      pyc.yield %v : i8
    }
    %d = pyc.comb(%y) : (i8) -> i8 {
    ^bb0(%py : i8):
      pyc.yield %py : i8
    }
    pyc.assign %w, %d : i8
    return %x, %y, %z : i8, i8, i8
  }
}
