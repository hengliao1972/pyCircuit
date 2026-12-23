module attributes {pyc.top = @comb_cone_order, pyc.frontend.contract = "pycircuit"} {
  func.func @comb_cone_order(%a: i1, %b: i1) -> (i1, i1) attributes {
      arg_names = ["a", "b"],
      result_names = ["r0", "r1"],
      pyc.kind = "module",
      pyc.inline = "false",
      pyc.params = "{}",
      pyc.base = "comb_cone_order",
      pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
      pyc.struct.collections = "[]",
      pyc.value_params = [],
      pyc.value_param_types = []
    } {
    %r0, %r1 = "pyc.comb"(%a, %b) ({
    ^bb0(%x: i1, %y: i1):
      %n = "pyc.not"(%x) : (i1) -> i1
      %s0 = "pyc.and"(%x, %y) : (i1, i1) -> i1
      %s1 = "pyc.or"(%n, %y) : (i1, i1) -> i1
      "pyc.yield"(%s0, %s1) : (i1, i1) -> ()
    }) : (i1, i1) -> (i1, i1)
    return %r0, %r1 : i1, i1
  }
}
