// Fused RegLoop commit-walk fixture. The fused loops cover every control
// shape the generated walk has to honor: hold selected by a port (one loop with
// lanes marked at three different comb results), by a comb result, no hold and
// a constant hold, two resets, a lane whose next value has no comb producer
// (constant / port), a two-word lane, a bank of 59 loops (two pending words)
// held by single bits of %ks, and one register held by state (phased loop, not
// part of the fused walk). Every q feeds comb logic, so each loop has a wake
// table and a skipped or extra commit shows up in the outputs.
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
    %q_port_d = pyc.wire : i8
    %q_port = pyc.reg %clk, %rst, %q_port_d, %init : i8
    %q_port2_d = pyc.wire : i8
    %q_port2 = pyc.reg %clk, %rst, %q_port2_d, %init : i8
    %q_p3_d = pyc.wire : i8
    %q_p3 = pyc.reg %clk, %rst, %q_p3_d, %init : i8
    %q_p4_d = pyc.wire : i8
    %q_p4 = pyc.reg %clk, %rst, %q_p4_d, %c9 : i8
    %q_comb_d = pyc.wire : i8
    %q_comb = pyc.reg %clk, %rst, %q_comb_d, %init : i8
    %q_one = pyc.reg %clk, %rst, %d_one, %init : i8
    %q_zero_d = pyc.wire : i8
    %q_zero = pyc.reg %clk, %rst, %q_zero_d, %init : i8
    %q_const_d = pyc.wire : i8
    %q_const = pyc.reg %clk, %rst, %q_const_d, %init : i8
    %q_r2_d = pyc.wire : i8
    %q_r2 = pyc.reg %clk, %rst2, %q_r2_d, %init : i8
    %ze = pyc.zext %d_sum : i8 -> i70
    %dw = pyc.xor %w, %ze : i70, i70 -> i70
    %q_wide_d = pyc.wire : i70
    %q_wide = pyc.reg %clk, %rst2, %q_wide_d, %initw : i70
    %qb = pyc.reg %clk, %rst, %sel, %zero1 : i1
    %q_phased_d = pyc.wire : i8
    %q_phased = pyc.reg %clk, %rst, %q_phased_d, %init : i8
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
    %q_0_d = pyc.wire : i8
    %q_0 = pyc.reg %clk, %rst, %q_0_d, %init : i8
    %k1 = pyc.extract %ks {lsb = 1} : i64 -> i1
    %q_1_d = pyc.wire : i8
    %q_1 = pyc.reg %clk, %rst, %q_1_d, %init : i8
    %k2 = pyc.extract %ks {lsb = 2} : i64 -> i1
    %q_2_d = pyc.wire : i8
    %q_2 = pyc.reg %clk, %rst, %q_2_d, %init : i8
    %k3 = pyc.extract %ks {lsb = 3} : i64 -> i1
    %q_3_d = pyc.wire : i8
    %q_3 = pyc.reg %clk, %rst, %q_3_d, %init : i8
    %k4 = pyc.extract %ks {lsb = 4} : i64 -> i1
    %q_4_d = pyc.wire : i8
    %q_4 = pyc.reg %clk, %rst, %q_4_d, %init : i8
    %k5 = pyc.extract %ks {lsb = 5} : i64 -> i1
    %q_5_d = pyc.wire : i8
    %q_5 = pyc.reg %clk, %rst, %q_5_d, %init : i8
    %k6 = pyc.extract %ks {lsb = 6} : i64 -> i1
    %q_6_d = pyc.wire : i8
    %q_6 = pyc.reg %clk, %rst, %q_6_d, %init : i8
    %k7 = pyc.extract %ks {lsb = 7} : i64 -> i1
    %q_7_d = pyc.wire : i8
    %q_7 = pyc.reg %clk, %rst, %q_7_d, %init : i8
    %k8 = pyc.extract %ks {lsb = 8} : i64 -> i1
    %q_8_d = pyc.wire : i8
    %q_8 = pyc.reg %clk, %rst, %q_8_d, %init : i8
    %k9 = pyc.extract %ks {lsb = 9} : i64 -> i1
    %q_9_d = pyc.wire : i8
    %q_9 = pyc.reg %clk, %rst, %q_9_d, %init : i8
    %k10 = pyc.extract %ks {lsb = 10} : i64 -> i1
    %q_10_d = pyc.wire : i8
    %q_10 = pyc.reg %clk, %rst, %q_10_d, %init : i8
    %k11 = pyc.extract %ks {lsb = 11} : i64 -> i1
    %q_11_d = pyc.wire : i8
    %q_11 = pyc.reg %clk, %rst, %q_11_d, %init : i8
    %k12 = pyc.extract %ks {lsb = 12} : i64 -> i1
    %q_12_d = pyc.wire : i8
    %q_12 = pyc.reg %clk, %rst, %q_12_d, %init : i8
    %k13 = pyc.extract %ks {lsb = 13} : i64 -> i1
    %q_13_d = pyc.wire : i8
    %q_13 = pyc.reg %clk, %rst, %q_13_d, %init : i8
    %k14 = pyc.extract %ks {lsb = 14} : i64 -> i1
    %q_14_d = pyc.wire : i8
    %q_14 = pyc.reg %clk, %rst, %q_14_d, %init : i8
    %k15 = pyc.extract %ks {lsb = 15} : i64 -> i1
    %q_15_d = pyc.wire : i8
    %q_15 = pyc.reg %clk, %rst, %q_15_d, %init : i8
    %k16 = pyc.extract %ks {lsb = 16} : i64 -> i1
    %q_16_d = pyc.wire : i8
    %q_16 = pyc.reg %clk, %rst, %q_16_d, %init : i8
    %k17 = pyc.extract %ks {lsb = 17} : i64 -> i1
    %q_17_d = pyc.wire : i8
    %q_17 = pyc.reg %clk, %rst, %q_17_d, %init : i8
    %k18 = pyc.extract %ks {lsb = 18} : i64 -> i1
    %q_18_d = pyc.wire : i8
    %q_18 = pyc.reg %clk, %rst, %q_18_d, %init : i8
    %k19 = pyc.extract %ks {lsb = 19} : i64 -> i1
    %q_19_d = pyc.wire : i8
    %q_19 = pyc.reg %clk, %rst, %q_19_d, %init : i8
    %k20 = pyc.extract %ks {lsb = 20} : i64 -> i1
    %q_20_d = pyc.wire : i8
    %q_20 = pyc.reg %clk, %rst, %q_20_d, %init : i8
    %k21 = pyc.extract %ks {lsb = 21} : i64 -> i1
    %q_21_d = pyc.wire : i8
    %q_21 = pyc.reg %clk, %rst, %q_21_d, %init : i8
    %k22 = pyc.extract %ks {lsb = 22} : i64 -> i1
    %q_22_d = pyc.wire : i8
    %q_22 = pyc.reg %clk, %rst, %q_22_d, %init : i8
    %k23 = pyc.extract %ks {lsb = 23} : i64 -> i1
    %q_23_d = pyc.wire : i8
    %q_23 = pyc.reg %clk, %rst, %q_23_d, %init : i8
    %k24 = pyc.extract %ks {lsb = 24} : i64 -> i1
    %q_24_d = pyc.wire : i8
    %q_24 = pyc.reg %clk, %rst, %q_24_d, %init : i8
    %k25 = pyc.extract %ks {lsb = 25} : i64 -> i1
    %q_25_d = pyc.wire : i8
    %q_25 = pyc.reg %clk, %rst, %q_25_d, %init : i8
    %k26 = pyc.extract %ks {lsb = 26} : i64 -> i1
    %q_26_d = pyc.wire : i8
    %q_26 = pyc.reg %clk, %rst, %q_26_d, %init : i8
    %k27 = pyc.extract %ks {lsb = 27} : i64 -> i1
    %q_27_d = pyc.wire : i8
    %q_27 = pyc.reg %clk, %rst, %q_27_d, %init : i8
    %k28 = pyc.extract %ks {lsb = 28} : i64 -> i1
    %q_28_d = pyc.wire : i8
    %q_28 = pyc.reg %clk, %rst, %q_28_d, %init : i8
    %k29 = pyc.extract %ks {lsb = 29} : i64 -> i1
    %q_29_d = pyc.wire : i8
    %q_29 = pyc.reg %clk, %rst, %q_29_d, %init : i8
    %k30 = pyc.extract %ks {lsb = 30} : i64 -> i1
    %q_30_d = pyc.wire : i8
    %q_30 = pyc.reg %clk, %rst, %q_30_d, %init : i8
    %k31 = pyc.extract %ks {lsb = 31} : i64 -> i1
    %q_31_d = pyc.wire : i8
    %q_31 = pyc.reg %clk, %rst, %q_31_d, %init : i8
    %k32 = pyc.extract %ks {lsb = 32} : i64 -> i1
    %q_32_d = pyc.wire : i8
    %q_32 = pyc.reg %clk, %rst, %q_32_d, %init : i8
    %k33 = pyc.extract %ks {lsb = 33} : i64 -> i1
    %q_33_d = pyc.wire : i8
    %q_33 = pyc.reg %clk, %rst, %q_33_d, %init : i8
    %k34 = pyc.extract %ks {lsb = 34} : i64 -> i1
    %q_34_d = pyc.wire : i8
    %q_34 = pyc.reg %clk, %rst, %q_34_d, %init : i8
    %k35 = pyc.extract %ks {lsb = 35} : i64 -> i1
    %q_35_d = pyc.wire : i8
    %q_35 = pyc.reg %clk, %rst, %q_35_d, %init : i8
    %k36 = pyc.extract %ks {lsb = 36} : i64 -> i1
    %q_36_d = pyc.wire : i8
    %q_36 = pyc.reg %clk, %rst, %q_36_d, %init : i8
    %k37 = pyc.extract %ks {lsb = 37} : i64 -> i1
    %q_37_d = pyc.wire : i8
    %q_37 = pyc.reg %clk, %rst, %q_37_d, %init : i8
    %k38 = pyc.extract %ks {lsb = 38} : i64 -> i1
    %q_38_d = pyc.wire : i8
    %q_38 = pyc.reg %clk, %rst, %q_38_d, %init : i8
    %k39 = pyc.extract %ks {lsb = 39} : i64 -> i1
    %q_39_d = pyc.wire : i8
    %q_39 = pyc.reg %clk, %rst, %q_39_d, %init : i8
    %k40 = pyc.extract %ks {lsb = 40} : i64 -> i1
    %q_40_d = pyc.wire : i8
    %q_40 = pyc.reg %clk, %rst, %q_40_d, %init : i8
    %k41 = pyc.extract %ks {lsb = 41} : i64 -> i1
    %q_41_d = pyc.wire : i8
    %q_41 = pyc.reg %clk, %rst, %q_41_d, %init : i8
    %k42 = pyc.extract %ks {lsb = 42} : i64 -> i1
    %q_42_d = pyc.wire : i8
    %q_42 = pyc.reg %clk, %rst, %q_42_d, %init : i8
    %k43 = pyc.extract %ks {lsb = 43} : i64 -> i1
    %q_43_d = pyc.wire : i8
    %q_43 = pyc.reg %clk, %rst, %q_43_d, %init : i8
    %k44 = pyc.extract %ks {lsb = 44} : i64 -> i1
    %q_44_d = pyc.wire : i8
    %q_44 = pyc.reg %clk, %rst, %q_44_d, %init : i8
    %k45 = pyc.extract %ks {lsb = 45} : i64 -> i1
    %q_45_d = pyc.wire : i8
    %q_45 = pyc.reg %clk, %rst, %q_45_d, %init : i8
    %k46 = pyc.extract %ks {lsb = 46} : i64 -> i1
    %q_46_d = pyc.wire : i8
    %q_46 = pyc.reg %clk, %rst, %q_46_d, %init : i8
    %k47 = pyc.extract %ks {lsb = 47} : i64 -> i1
    %q_47_d = pyc.wire : i8
    %q_47 = pyc.reg %clk, %rst, %q_47_d, %init : i8
    %k48 = pyc.extract %ks {lsb = 48} : i64 -> i1
    %q_48_d = pyc.wire : i8
    %q_48 = pyc.reg %clk, %rst, %q_48_d, %init : i8
    %k49 = pyc.extract %ks {lsb = 49} : i64 -> i1
    %q_49_d = pyc.wire : i8
    %q_49 = pyc.reg %clk, %rst, %q_49_d, %init : i8
    %k50 = pyc.extract %ks {lsb = 50} : i64 -> i1
    %q_50_d = pyc.wire : i8
    %q_50 = pyc.reg %clk, %rst, %q_50_d, %init : i8
    %k51 = pyc.extract %ks {lsb = 51} : i64 -> i1
    %q_51_d = pyc.wire : i8
    %q_51 = pyc.reg %clk, %rst, %q_51_d, %init : i8
    %k52 = pyc.extract %ks {lsb = 52} : i64 -> i1
    %q_52_d = pyc.wire : i8
    %q_52 = pyc.reg %clk, %rst, %q_52_d, %init : i8
    %k53 = pyc.extract %ks {lsb = 53} : i64 -> i1
    %q_53_d = pyc.wire : i8
    %q_53 = pyc.reg %clk, %rst, %q_53_d, %init : i8
    %k54 = pyc.extract %ks {lsb = 54} : i64 -> i1
    %q_54_d = pyc.wire : i8
    %q_54 = pyc.reg %clk, %rst, %q_54_d, %init : i8
    %k55 = pyc.extract %ks {lsb = 55} : i64 -> i1
    %q_55_d = pyc.wire : i8
    %q_55 = pyc.reg %clk, %rst, %q_55_d, %init : i8
    %k56 = pyc.extract %ks {lsb = 56} : i64 -> i1
    %q_56_d = pyc.wire : i8
    %q_56 = pyc.reg %clk, %rst, %q_56_d, %init : i8
    %k57 = pyc.extract %ks {lsb = 57} : i64 -> i1
    %q_57_d = pyc.wire : i8
    %q_57 = pyc.reg %clk, %rst2, %q_57_d, %init : i8
    %k58 = pyc.extract %ks {lsb = 58} : i64 -> i1
    %q_58_d = pyc.wire : i8
    %q_58 = pyc.reg %clk, %rst2, %q_58_d, %init : i8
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
    %q_port_h = pyc.mux %en, %d_port, %q_port : i1, i8, i8 -> i8
    pyc.assign %q_port_d, %q_port_h : i8
    %q_port2_h = pyc.mux %en, %d_sum, %q_port2 : i1, i8, i8 -> i8
    pyc.assign %q_port2_d, %q_port2_h : i8
    %q_p3_h = pyc.mux %en, %d_one, %q_p3 : i1, i8, i8 -> i8
    pyc.assign %q_p3_d, %q_p3_h : i8
    %q_p4_h = pyc.mux %en, %d_sum, %q_p4 : i1, i8, i8 -> i8
    pyc.assign %q_p4_d, %q_p4_h : i8
    %q_comb_h = pyc.mux %en_comb, %d_sum, %q_comb : i1, i8, i8 -> i8
    pyc.assign %q_comb_d, %q_comb_h : i8
    %q_zero_h = pyc.mux %zero1, %d_sum, %q_zero : i1, i8, i8 -> i8
    pyc.assign %q_zero_d, %q_zero_h : i8
    %q_const_h = pyc.mux %en, %c5, %q_const : i1, i8, i8 -> i8
    pyc.assign %q_const_d, %q_const_h : i8
    %q_r2_h = pyc.mux %en2, %d_port, %q_r2 : i1, i8, i8 -> i8
    pyc.assign %q_r2_d, %q_r2_h : i8
    %q_wide_h = pyc.mux %en_comb, %dw, %q_wide : i1, i70, i70 -> i70
    pyc.assign %q_wide_d, %q_wide_h : i70
    %q_phased_h = pyc.mux %qb, %a, %q_phased : i1, i8, i8 -> i8
    pyc.assign %q_phased_d, %q_phased_h : i8
    %q_0_h = pyc.mux %k0, %d_port, %q_0 : i1, i8, i8 -> i8
    pyc.assign %q_0_d, %q_0_h : i8
    %q_1_h = pyc.mux %k1, %d_port, %q_1 : i1, i8, i8 -> i8
    pyc.assign %q_1_d, %q_1_h : i8
    %q_2_h = pyc.mux %k2, %d_port, %q_2 : i1, i8, i8 -> i8
    pyc.assign %q_2_d, %q_2_h : i8
    %q_3_h = pyc.mux %k3, %d_port, %q_3 : i1, i8, i8 -> i8
    pyc.assign %q_3_d, %q_3_h : i8
    %q_4_h = pyc.mux %k4, %d_port, %q_4 : i1, i8, i8 -> i8
    pyc.assign %q_4_d, %q_4_h : i8
    %q_5_h = pyc.mux %k5, %d_port, %q_5 : i1, i8, i8 -> i8
    pyc.assign %q_5_d, %q_5_h : i8
    %q_6_h = pyc.mux %k6, %d_port, %q_6 : i1, i8, i8 -> i8
    pyc.assign %q_6_d, %q_6_h : i8
    %q_7_h = pyc.mux %k7, %d_port, %q_7 : i1, i8, i8 -> i8
    pyc.assign %q_7_d, %q_7_h : i8
    %q_8_h = pyc.mux %k8, %d_port, %q_8 : i1, i8, i8 -> i8
    pyc.assign %q_8_d, %q_8_h : i8
    %q_9_h = pyc.mux %k9, %d_port, %q_9 : i1, i8, i8 -> i8
    pyc.assign %q_9_d, %q_9_h : i8
    %q_10_h = pyc.mux %k10, %d_port, %q_10 : i1, i8, i8 -> i8
    pyc.assign %q_10_d, %q_10_h : i8
    %q_11_h = pyc.mux %k11, %d_port, %q_11 : i1, i8, i8 -> i8
    pyc.assign %q_11_d, %q_11_h : i8
    %q_12_h = pyc.mux %k12, %d_port, %q_12 : i1, i8, i8 -> i8
    pyc.assign %q_12_d, %q_12_h : i8
    %q_13_h = pyc.mux %k13, %d_port, %q_13 : i1, i8, i8 -> i8
    pyc.assign %q_13_d, %q_13_h : i8
    %q_14_h = pyc.mux %k14, %d_port, %q_14 : i1, i8, i8 -> i8
    pyc.assign %q_14_d, %q_14_h : i8
    %q_15_h = pyc.mux %k15, %d_port, %q_15 : i1, i8, i8 -> i8
    pyc.assign %q_15_d, %q_15_h : i8
    %q_16_h = pyc.mux %k16, %d_port, %q_16 : i1, i8, i8 -> i8
    pyc.assign %q_16_d, %q_16_h : i8
    %q_17_h = pyc.mux %k17, %d_port, %q_17 : i1, i8, i8 -> i8
    pyc.assign %q_17_d, %q_17_h : i8
    %q_18_h = pyc.mux %k18, %d_port, %q_18 : i1, i8, i8 -> i8
    pyc.assign %q_18_d, %q_18_h : i8
    %q_19_h = pyc.mux %k19, %d_port, %q_19 : i1, i8, i8 -> i8
    pyc.assign %q_19_d, %q_19_h : i8
    %q_20_h = pyc.mux %k20, %d_port, %q_20 : i1, i8, i8 -> i8
    pyc.assign %q_20_d, %q_20_h : i8
    %q_21_h = pyc.mux %k21, %d_port, %q_21 : i1, i8, i8 -> i8
    pyc.assign %q_21_d, %q_21_h : i8
    %q_22_h = pyc.mux %k22, %d_port, %q_22 : i1, i8, i8 -> i8
    pyc.assign %q_22_d, %q_22_h : i8
    %q_23_h = pyc.mux %k23, %d_port, %q_23 : i1, i8, i8 -> i8
    pyc.assign %q_23_d, %q_23_h : i8
    %q_24_h = pyc.mux %k24, %d_port, %q_24 : i1, i8, i8 -> i8
    pyc.assign %q_24_d, %q_24_h : i8
    %q_25_h = pyc.mux %k25, %d_port, %q_25 : i1, i8, i8 -> i8
    pyc.assign %q_25_d, %q_25_h : i8
    %q_26_h = pyc.mux %k26, %d_port, %q_26 : i1, i8, i8 -> i8
    pyc.assign %q_26_d, %q_26_h : i8
    %q_27_h = pyc.mux %k27, %d_port, %q_27 : i1, i8, i8 -> i8
    pyc.assign %q_27_d, %q_27_h : i8
    %q_28_h = pyc.mux %k28, %d_port, %q_28 : i1, i8, i8 -> i8
    pyc.assign %q_28_d, %q_28_h : i8
    %q_29_h = pyc.mux %k29, %d_port, %q_29 : i1, i8, i8 -> i8
    pyc.assign %q_29_d, %q_29_h : i8
    %q_30_h = pyc.mux %k30, %d_port, %q_30 : i1, i8, i8 -> i8
    pyc.assign %q_30_d, %q_30_h : i8
    %q_31_h = pyc.mux %k31, %d_port, %q_31 : i1, i8, i8 -> i8
    pyc.assign %q_31_d, %q_31_h : i8
    %q_32_h = pyc.mux %k32, %d_port, %q_32 : i1, i8, i8 -> i8
    pyc.assign %q_32_d, %q_32_h : i8
    %q_33_h = pyc.mux %k33, %d_port, %q_33 : i1, i8, i8 -> i8
    pyc.assign %q_33_d, %q_33_h : i8
    %q_34_h = pyc.mux %k34, %d_port, %q_34 : i1, i8, i8 -> i8
    pyc.assign %q_34_d, %q_34_h : i8
    %q_35_h = pyc.mux %k35, %d_port, %q_35 : i1, i8, i8 -> i8
    pyc.assign %q_35_d, %q_35_h : i8
    %q_36_h = pyc.mux %k36, %d_port, %q_36 : i1, i8, i8 -> i8
    pyc.assign %q_36_d, %q_36_h : i8
    %q_37_h = pyc.mux %k37, %d_port, %q_37 : i1, i8, i8 -> i8
    pyc.assign %q_37_d, %q_37_h : i8
    %q_38_h = pyc.mux %k38, %d_port, %q_38 : i1, i8, i8 -> i8
    pyc.assign %q_38_d, %q_38_h : i8
    %q_39_h = pyc.mux %k39, %d_port, %q_39 : i1, i8, i8 -> i8
    pyc.assign %q_39_d, %q_39_h : i8
    %q_40_h = pyc.mux %k40, %d_port, %q_40 : i1, i8, i8 -> i8
    pyc.assign %q_40_d, %q_40_h : i8
    %q_41_h = pyc.mux %k41, %d_port, %q_41 : i1, i8, i8 -> i8
    pyc.assign %q_41_d, %q_41_h : i8
    %q_42_h = pyc.mux %k42, %d_port, %q_42 : i1, i8, i8 -> i8
    pyc.assign %q_42_d, %q_42_h : i8
    %q_43_h = pyc.mux %k43, %d_port, %q_43 : i1, i8, i8 -> i8
    pyc.assign %q_43_d, %q_43_h : i8
    %q_44_h = pyc.mux %k44, %d_port, %q_44 : i1, i8, i8 -> i8
    pyc.assign %q_44_d, %q_44_h : i8
    %q_45_h = pyc.mux %k45, %d_port, %q_45 : i1, i8, i8 -> i8
    pyc.assign %q_45_d, %q_45_h : i8
    %q_46_h = pyc.mux %k46, %d_port, %q_46 : i1, i8, i8 -> i8
    pyc.assign %q_46_d, %q_46_h : i8
    %q_47_h = pyc.mux %k47, %d_port, %q_47 : i1, i8, i8 -> i8
    pyc.assign %q_47_d, %q_47_h : i8
    %q_48_h = pyc.mux %k48, %d_port, %q_48 : i1, i8, i8 -> i8
    pyc.assign %q_48_d, %q_48_h : i8
    %q_49_h = pyc.mux %k49, %d_port, %q_49 : i1, i8, i8 -> i8
    pyc.assign %q_49_d, %q_49_h : i8
    %q_50_h = pyc.mux %k50, %d_port, %q_50 : i1, i8, i8 -> i8
    pyc.assign %q_50_d, %q_50_h : i8
    %q_51_h = pyc.mux %k51, %d_port, %q_51 : i1, i8, i8 -> i8
    pyc.assign %q_51_d, %q_51_h : i8
    %q_52_h = pyc.mux %k52, %d_port, %q_52 : i1, i8, i8 -> i8
    pyc.assign %q_52_d, %q_52_h : i8
    %q_53_h = pyc.mux %k53, %d_port, %q_53 : i1, i8, i8 -> i8
    pyc.assign %q_53_d, %q_53_h : i8
    %q_54_h = pyc.mux %k54, %d_port, %q_54 : i1, i8, i8 -> i8
    pyc.assign %q_54_d, %q_54_h : i8
    %q_55_h = pyc.mux %k55, %d_port, %q_55 : i1, i8, i8 -> i8
    pyc.assign %q_55_d, %q_55_h : i8
    %q_56_h = pyc.mux %k56, %d_port, %q_56 : i1, i8, i8 -> i8
    pyc.assign %q_56_d, %q_56_h : i8
    %q_57_h = pyc.mux %k57, %d_port, %q_57 : i1, i8, i8 -> i8
    pyc.assign %q_57_d, %q_57_h : i8
    %q_58_h = pyc.mux %k58, %d_port, %q_58 : i1, i8, i8 -> i8
    pyc.assign %q_58_d, %q_58_h : i8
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
