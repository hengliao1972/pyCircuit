// Test 1: Completely disjoint register cones must stay in separate pyc.comb
// partitions even under full ESSENT coarsening.
func.func @DisjointCones(%clk : !pyc.clock, %rst : !pyc.reset, %a : i8, %b : i8) -> (i8, i8) {
  %t = pyc.constant 1 : i1
  %c0 = pyc.constant 0 : i8
  %p = pyc.reg %clk, %rst, %t, %a, %c0 : i8
  %q = pyc.reg %clk, %rst, %t, %b, %c0 : i8
  %p1 = pyc.not %p : i8
  %q1 = pyc.not %q : i8
  %p2 = pyc.add %p1, %p : i8, i8 -> i8
  %q2 = pyc.add %q1, %q : i8, i8 -> i8
  return %p2, %q2 : i8, i8
}

// Test 2: Exact ESSENT AcyclicPartSpec Graph 1 topology:
//   n0 -> n1 -> n2
//             /
//   n3 -> n4 -> n5
//   n6 -> n7
// Pure MFFC (cutoff=0): 4 combs: {n0,n1,n2}, {n3,n4}, {n5}, {n6,n7}.
// Full ESSENT (cutoff=20): 2 combs: {n0..n5}, {n6,n7}.
func.func @MffcAndCoarsen(%clk : !pyc.clock, %rst : !pyc.reset,
                          %in0 : i8, %in3 : i8, %in6 : i8) -> (i8, i8, i8) {
  %t = pyc.constant 1 : i1
  %c0 = pyc.constant 0 : i8
  %r0 = pyc.reg %clk, %rst, %t, %in0, %c0 : i8
  %r3 = pyc.reg %clk, %rst, %t, %in3, %c0 : i8
  %r6 = pyc.reg %clk, %rst, %t, %in6, %c0 : i8

  %n0 = pyc.not %r0 : i8
  %n1 = pyc.not %n0 : i8
  %n3 = pyc.not %r3 : i8
  %n4 = pyc.not %n3 : i8
  %n2 = pyc.xor %n1, %n4 : i8, i8 -> i8
  %n5 = pyc.not %n4 : i8
  %n6 = pyc.not %r6 : i8
  %n7 = pyc.not %n6 : i8
  return %n2, %n5, %n7 : i8, i8, i8
}

// Test 3: Diamond topology with a large middle partition:
//   top -> mid (4 ops) -> bot, and top -> bot directly.
// With cutoff=2, top and bot are small while mid is >= cutoff.
// Merging top and bot directly would create a cycle through mid and must be
// prevented while keeping the resulting pyc.comb DAG strictly acyclic.
func.func @DiamondNoCycle(%clk : !pyc.clock, %rst : !pyc.reset,
                          %x : i8, %y : i8) -> (i8, i8, i8) {
  %t = pyc.constant 1 : i1
  %c0 = pyc.constant 0 : i8
  %rx = pyc.reg %clk, %rst, %t, %x, %c0 : i8
  %ry = pyc.reg %clk, %rst, %t, %y, %c0 : i8

  %top = pyc.xor %rx, %ry : i8, i8 -> i8
  %m1 = pyc.not %top : i8
  %m2 = pyc.add %m1, %rx : i8, i8 -> i8
  %m3 = pyc.xor %m2, %ry : i8, i8 -> i8
  %m4 = pyc.not %m3 : i8
  %bot = pyc.and %top, %m4 : i8, i8 -> i8
  return %top, %m4, %bot : i8, i8, i8
}
