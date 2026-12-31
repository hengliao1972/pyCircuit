# Changelog

This project is still in an early prototype stage; APIs and generated outputs may change frequently.

## Unreleased

- C++ emitter: on the cyclic-graph path, evaluate instances, FIFOs, async FIFOs
  and async memories from the same dirty set as the fused combinational groups:
  each primitive owns a dirty bit after the comb bits, producers mark it through
  their fanout, and `eval_comb_pass()` runs it when its bit or a polled boundary
  input changed. The separate primitive fixed-point/SCC phase after
  `eval_comb_pass()` and the `PYC_SIM_FAST` / `PYC_DISABLE_SCC_WORKLIST_EVAL`
  switches are removed.
- C++ emitter: refresh delay-tap wires at the entry of `eval()`, before the early return of the unchanged-input gate. A register sampling a tap used to take the value of an older commit when no combinational group was dirty after an edge.
- Replace `pyc.byte_mem` with `pyc.async_mem_nm` (N combinational read ports x M synchronous write ports) and add optional static `init` to `async_mem_nm` / `sync_mem_nm`.
- C++ emitter: reevaluate fused combinational logic only when an input changes.
  A same-tick dependency schedule marks downstream comb groups dirty, and
  register, FIFO, and memory commits wake only the groups whose visible outputs
  changed.
- Add `pyc.concat` lowering for readable `{a, b, c}` packed concatenations in generated Verilog and C++.
- Improve generated identifier readability and traceability (scope + file/line name mangling).
- C++ emitter: add default-on hierarchical instance input-change cache to skip redundant submodule `eval()` calls; add `PYC_DISABLE_INSTANCE_EVAL_CACHE` override for A/B checks.
- C++ emitter: preserve instance eval-cache across `tick_commit()` for combinational-only callee hierarchies (stateful callees still invalidate for correctness).
- C++ emitter/runtime: add simulator perf controls `PYC_SIM_STATS`, `PYC_SIM_STATS_PATH`, and `PYC_SIM_FAST` (fidelity default).
- C++ emitter: add optional SCC worklist fallback scheduling path for cyclic graphs (`-DPYC_DISABLE_SCC_WORKLIST_EVAL` to force legacy loop).
- C++ emitter: add versioned input cache path (`-DPYC_DISABLE_VERSIONED_INPUT_CACHE` to force pure value-compare checks).
- Runtime primitives: add low-overhead unchanged-input/output fast paths in `pyc_byte_mem`, `pyc_fifo`, and `pyc_async_fifo`.
