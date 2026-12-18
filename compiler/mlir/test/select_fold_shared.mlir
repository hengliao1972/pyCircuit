module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @select_fold_shared} {
  func.func @select_fold_shared(%arg0: i3) -> i32 {
    %zero = "pyc.constant"() {value = 0 : i32} : () -> i32
    %k0 = "pyc.constant"() {value = 0 : i3} : () -> i3
    %k1 = "pyc.constant"() {value = 1 : i3} : () -> i3
    %k2 = "pyc.constant"() {value = 2 : i3} : () -> i3
    %k3 = "pyc.constant"() {value = 3 : i3} : () -> i3
    %e0 = pyc.eq %arg0, %k0 : i3, i3 -> i1
    %e1 = pyc.eq %arg0, %k1 : i3, i3 -> i1
    %e2 = pyc.eq %arg0, %k2 : i3, i3 -> i1
    %e3 = pyc.eq %arg0, %k3 : i3, i3 -> i1
    %r0 = "pyc.constant"() {value = 10 : i32} : () -> i32
    %r1 = "pyc.constant"() {value = 20 : i32} : () -> i32
    %r2 = "pyc.constant"() {value = 30 : i32} : () -> i32
    %r3 = "pyc.constant"() {value = 40 : i32} : () -> i32
    // m1 has a user outside the spine: the spine is cut there and the
    // shared suffix (m1, m0) stays a single select.
    %m0 = pyc.mux %e0, %r0, %zero : i1, i32, i32 -> i32
    %m1 = pyc.mux %e1, %r1, %m0 : i1, i32, i32 -> i32
    %m2 = pyc.mux %e2, %r2, %m1 : i1, i32, i32 -> i32
    %m3 = pyc.mux %e3, %r3, %m2 : i1, i32, i32 -> i32
    %add = pyc.add %m3, %m1 : i32, i32 -> i32
    return %add : i32
  }
}
