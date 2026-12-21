// Fused RegLoop commit-walk fixture. The fused loops cover every control
// shape the generated walk has to honor: enable from a port (one loop with
// lanes marked at three different comb results), enable from a comb result,
// constant enable 1 and 0, two resets, a lane whose next value has no comb
// producer (constant / port), a two-word lane, a bank of 59 loops (two
// pending words) enabled by single bits of %ks, and one register enabled by
// state (phased loop, not part of the fused walk). Every q feeds comb logic,
// so each loop has a wake table and a skipped or extra commit shows up in the
// outputs.
module attributes {pyc.top = @state_fused_pending,
                   pyc.frontend.contract = "pycircuit"} {
  func.func @state_fused_pending(
      %clk: !pyc.clock, %rst: !pyc.reset, %rst2: !pyc.reset, %en: i1, %en2: i1,
      %sel: i1, %a: i8, %b: i8, %w: i70, %ks: i64)
      -> (i8, i8, i8, i8, i8, i8, i8, i8, i8, i70, i1, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "rst2", "en", "en2", "sel", "a", "b", "w", "ks"],
                  result_names = ["q_port", "q_port2", "q_p3", "q_p4", "q_comb", "q_one", "q_zero", "q_const", "q_r2", "q_wide", "qb", "q_phased", "q_0", "q_1", "q_2", "q_3", "q_4", "q_5", "q_6", "q_7", "q_8", "q_9", "q_10", "q_11", "q_12", "q_13", "q_14", "q_15", "q_16", "q_17", "q_18", "q_19", "q_20", "q_21", "q_22", "q_23", "q_24", "q_25", "q_26", "q_27", "q_28", "q_29", "q_30", "q_31", "q_32", "q_33", "q_34", "q_35", "q_36", "q_37", "q_38", "q_39", "q_40", "q_41", "q_42", "q_43", "q_44", "q_45", "q_46", "q_47", "q_48", "q_49", "q_50", "q_51", "q_52", "q_53", "q_54", "q_55", "q_56", "q_57", "q_58", "o0", "o1", "o2", "o3", "o4", "o5", "o6", "ob"],
                  pyc.kind = "module", pyc.inline = "false", pyc.params = "{}",
                  pyc.base = "state_fused_pending",
                  pyc.struct.metrics = "{\"ast_node_count\":0,\"collection_count\":0,\"collection_instance_count\":0,\"estimated_inline_cost\":0,\"hardware_call_count\":0,\"instance_count\":0,\"loop_count\":0,\"module_call_count\":0,\"module_family_collection_count\":0,\"repeat_pressure\":0,\"repeated_body_clusters\":[],\"source_loc\":0,\"state_alloc_count\":0,\"state_call_count\":0}",
                  pyc.struct.collections = "[]", pyc.value_params = [],
                  pyc.value_param_types = []} {
    %init = pyc.constant 0 : i8
    %c5 = pyc.constant 5 : i8
    %c9 = pyc.constant 9 : i8
    %initw = pyc.constant 0 : i70
    %one1 = pyc.constant 1 : i1
    %zero1 = pyc.constant 0 : i1
    %d_port = pyc.xor %a, %b : i8, i8 -> i8
    %d_sum = pyc.add %a, %b : i8, i8 -> i8
    %d_one = pyc.sub %a, %b : i8, i8 -> i8
    %en_comb = pyc.and %en, %sel : i1, i1 -> i1
    %q_port = pyc.reg %clk, %rst, %en, %d_port, %init : i8
    %q_port2 = pyc.reg %clk, %rst, %en, %d_sum, %init : i8
    %q_p3 = pyc.reg %clk, %rst, %en, %d_one, %init : i8
    %q_p4 = pyc.reg %clk, %rst, %en, %d_sum, %c9 : i8
    %q_comb = pyc.reg %clk, %rst, %en_comb, %d_sum, %init : i8
    %q_one = pyc.reg %clk, %rst, %one1, %d_one, %init : i8
    %q_zero = pyc.reg %clk, %rst, %zero1, %d_sum, %init : i8
    %q_const = pyc.reg %clk, %rst, %en, %c5, %init : i8
    %q_r2 = pyc.reg %clk, %rst2, %en2, %d_port, %init : i8
    %ze = pyc.zext %d_sum : i8 -> i70
    %dw = pyc.xor %w, %ze : i70, i70 -> i70
    %q_wide = pyc.reg %clk, %rst2, %en_comb, %dw, %initw : i70
    %qb = pyc.reg %clk, %rst, %one1, %sel, %zero1 : i1
    %q_phased = pyc.reg %clk, %rst, %qb, %a, %init : i8
    %o0 = pyc.xor %q_port, %q_port2 : i8, i8 -> i8
    %o1 = pyc.add %q_comb, %a : i8, i8 -> i8
    %qbw = pyc.zext %qb : i1 -> i8
    %o2 = pyc.add %q_one, %qbw : i8, i8 -> i8
    %o3 = pyc.xor %q_zero, %q_const : i8, i8 -> i8
    %o4 = pyc.xor %q_r2, %a : i8, i8 -> i8
    %qwt = pyc.trunc %q_wide : i70 -> i8
    %o5 = pyc.xor %qwt, %a : i8, i8 -> i8
    %o6 = pyc.add %q_phased, %b : i8, i8 -> i8
    %k0 = pyc.extract %ks {lsb = 0} : i64 -> i1
    %q_0 = pyc.reg %clk, %rst, %k0, %d_port, %init : i8
    %k1 = pyc.extract %ks {lsb = 1} : i64 -> i1
    %q_1 = pyc.reg %clk, %rst, %k1, %d_port, %init : i8
    %k2 = pyc.extract %ks {lsb = 2} : i64 -> i1
    %q_2 = pyc.reg %clk, %rst, %k2, %d_port, %init : i8
    %k3 = pyc.extract %ks {lsb = 3} : i64 -> i1
    %q_3 = pyc.reg %clk, %rst, %k3, %d_port, %init : i8
    %k4 = pyc.extract %ks {lsb = 4} : i64 -> i1
    %q_4 = pyc.reg %clk, %rst, %k4, %d_port, %init : i8
    %k5 = pyc.extract %ks {lsb = 5} : i64 -> i1
    %q_5 = pyc.reg %clk, %rst, %k5, %d_port, %init : i8
    %k6 = pyc.extract %ks {lsb = 6} : i64 -> i1
    %q_6 = pyc.reg %clk, %rst, %k6, %d_port, %init : i8
    %k7 = pyc.extract %ks {lsb = 7} : i64 -> i1
    %q_7 = pyc.reg %clk, %rst, %k7, %d_port, %init : i8
    %k8 = pyc.extract %ks {lsb = 8} : i64 -> i1
    %q_8 = pyc.reg %clk, %rst, %k8, %d_port, %init : i8
    %k9 = pyc.extract %ks {lsb = 9} : i64 -> i1
    %q_9 = pyc.reg %clk, %rst, %k9, %d_port, %init : i8
    %k10 = pyc.extract %ks {lsb = 10} : i64 -> i1
    %q_10 = pyc.reg %clk, %rst, %k10, %d_port, %init : i8
    %k11 = pyc.extract %ks {lsb = 11} : i64 -> i1
    %q_11 = pyc.reg %clk, %rst, %k11, %d_port, %init : i8
    %k12 = pyc.extract %ks {lsb = 12} : i64 -> i1
    %q_12 = pyc.reg %clk, %rst, %k12, %d_port, %init : i8
    %k13 = pyc.extract %ks {lsb = 13} : i64 -> i1
    %q_13 = pyc.reg %clk, %rst, %k13, %d_port, %init : i8
    %k14 = pyc.extract %ks {lsb = 14} : i64 -> i1
    %q_14 = pyc.reg %clk, %rst, %k14, %d_port, %init : i8
    %k15 = pyc.extract %ks {lsb = 15} : i64 -> i1
    %q_15 = pyc.reg %clk, %rst, %k15, %d_port, %init : i8
    %k16 = pyc.extract %ks {lsb = 16} : i64 -> i1
    %q_16 = pyc.reg %clk, %rst, %k16, %d_port, %init : i8
    %k17 = pyc.extract %ks {lsb = 17} : i64 -> i1
    %q_17 = pyc.reg %clk, %rst, %k17, %d_port, %init : i8
    %k18 = pyc.extract %ks {lsb = 18} : i64 -> i1
    %q_18 = pyc.reg %clk, %rst, %k18, %d_port, %init : i8
    %k19 = pyc.extract %ks {lsb = 19} : i64 -> i1
    %q_19 = pyc.reg %clk, %rst, %k19, %d_port, %init : i8
    %k20 = pyc.extract %ks {lsb = 20} : i64 -> i1
    %q_20 = pyc.reg %clk, %rst, %k20, %d_port, %init : i8
    %k21 = pyc.extract %ks {lsb = 21} : i64 -> i1
    %q_21 = pyc.reg %clk, %rst, %k21, %d_port, %init : i8
    %k22 = pyc.extract %ks {lsb = 22} : i64 -> i1
    %q_22 = pyc.reg %clk, %rst, %k22, %d_port, %init : i8
    %k23 = pyc.extract %ks {lsb = 23} : i64 -> i1
    %q_23 = pyc.reg %clk, %rst, %k23, %d_port, %init : i8
    %k24 = pyc.extract %ks {lsb = 24} : i64 -> i1
    %q_24 = pyc.reg %clk, %rst, %k24, %d_port, %init : i8
    %k25 = pyc.extract %ks {lsb = 25} : i64 -> i1
    %q_25 = pyc.reg %clk, %rst, %k25, %d_port, %init : i8
    %k26 = pyc.extract %ks {lsb = 26} : i64 -> i1
    %q_26 = pyc.reg %clk, %rst, %k26, %d_port, %init : i8
    %k27 = pyc.extract %ks {lsb = 27} : i64 -> i1
    %q_27 = pyc.reg %clk, %rst, %k27, %d_port, %init : i8
    %k28 = pyc.extract %ks {lsb = 28} : i64 -> i1
    %q_28 = pyc.reg %clk, %rst, %k28, %d_port, %init : i8
    %k29 = pyc.extract %ks {lsb = 29} : i64 -> i1
    %q_29 = pyc.reg %clk, %rst, %k29, %d_port, %init : i8
    %k30 = pyc.extract %ks {lsb = 30} : i64 -> i1
    %q_30 = pyc.reg %clk, %rst, %k30, %d_port, %init : i8
    %k31 = pyc.extract %ks {lsb = 31} : i64 -> i1
    %q_31 = pyc.reg %clk, %rst, %k31, %d_port, %init : i8
    %k32 = pyc.extract %ks {lsb = 32} : i64 -> i1
    %q_32 = pyc.reg %clk, %rst, %k32, %d_port, %init : i8
    %k33 = pyc.extract %ks {lsb = 33} : i64 -> i1
    %q_33 = pyc.reg %clk, %rst, %k33, %d_port, %init : i8
    %k34 = pyc.extract %ks {lsb = 34} : i64 -> i1
    %q_34 = pyc.reg %clk, %rst, %k34, %d_port, %init : i8
    %k35 = pyc.extract %ks {lsb = 35} : i64 -> i1
    %q_35 = pyc.reg %clk, %rst, %k35, %d_port, %init : i8
    %k36 = pyc.extract %ks {lsb = 36} : i64 -> i1
    %q_36 = pyc.reg %clk, %rst, %k36, %d_port, %init : i8
    %k37 = pyc.extract %ks {lsb = 37} : i64 -> i1
    %q_37 = pyc.reg %clk, %rst, %k37, %d_port, %init : i8
    %k38 = pyc.extract %ks {lsb = 38} : i64 -> i1
    %q_38 = pyc.reg %clk, %rst, %k38, %d_port, %init : i8
    %k39 = pyc.extract %ks {lsb = 39} : i64 -> i1
    %q_39 = pyc.reg %clk, %rst, %k39, %d_port, %init : i8
    %k40 = pyc.extract %ks {lsb = 40} : i64 -> i1
    %q_40 = pyc.reg %clk, %rst, %k40, %d_port, %init : i8
    %k41 = pyc.extract %ks {lsb = 41} : i64 -> i1
    %q_41 = pyc.reg %clk, %rst, %k41, %d_port, %init : i8
    %k42 = pyc.extract %ks {lsb = 42} : i64 -> i1
    %q_42 = pyc.reg %clk, %rst, %k42, %d_port, %init : i8
    %k43 = pyc.extract %ks {lsb = 43} : i64 -> i1
    %q_43 = pyc.reg %clk, %rst, %k43, %d_port, %init : i8
    %k44 = pyc.extract %ks {lsb = 44} : i64 -> i1
    %q_44 = pyc.reg %clk, %rst, %k44, %d_port, %init : i8
    %k45 = pyc.extract %ks {lsb = 45} : i64 -> i1
    %q_45 = pyc.reg %clk, %rst, %k45, %d_port, %init : i8
    %k46 = pyc.extract %ks {lsb = 46} : i64 -> i1
    %q_46 = pyc.reg %clk, %rst, %k46, %d_port, %init : i8
    %k47 = pyc.extract %ks {lsb = 47} : i64 -> i1
    %q_47 = pyc.reg %clk, %rst, %k47, %d_port, %init : i8
    %k48 = pyc.extract %ks {lsb = 48} : i64 -> i1
    %q_48 = pyc.reg %clk, %rst, %k48, %d_port, %init : i8
    %k49 = pyc.extract %ks {lsb = 49} : i64 -> i1
    %q_49 = pyc.reg %clk, %rst, %k49, %d_port, %init : i8
    %k50 = pyc.extract %ks {lsb = 50} : i64 -> i1
    %q_50 = pyc.reg %clk, %rst, %k50, %d_port, %init : i8
    %k51 = pyc.extract %ks {lsb = 51} : i64 -> i1
    %q_51 = pyc.reg %clk, %rst, %k51, %d_port, %init : i8
    %k52 = pyc.extract %ks {lsb = 52} : i64 -> i1
    %q_52 = pyc.reg %clk, %rst, %k52, %d_port, %init : i8
    %k53 = pyc.extract %ks {lsb = 53} : i64 -> i1
    %q_53 = pyc.reg %clk, %rst, %k53, %d_port, %init : i8
    %k54 = pyc.extract %ks {lsb = 54} : i64 -> i1
    %q_54 = pyc.reg %clk, %rst, %k54, %d_port, %init : i8
    %k55 = pyc.extract %ks {lsb = 55} : i64 -> i1
    %q_55 = pyc.reg %clk, %rst, %k55, %d_port, %init : i8
    %k56 = pyc.extract %ks {lsb = 56} : i64 -> i1
    %q_56 = pyc.reg %clk, %rst, %k56, %d_port, %init : i8
    %k57 = pyc.extract %ks {lsb = 57} : i64 -> i1
    %q_57 = pyc.reg %clk, %rst2, %k57, %d_port, %init : i8
    %k58 = pyc.extract %ks {lsb = 58} : i64 -> i1
    %q_58 = pyc.reg %clk, %rst2, %k58, %d_port, %init : i8
    %xb0_0 = pyc.xor %q_0, %q_1 : i8, i8 -> i8
    %xb0_1 = pyc.xor %q_2, %q_3 : i8, i8 -> i8
    %xb0_2 = pyc.xor %q_4, %q_5 : i8, i8 -> i8
    %xb0_3 = pyc.xor %q_6, %q_7 : i8, i8 -> i8
    %xb0_4 = pyc.xor %q_8, %q_9 : i8, i8 -> i8
    %xb0_5 = pyc.xor %q_10, %q_11 : i8, i8 -> i8
    %xb0_6 = pyc.xor %q_12, %q_13 : i8, i8 -> i8
    %xb0_7 = pyc.xor %q_14, %q_15 : i8, i8 -> i8
    %xb0_8 = pyc.xor %q_16, %q_17 : i8, i8 -> i8
    %xb0_9 = pyc.xor %q_18, %q_19 : i8, i8 -> i8
    %xb0_10 = pyc.xor %q_20, %q_21 : i8, i8 -> i8
    %xb0_11 = pyc.xor %q_22, %q_23 : i8, i8 -> i8
    %xb0_12 = pyc.xor %q_24, %q_25 : i8, i8 -> i8
    %xb0_13 = pyc.xor %q_26, %q_27 : i8, i8 -> i8
    %xb0_14 = pyc.xor %q_28, %q_29 : i8, i8 -> i8
    %xb0_15 = pyc.xor %q_30, %q_31 : i8, i8 -> i8
    %xb0_16 = pyc.xor %q_32, %q_33 : i8, i8 -> i8
    %xb0_17 = pyc.xor %q_34, %q_35 : i8, i8 -> i8
    %xb0_18 = pyc.xor %q_36, %q_37 : i8, i8 -> i8
    %xb0_19 = pyc.xor %q_38, %q_39 : i8, i8 -> i8
    %xb0_20 = pyc.xor %q_40, %q_41 : i8, i8 -> i8
    %xb0_21 = pyc.xor %q_42, %q_43 : i8, i8 -> i8
    %xb0_22 = pyc.xor %q_44, %q_45 : i8, i8 -> i8
    %xb0_23 = pyc.xor %q_46, %q_47 : i8, i8 -> i8
    %xb0_24 = pyc.xor %q_48, %q_49 : i8, i8 -> i8
    %xb0_25 = pyc.xor %q_50, %q_51 : i8, i8 -> i8
    %xb0_26 = pyc.xor %q_52, %q_53 : i8, i8 -> i8
    %xb0_27 = pyc.xor %q_54, %q_55 : i8, i8 -> i8
    %xb0_28 = pyc.xor %q_56, %q_57 : i8, i8 -> i8
    %xb1_0 = pyc.xor %xb0_0, %xb0_1 : i8, i8 -> i8
    %xb1_1 = pyc.xor %xb0_2, %xb0_3 : i8, i8 -> i8
    %xb1_2 = pyc.xor %xb0_4, %xb0_5 : i8, i8 -> i8
    %xb1_3 = pyc.xor %xb0_6, %xb0_7 : i8, i8 -> i8
    %xb1_4 = pyc.xor %xb0_8, %xb0_9 : i8, i8 -> i8
    %xb1_5 = pyc.xor %xb0_10, %xb0_11 : i8, i8 -> i8
    %xb1_6 = pyc.xor %xb0_12, %xb0_13 : i8, i8 -> i8
    %xb1_7 = pyc.xor %xb0_14, %xb0_15 : i8, i8 -> i8
    %xb1_8 = pyc.xor %xb0_16, %xb0_17 : i8, i8 -> i8
    %xb1_9 = pyc.xor %xb0_18, %xb0_19 : i8, i8 -> i8
    %xb1_10 = pyc.xor %xb0_20, %xb0_21 : i8, i8 -> i8
    %xb1_11 = pyc.xor %xb0_22, %xb0_23 : i8, i8 -> i8
    %xb1_12 = pyc.xor %xb0_24, %xb0_25 : i8, i8 -> i8
    %xb1_13 = pyc.xor %xb0_26, %xb0_27 : i8, i8 -> i8
    %xb1_14 = pyc.xor %xb0_28, %q_58 : i8, i8 -> i8
    %xb2_0 = pyc.xor %xb1_0, %xb1_1 : i8, i8 -> i8
    %xb2_1 = pyc.xor %xb1_2, %xb1_3 : i8, i8 -> i8
    %xb2_2 = pyc.xor %xb1_4, %xb1_5 : i8, i8 -> i8
    %xb2_3 = pyc.xor %xb1_6, %xb1_7 : i8, i8 -> i8
    %xb2_4 = pyc.xor %xb1_8, %xb1_9 : i8, i8 -> i8
    %xb2_5 = pyc.xor %xb1_10, %xb1_11 : i8, i8 -> i8
    %xb2_6 = pyc.xor %xb1_12, %xb1_13 : i8, i8 -> i8
    %xb3_0 = pyc.xor %xb2_0, %xb2_1 : i8, i8 -> i8
    %xb3_1 = pyc.xor %xb2_2, %xb2_3 : i8, i8 -> i8
    %xb3_2 = pyc.xor %xb2_4, %xb2_5 : i8, i8 -> i8
    %xb3_3 = pyc.xor %xb2_6, %xb1_14 : i8, i8 -> i8
    %xb4_0 = pyc.xor %xb3_0, %xb3_1 : i8, i8 -> i8
    %xb4_1 = pyc.xor %xb3_2, %xb3_3 : i8, i8 -> i8
    %ob = pyc.xor %xb4_0, %xb4_1 : i8, i8 -> i8
    func.return %q_port, %q_port2, %q_p3, %q_p4, %q_comb, %q_one, %q_zero, %q_const, %q_r2, %q_wide,
      %qb, %q_phased, %q_0, %q_1, %q_2, %q_3, %q_4, %q_5, %q_6, %q_7,
      %q_8, %q_9, %q_10, %q_11, %q_12, %q_13, %q_14, %q_15, %q_16, %q_17,
      %q_18, %q_19, %q_20, %q_21, %q_22, %q_23, %q_24, %q_25, %q_26, %q_27,
      %q_28, %q_29, %q_30, %q_31, %q_32, %q_33, %q_34, %q_35, %q_36, %q_37,
      %q_38, %q_39, %q_40, %q_41, %q_42, %q_43, %q_44, %q_45, %q_46, %q_47,
      %q_48, %q_49, %q_50, %q_51, %q_52, %q_53, %q_54, %q_55, %q_56, %q_57,
      %q_58, %o0, %o1, %o2, %o3, %o4, %o5, %o6, %ob :
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i70,
      i1, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8, i8,
      i8, i8, i8, i8, i8, i8, i8, i8, i8
  }
}
