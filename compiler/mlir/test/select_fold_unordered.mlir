module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @select_fold_unordered} {
  func.func @select_fold_unordered(%arg0: i3) -> i32 {
    %zero = "pyc.constant"() {value = 0 : i32} : () -> i32
    %k0 = "pyc.constant"() {value = 0 : i3} : () -> i3
    %k1 = "pyc.constant"() {value = 1 : i3} : () -> i3
    %k2 = "pyc.constant"() {value = 2 : i3} : () -> i3
    %e0 = pyc.eq %arg0, %k0 : i3, i3 -> i1
    %e1 = pyc.eq %arg0, %k1 : i3, i3 -> i1
    %e2 = pyc.eq %arg0, %k2 : i3, i3 -> i1
    %r0 = "pyc.constant"() {value = 10 : i32} : () -> i32
    %r1 = "pyc.constant"() {value = 20 : i32} : () -> i32
    %r2 = "pyc.constant"() {value = 30 : i32} : () -> i32
    // Keys outermost->innermost are 1, 0, 2: not a contiguous descending run,
    // so this must stay a priority select (order matters), not a table.
    %m0 = pyc.mux %e2, %r2, %zero : i1, i32, i32 -> i32
    %m1 = pyc.mux %e0, %r0, %m0 : i1, i32, i32 -> i32
    %m2 = pyc.mux %e1, %r1, %m1 : i1, i32, i32 -> i32
    return %m2 : i32
  }
}
