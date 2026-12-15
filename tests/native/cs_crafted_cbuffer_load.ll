; Written by hand from cs_bounds_cbv_sm62.cso (dxil_assemble --dis); dxil_assemble makes cs_crafted_cbuffer_load.cso from it.
; Each row read as four cbufferLoad words, which DXC does not emit but DXIL allows.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

%dx.types.Handle = type { i8* }
%struct.RWByteAddressBuffer = type { i32 }
%Rows = type { [64 x <4 x i32>] }

define void @cbv() {
  %1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)
  %3 = call i32 @dx.op.threadId.i32(i32 93, i32 0)
  %4 = shl i32 %3, 4
  %o1 = add i32 %4, 4
  %o2 = add i32 %4, 8
  %o3 = add i32 %4, 12
  %5 = call i32 @dx.op.cbufferLoad.i32(i32 58, %dx.types.Handle %2, i32 %4, i32 4)
  %6 = call i32 @dx.op.cbufferLoad.i32(i32 58, %dx.types.Handle %2, i32 %o1, i32 4)
  %7 = call i32 @dx.op.cbufferLoad.i32(i32 58, %dx.types.Handle %2, i32 %o2, i32 4)
  %8 = call i32 @dx.op.cbufferLoad.i32(i32 58, %dx.types.Handle %2, i32 %o3, i32 4)
  %9 = add i32 %5, 1000
  %10 = add i32 %6, 1000
  %11 = add i32 %7, 1000
  %12 = add i32 %8, 1000
  %13 = shl i32 %3, 4
  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %1, i32 %13, i32 undef, i32 %9, i32 %10, i32 %11, i32 %12, i8 15, i32 4)
  ret void
}

; Function Attrs: nounwind readnone
declare i32 @dx.op.threadId.i32(i32, i32) #0

; Function Attrs: nounwind
declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) #1

; Function Attrs: nounwind readonly
declare i32 @dx.op.cbufferLoad.i32(i32, %dx.types.Handle, i32, i32) #2

; Function Attrs: nounwind readonly
declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #2

attributes #0 = { nounwind readnone }
attributes #1 = { nounwind }
attributes #2 = { nounwind readonly }

!llvm.ident = !{!0}
!dx.version = !{!1}
!dx.valver = !{!2}
!dx.shaderModel = !{!3}
!dx.resources = !{!4}
!dx.entryPoints = !{!9}

!0 = !{!"dxcoob 1.10.2611.19 (b6a4228f9)"}
!1 = !{i32 1, i32 2}
!2 = !{i32 1, i32 10}
!3 = !{!"cs", i32 6, i32 2}
!4 = !{null, !5, !7, null}
!5 = !{!6}
!6 = !{i32 0, %struct.RWByteAddressBuffer* undef, !"", i32 0, i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}
!7 = !{!8}
!8 = !{i32 0, %Rows* undef, !"", i32 0, i32 0, i32 1, i32 1024, null}
!9 = !{void ()* @cbv, !"cbv", null, !4, !10}
!10 = !{i32 0, i64 16, i32 4, !11}
!11 = !{i32 64, i32 1, i32 1}
