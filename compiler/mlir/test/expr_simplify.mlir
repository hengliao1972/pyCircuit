module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @onehot_positive} {
  func.func @onehot_positive(%a: i4, %b: i3) -> (i1, i1, i1, i1, i1) {
    %c1 = pyc.constant 1 : i16
    %sh = pyc.shl %c1, %a : i16, i4
    %e0 = pyc.extract %sh {lsb = 0 : i64, msb = 0 : i64} : i16 -> i1
    %e15 = pyc.extract %sh {lsb = 15 : i64, msb = 15 : i64} : i16 -> i1
    %c4 = pyc.constant 4 : i16
    %sh4 = pyc.shl %c4, %a : i16, i4
    %e2 = pyc.extract %sh4 {lsb = 2 : i64, msb = 2 : i64} : i16 -> i1
    %e5 = pyc.extract %sh4 {lsb = 5 : i64, msb = 5 : i64} : i16 -> i1
    %shb = pyc.shl %c1, %b : i16, i3
    %eb7 = pyc.extract %shb {lsb = 7 : i64, msb = 7 : i64} : i16 -> i1
    return %e0, %e15, %e2, %e5, %eb7 : i1, i1, i1, i1, i1
  }

  func.func @onehot_zero(%a: i4, %b: i3) -> (i1, i1) {
    %c1 = pyc.constant 1 : i16
    %c4 = pyc.constant 4 : i16
    %sh4 = pyc.shl %c4, %a : i16, i4
    %z0 = pyc.extract %sh4 {lsb = 1 : i64, msb = 1 : i64} : i16 -> i1
    %shb = pyc.shl %c1, %b : i16, i3
    %z1 = pyc.extract %shb {lsb = 8 : i64, msb = 8 : i64} : i16 -> i1
    return %z0, %z1 : i1, i1
  }

  func.func @extract_collapse(%x: i16, %lo: i3, %hi: i5, %s: i8) -> (i2, i3, i2, i2, i2, i2, i2, i2) {
    %a1 = pyc.extract %x {lsb = 3 : i64, msb = 5 : i64} : i16 -> i3
    %a2 = pyc.extract %a1 {lsb = 1 : i64, msb = 2 : i64} : i3 -> i2
    %t = pyc.trunc %x : i16 -> i6
    %b1 = pyc.extract %t {lsb = 2 : i64, msb = 4 : i64} : i6 -> i3
    %z = pyc.zext %lo : i3 -> i8
    %c1 = pyc.extract %z {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %c2 = pyc.extract %z {lsb = 5 : i64, msb = 6 : i64} : i8 -> i2
    %cat = pyc.concat(%hi, %lo) : (i5, i3) -> i8
    %d1 = pyc.extract %cat {lsb = 4 : i64, msb = 5 : i64} : i8 -> i2
    %d2 = pyc.extract %cat {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %sl = pyc.shli %s {amount = 4 : i64} : i8
    %e1 = pyc.extract %sl {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %e2 = pyc.extract %sl {lsb = 5 : i64, msb = 6 : i64} : i8 -> i2
    return %a2, %b1, %c1, %c2, %d1, %d2, %e1, %e2 : i2, i3, i2, i2, i2, i2, i2, i2
  }

  func.func @extract_negative(%x: i16, %lo: i3, %hi: i5, %s: i8, %a4: i4, %a33: i33, %var: i16)
      -> (i1, i1, i2, i1, i2, i2, i2) {
    %c3 = pyc.constant 3 : i16
    %sh3 = pyc.shl %c3, %a4 : i16, i4
    %n1 = pyc.extract %sh3 {lsb = 0 : i64, msb = 0 : i64} : i16 -> i1
    %c1 = pyc.constant 1 : i16
    %shw = pyc.shl %c1, %a33 : i16, i33
    %n2 = pyc.extract %shw {lsb = 5 : i64, msb = 5 : i64} : i16 -> i1
    %sh2 = pyc.shl %c1, %a4 : i16, i4
    %n3 = pyc.extract %sh2 {lsb = 3 : i64, msb = 4 : i64} : i16 -> i2
    %shv = pyc.shl %var, %a4 : i16, i4
    %n4 = pyc.extract %shv {lsb = 0 : i64, msb = 0 : i64} : i16 -> i1
    %cat = pyc.concat(%lo, %hi) : (i3, i5) -> i8
    %n5 = pyc.extract %cat {lsb = 4 : i64, msb = 5 : i64} : i8 -> i2
    %z = pyc.zext %lo : i3 -> i8
    %n6 = pyc.extract %z {lsb = 2 : i64, msb = 3 : i64} : i8 -> i2
    %sl = pyc.shli %s {amount = 4 : i64} : i8
    %n7 = pyc.extract %sl {lsb = 3 : i64, msb = 4 : i64} : i8 -> i2
    return %n1, %n2, %n3, %n4, %n5, %n6, %n7 : i1, i1, i2, i1, i2, i2, i2
  }
}
