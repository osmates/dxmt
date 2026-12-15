; Written by hand from DXC's program; dxil_assemble makes ds_crafted_usage_mask.cso from it with
; vs_unread_input.cso's versions.
; Control points blended by the domain location and tinted by the patch constant. The usage masks of the inputs, outputs
; and patch constants name x alone, and the program reads and writes all four components.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

define void @main() {
  %1 = call float @dx.op.loadPatchConstant.f32(i32 104, i32 2, i32 0, i8 0)
  %2 = call float @dx.op.loadPatchConstant.f32(i32 104, i32 2, i32 0, i8 1)
  %3 = call float @dx.op.loadPatchConstant.f32(i32 104, i32 2, i32 0, i8 2)
  %4 = call float @dx.op.loadPatchConstant.f32(i32 104, i32 2, i32 0, i8 3)
  %5 = call float @dx.op.domainLocation.f32(i32 105, i8 0)
  %6 = call float @dx.op.domainLocation.f32(i32 105, i8 1)
  %7 = call float @dx.op.domainLocation.f32(i32 105, i8 2)
  %8 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 0)
  %9 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 1, i32 0)
  %10 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 0)
  %11 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 3, i32 0)
  %12 = fmul fast float %8, %5
  %13 = fmul fast float %9, %5
  %14 = fmul fast float %10, %5
  %15 = fmul fast float %11, %5
  %16 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 1)
  %17 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 1, i32 1)
  %18 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 1)
  %19 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 3, i32 1)
  %20 = fmul fast float %16, %6
  %21 = fmul fast float %17, %6
  %22 = fmul fast float %18, %6
  %23 = fmul fast float %19, %6
  %24 = fadd fast float %20, %12
  %25 = fadd fast float %21, %13
  %26 = fadd fast float %22, %14
  %27 = fadd fast float %23, %15
  %28 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 2)
  %29 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 1, i32 2)
  %30 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 2)
  %31 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 3, i32 2)
  %32 = fmul fast float %28, %7
  %33 = fmul fast float %29, %7
  %34 = fmul fast float %30, %7
  %35 = fmul fast float %31, %7
  %36 = fadd fast float %24, %32
  %37 = fadd fast float %25, %33
  %38 = fadd fast float %26, %34
  %39 = fadd fast float %27, %35
  %40 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 0, i32 0)
  %41 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 1, i32 0)
  %42 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 2, i32 0)
  %43 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 3, i32 0)
  %44 = fmul fast float %40, %5
  %45 = fmul fast float %41, %5
  %46 = fmul fast float %42, %5
  %47 = fmul fast float %43, %5
  %48 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 0, i32 1)
  %49 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 1, i32 1)
  %50 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 2, i32 1)
  %51 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 3, i32 1)
  %52 = fmul fast float %48, %6
  %53 = fmul fast float %49, %6
  %54 = fmul fast float %50, %6
  %55 = fmul fast float %51, %6
  %56 = fadd fast float %52, %44
  %57 = fadd fast float %53, %45
  %58 = fadd fast float %54, %46
  %59 = fadd fast float %55, %47
  %60 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 0, i32 2)
  %61 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 1, i32 2)
  %62 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 2, i32 2)
  %63 = call float @dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 3, i32 2)
  %64 = fmul fast float %60, %7
  %65 = fmul fast float %61, %7
  %66 = fmul fast float %62, %7
  %67 = fmul fast float %63, %7
  %68 = fadd fast float %56, %64
  %69 = fadd fast float %57, %65
  %70 = fadd fast float %58, %66
  %71 = fadd fast float %59, %67
  %72 = fmul fast float %68, %1
  %73 = fmul fast float %69, %2
  %74 = fmul fast float %70, %3
  %75 = fmul fast float %71, %4
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %36)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %37)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %38)
  call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 3, float %39)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 0, float %72)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 1, float %73)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 2, float %74)
  call void @dx.op.storeOutput.f32(i32 5, i32 1, i32 0, i8 3, float %75)
  ret void
}

declare float @dx.op.domainLocation.f32(i32, i8) #0

declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) #0

declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) #1

declare float @dx.op.loadPatchConstant.f32(i32, i32, i32, i8) #0

attributes #0 = { nounwind readnone }
attributes #1 = { nounwind }

!dx.version = !{!1}
!dx.valver = !{!2}
!dx.shaderModel = !{!3}
!dx.entryPoints = !{!5}

!1 = !{i32 1, i32 0}
!2 = !{i32 1, i32 0}
!3 = !{!"ds", i32 6, i32 0}
!5 = !{void ()* @main, !"main", !6, null, !17}
!6 = !{!7, !7, !12}
!7 = !{!8, !11}
!8 = !{i32 0, !"SV_Position", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}
!9 = !{i32 0}
!10 = !{i32 3, i32 1}
!11 = !{i32 1, !"COLOR", i8 9, i8 0, !9, i8 2, i32 1, i8 4, i32 1, i8 0, !10}
!12 = !{!13, !15, !16}
!13 = !{i32 0, !"SV_TessFactor", i8 9, i8 25, !14, i8 0, i32 3, i8 1, i32 0, i8 3, null}
!14 = !{i32 0, i32 1, i32 2}
!15 = !{i32 1, !"SV_InsideTessFactor", i8 9, i8 26, !9, i8 0, i32 1, i8 1, i32 3, i8 0, null}
!16 = !{i32 2, !"TINT", i8 9, i8 0, !9, i8 0, i32 1, i8 4, i32 4, i8 0, !10}
!17 = !{i32 2, !18}
!18 = !{i32 2, i32 3}
