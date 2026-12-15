; SPDX-License-Identifier: BSD-2-Clause-Patent
; A840 zero-copy GPU compute kernel: bi-planar YCbCr (420v / 420f / P010) -> RGBA8_UNORM.
; Matches nm_v2_ycbcr_to_rgba8 fixed-point math bit-for-bit across BT.601/BT.709/BT.2020
; and Full/Video ranges. Uses strictly 32-bit aligned device loads/stores so arbitrary
; plane offsets and row strides work safely on Adreno Gen8 without sub-dword ldg issues.
;
; Equivalent Metal signature:
;   kernel void nm_ycbcr_to_rgba8(
;       device const uint *src [[buffer(0)]],
;       device uint       *dst [[buffer(1)]],
;       constant uint     *p   [[buffer(2)]],
;       uint2 gid [[thread_position_in_grid]])
;
; Uniform layout p[0..15] (64 bytes):
;   p[0]  = width        p[1]  = height
;   p[2]  = y_off        p[3]  = y_bpr
;   p[4]  = uv_off       p[5]  = uv_bpr
;   p[6]  = dst_bpr      p[7]  = flags (bit 0 = isP010)
;   p[8]  = cY           p[9]  = yOff
;   p[10] = cRv          p[11] = cGu
;   p[12] = cGv          p[13] = cBu
;   p[14] = y_height     p[15] = uv_height

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-ios27.0.0"

