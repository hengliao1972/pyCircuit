// ESSENT pseudo-cycle through a late-assigned wire (same run).
//
// Value graph (acyclic; pyc-check-comb-cycles accepts it):
//
//     in -> a ──┬──> c          a = !in,  b = w & k,  b2 = !b,  c = a ^ b2
//          k ---┼- w ─> b       (a drives the wire w, b reads it)
//               └────────────> c
//
// Block order puts the reader b before the driver a, and the assign last:
//
//     w: wire ; b = w & k ; b2 = !b ; a = !in ; c = a ^ b2 ; assign w, a
//
// A partitioner that adds the wire edge a -> b only when the driver precedes
// the reader in block order sees a's only fanout as c, so MFFC coarsening
// merges a into c:  comb{a, c} and comb{b}.  Those two depend on each other
// (b -> c, and a -> w -> b), so the C++ emitter finds no topological order
// over the combs and falls back to a fixpoint loop over the whole schedule --
// the pseudo-cycle seen on Rocket (0.85 extra scheduler passes per CoreMark
// cycle).  With the complete wire edge a's fanouts are {b, c}, a stays its
// own partition, and the layout a, b, c is a topological order.
//
// o = c = !in ^ !( !in & k):
//   o(in=0,k=0) = 0   o(0,1) = 1   o(1,0) = 1   o(1,1) = 1
// Gate: fuse_comb_essent_wire_cycle_smoke.sh (parts A and C).
func.func @EssentWireCycle(%in : i1, %k : i1) -> i1 {
  %w = pyc.wire : i1
  %b = pyc.and %w, %k : i1, i1 -> i1
  %b2 = pyc.not %b : i1
  %a = pyc.not %in : i1
  %c = pyc.xor %a, %b2 : i1, i1 -> i1
  pyc.assign %w, %a : i1
  return %c : i1
}
