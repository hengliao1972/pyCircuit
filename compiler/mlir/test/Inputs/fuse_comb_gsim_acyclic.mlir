// Crossing branches: sibling and sole-input merges must keep the emitted comb
// graph acyclic and in topological order.
func.func @GsimAcyclic(%a : i1, %b : i1, %c : i1) -> (i1, i1) {
  %t1 = pyc.and %a, %b : i1, i1 -> i1
  %t2 = pyc.or %a, %b : i1, i1 -> i1
  %t3 = pyc.xor %t1, %c : i1, i1 -> i1
  %t4 = pyc.xor %t2, %c : i1, i1 -> i1
  %t5 = pyc.and %t3, %t4 : i1, i1 -> i1
  %t6 = pyc.or %t3, %t1 : i1, i1 -> i1
  return %t5, %t6 : i1, i1
}