define void @nm_ycbcr_to_rgba8(
    ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src,
    ptr addrspace(1) noundef "air-buffer-no-alias" %dst,
    ptr addrspace(2) noundef readonly align 16 dereferenceable(64) "air-buffer-no-alias" %p,
    <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %h = load i32, ptr addrspace(2) %p1, align 4
  %x = extractelement <2 x i32> %gid, i64 0
  %y = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %p2 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %y_off = load i32, ptr addrspace(2) %p2, align 8
  %p3 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %y_bpr = load i32, ptr addrspace(2) %p3, align 4
  %p4 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 4
  %uv_off = load i32, ptr addrspace(2) %p4, align 16
  %p5 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 5
  %uv_bpr = load i32, ptr addrspace(2) %p5, align 4
  %p6 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 6
  %dst_bpr = load i32, ptr addrspace(2) %p6, align 8
  %p7 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 7
  %flags = load i32, ptr addrspace(2) %p7, align 4
  %p8 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 8
  %cY = load i32, ptr addrspace(2) %p8, align 16
  %p9 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 9
  %yOff = load i32, ptr addrspace(2) %p9, align 4
  %p10 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 10
  %cRv = load i32, ptr addrspace(2) %p10, align 8
  %p11 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 11
  %cGu = load i32, ptr addrspace(2) %p11, align 4
  %p12 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 12
  %cGv = load i32, ptr addrspace(2) %p12, align 16
  %p13 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 13
  %cBu = load i32, ptr addrspace(2) %p13, align 4
  %p14 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 14
  %y_h = load i32, ptr addrspace(2) %p14, align 8
  %p15 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 15
  %uv_h = load i32, ptr addrspace(2) %p15, align 4

  ; Clamp y_row < y_h and uv_row < uv_h
  %y_max = sub i32 %y_h, 1
  %y_gt = icmp ugt i32 %y, %y_max
  %yr = select i1 %y_gt, i32 %y_max, i32 %y

  %uvy_raw = lshr i32 %y, 1
  %uv_max = sub i32 %uv_h, 1
  %uv_gt = icmp ugt i32 %uvy_raw, %uv_max
  %uvr = select i1 %uv_gt, i32 %uv_max, i32 %uvy_raw

  %is_p010_bit = and i32 %flags, 1
  %is_p010 = icmp ne i32 %is_p010_bit, 0
  br i1 %is_p010, label %load_p010, label %load_nv12

load_nv12:
  ; Y byte address = y_off + yr * y_bpr + x
  %yr_n64 = zext i32 %yr to i64
  %ybpr_n64 = zext i32 %y_bpr to i64
  %yoff_n64 = zext i32 %y_off to i64
  %x_n64 = zext i32 %x to i64
  %ymul_n = mul i64 %yr_n64, %ybpr_n64
  %yrow_n = add i64 %yoff_n64, %ymul_n
  %ybyte_n = add i64 %yrow_n, %x_n64
  %yword_idx_n = lshr i64 %ybyte_n, 2
  %yp_n = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %yword_idx_n
  %yw_n = load i32, ptr addrspace(1) %yp_n, align 4
  %ybyte_lo_n = trunc i64 %ybyte_n to i32
  %ysh_n = shl i32 %ybyte_lo_n, 3
  %ysh_m_n = and i32 %ysh_n, 24
  %y_shifted_n = lshr i32 %yw_n, %ysh_m_n
  %Y_nv12 = and i32 %y_shifted_n, 255

  ; UV byte address = uv_off + uvr * uv_bpr + (x & ~1)
  %uvr_n64 = zext i32 %uvr to i64
  %uvbpr_n64 = zext i32 %uv_bpr to i64
  %uvoff_n64 = zext i32 %uv_off to i64
  %x_even_n = and i32 %x, -2
  %xe_n64 = zext i32 %x_even_n to i64
  %uvmul_n = mul i64 %uvr_n64, %uvbpr_n64
  %uvrow_n = add i64 %uvoff_n64, %uvmul_n
  %uvbyte_n = add i64 %uvrow_n, %xe_n64
  ; Load Cb at uvbyte_n and Cr at uvbyte_n+1 using safe 32-bit aligned loads
  %cb_widx_n = lshr i64 %uvbyte_n, 2
  %cbp_n = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cb_widx_n
  %cbw_n = load i32, ptr addrspace(1) %cbp_n, align 4
  %cb_lo_n = trunc i64 %uvbyte_n to i32
  %cb_sh_n = shl i32 %cb_lo_n, 3
  %cb_shm_n = and i32 %cb_sh_n, 24
  %cb_s_n = lshr i32 %cbw_n, %cb_shm_n
  %Cb_nv12 = and i32 %cb_s_n, 255

  %crbyte_n = add i64 %uvbyte_n, 1
  %cr_widx_n = lshr i64 %crbyte_n, 2
  %crp_n = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cr_widx_n
  %crw_n = load i32, ptr addrspace(1) %crp_n, align 4
  %cr_lo_n = trunc i64 %crbyte_n to i32
  %cr_sh_n = shl i32 %cr_lo_n, 3
  %cr_shm_n = and i32 %cr_sh_n, 24
  %cr_s_n = lshr i32 %crw_n, %cr_shm_n
  %Cr_nv12 = and i32 %cr_s_n, 255
  br label %convert

load_p010:
  ; P010: Y is uint16 (high 8 bits at byte+1), byte address = y_off + yr * y_bpr + x*2
  %yr_p64 = zext i32 %yr to i64
  %ybpr_p64 = zext i32 %y_bpr to i64
  %yoff_p64 = zext i32 %y_off to i64
  %x_p64 = zext i32 %x to i64
  %x2_p64 = shl i64 %x_p64, 1
  %ymul_p = mul i64 %yr_p64, %ybpr_p64
  %yrow_p = add i64 %yoff_p64, %ymul_p
  %ybyte_hi_p = add i64 %yrow_p, %x2_p64
  %ybyte_msb_p = add i64 %ybyte_hi_p, 1
  %ywidx_p = lshr i64 %ybyte_msb_p, 2
  %yp_p = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %ywidx_p
  %yw_p = load i32, ptr addrspace(1) %yp_p, align 4
  %ylo_p = trunc i64 %ybyte_msb_p to i32
  %ysh_p = shl i32 %ylo_p, 3
  %yshm_p = and i32 %ysh_p, 24
  %ys_p = lshr i32 %yw_p, %yshm_p
  %Y_p010 = and i32 %ys_p, 255

  ; P010 UV: pairs of uint16 (Cb, Cr) at uv_off + uvr * uv_bpr + (x & ~1)*2
  %uvr_p64 = zext i32 %uvr to i64
  %uvbpr_p64 = zext i32 %uv_bpr to i64
  %uvoff_p64 = zext i32 %uv_off to i64
  %xe_p = and i32 %x, -2
  %xe_p64 = zext i32 %xe_p to i64
  %xe2_p64 = shl i64 %xe_p64, 1
  %uvmul_p = mul i64 %uvr_p64, %uvbpr_p64
  %uvrow_p = add i64 %uvoff_p64, %uvmul_p
  %uvbyte_p = add i64 %uvrow_p, %xe2_p64
  %cb_msb_p = add i64 %uvbyte_p, 1
  %cb_widx_p = lshr i64 %cb_msb_p, 2
  %cbp_p = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cb_widx_p
  %cbw_p = load i32, ptr addrspace(1) %cbp_p, align 4
  %cblo_p = trunc i64 %cb_msb_p to i32
  %cbsh_p = shl i32 %cblo_p, 3
  %cbshm_p = and i32 %cbsh_p, 24
  %cbs_p = lshr i32 %cbw_p, %cbshm_p
  %Cb_p010 = and i32 %cbs_p, 255

  %cr_msb_p = add i64 %uvbyte_p, 3
  %cr_widx_p = lshr i64 %cr_msb_p, 2
  %crp_p = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cr_widx_p
  %crw_p = load i32, ptr addrspace(1) %crp_p, align 4
  %crlo_p = trunc i64 %cr_msb_p to i32
  %crsh_p = shl i32 %crlo_p, 3
  %crshm_p = and i32 %crsh_p, 24
  %crs_p = lshr i32 %crw_p, %crshm_p
  %Cr_p010 = and i32 %crs_p, 255
  br label %convert

convert:
  %Yv = phi i32 [ %Y_nv12, %load_nv12 ], [ %Y_p010, %load_p010 ]
  %Cbv = phi i32 [ %Cb_nv12, %load_nv12 ], [ %Cb_p010, %load_p010 ]
  %Crv = phi i32 [ %Cr_nv12, %load_nv12 ], [ %Cr_p010, %load_p010 ]

  %y_adj = sub i32 %Yv, %yOff
  %y_pos_cmp = icmp sgt i32 %y_adj, 0
  %y_clamped = select i1 %y_pos_cmp, i32 %y_adj, i32 0
  %y_term = mul i32 %y_clamped, %cY
  %y_base = add i32 %y_term, 128

  %u = sub i32 %Cbv, 128
  %v = sub i32 %Crv, 128

  ; R = clamp((y_base + cRv * v) >> 8, 0, 255)
  %rv = mul i32 %cRv, %v
  %r_raw = add i32 %y_base, %rv
  %r_sh = ashr i32 %r_raw, 8
  %r_lo = icmp slt i32 %r_sh, 0
  %r_c0 = select i1 %r_lo, i32 0, i32 %r_sh
  %r_hi = icmp sgt i32 %r_c0, 255
  %R = select i1 %r_hi, i32 255, i32 %r_c0

  ; G = clamp((y_base - cGu * u - cGv * v) >> 8, 0, 255)
  %gu = mul i32 %cGu, %u
  %gv = mul i32 %cGv, %v
  %g_t1 = sub i32 %y_base, %gu
  %g_raw = sub i32 %g_t1, %gv
  %g_sh = ashr i32 %g_raw, 8
  %g_lo = icmp slt i32 %g_sh, 0
  %g_c0 = select i1 %g_lo, i32 0, i32 %g_sh
  %g_hi = icmp sgt i32 %g_c0, 255
  %G = select i1 %g_hi, i32 255, i32 %g_c0

  ; B = clamp((y_base + cBu * u) >> 8, 0, 255)
  %bu = mul i32 %cBu, %u
  %b_raw = add i32 %y_base, %bu
  %b_sh = ashr i32 %b_raw, 8
  %b_lo = icmp slt i32 %b_sh, 0
  %b_c0 = select i1 %b_lo, i32 0, i32 %b_sh
  %b_hi = icmp sgt i32 %b_c0, 255
  %B = select i1 %b_hi, i32 255, i32 %b_c0

  ; Pack RGBA8 little-endian: R | (G << 8) | (B << 16) | 0xFF000000
  %g8 = shl i32 %G, 8
  %b16 = shl i32 %B, 16
  %rg = or i32 %R, %g8
  %rgb = or i32 %rg, %b16
  %px = or i32 %rgb, -16777216

  ; Store at dst[(y * (dst_bpr >> 2)) + x]
  %dst_wpr = lshr i32 %dst_bpr, 2
  %y_d64 = zext i32 %y to i64
  %dwpr64 = zext i32 %dst_wpr to i64
  %x_d64 = zext i32 %x to i64
  %drow = mul i64 %y_d64, %dwpr64
  %di = add i64 %drow, %x_d64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di
  store i32 %px, ptr addrspace(1) %dp, align 4
  br label %done

done:
  ret void
}

attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.kernel = !{!9}
!air.compile_options = !{!16, !17}
!llvm.ident = !{!18}
!air.version = !{!19}
!air.language_version = !{!20}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 0]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{ptr @nm_ycbcr_to_rgba8, !10, !11}
!10 = !{}
!11 = !{!12, !13, !14, !15}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!14 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 64, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p"}
!15 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!16 = !{!"air.compile.denorms_disable"}
!17 = !{!"air.compile.fast_math_enable"}
!18 = !{!"Apple metal version 32023.921 (metalfe-32023.921.6)"}
!19 = !{i32 2, i32 8, i32 0}
!20 = !{!"Metal", i32 4, i32 0, i32 0}
