; Written by hand from DXC's program; dxil_assemble makes hs_crafted_usage_mask.cso from it with
; vs_unread_input.cso's versions.
; Control points passed through, with a tint of ones for the domain shader among the patch constants. The usage masks of
; the inputs, outputs and patch constants name x alone, and the programs read and write all four components.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

define void @constants() {
  call void @dx.op.storePatchConstant.f32(i32 106, i32 0, i32 0, i8 0, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 0, i32 1, i8 0, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 0, i32 2, i8 0, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 1, i32 0, i8 0, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 2, i32 0, i8 0, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 2, i32 0, i8 1, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 2, i32 0, i8 2, float 1.000000e+00)
  call void @dx.op.storePatchConstant.f32(i32 106, i32 2, i32 0, i8 3, float 1.000000e+00)
  ret void
}

define void @main() {
  %1 = call i32 @dx.op.outputControlPointID.i32(i32 107)
  %2 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 %1)
  %3 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 1, i32 %1)
  %4 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 %1)
  %5 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 3, i32 %1)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %2)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %3)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %4)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 3, float %5)
  %6 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 0, i32 %1)
  %7 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 1, i32 %1)
  %8 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 2, i32 %1)
  %9 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 3, i32 %1)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 0, float %6)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 1, float %7)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 2, float %8)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 3, float %9)
  ret void
}

declare i32 @dx.op.outputControlPointID.i32(i32) #0

declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) #0

declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) #1

declare void @dx.op.storePatchConstant.f32(i32, i32, i32, i8, float) #1

attributes #0 = { nounwind readnone }
attributes #1 = { nounwind }

!dx.version = !{!1}
!dx.valver = !{!2}
!dx.shaderModel = !{!3}
!dx.entryPoints = !{!5}

!1 = !{i32 1, i32 0}
!2 = !{i32 1, i32 0}
!3 = !{!"hs", i32 6, i32 0}
!5 = !{void ()* @main, !"main", !6, null, !18}
!6 = !{!7, !7, !12}
!7 = !{!8, !11}
!8 = !{i32 0, !"SV_Position", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}
!9 = !{i32 0}
!10 = !{i32 3, i32 1}
!11 = !{i32 1, !"COLOR", i8 9, i8 0, !9, i8 2, i32 1, i8 4, i32 1, i8 0, !10}
!12 = !{!13, !16, !17}
!13 = !{i32 0, !"SV_TessFactor", i8 9, i8 25, !14, i8 0, i32 3, i8 1, i32 0, i8 3, !15}
!14 = !{i32 0, i32 1, i32 2}
!15 = !{i32 3, i32 1}
!16 = !{i32 1, !"SV_InsideTessFactor", i8 9, i8 26, !9, i8 0, i32 1, i8 1, i32 3, i8 0, !15}
!17 = !{i32 2, !"TINT", i8 9, i8 0, !9, i8 0, i32 1, i8 4, i32 4, i8 0, !10}
!18 = !{i32 3, !19}
!19 = !{void ()* @constants, i32 3, i32 3, i32 2, i32 1, i32 3, float 6.400000e+01}
