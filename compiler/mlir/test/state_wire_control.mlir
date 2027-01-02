module attributes {pyc.top = @state_wire_control,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @state_wire_control(
      %clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %in: i1, %din: i8)
      -> (i1, i1, i8)
      attributes {arg_names = ["clk", "rst", "en", "in", "din"],
                  result_names = ["anchor", "qa", "qb"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_wire_control",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %zero1 = pyc.constant 0 : i1
    %one1 = pyc.constant 1 : i1
    %zero8 = pyc.constant 0 : i8
    %w = pyc.wire : i1
    %anchor_d = pyc.wire : i1
    %anchor = pyc.reg %clk, %rst, %anchor_d, %one1 : i1
    %qb_d = pyc.wire : i8
    %qb = pyc.reg %clk, %rst, %qb_d, %zero8 : i8
    %qa_d = pyc.wire : i1
    %qa = pyc.reg %clk, %rst, %qa_d, %zero1 : i1
    pyc.assign %w, %qa : i1
    %anchor_h = pyc.mux %en, %one1, %anchor : i1, i1, i1 -> i1
    pyc.assign %anchor_d, %anchor_h : i1
    %qb_h = pyc.mux %w, %din, %qb : i1, i8, i8 -> i8
    pyc.assign %qb_d, %qb_h : i8
    %qa_h = pyc.mux %en, %in, %qa : i1, i1, i1 -> i1
    pyc.assign %qa_d, %qa_h : i1
    func.return %anchor, %qa, %qb : i1, i1, i8
  }
}
