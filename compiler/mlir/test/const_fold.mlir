module {
  func.func @shift_const() -> (i8, i8, i8, i8, i8, i8) {
    %x = pyc.constant 129 : i8
    %a0 = pyc.constant 0 : i4
    %a3 = pyc.constant 3 : i4
    %a8 = pyc.constant 8 : i4
    %s0 = pyc.shl %x, %a0 : i8, i4
    %s1 = pyc.lshr %x, %a3 : i8, i4
    %s2 = pyc.ashr %x, %a3 : i8, i4
    %s3 = pyc.shl %x, %a8 : i8, i4
    %s4 = pyc.lshr %x, %a8 : i8, i4
    %s5 = pyc.ashr %x, %a8 : i8, i4
    return %s0, %s1, %s2, %s3, %s4, %s5 : i8, i8, i8, i8, i8, i8
  }

  func.func @shift_zero(%a: i4) -> (i8, i8, i8, i8) {
    %z = pyc.constant 0 : i8
    %o = pyc.constant 255 : i8
    %s0 = pyc.shl %z, %a : i8, i4
    %s1 = pyc.lshr %z, %a : i8, i4
    %s2 = pyc.ashr %z, %a : i8, i4
    %s3 = pyc.ashr %o, %a : i8, i4
    return %s0, %s1, %s2, %s3 : i8, i8, i8, i8
  }

  func.func @shift_norm(%x: i8) -> (i8, i8, i8, i8, i8, i8) {
    %a3 = pyc.constant 3 : i4
    %a8 = pyc.constant 8 : i4
    %s0 = pyc.shl %x, %a3 : i8, i4
    %s1 = pyc.lshr %x, %a3 : i8, i4
    %s2 = pyc.ashr %x, %a3 : i8, i4
    %s3 = pyc.shl %x, %a8 : i8, i4
    %s4 = pyc.lshr %x, %a8 : i8, i4
    %s5 = pyc.ashr %x, %a8 : i8, i4
    return %s0, %s1, %s2, %s3, %s4, %s5 : i8, i8, i8, i8, i8, i8
  }

  func.func @shift_wide_amount(%x: i8) -> i8 {
    %amt = pyc.constant 4294967296 : i33
    %s = pyc.shl %x, %amt : i8, i33
    return %s : i8
  }

  func.func @select_fold(%v: i4, %d: i4) -> (i4, i4, i4, i4, i4, i4) {
    %c0 = pyc.constant 0 : i1
    %c1 = pyc.constant 1 : i1
    %k = pyc.constant 5 : i4
    %i2 = pyc.constant 2 : i4
    %a = pyc.constant 7 : i4
    %b = pyc.constant 9 : i4
    %p0 = pyc.prio_select %d, [%c0, %c1], [%v, %k] : i4
    %p1 = pyc.prio_select %d, [%c0, %c0], [%v, %k] : i4
    %p2 = pyc.prio_select %d, [%c1], [%v] : i4
    %i0 = pyc.indexed_select %i2, %d, [%a, %b] {lo = 2 : i64} : i4, i4
    %i1 = pyc.indexed_select %i2, %d, [%a, %b] {lo = 3 : i64} : i4, i4
    %i2s = pyc.indexed_select %v, %d, [%d, %d] {lo = 0 : i64} : i4, i4
    return %p0, %p1, %p2, %i0, %i1, %i2s : i4, i4, i4, i4, i4, i4
  }

  func.func @select_observed(%d: i4) -> i4 {
    %c1 = pyc.constant 1 : i1
    %v = pyc.constant 5 : i4
    %p = pyc.prio_select %d, [%c1], [%v] {pyc.name = "keep"} : i4
    return %p : i4
  }

  func.func @select_indexed_oob_lo(%d: i4) -> i4 {
    %idx = pyc.constant 0 : i4
    %a = pyc.constant 7 : i4
    %b = pyc.constant 9 : i4
    %s = pyc.indexed_select %idx, %d, [%a, %b] {lo = 16 : i64} : i4, i4
    return %s : i4
  }

  func.func @select_indexed_empty(%d: i4) -> i4 {
    %idx = pyc.constant 0 : i4
    %s = pyc.indexed_select %idx, %d, [] {lo = 0 : i64} : i4, i4
    return %s : i4
  }

  func.func @compare_fold(%x: i8) -> (i1, i1, i1, i1, i1) {
    %z = pyc.constant 0 : i8
    %maxu = pyc.constant 255 : i8
    %smin = pyc.constant 128 : i8
    %smax = pyc.constant 127 : i8
    %a = pyc.ult %x, %z : i8, i8 -> i1
    %b = pyc.ult %maxu, %x : i8, i8 -> i1
    %c = pyc.slt %x, %smin : i8, i8 -> i1
    %d = pyc.slt %smax, %x : i8, i8 -> i1
    %e = pyc.eq %x, %x : i8, i8 -> i1
    return %a, %b, %c, %d, %e : i1, i1, i1, i1, i1
  }

  func.func @rem_self(%x: i8) -> (i8, i8) {
    %a = pyc.urem %x, %x : i8, i8 -> i8
    %b = pyc.srem %x, %x : i8, i8 -> i8
    return %a, %b : i8, i8
  }
}
