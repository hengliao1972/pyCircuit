module attributes {pyc.top = @state_delay_tap_codegen,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @state_delay_tap_codegen(
      %clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %in: i8) -> (i8, i8)
      attributes {arg_names = ["clk", "rst", "en", "in"],
                  result_names = ["tap", "tail"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_delay_tap_codegen",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %q0_d = pyc.wire : i8
    %q0 = pyc.reg %clk, %rst, %q0_d, %init : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %init {pyc.name = "stage1"} : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %init {pyc.name = "stage2"} : i8
    %q3_d = pyc.wire : i8
    %q3 = pyc.reg %clk, %rst, %q3_d, %init : i8
    %side = pyc.add %q1, %init : i8, i8 -> i8
    %q0_h = pyc.mux %en, %in, %q0 : i1, i8, i8 -> i8
    pyc.assign %q0_d, %q0_h : i8
    %q1_h = pyc.mux %en, %q0, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_h = pyc.mux %en, %q1, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %q3_h = pyc.mux %en, %q2, %q3 : i1, i8, i8 -> i8
    pyc.assign %q3_d, %q3_h : i8
    func.return %side, %q3 : i8, i8
  }
}
