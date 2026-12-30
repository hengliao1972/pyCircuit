module attributes {pyc.top = "delay_tap_gate_refresh",
                   pyc.frontend.contract = "pycircuit"} {
  func.func @delay_tap_gate_refresh(
      %clk: !pyc.clock, %rst: !pyc.reset, %i0: i8, %i1: i8, %i2: i8, %i3: i8, %i4: i8, %i5: i8, %i6: i8, %i7: i8, %i8: i8, %i9: i8, %i10: i8, %i11: i8, %i12: i8, %i13: i8, %i14: i8, %i15: i8) -> (i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "i0", "i1", "i2", "i3", "i4", "i5", "i6", "i7", "i8", "i9", "i10", "i11", "i12", "i13", "i14", "i15"],
                  result_names = ["q", "tap", "o0", "o1", "o2", "o3", "o4", "o5", "o6", "o7", "o8", "o9", "o10", "o11", "o12", "o13", "o14", "o15"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "delay_tap_gate_refresh",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %one = pyc.constant 1 : i8
    %line = pyc.delay_line %clk, %rst, %i0, %init {depth = 3 : i64} : i8
    %tap = pyc.delay_tap %line {depth = 3 : i64} : i8
    %tap_d = pyc.wire : i8
    pyc.assign %tap_d, %tap : i8
    %q = pyc.reg %clk, %rst, %tap_d, %init : i8
    %o0 = pyc.add %i0, %one : i8, i8 -> i8
    %o1 = pyc.add %i1, %one : i8, i8 -> i8
    %o2 = pyc.add %i2, %one : i8, i8 -> i8
    %o3 = pyc.add %i3, %one : i8, i8 -> i8
    %o4 = pyc.add %i4, %one : i8, i8 -> i8
    %o5 = pyc.add %i5, %one : i8, i8 -> i8
    %o6 = pyc.add %i6, %one : i8, i8 -> i8
    %o7 = pyc.add %i7, %one : i8, i8 -> i8
    %o8 = pyc.add %i8, %one : i8, i8 -> i8
    %o9 = pyc.add %i9, %one : i8, i8 -> i8
    %o10 = pyc.add %i10, %one : i8, i8 -> i8
    %o11 = pyc.add %i11, %one : i8, i8 -> i8
    %o12 = pyc.add %i12, %one : i8, i8 -> i8
    %o13 = pyc.add %i13, %one : i8, i8 -> i8
    %o14 = pyc.add %i14, %one : i8, i8 -> i8
    %o15 = pyc.add %i15, %one : i8, i8 -> i8
    func.return %q, %tap, %o0, %o1, %o2, %o3, %o4, %o5, %o6, %o7, %o8, %o9, %o10, %o11, %o12, %o13, %o14, %o15 : i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8
  }
}
