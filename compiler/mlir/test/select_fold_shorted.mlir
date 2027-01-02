module {
  func.func @shorted_prio(%sel: i1, %a: i4, %b: i4, %d: i4) -> i4 {
    %c0 = pyc.constant 0 : i1
    %c1 = pyc.constant 1 : i1
    %p = pyc.prio_select %d, [%c0, %sel, %sel, %c1], [%a, %a, %b, %d] : i4
    %q = pyc.prio_select %d, [%sel, %c0], [%a, %b] : i4
    %r = pyc.add %p, %q : i4, i4 -> i4
    func.return %r : i4
  }

  func.func @shorted_indexed(%idx: i3, %a: i4, %b: i4, %d: i4) -> i4 {
    %one = pyc.constant 1 : i3
    %s = pyc.indexed_select %one, %d, [%a, %b] {lo = 1 : i64} : i3, i4
    %t = pyc.indexed_select %one, %d, [%d, %d] {lo = 4 : i64} : i3, i4
    %u = pyc.indexed_select %idx, %d, [%d, %d] {lo = 0 : i64} : i3, i4
    %r = pyc.add %s, %t : i4, i4 -> i4
    %r2 = pyc.add %r, %u : i4, i4 -> i4
    func.return %r2 : i4
  }

  func.func @shorted_indexed_oob(%a: i4, %b: i4, %d: i4) -> i4 {
    %zero = pyc.constant 0 : i3
    %s = pyc.indexed_select %zero, %d, [%a, %b] {lo = 1 : i64} : i3, i4
    func.return %s : i4
  }
}
