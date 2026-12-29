// RUN: pyc-opt %s --pass-pipeline='builtin.module(func.func(pyc-merge-reg-copies))' | FileCheck %s

// Parallel copies with identical control, hold and data collapse into one register.
// CHECK-LABEL: func.func @merge_copies
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 1
// CHECK: = pyc.reg
// CHECK-NOT: = pyc.reg

// Same data but only one side holds: not the same flip-flop, keep both.
// CHECK-LABEL: func.func @distinct_en
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK: = pyc.reg
// CHECK: = pyc.reg %arg0, %arg1, %arg3,

// CHECK-LABEL: func.func @distinct_hold_sel
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK: = pyc.reg
// CHECK: = pyc.reg

// Different init: different power-up value, keep both.
// CHECK-LABEL: func.func @distinct_init
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK: = pyc.reg
// CHECK: = pyc.reg

// Two followers with identical control/init sampling the same register are
// one flip-flop twice: merge them. A single follower stays a pipeline stage.
// CHECK-LABEL: func.func @follows_register
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 1
// CHECK-COUNT-2: = pyc.reg
// CHECK-NOT: = pyc.reg

// One follower alone is a real pipeline stage, never merged.
// CHECK-LABEL: func.func @single_follower
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK-COUNT-2: = pyc.reg

// Followers with different init are different flip-flops.
// CHECK-LABEL: func.func @follower_distinct_init
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK-COUNT-3: = pyc.reg

// Equal constants from distinct ConstantOps are the same power-up state.
// CHECK-LABEL: func.func @dup_const_init
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 1
// CHECK: = pyc.reg
// CHECK-NOT: = pyc.reg

// Data that reads the register itself stays untouched.
// CHECK-LABEL: func.func @hold_loop
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK: pyc.mux

// Non-constant init is out of scope.
// CHECK-LABEL: func.func @nonconst_init
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 0
// CHECK-COUNT-2: = pyc.reg

// An externally observable copy still merges: its name survives as a
// read-only alias of the survivor, so a probe reads the identical value.
// CHECK-LABEL: func.func @named_copies
// CHECK-SAME: pyc.stats.merge_reg_copies_merged = 1
// CHECK: %[[Q:.*]] = pyc.reg
// CHECK: pyc.alias %[[Q]] {pyc.name = "keep_me"}
// CHECK-NOT: = pyc.reg

module {
  func.func @merge_copies(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero : i8
    %q2_h = pyc.mux %en, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @distinct_en(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %one = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2 = pyc.reg %clk, %rst, %a, %zero : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @distinct_hold_sel(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %en2: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero : i8
    %q2_h = pyc.mux %en2, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @distinct_init(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %one = pyc.constant 1 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %one : i8
    %q2_h = pyc.mux %en, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @follows_register(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero : i8
    %q2_h = pyc.mux %en, %q1, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %q3_d = pyc.wire : i8
    %q3 = pyc.reg %clk, %rst, %q3_d, %zero : i8
    %q3_h = pyc.mux %en, %q1, %q3 : i1, i8, i8 -> i8
    pyc.assign %q3_d, %q3_h : i8
    %u = pyc.xor %q2, %q3 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @single_follower(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero : i8
    %q2_h = pyc.mux %en, %q1, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q2, %q1 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @follower_distinct_init(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %one = pyc.constant 1 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero : i8
    %q2_h = pyc.mux %en, %q1, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %q3_d = pyc.wire : i8
    %q3 = pyc.reg %clk, %rst, %q3_d, %one : i8
    %q3_h = pyc.mux %en, %q1, %q3 : i1, i8, i8 -> i8
    pyc.assign %q3_d, %q3_h : i8
    %u = pyc.xor %q2, %q3 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @dup_const_init(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %five_a = pyc.constant 5 : i8
    %five_b = pyc.constant 5 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %five_a : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %five_b : i8
    %q2_h = pyc.mux %en, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @hold_loop(%clk: !pyc.clock, %rst: !pyc.reset, %cond: i1, %in: i8) -> i8 {
    %w = pyc.wire : i8
    %one = pyc.constant 1 : i1
    %zero = pyc.constant 0 : i8
    %q = pyc.reg %clk, %rst, %w, %zero : i8
    %n = pyc.xor %q, %in : i8, i8 -> i8
    %m = pyc.mux %cond, %n, %q : i1, i8, i8 -> i8
    pyc.assign %w, %m : i8
    %u = pyc.and %q, %in : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @nonconst_init(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8, %k: i8) -> i8 {
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %k : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %k : i8
    %q2_h = pyc.mux %en, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }

  func.func @named_copies(%clk: !pyc.clock, %rst: !pyc.reset, %en: i1, %a: i8) -> i8 {
    %zero = pyc.constant 0 : i8
    %q1_d = pyc.wire : i8
    %q1 = pyc.reg %clk, %rst, %q1_d, %zero : i8
    %q1_h = pyc.mux %en, %a, %q1 : i1, i8, i8 -> i8
    pyc.assign %q1_d, %q1_h : i8
    %q2_d = pyc.wire : i8
    %q2 = pyc.reg %clk, %rst, %q2_d, %zero {pyc.name = "keep_me"} : i8
    %q2_h = pyc.mux %en, %a, %q2 : i1, i8, i8 -> i8
    pyc.assign %q2_d, %q2_h : i8
    %u = pyc.xor %q1, %q2 : i8, i8 -> i8
    func.return %u : i8
  }
}
