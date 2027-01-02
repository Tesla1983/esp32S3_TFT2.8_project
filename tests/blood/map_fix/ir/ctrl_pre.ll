; std.Map 控制掩码原语 IR 片段（源自构建产物 0029-shard_std_11.ll 的 ctrl_* define 块）
; Blood 0.0.28 (#905363dd) wasm32 IR, Blood 侧 -mno-simd128。仅额外保留 attributes 组。
source_filename = "blood"
target datalayout = "e-m:e-p:32:32-p10:8:8-p20:8:8-i64:64-i128:128-n32:64-S128-ni:1:10:20"
target triple = "wasm32-unknown-unknown"
declare void @__blood_trap_bounds_check_id(i32, i32) #1

define hidden fastcc noundef i32 @blood$std.ctrl_deleted16$e50a089fb6875480fe0303e66c9218e3(ptr noalias nonnull readonly nocapture align 16 dereferenceable(16) %arg_0) alwaysinline nofree nosync memory(argmem: read) willreturn mustprogress #0 {
entry_alloca:
  %areg_1 = alloca [1 x <16 x i8>], align 16
  %areg_3 = alloca [16 x i8], align 1
  br label %bb_0
bb_0:
  %lns_i_0 = insertelement <16 x i8> poison, i8 254, i32 0
  %lns_v_0 = shufflevector <16 x i8> %lns_i_0, <16 x i8> poison, <16 x i32> zeroinitializer
  store <16 x i8> %lns_v_0, ptr %areg_1, align 16
  %lnv_1 = load <16 x i8>, ptr %arg_0, align 16
  %lnv_2 = load <16 x i8>, ptr %areg_1, align 16
  %lnb_c_3 = icmp eq <16 x i8> %lnv_1, %lnv_2
  %lnb_z_3 = zext <16 x i1> %lnb_c_3 to <16 x i8>
  %rl_3_0_3 = select i1 true, <16 x i8> %lnb_z_3, <16 x i8> %lnb_z_3
  store <16 x i8> %rl_3_0_3, ptr %areg_3, align 1
  %lmm_b_4 = trunc <16 x i8> %rl_3_0_3 to <16 x i1>
  %lmm_i_4 = bitcast <16 x i1> %lmm_b_4 to i16
  %r_4 = zext i16 %lmm_i_4 to i32
  ret i32 %r_4
}

define hidden fastcc noundef i32 @blood$std.ctrl_empty16$f09ce8cb9cf485174e26316649c31c75(ptr noalias nonnull readonly nocapture align 16 dereferenceable(16) %arg_0) alwaysinline nofree nosync memory(argmem: read) willreturn mustprogress #0 {
entry_alloca:
  %areg_1 = alloca [1 x <16 x i8>], align 16
  %areg_3 = alloca [16 x i8], align 1
  br label %bb_0
bb_0:
  %lns_i_0 = insertelement <16 x i8> poison, i8 128, i32 0
  %lns_v_0 = shufflevector <16 x i8> %lns_i_0, <16 x i8> poison, <16 x i32> zeroinitializer
  store <16 x i8> %lns_v_0, ptr %areg_1, align 16
  %lnv_1 = load <16 x i8>, ptr %arg_0, align 16
  %lnv_2 = load <16 x i8>, ptr %areg_1, align 16
  %lnb_c_3 = icmp eq <16 x i8> %lnv_1, %lnv_2
  %lnb_z_3 = zext <16 x i1> %lnb_c_3 to <16 x i8>
  %rl_3_0_3 = select i1 true, <16 x i8> %lnb_z_3, <16 x i8> %lnb_z_3
  store <16 x i8> %rl_3_0_3, ptr %areg_3, align 1
  %lmm_b_4 = trunc <16 x i8> %rl_3_0_3 to <16 x i1>
  %lmm_i_4 = bitcast <16 x i1> %lmm_b_4 to i16
  %r_4 = zext i16 %lmm_i_4 to i32
  ret i32 %r_4
}

define hidden fastcc void @blood$std.ctrl_load16$704fcfa85943961cfd44de539a62469c(ptr noalias nonnull sret([1 x <16 x i8>]) align 16 dereferenceable(16) %__sret, ptr noalias nonnull readonly nocapture align 8 dereferenceable(24) %arg_0, i64 noundef %arg_1) alwaysinline align 64 #0 {
entry_alloca:
  %slot_1 = alloca i64, align 8
  %slot_2 = alloca i64, align 8
  %slot_3 = alloca i64, align 8
  %slot_4 = alloca i64, align 8
  %slot_5 = alloca i64, align 8
  %slot_6 = alloca [16 x i8], align 1
  %slot_7 = alloca { ptr, i64 }, align 8
  %slot_8 = alloca { ptr, i64 }, align 8
  %slot_9 = alloca {}, align 1
  %areg_24 = alloca [16 x i8], align 1
  store i64 %arg_1, ptr %slot_1, align 8
  br label %bb_0
