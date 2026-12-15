; Written by hand from cs_gather_cmp_sm60.cso (dxil_assemble --dis); dxil_assemble makes cs_crafted_gather_cmp_undef.cso from it.
; The GatherCmp's offset and its channel, which GatherCmp does not read, are undef, as DXIL compilers other than DXC
; may emit them.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

%dx.types.Handle = type { i8* }
%dx.types.ResRet.f32 = type { float, float, float, float, i32 }
%"class.Texture2D<float>" = type { float, %"class.Texture2D<float>::mips_type" }
%"class.Texture2D<float>::mips_type" = type { i32 }
%struct.RWByteAddressBuffer = type { i32 }
%struct.SamplerComparisonState = type { i32 }

define void @cmp() {
  %1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 0, i1 false)
  %3 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 0, i32 0, i1 false)
  %4 = call i32 @dx.op.threadId.i32(i32 93, i32 0)
  %5 = and i32 %4, 3
  %6 = lshr i32 %4, 2
  %7 = add nuw nsw i32 %5, 1
  %8 = uitofp i32 %7 to float
  %9 = add nuw nsw i32 %6, 1
  %10 = uitofp i32 %9 to float
  %11 = fmul fast float %8, 2.500000e-01
  %12 = fmul fast float %10, 2.500000e-01
  %13 = and i32 %4, 1
  %14 = icmp ne i32 %13, 0
  %15 = select i1 %14, float 5.000000e-01, float 0x3FB99999A0000000
  %16 = call %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32(i32 74, %dx.types.Handle %2, %dx.types.Handle %3, float %11, float %12, float undef, float undef, i32 undef, i32 undef, i32 undef, float %15)
  %17 = extractvalue %dx.types.ResRet.f32 %16, 0
  %18 = extractvalue %dx.types.ResRet.f32 %16, 1
  %19 = extractvalue %dx.types.ResRet.f32 %16, 2
  %20 = extractvalue %dx.types.ResRet.f32 %16, 3
  %21 = bitcast float %17 to i32
  %22 = bitcast float %18 to i32
  %23 = bitcast float %19 to i32
  %24 = bitcast float %20 to i32
  %25 = shl i32 %4, 6
  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %1, i32 %25, i32 undef, i32 %21, i32 %22, i32 %23, i32 %24, i8 15)
  ret void
}

; Function Attrs: nounwind readnone
declare i32 @dx.op.threadId.i32(i32, i32) #0

; Function Attrs: nounwind readonly
declare %dx.types.ResRet.f32 @dx.op.textureGatherCmp.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float) #1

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
!dx.entryPoints = !{!12}

!0 = !{!"dxc(private) 1.9.0.5512 (01b62ad47)"}
!1 = !{i32 1, i32 0}
!2 = !{i32 1, i32 9}
!3 = !{!"cs", i32 6, i32 0}
!4 = !{!5, !8, null, !10}
!5 = !{!6}
!6 = !{i32 0, %"class.Texture2D<float>"* undef, !"", i32 0, i32 0, i32 1, i32 2, i32 0, !7}
!7 = !{i32 0, i32 9}
!8 = !{!9}
!9 = !{i32 0, %struct.RWByteAddressBuffer* undef, !"", i32 0, i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}
!10 = !{!11}
!11 = !{i32 0, %struct.SamplerComparisonState* undef, !"", i32 0, i32 0, i32 1, i32 1, null}
!12 = !{void ()* @cmp, !"cmp", null, !4, !13}
!13 = !{i32 0, i64 16, i32 4, !14}
!14 = !{i32 16, i32 1, i32 1}
