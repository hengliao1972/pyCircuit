module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @select_fold} {
  func.func @select_fold(%arg0: i3, %arg1: i1, %arg2: i1, %arg3: i1) -> i32 {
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
    // Contiguous eq keys on one index: folds to pyc.indexed_select.
    %m0 = pyc.mux %e0, %r0, %zero : i1, i32, i32 -> i32
    %m1 = pyc.mux %e1, %r1, %m0 : i1, i32, i32 -> i32
    %m2 = pyc.mux %e2, %r2, %m1 : i1, i32, i32 -> i32
    // Generic when-chain: folds to pyc.prio_select, tail first in order.
    %g1 = pyc.mux %arg1, %r0, %zero : i1, i32, i32 -> i32
    %g2 = pyc.mux %arg2, %r1, %g1 : i1, i32, i32 -> i32
    // True-arm chain (A is mux, B is not): condition negated, arms swap.
    %km = pyc.mux %arg3, %r2, %zero : i1, i32, i32 -> i32
    %h1 = pyc.mux %arg2, %km, %zero : i1, i32, i32 -> i32
    %add = pyc.add %m2, %g2 : i32, i32 -> i32
    %add2 = pyc.add %add, %h1 : i32, i32 -> i32
    return %add2 : i32
  }
}
