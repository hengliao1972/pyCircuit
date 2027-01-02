module {
  func.func @pack_holds(%clk: !pyc.clock, %rst: !pyc.reset, %ea: i1, %eb: i1, %d0: i1, %d1: i1, %d2: i1, %d3: i1) -> (i1, i1, i1, i1) attributes {arg_names = ["clk", "rst", "ea", "eb", "d0", "d1", "d2", "d3"], result_names = ["q0", "q1", "q2", "q3"]} {
    %c0 = pyc.constant 0 : i1
    %w0 = pyc.wire : i1
    %q0 = pyc.reg %clk, %rst, %w0, %c0 : i1
    %w1 = pyc.wire : i1
    %q1 = pyc.reg %clk, %rst, %w1, %c0 : i1
    %w2 = pyc.wire : i1
    %q2 = pyc.reg %clk, %rst, %w2, %c0 : i1
    %w3 = pyc.wire : i1
    %q3 = pyc.reg %clk, %rst, %w3, %c0 : i1
    %m0 = pyc.mux %ea, %d0, %q0 : i1, i1, i1 -> i1
    pyc.assign %w0, %m0 : i1
    %m1 = pyc.mux %ea, %d1, %q1 : i1, i1, i1 -> i1
    pyc.assign %w1, %m1 : i1
    %m2 = pyc.mux %eb, %d2, %q2 : i1, i1, i1 -> i1
    pyc.assign %w2, %m2 : i1
    %m3 = pyc.mux %eb, %d3, %q3 : i1, i1, i1 -> i1
    pyc.assign %w3, %m3 : i1
    return %q0, %q1, %q2, %q3 : i1, i1, i1, i1
  }
}
