// GSIM pre-group rules and the supernode size cap: a sole-consumer pair, a
// sole-predecessor pair and same-predecessor siblings stay fused, while the
// long chain is cut into chunks no larger than the max size.
func.func @Gsim(%a : i1, %b : i1, %c : i1, %d : i1, %e : i1) -> (i1, i1, i1, i1, i1, i1, i1) {
  %x = pyc.and %a, %b : i1, i1 -> i1
  %y = pyc.or %x, %c : i1, i1 -> i1
  %p = pyc.xor %a, %d : i1, i1 -> i1
  %q = pyc.not %p : i1
  %s1 = pyc.xor %a, %c : i1, i1 -> i1
  %s2 = pyc.and %a, %c : i1, i1 -> i1
  %l1 = pyc.not %e : i1
  %l2 = pyc.not %l1 : i1
  %l3 = pyc.not %l2 : i1
  %l4 = pyc.not %l3 : i1
  %l5 = pyc.not %l4 : i1
  %l6 = pyc.not %l5 : i1
  %l7 = pyc.not %l6 : i1
  %l8 = pyc.not %l7 : i1
  return %x, %y, %p, %q, %s1, %s2, %l8 : i1, i1, i1, i1, i1, i1, i1
}