bb_0:
  %r_1.lp = getelementptr inbounds { ptr, i64, i64 }, ptr %arg_0, i64 0, i32 1
  %r_1 = load i64, ptr %r_1.lp, align 8, !range !{i64 0, i64 281474976710656}, !noundef !{}
  store i64 %r_1, ptr %slot_2, align 8
  %r_3 = load i64, ptr %slot_2, align 8
  %r_4 = icmp ult i64 %r_3, 2
  br i1 %r_4, label %bb_2, label %bb_3
bb_1:
  br label %bb_4
bb_2:
  %lns_i_0 = insertelement <16 x i8> poison, i8 128, i32 0
  %lns_v_0 = shufflevector <16 x i8> %lns_i_0, <16 x i8> poison, <16 x i32> zeroinitializer
  store <16 x i8> %lns_v_0, ptr %__sret, align 16
  ret void
bb_3:
  br label %bb_1
bb_4:
  %r_10 = load i64, ptr %slot_2, align 8
  %r_11 = sub nuw i64 %r_10, 2
  %r_12 = load i64, ptr %slot_1, align 8
  %r_13 = and i64 %r_12, %r_11
  store i64 %r_13, ptr %slot_3, align 8
  %r_15 = load i64, ptr %slot_3, align 8
  %bg1_h = load ptr, ptr %arg_0, align 8
  %bg1_lp = getelementptr inbounds { ptr, i64, i64 }, ptr %arg_0, i64 0, i32 1
  %bg1_l = load i64, ptr %bg1_lp, align 8, !range !{i64 0, i64 281474976710656}, !noundef !{}
  %bgepi_1 = trunc i64 %r_15 to i32
  %bgep_1 = getelementptr i64, ptr %bg1_h, i32 %bgepi_1
  %r_16 = load i64, ptr %bgep_1, align 8
  store i64 %r_16, ptr %slot_4, align 8
  %r_18 = load i64, ptr %slot_3, align 8
  %r_19 = add nuw i64 %r_18, 1
  %bg2_h = load ptr, ptr %arg_0, align 8
  %bg2_lp = getelementptr inbounds { ptr, i64, i64 }, ptr %arg_0, i64 0, i32 1
  %bg2_l = load i64, ptr %bg2_lp, align 8, !range !{i64 0, i64 281474976710656}, !noundef !{}
  %bgepi_2 = trunc i64 %r_19 to i32
  %bgep_2 = getelementptr i64, ptr %bg2_h, i32 %bgepi_2
  %r_21 = load i64, ptr %bgep_2, align 8
  store i64 %r_21, ptr %slot_5, align 8
  %r_49 = icmp eq i64 16, 16
  br label %bb_5
bb_5:
  br label %arr_pre_3
arr_pre_3:
  br label %arr_hdr_3
arr_hdr_3:
  %ari_3 = phi i32 [ 0, %arr_pre_3 ], [ %arn_3, %arr_latch_3 ]
  %arc_3 = icmp ult i32 %ari_3, 16
  br i1 %arc_3, label %arr_body_3, label %arr_done_3
arr_body_3:
  %arp_3 = getelementptr [16 x i8], ptr %areg_24, i32 0, i32 %ari_3
  store i8 0, ptr %arp_3, align 1
  br label %arr_latch_3
arr_latch_3:
  %arn_3 = add nuw i32 %ari_3, 1
  br label %arr_hdr_3
