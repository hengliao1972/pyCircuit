// Depth is packed with the loop id in the C++ emitter, so it must stay below 256.
module {
  func.func @depth_too_deep(%clk: !pyc.clock, %rst: !pyc.reset, %in: i8) -> i8 {
    %en = pyc.constant 1 : i1
    %init = pyc.constant 0 : i8
    // expected-error@+1 {{attribute 'depth' failed to satisfy constraint}}
    %q = pyc.delay_line %clk, %rst, %en, %in, %init {depth = 256 : i64} : i8
    func.return %q : i8
  }
}
