; Written by hand from cs_bounds_cbv_sm62.cso (dxil_assemble --dis); dxil_assemble makes cs_crafted_byte_cbuffer.cso from it.
; cbufferLoadLegacy with an i8 overload, which DXIL does not allow for it.
; ModuleID = 'dxil'
source_filename = "dxil"
target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"

%dx.types.Handle = type { i8* }
%dx.types.CBufRet.i8 = type { i8, i8, i8, i8 }
%struct.RWByteAddressBuffer = type { i32 }
%Rows = type { [64 x <4 x i32>] }

define void @cbv() {
  %1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)
  %3 = call i32 @dx.op.threadId.i32(i32 93, i32 0)
  %4 = call %dx.types.CBufRet.i8 @dx.op.cbufferLoadLegacy.i8(i32 59, %dx.types.Handle %2, i32 %3)
  %b0 = extractvalue %dx.types.CBufRet.i8 %4, 0
  %b1 = extractvalue %dx.types.CBufRet.i8 %4, 1
  %b2 = extractvalue %dx.types.CBufRet.i8 %4, 2
  %b3 = extractvalue %dx.types.CBufRet.i8 %4, 3
  %5 = zext i8 %b0 to i32
  %6 = zext i8 %b1 to i32
  %7 = zext i8 %b2 to i32
  %8 = zext i8 %b3 to i32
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
declare %dx.types.CBufRet.i8 @dx.op.cbufferLoadLegacy.i8(i32, %dx.types.Handle, i32) #2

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
