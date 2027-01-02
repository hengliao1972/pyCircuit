module {
  func.func @constant_state(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %in: i4) -> (i4, i4) {
    %zero = pyc.constant 0 : i4
    %one = pyc.constant 1 : i4
    %w = pyc.wire : i4
    %hold = pyc.reg %clk, %rst, %w, %zero : i4
    %next = pyc.mux %en, %zero, %hold : i1, i4, i4 -> i4
    pyc.assign %w, %next : i4
    %live = pyc.reg %clk, %rst, %in, %zero : i4
    %wakes = pyc.reg %clk, %rst, %one, %one : i4
    %named = pyc.reg %clk, %rst, %zero, %zero {pyc.name = "kept"} : i4
    %port = pyc.reg %clk, %rst, %zero, %zero : i4
    %sum = pyc.add %hold, %live : i4, i4 -> i4
    %out = pyc.xor %sum, %wakes : i4, i4 -> i4
    func.return %out, %port : i4, i4
  }
}
