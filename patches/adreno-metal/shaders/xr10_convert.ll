target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%struct._texture_2d_t = type opaque

define void @xr10_decode(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src, ptr addrspace(1) noundef "air-buffer-no-alias" %dst, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %x = extractelement <2 x i32> %gid, i32 0
  %y = extractelement <2 x i32> %gid, i32 1
  %width = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr i32, ptr addrspace(2) %p, i64 1
  %height = load i32, ptr addrspace(2) %p1, align 4
  %inX = icmp ult i32 %x, %width
  %inY = icmp ult i32 %y, %height
  %inside = and i1 %inX, %inY
  br i1 %inside, label %convert, label %done

convert:
  %p2 = getelementptr i32, ptr addrspace(2) %p, i64 2
  %ss = load i32, ptr addrspace(2) %p2, align 8
  %p3 = getelementptr i32, ptr addrspace(2) %p, i64 3
  %ds = load i32, ptr addrspace(2) %p3, align 4
  %x64 = zext i32 %x to i64
  %y64 = zext i32 %y to i64
  %ss64 = zext i32 %ss to i64
  %ds64 = zext i32 %ds to i64
  %srcRow = mul nuw i64 %y64, %ss64
  %dstRow = mul nuw i64 %y64, %ds64
  %si = add nuw i64 %srcRow, %x64
  %di = add nuw i64 %dstRow, %x64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di
  %w = load i32, ptr addrspace(1) %sp, align 4
  %gBits = lshr i32 %w, 10
  %rBits = lshr i32 %w, 20
  %bRaw = and i32 %w, 1023
  %gRaw = and i32 %gBits, 1023
  %rRaw = and i32 %rBits, 1023
  %bSub = sub nsw i32 %bRaw, 383
  %gSub = sub nsw i32 %gRaw, 383
  %rSub = sub nsw i32 %rRaw, 383
  %bSh = ashr i32 %bSub, 1
  %gSh = ashr i32 %gSub, 1
  %rSh = ashr i32 %rSub, 1
  %bBelow = icmp slt i32 %bSh, 0
  %gBelow = icmp slt i32 %gSh, 0
  %rBelow = icmp slt i32 %rSh, 0
  %bLo = select i1 %bBelow, i32 0, i32 %bSh
  %gLo = select i1 %gBelow, i32 0, i32 %gSh
  %rLo = select i1 %rBelow, i32 0, i32 %rSh
  %bAbove = icmp sgt i32 %bLo, 255
  %gAbove = icmp sgt i32 %gLo, 255
  %rAbove = icmp sgt i32 %rLo, 255
  %bCl = select i1 %bAbove, i32 255, i32 %bLo
  %gCl = select i1 %gAbove, i32 255, i32 %gLo
  %rCl = select i1 %rAbove, i32 255, i32 %rLo
  %g8 = shl i32 %gCl, 8
  %r16 = shl i32 %rCl, 16
  %bg = or i32 %bCl, %g8
  %bgr = or i32 %bg, %r16
  %px = or i32 %bgr, -16777216
  store i32 %px, ptr addrspace(1) %dp, align 4
  br label %done

done:
  ret void
}

define void @xr10_encode(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src, ptr addrspace(1) noundef "air-buffer-no-alias" %dst, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %x = extractelement <2 x i32> %gid, i32 0
  %y = extractelement <2 x i32> %gid, i32 1
  %width = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr i32, ptr addrspace(2) %p, i64 1
  %height = load i32, ptr addrspace(2) %p1, align 4
  %inX = icmp ult i32 %x, %width
  %inY = icmp ult i32 %y, %height
  %inside = and i1 %inX, %inY
  br i1 %inside, label %convert, label %done

convert:
  %p2 = getelementptr i32, ptr addrspace(2) %p, i64 2
  %ss = load i32, ptr addrspace(2) %p2, align 8
  %p3 = getelementptr i32, ptr addrspace(2) %p, i64 3
  %ds = load i32, ptr addrspace(2) %p3, align 4
  %x64 = zext i32 %x to i64
  %y64 = zext i32 %y to i64
  %ss64 = zext i32 %ss to i64
  %ds64 = zext i32 %ds to i64
  %srcRow = mul nuw i64 %y64, %ss64
  %dstRow = mul nuw i64 %y64, %ds64
  %si = add nuw i64 %srcRow, %x64
  %di = add nuw i64 %dstRow, %x64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di
  %px = load i32, ptr addrspace(1) %sp, align 4
  %gBits = lshr i32 %px, 8
  %rBits = lshr i32 %px, 16
  %b8 = and i32 %px, 255
  %g8 = and i32 %gBits, 255
  %r8 = and i32 %rBits, 255
  %b2 = shl nuw nsw i32 %b8, 1
  %g2 = shl nuw nsw i32 %g8, 1
  %r2 = shl nuw nsw i32 %r8, 1
  %b10 = add nuw nsw i32 %b2, 384
  %g10 = add nuw nsw i32 %g2, 384
  %r10 = add nuw nsw i32 %r2, 384
  %gSh = shl i32 %g10, 10
  %rSh = shl i32 %r10, 20
  %w0 = or i32 %b10, %gSh
  %w = or i32 %w0, %rSh
  store i32 %w, ptr addrspace(1) %dp, align 4
  br label %done

done:
  ret void
}

