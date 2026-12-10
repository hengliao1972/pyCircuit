// Verifier coverage for pyc.ext_module comb_cut.
module {
  pyc.ext_module @ok {function_type = (i8) -> (i8), arg_names = ["d"], result_names = ["q"], comb_cut = {"d" = ["q"]}} : (i8) -> (i8)
}

// -----
module {
  // expected-error@+1 {{comb_cut key must name an input port: nope}}
  pyc.ext_module @bad_key {function_type = (i8) -> (i8), arg_names = ["d"], result_names = ["q"], comb_cut = {"nope" = ["q"]}} : (i8) -> (i8)
}

// -----
module {
  // expected-error@+1 {{comb_cut value must name an output port}}
  pyc.ext_module @bad_val {function_type = (i8) -> (i8), arg_names = ["d"], result_names = ["q"], comb_cut = {"d" = ["zzz"]}} : (i8) -> (i8)
}
