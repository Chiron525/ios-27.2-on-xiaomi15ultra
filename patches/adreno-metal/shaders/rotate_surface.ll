; SPDX-License-Identifier: MIT
; GPU rotation compute kernel for rotated framebuffer-only IOSurfaces (iOS 26 QuartzCore landscape rotation).
;   kernel void rotate_surface(device const uint *src [[buffer(0)]], device uint *dst [[buffer(1)]],
;                              constant uint *p [[buffer(2)]], uint2 gid [[thread_position_in_grid]])
; p[0..8]: width, height, logical_stride_words, stored_stride_words, rotation (1..4), dir (0=store, 1=load),
;          words_per_texel (1 or 2), plane_offset_words.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define void @rotate_surface(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src, ptr addrspace(1) noundef "air-buffer-no-alias" %dst, ptr addrspace(2) noundef readonly align 4 dereferenceable(32) "air-buffer-no-alias" %p, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p, align 4
  %ph = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %h = load i32, ptr addrspace(2) %ph, align 4
  %pls = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %lstride = load i32, ptr addrspace(2) %pls, align 4
  %pss = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %sstride = load i32, ptr addrspace(2) %pss, align 4
  %prot = getelementptr inbounds i32, ptr addrspace(2) %p, i64 4
  %rot = load i32, ptr addrspace(2) %prot, align 4
  %pdir = getelementptr inbounds i32, ptr addrspace(2) %p, i64 5
  %dir = load i32, ptr addrspace(2) %pdir, align 4
  %pwpt = getelementptr inbounds i32, ptr addrspace(2) %p, i64 6
  %wpt = load i32, ptr addrspace(2) %pwpt, align 4
  %poff = getelementptr inbounds i32, ptr addrspace(2) %p, i64 7
  %poff_w = load i32, ptr addrspace(2) %poff, align 4
  %x = extractelement <2 x i32> %gid, i64 0
  %y = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %wm1 = add i32 %w, -1
  %hm1 = add i32 %h, -1
  %wm1_x = sub i32 %wm1, %x
  %hm1_y = sub i32 %hm1, %y
  %is_r1 = icmp eq i32 %rot, 1
  %is_r2 = icmp eq i32 %rot, 2
  %is_r3 = icmp eq i32 %rot, 3
  %is_load = icmp ne i32 %dir, 0
  %sx_4 = select i1 %is_load, i32 %y, i32 %hm1_y
  %sx_3 = select i1 %is_r3, i32 %y, i32 %sx_4
  %sx_2 = select i1 %is_r2, i32 %wm1_x, i32 %sx_3
  %sx = select i1 %is_r1, i32 %hm1_y, i32 %sx_2
  %sy_3 = select i1 %is_r3, i32 %wm1_x, i32 %x
  %sy_2 = select i1 %is_r2, i32 %hm1_y, i32 %sy_3
  %sy = select i1 %is_r1, i32 %x, i32 %sy_2
  %x64 = zext i32 %x to i64
  %y64 = zext i32 %y to i64
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %ls64 = zext i32 %lstride to i64
  %ss64 = zext i32 %sstride to i64
  %wpt64 = zext i32 %wpt to i64
  %poff64 = zext i32 %poff_w to i64
  %lrow = mul i64 %y64, %ls64
  %lx = mul i64 %x64, %wpt64
  %lidx = add i64 %lrow, %lx
  %srow = mul i64 %sy64, %ss64
  %sxw = mul i64 %sx64, %wpt64
  %srel = add i64 %srow, %sxw
  %sidx = add i64 %poff64, %srel
  %ridx = select i1 %is_load, i64 %sidx, i64 %lidx
  %widx = select i1 %is_load, i64 %lidx, i64 %sidx
  %sp0 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %ridx
  %v0 = load i32, ptr addrspace(1) %sp0, align 4
  %dp0 = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %widx
  store i32 %v0, ptr addrspace(1) %dp0, align 4
  %has2 = icmp ugt i32 %wpt, 1
  br i1 %has2, label %word1, label %done

word1:
  %ridx1 = add i64 %ridx, 1
  %widx1 = add i64 %widx, 1
  %sp1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %ridx1
  %v1 = load i32, ptr addrspace(1) %sp1, align 4
  %dp1 = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %widx1
  store i32 %v1, ptr addrspace(1) %dp1, align 4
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
!9 = !{ptr @rotate_surface, !10, !11}
!10 = !{}
!11 = !{!12, !13, !14, !15}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!14 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
!15 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!16 = !{!"air.compile.denorms_disable"}
!17 = !{!"air.compile.fast_math_enable"}
!18 = !{!"Apple metal version 32023.921 (metalfe-32023.921.6)"}
!19 = !{i32 2, i32 8, i32 0}
!20 = !{!"Metal", i32 4, i32 0, i32 0}