define void @xr10_decode_tex(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p, ptr addrspace(1) %dst, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %x = extractelement <2 x i32> %gid, i32 0
  %y = extractelement <2 x i32> %gid, i32 1
  %width = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr i32, ptr addrspace(2) %p, i64 1
  %height = load i32, ptr addrspace(2) %p1, align 4
  %inX = icmp ult i32 %x, %width
  %inY = icmp ult i32 %y, %height
  %inside = and i1 %inX, %inY
  br i1 %inside, label %convert, label %done

convert:
  %p2 = getelementptr i32, ptr addrspace(2) %p, i64 2
  %ss = load i32, ptr addrspace(2) %p2, align 8
  %x64 = zext i32 %x to i64
  %y64 = zext i32 %y to i64
  %ss64 = zext i32 %ss to i64
  %srcRow = mul nuw i64 %y64, %ss64
  %si = add nuw i64 %srcRow, %x64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si
  %w = load i32, ptr addrspace(1) %sp, align 4
  %gBits = lshr i32 %w, 10
  %rBits = lshr i32 %w, 20
  %bRaw = and i32 %w, 1023
  %gRaw = and i32 %gBits, 1023
  %rRaw = and i32 %rBits, 1023
  %bSub = sub nsw i32 %bRaw, 383
  %gSub = sub nsw i32 %gRaw, 383
  %rSub = sub nsw i32 %rRaw, 383
  %bSh = ashr i32 %bSub, 1
  %gSh = ashr i32 %gSub, 1
  %rSh = ashr i32 %rSub, 1
  %bBelow = icmp slt i32 %bSh, 0
  %gBelow = icmp slt i32 %gSh, 0
  %rBelow = icmp slt i32 %rSh, 0
  %bLo = select i1 %bBelow, i32 0, i32 %bSh
  %gLo = select i1 %gBelow, i32 0, i32 %gSh
  %rLo = select i1 %rBelow, i32 0, i32 %rSh
  %bAbove = icmp sgt i32 %bLo, 255
  %gAbove = icmp sgt i32 %gLo, 255
  %rAbove = icmp sgt i32 %rLo, 255
  %bCl = select i1 %bAbove, i32 255, i32 %bLo
  %gCl = select i1 %gAbove, i32 255, i32 %gLo
  %rCl = select i1 %rAbove, i32 255, i32 %rLo
  %rFloat = uitofp i32 %rCl to float
  %gFloat = uitofp i32 %gCl to float
  %bFloat = uitofp i32 %bCl to float
  %rNormalized = fmul float %rFloat, 0x3F70101020000000
  %gNormalized = fmul float %gFloat, 0x3F70101020000000
  %bNormalized = fmul float %bFloat, 0x3F70101020000000
  %red = insertelement <4 x float> poison, float %rNormalized, i32 0
  %green = insertelement <4 x float> %red, float %gNormalized, i32 1
  %blue = insertelement <4 x float> %green, float %bNormalized, i32 2
  %rgba = insertelement <4 x float> %blue, float 1.000000e+00, i32 3
  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) nocapture %dst, <2 x i32> %gid, <4 x float> %rgba, i32 0, i32 2)
  br label %done

done:
  ret void
}

declare void @air.write_texture_2d.v4f32(ptr addrspace(1) nocapture, <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr #1
attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" }
attributes #1 = { argmemonly mustprogress nounwind willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.compile_options = !{!17, !18}
!air.version = !{!20}
!air.language_version = !{!21}
!air.kernel = !{!9, !10, !13}
!9 = !{ptr @xr10_decode, !11, !12}
!10 = !{ptr @xr10_encode, !11, !12}
!11 = !{}
!12 = !{!26, !27, !25, !24}
!13 = !{ptr @xr10_decode_tex, !11, !14}
!14 = !{!26, !15, !16, !24}
!15 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p"}
!16 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"dst"}
!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 0]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!17 = !{!"air.compile.denorms_disable"}
!18 = !{!"air.compile.fast_math_enable"}
!20 = !{i32 2, i32 8, i32 0}
!21 = !{!"Metal", i32 4, i32 0, i32 0}
!24 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!25 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p"}
!26 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!27 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
