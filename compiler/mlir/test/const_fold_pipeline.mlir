module attributes {pyc.top = @const_fold_pipeline, pyc.frontend.contract = "pycircuit"} {
  func.func @const_fold_pipeline(%a: i8) -> i8
      attributes {arg_names = ["a"], result_names = ["out"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "const_fold_pipeline",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %c = pyc.constant 3 : i4
    %s = pyc.shl %a, %c : i8, i4
    return %s : i8
  }
}
