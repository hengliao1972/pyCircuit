module {
  pyc.ext_module @ext_reg {function_type = (!pyc.clock, !pyc.reset, i8) -> (i8), verilog_top = "ext_reg", arg_names = ["clk", "rst", "d"], result_names = ["q"], comb_cut = {"d" = ["q"]}} : (!pyc.clock, !pyc.reset, i8) -> (i8)
  func.func @top(%clk: !pyc.clock, %rst: !pyc.reset, %inc: i8) -> i8 {
    %fb = pyc.wire : i8
    %q = pyc.instance %clk, %rst, %fb {callee = @ext_reg, name = "u_r"} : (!pyc.clock, !pyc.reset, i8) -> i8
    %s = pyc.add %inc, %q : i8, i8 -> i8
    pyc.assign %fb, %s : i8
    func.return %q : i8
  }
}