arr_done_3:
  call void @llvm.memcpy.p0.p0.i64(ptr nonnull align 1 %slot_6, ptr nonnull align 1 %areg_24, i64 16, i1 false)
  %bslepi_4 = trunc i64 0 to i32
  %bslep_4 = getelementptr i8, ptr %slot_6, i32 %bslepi_4
  %bslres_l_4 = sub i64 16, 0
  %bslv0_4 = insertvalue { ptr, i64 } poison, ptr %bslep_4, 0
  %r_28 = insertvalue { ptr, i64 } %bslv0_4, i64 %bslres_l_4, 1
  store { ptr, i64 } %r_28, ptr %slot_7, align 8
  %r_31 = load i64, ptr %slot_4, align 8
  %cslp_6 = load ptr, ptr %slot_7, align 4
  %csllp_6 = getelementptr inbounds { ptr, i64 }, ptr %slot_7, i32 0, i32 1
  %csll_6 = load i64, ptr %csllp_6, align 8, !range !{i64 0, i64 4294967296}
  %stpi_5 = trunc i64 0 to i32
  %stp_5 = getelementptr i8, ptr %cslp_6, i32 %stpi_5
  store i64 %r_31, ptr %stp_5, align 1
  %bslepi_7 = trunc i64 0 to i32
  %bslep_7 = getelementptr i8, ptr %slot_6, i32 %bslepi_7
  %bslres_l_7 = sub i64 16, 0
  %bslv0_7 = insertvalue { ptr, i64 } poison, ptr %bslep_7, 0
  %r_36 = insertvalue { ptr, i64 } %bslv0_7, i64 %bslres_l_7, 1
  store { ptr, i64 } %r_36, ptr %slot_8, align 8
  %r_39 = load i64, ptr %slot_5, align 8
  %cslp_9 = load ptr, ptr %slot_8, align 4
  %csllp_9 = getelementptr inbounds { ptr, i64 }, ptr %slot_8, i32 0, i32 1
  %csll_9 = load i64, ptr %csllp_9, align 8, !range !{i64 0, i64 4294967296}
  %stpi_8 = trunc i64 8 to i32
  %stp_8 = getelementptr i8, ptr %cslp_9, i32 %stpi_8
  store i64 %r_39, ptr %stp_8, align 1
  %bslepi_10 = trunc i64 0 to i32
  %bslep_10 = getelementptr i8, ptr %slot_6, i32 %bslepi_10
  %bslres_l_10 = sub i64 16, 0
  %bslv0_10 = insertvalue { ptr, i64 } poison, ptr %bslep_10, 0
  %r_44 = insertvalue { ptr, i64 } %bslv0_10, i64 %bslres_l_10, 1
  %lld_p0_11 = extractvalue { ptr, i64 } %r_44, 0
  %lld_pi_11 = trunc i64 0 to i32
  %lld_p_11 = getelementptr i8, ptr %lld_p0_11, i32 %lld_pi_11
  %lld_v_11 = load <16 x i8>, ptr %lld_p_11, align 1
  %rl_46_5_24 = select i1 true, <16 x i8> %lld_v_11, <16 x i8> %lld_v_11
  store <16 x i8> %rl_46_5_24, ptr %__sret, align 16
  ret void
bb_6:
  call void @__blood_trap_bounds_check_id(i32 412483415, i32 29) #1
  unreachable
}

define hidden fastcc noundef i32 @blood$std.ctrl_match16$ef1e3600dc1bffdd0384a61ce27d6252(ptr noalias nonnull readonly nocapture align 16 dereferenceable(16) %arg_0, i8 noundef %arg_1) alwaysinline nofree nosync memory(argmem: read) willreturn mustprogress #0 {
entry_alloca:
  %slot_1 = alloca i8, align 1
  %areg_1 = alloca [1 x <16 x i8>], align 16
  %areg_3 = alloca [16 x i8], align 1
  store i8 %arg_1, ptr %slot_1, align 1
  br label %bb_0
bb_0:
  %r_0 = load i8, ptr %slot_1, align 1
  %lns_i_0 = insertelement <16 x i8> poison, i8 %r_0, i32 0
  %lns_v_0 = shufflevector <16 x i8> %lns_i_0, <16 x i8> poison, <16 x i32> zeroinitializer
  store <16 x i8> %lns_v_0, ptr %areg_1, align 16
  %lnv_1 = load <16 x i8>, ptr %arg_0, align 16
  %lnv_2 = load <16 x i8>, ptr %areg_1, align 16
  %lnb_c_3 = icmp eq <16 x i8> %lnv_1, %lnv_2
  %lnb_z_3 = zext <16 x i1> %lnb_c_3 to <16 x i8>
  %rl_3_0_3 = select i1 true, <16 x i8> %lnb_z_3, <16 x i8> %lnb_z_3
  store <16 x i8> %rl_3_0_3, ptr %areg_3, align 1
  %lmm_b_4 = trunc <16 x i8> %rl_3_0_3 to <16 x i1>
  %lmm_i_4 = bitcast <16 x i1> %lmm_b_4 to i16
  %r_4 = zext i16 %lmm_i_4 to i32
  ret i32 %r_4
}

attributes #0 = { nounwind "frame-pointer"="non-leaf" "less-precise-fpmad"="false" "no-infs-fp-math"="false" "no-nans-fp-math"="false" "unsafe-fp-math"="false" "target-cpu"="generic" "target-features"="-simd128,+bulk-memory,+mutable-globals,+sign-ext,+nontrapping-fptoint" }
attributes #1 = { cold noreturn nounwind }
