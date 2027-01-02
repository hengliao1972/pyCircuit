module attributes {pyc.top = @expr_simplify_model,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @expr_simplify_model(%a: i4, %b: i3, %x: i8) -> i39
      attributes {arg_names = ["a", "b", "x"],
                  result_names = ["out"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "expr_simplify_model",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %c1_16 = pyc.constant 1 : i16
    %c4_16 = pyc.constant 4 : i16
    %c3_16 = pyc.constant 3 : i16
    %onehot_a = pyc.shl %c1_16, %a : i16, i4
    %oh_a0 = pyc.extract %onehot_a {lsb = 0 : i64, msb = 0 : i64} : i16 -> i1
    %oh_a5 = pyc.extract %onehot_a {lsb = 5 : i64, msb = 5 : i64} : i16 -> i1
    %oh_a15 = pyc.extract %onehot_a {lsb = 15 : i64, msb = 15 : i64} : i16 -> i1
    %pow2_a = pyc.shl %c4_16, %a : i16, i4
    %p2_a1 = pyc.extract %pow2_a {lsb = 1 : i64, msb = 1 : i64} : i16 -> i1
    %p2_a2 = pyc.extract %pow2_a {lsb = 2 : i64, msb = 2 : i64} : i16 -> i1
    %p2_a7 = pyc.extract %pow2_a {lsb = 7 : i64, msb = 7 : i64} : i16 -> i1
    %onehot_b = pyc.shl %c1_16, %b : i16, i3
    %oh_b0 = pyc.extract %onehot_b {lsb = 0 : i64, msb = 0 : i64} : i16 -> i1
    %oh_b7 = pyc.extract %onehot_b {lsb = 7 : i64, msb = 7 : i64} : i16 -> i1
    %oh_b8 = pyc.extract %onehot_b {lsb = 8 : i64, msb = 8 : i64} : i16 -> i1
    %x_ee_in = pyc.extract %x {lsb = 2 : i64, msb = 6 : i64} : i8 -> i5
    %x_ee = pyc.extract %x_ee_in {lsb = 1 : i64, msb = 3 : i64} : i5 -> i3
    %x_t = pyc.trunc %x : i8 -> i6
    %x_tr = pyc.extract %x_t {lsb = 1 : i64, msb = 4 : i64} : i6 -> i4
    %lo3 = pyc.extract %x {lsb = 0 : i64, msb = 2 : i64} : i8 -> i3
    %hi5 = pyc.extract %x {lsb = 3 : i64, msb = 7 : i64} : i8 -> i5
    %z = pyc.zext %lo3 : i3 -> i8
    %x_ze = pyc.extract %z {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %x_z5 = pyc.extract %z {lsb = 5 : i64, msb = 6 : i64} : i8 -> i2
    %cat = pyc.concat(%hi5, %lo3) : (i5, i3) -> i8
    %x_cat1 = pyc.extract %cat {lsb = 4 : i64, msb = 5 : i64} : i8 -> i2
    %x_cat2 = pyc.extract %cat {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %sl = pyc.shli %x {amount = 4 : i64} : i8
    %x_sl0 = pyc.extract %sl {lsb = 1 : i64, msb = 2 : i64} : i8 -> i2
    %x_sl1 = pyc.extract %sl {lsb = 5 : i64, msb = 6 : i64} : i8 -> i2
    %x_sl_span = pyc.extract %sl {lsb = 3 : i64, msb = 4 : i64} : i8 -> i2
    %sh3 = pyc.shl %c3_16, %a : i16, i4
    %np2 = pyc.extract %sh3 {lsb = 3 : i64, msb = 3 : i64} : i16 -> i1
    %a33 = pyc.zext %a : i4 -> i33
    %shw = pyc.shl %c1_16, %a33 : i16, i33
    %wide = pyc.extract %shw {lsb = 5 : i64, msb = 5 : i64} : i16 -> i1
    %sh2 = pyc.shl %c1_16, %a : i16, i4
    %w2 = pyc.extract %sh2 {lsb = 3 : i64, msb = 4 : i64} : i16 -> i2
    %shv = pyc.shl %x, %a : i8, i4
    %varb = pyc.extract %shv {lsb = 2 : i64, msb = 2 : i64} : i8 -> i1
    %cat_neg = pyc.concat(%lo3, %hi5) : (i3, i5) -> i8
    %cats = pyc.extract %cat_neg {lsb = 4 : i64, msb = 5 : i64} : i8 -> i2
    %zstr = pyc.extract %z {lsb = 2 : i64, msb = 3 : i64} : i8 -> i2
    %out = pyc.concat(%oh_a0, %oh_a5, %oh_a15, %p2_a1, %p2_a2, %p2_a7, %oh_b0, %oh_b7, %oh_b8, %x_ee, %x_tr, %x_ze, %x_z5, %x_cat1, %x_cat2, %x_sl0, %x_sl1, %x_sl_span, %np2, %wide, %w2, %varb, %cats, %zstr) : (i1, i1, i1, i1, i1, i1, i1, i1, i1, i3, i4, i2, i2, i2, i2, i2, i2, i2, i1, i1, i2, i1, i2, i2) -> i39
    return %out : i39
  }
}
