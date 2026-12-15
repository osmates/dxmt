; Written by hand from cs_gather_sm60.cso (dxil_assemble --dis); dxil_assemble makes cs_crafted_gather_undef.cso from it.
; The gathers without an offset take undef ones, as DXIL compilers other than DXC emit them; the one from root constants
; has an undef y, and the one in the branch an x that becomes undef once optimized.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

%dx.types.Handle = type { i8* }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }
%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }
%"class.Texture2D<vector<float, 4> >" = type { <4 x float>, %"class.Texture2D<vector<float, 4> >::mips_type" }
%"class.Texture2D<vector<float, 4> >::mips_type" = type { i32 }
%struct.RWByteAddressBuffer = type { i32 }
%Shift = type { <2 x i32> }
%struct.SamplerState = type { i32 }

define void @main() {
  %1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 0, i1 false)
  %3 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 0, i32 0, i1 false)
  %4 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)
  %5 = call i32 @dx.op.threadId.i32(i32 93, i32 0)
  %6 = and i32 %5, 3
  %7 = lshr i32 %5, 2
  %8 = add nuw nsw i32 %6, 1
  %9 = uitofp i32 %8 to float
  %10 = add nuw nsw i32 %7, 1
  %11 = uitofp i32 %10 to float
  %12 = fmul fast float %9, 2.500000e-01
  %13 = fmul fast float %11, 2.500000e-01
  %14 = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %2, %dx.types.Handle %3, float %12, float %13, float undef, float undef, i32 undef, i32 undef, i32 0)
  %15 = extractvalue %dx.types.ResRet.f32 %14, 0
  %16 = extractvalue %dx.types.ResRet.f32 %14, 1
  %17 = extractvalue %dx.types.ResRet.f32 %14, 2
  %18 = extractvalue %dx.types.ResRet.f32 %14, 3
  %19 = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %2, %dx.types.Handle %3, float %12, float %13, float undef, float undef, i32 -1, i32 0, i32 1)
  %20 = extractvalue %dx.types.ResRet.f32 %19, 0
  %21 = extractvalue %dx.types.ResRet.f32 %19, 1
  %22 = extractvalue %dx.types.ResRet.f32 %19, 2
  %23 = extractvalue %dx.types.ResRet.f32 %19, 3
  %24 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %4, i32 0)
  %25 = extractvalue %dx.types.CBufRet.i32 %24, 0
  %26 = extractvalue %dx.types.CBufRet.i32 %24, 1
  %27 = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %2, %dx.types.Handle %3, float %12, float %13, float undef, float undef, i32 %25, i32 undef, i32 2)
  %28 = extractvalue %dx.types.ResRet.f32 %27, 0
  %29 = extractvalue %dx.types.ResRet.f32 %27, 1
  %30 = extractvalue %dx.types.ResRet.f32 %27, 2
  %31 = extractvalue %dx.types.ResRet.f32 %27, 3
  %32 = and i32 %7, 1
  %33 = icmp eq i32 %32, 0
  br i1 %33, label %40, label %34

34:                                               ; preds = %0
  %folded = add i32 undef, 1
  %35 = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73, %dx.types.Handle %2, %dx.types.Handle %3, float %12, float %13, float undef, float undef, i32 %folded, i32 undef, i32 3)
  %36 = extractvalue %dx.types.ResRet.f32 %35, 0
  %37 = extractvalue %dx.types.ResRet.f32 %35, 1
  %38 = extractvalue %dx.types.ResRet.f32 %35, 2
  %39 = extractvalue %dx.types.ResRet.f32 %35, 3
  br label %40

40:                                               ; preds = %34, %0
  %41 = phi float [ %36, %34 ], [ %15, %0 ]
  %42 = phi float [ %37, %34 ], [ %16, %0 ]
  %43 = phi float [ %38, %34 ], [ %17, %0 ]
  %44 = phi float [ %39, %34 ], [ %18, %0 ]
  %45 = bitcast float %15 to i32
  %46 = bitcast float %16 to i32
  %47 = bitcast float %17 to i32
  %48 = bitcast float %18 to i32
  %49 = shl i32 %5, 6
  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %1, i32 %49, i32 undef, i32 %45, i32 %46, i32 %47, i32 %48, i8 15)
  %50 = bitcast float %20 to i32
  %51 = bitcast float %21 to i32
  %52 = bitcast float %22 to i32
  %53 = bitcast float %23 to i32
  %54 = or i32 %49, 16
  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %1, i32 %54, i32 undef, i32 %50, i32 %51, i32 %52, i32 %53, i8 15)
  %55 = bitcast float %28 to i32
  %56 = bitcast float %29 to i32
  %57 = bitcast float %30 to i32
  %58 = bitcast float %31 to i32
  %59 = or i32 %49, 32
  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %1, i32 %59, i32 undef, i32 %55, i32 %56, i32 %57, i32 %58, i8 15)
  %60 = bitcast float %41 to i32
  %61 = bitcast float %42 to i32
  %62 = bitcast float %43 to i32
  %63 = bitcast float %44 to i32
  %64 = or i32 %49, 48
  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %1, i32 %64, i32 undef, i32 %60, i32 %61, i32 %62, i32 %63, i8 15)
  ret void
}

; Function Attrs: nounwind readnone
declare i32 @dx.op.threadId.i32(i32, i32) #0

; Function Attrs: nounwind readonly
declare %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32) #1

; Function Attrs: nounwind readonly
declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #1

; Function Attrs: nounwind readonly
declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1

; Function Attrs: nounwind
declare void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8) #2

attributes #0 = { nounwind readnone }
attributes #1 = { nounwind readonly }
attributes #2 = { nounwind }

!llvm.ident = !{!0}
!dx.version = !{!1}
!dx.valver = !{!2}
!dx.shaderModel = !{!3}
!dx.resources = !{!4}
!dx.entryPoints = !{!14}

!0 = !{!"dxc(private) 1.9.0.5512 (01b62ad47)"}
!1 = !{i32 1, i32 0}
!2 = !{i32 1, i32 9}
!3 = !{!"cs", i32 6, i32 0}
!4 = !{!5, !8, !10, !12}
!5 = !{!6}
!6 = !{i32 0, %"class.Texture2D<vector<float, 4> >"* undef, !"", i32 0, i32 0, i32 1, i32 2, i32 0, !7}
!7 = !{i32 0, i32 9}
!8 = !{!9}
!9 = !{i32 0, %struct.RWByteAddressBuffer* undef, !"", i32 0, i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}
!10 = !{!11}
!11 = !{i32 0, %Shift* undef, !"", i32 0, i32 0, i32 1, i32 8, null}
!12 = !{!13}
!13 = !{i32 0, %struct.SamplerState* undef, !"", i32 0, i32 0, i32 1, i32 0, null}
!14 = !{void ()* @main, !"main", null, !4, !15}
!15 = !{i32 0, i64 16, i32 4, !16}
!16 = !{i32 16, i32 1, i32 1}
