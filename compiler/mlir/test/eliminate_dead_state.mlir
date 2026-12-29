// Gate fixture for pyc-eliminate-dead-state: self-updating and cyclic state
// that cannot reach an observable root must be removed with its dead cone;
// observed/returned/asserted/memory-used state and live comb inputs stay.
module {
  func.func @dead_self_updating(%clk: !pyc.clock, %rst: !pyc.reset) {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i1
    %init = pyc.concat(%zero, %zero) : (i1, i1) -> i2
    %w = pyc.wire : i2
    %q = pyc.reg %clk, %rst, %en, %w, %init : i2
    %one = pyc.constant 1 : i2
    %inc = pyc.add %q, %one : i2, i2 -> i2
    pyc.assign %w, %inc : i2
    %unused = pyc.xor %q, %one : i2, i2 -> i2
    func.return
  }

  func.func @dead_cyclic_states(%clk: !pyc.clock, %rst: !pyc.reset) {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i4
    %w0 = pyc.wire : i4
    %w1 = pyc.wire : i4
    %a = pyc.reg %clk, %rst, %en, %w0, %zero : i4
    %b = pyc.reg %clk, %rst, %en, %w1, %zero : i4
    pyc.assign %w0, %b : i4
    pyc.assign %w1, %a : i4
    func.return
  }

  func.func @dead_self_updating_delay(%clk: !pyc.clock, %rst: !pyc.reset) {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i2
    %w = pyc.wire : i2
    %dl = pyc.delay_line %clk, %rst, %en, %w, %zero {depth = 2 : i64} : i2
    %tap = pyc.delay_tap %dl {depth = 1 : i64} : i2
    %n = pyc.xor %dl, %tap : i2, i2 -> i2
    pyc.assign %w, %n : i2
    func.return
  }

  func.func @dead_comb_with_state(%clk: !pyc.clock, %rst: !pyc.reset) {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i1
    %w = pyc.wire : i1
    %q = pyc.reg %clk, %rst, %en, %w, %zero : i1
    %inv = pyc.comb(%q) : (i1) -> i1 {
    ^bb0(%x: i1):
      %r = pyc.not %x : i1
      pyc.yield %r : i1
    }
    %n = pyc.not %q : i1
    pyc.assign %w, %n : i1
    func.return
  }

  func.func @live_reg_keeps_init_cone(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %din: i4) -> i4 {
    %bit = pyc.constant 0 : i1
    %init = pyc.concat(%bit, %bit, %bit, %bit) : (i1, i1, i1, i1) -> i4
    %w = pyc.wire : i4
    %q = pyc.reg %clk, %rst, %en, %w, %init : i4
    %inv = pyc.not %q : i4
    %next = pyc.mux %en, %din, %q : i1, i4, i4 -> i4
    pyc.assign %w, %next : i4
    %live = pyc.add %inv, %q : i4, i4 -> i4
    func.return %live : i4
  }

  func.func @live_comb_keeps_input_state(%clk: !pyc.clock, %rst: !pyc.reset) -> i1 {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i1
    %w = pyc.wire : i1
    %q = pyc.reg %clk, %rst, %en, %w, %zero : i1
    %inv = pyc.comb(%q) : (i1) -> i1 {
    ^bb0(%x: i1):
      %r = pyc.not %x : i1
      pyc.yield %r : i1
    }
    %n = pyc.not %q : i1
    pyc.assign %w, %n : i1
    func.return %inv : i1
  }

  func.func @observed_state_kept(%clk: !pyc.clock, %rst: !pyc.reset, %in: i8) {
    %en = pyc.constant 1 : i1
    %init = pyc.constant 0 : i8
    %q = pyc.reg %clk, %rst, %en, %in, %init : i8
    %tap = pyc.alias %q {pyc.name = "debug_tap", pyc.probe.internal = true} : i8
    func.return
  }

  func.func @observed_reg_direct(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %in: i8) {
    %init = pyc.constant 0 : i8
    %q = pyc.reg %clk, %rst, %en, %in, %init {pyc.observable = true} : i8
    func.return
  }

  func.func @assert_keeps_state(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %cond: i1) {
    %zero = pyc.constant 0 : i1
    %w = pyc.wire : i1
    %q = pyc.reg %clk, %rst, %en, %w, %zero : i1
    %n = pyc.or %q, %cond : i1, i1 -> i1
    pyc.assign %w, %n : i1
    pyc.assert %q
    func.return
  }

  func.func @mem_keeps_state(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1) {
    %true = arith.constant true
    %false = arith.constant false
    %zero5 = arith.constant 0 : i5
    %zero32 = arith.constant 0 : i32
    %zero4 = arith.constant 0 : i4
    %w = pyc.wire : i32
    %q = pyc.reg %clk, %rst, %en, %w, %zero32 : i32
    %inv = pyc.not %q : i32
    pyc.assign %w, %inv : i32
    %r = "pyc.async_mem_nm"(%false, %zero5, %true, %zero5, %q, %zero4, %clk) {depth = 32 : i64, name = "mem_keep", rd_ports = 1 : i64, wr_ports = 1 : i64, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return
  }

  func.func @dead_pure_kept_obs(%a: i1, %b: i1) -> i1 {
    %dead1 = pyc.and %a, %b : i1, i1 -> i1
    %dead2 = pyc.or %dead1, %a : i1, i1 -> i1
    %named = pyc.xor %a, %b {pyc.name = "keep_me"} : i1, i1 -> i1
    %obs = pyc.not %a {pyc.observable = true} : i1
    %probe = pyc.zext %a {pyc.probe = true} : i1 -> i2
    %trace = pyc.and %a, %b {pyc.trace = true} : i1, i1 -> i1
    %debug = pyc.or %a, %b {pyc.debug_keep = true} : i1, i1 -> i1
    func.return %b : i1
  }

  func.func @dead_wire_alone(%a: i1) -> i1 {
    %w = pyc.wire : i1
    pyc.assign %w, %a : i1
    %x = pyc.not %a : i1
    func.return %a : i1
  }

  func.func @dead_comb_result_pruned(%a: i1, %b: i1) -> i1 {
    %dead_arm = pyc.not %b : i1
    %c:2 = pyc.comb(%a, %dead_arm) : (i1, i1) -> (i1, i1) {
    ^bb0(%x: i1, %y: i1):
      %r0 = pyc.not %x : i1
      %r1 = pyc.and %x, %y : i1, i1 -> i1
      %dead_inner = pyc.or %x, %y : i1, i1 -> i1
      pyc.yield %r0, %r1 : i1, i1
    }
    func.return %c#0 : i1
  }

  func.func @dead_state_into_comb_result(%clk: !pyc.clock, %rst: !pyc.reset, %a: i1) -> i1 {
    %en = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i1
    %w = pyc.wire : i1
    %q = pyc.reg %clk, %rst, %en, %w, %zero : i1
    %c:2 = pyc.comb(%a, %q) : (i1, i1) -> (i1, i1) {
    ^bb0(%x: i1, %y: i1):
      %r0 = pyc.not %x : i1
      %r1 = pyc.and %x, %y : i1, i1 -> i1
      pyc.yield %r0, %r1 : i1, i1
    }
    %n = pyc.not %q : i1
    pyc.assign %w, %n : i1
    func.return %c#0 : i1
  }

  func.func @observed_comb_keeps_results(%a: i1) -> i1 {
    %c:2 = pyc.comb(%a) {pyc.name = "keep_comb"} : (i1) -> (i1, i1) {
    ^bb0(%x: i1):
      %r0 = pyc.not %x : i1
      %r1 = pyc.and %x, %x : i1, i1 -> i1
      pyc.yield %r0, %r1 : i1, i1
    }
    func.return %c#0 : i1
  }

  func.func @dead_mem_pyc_constant_false(%clk: !pyc.clock, %rst: !pyc.reset) {
    %false = pyc.constant 0 : i1
    %zero5 = pyc.constant 0 : i5
    %zero32 = pyc.constant 0 : i32
    %zero4 = pyc.constant 0 : i4
    %r = "pyc.async_mem_nm"(%false, %zero5, %false, %zero5, %zero32, %zero4, %clk) {depth = 32 : i64, name = "mem_dead", rd_ports = 1 : i64, wr_ports = 1 : i64, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return
  }
}
