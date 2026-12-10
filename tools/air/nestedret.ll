; A struct with arrays in it, returned by a function of the module, air.sincos, and
; a constant table: what kept the Pride wallpaper (PridePoster) black.
;
; Hand-written, not Apple's. Assemble and run, on a GPU or on softpipe:
;
;   llvm-as tools/air/nestedret.ll -o /tmp/nestedret.bc
;   air_run --zero --buffer 0@0=0000003f /tmp/nestedret.bc
;
; with 0.5 in the first float of the buffer. It must read back, from float 1 on:
;
;   0.479426 0.877583   sin and cos of 0.5, through an array in the struct
;   3 0.25              an array's last element, and a half member
;   7 0.841471          a nested struct's short, and the sine of 1.0 in its array
;   0.540302 0.75       the cosine of 1.0 (half), and row 2, component 1 of the table
;
; `insertvalue %struct.S undef, float %s, 0, 0` names a number inside an array
; that nothing has made yet, and the return needs a parameter per number.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@table = internal unnamed_addr addrspace(2) constant [3 x <3 x half>] [<3 x half> <half 0.125, half 0.25, half 0.5>, <3 x half> zeroinitializer, <3 x half> <half 1.5, half 0.75, half 2.0>], align 8

%struct.In = type { i16, [2 x half] }
%struct.S = type { [3 x float], half, %struct.In, [8 x i8] }

define internal fastcc %struct.S @make(float %0) unnamed_addr {
  %2 = alloca float, align 4
  %3 = alloca <2 x half>, align 4
  %4 = call fast float @air.fast_sincos.f32(float %0, ptr nonnull %2)
  %5 = load float, ptr %2, align 4
  %6 = call fast <2 x half> @air.sincos.v2f16(<2 x half> <half 0.0, half 1.0>, ptr nonnull %3)
  %7 = load <2 x half>, ptr %3, align 4
  %8 = extractelement <2 x half> %6, i64 1
  %9 = extractelement <2 x half> %7, i64 1
  %10 = insertvalue %struct.S undef, float %4, 0, 0
  %11 = insertvalue %struct.S %10, float %5, 0, 1
  %12 = insertvalue %struct.S %11, float 3.0, 0, 2
  %13 = insertvalue %struct.S %12, half 0.25, 1
  %14 = insertvalue %struct.S %13, i16 7, 2, 0
  %15 = insertvalue %struct.S %14, half %8, 2, 1, 0
  %16 = insertvalue %struct.S %15, half %9, 2, 1, 1
  ret %struct.S %16
}

define void @nestedret(ptr addrspace(1) %0) local_unnamed_addr {
  %2 = load float, ptr addrspace(1) %0, align 4
  %3 = tail call fastcc %struct.S @make(float %2)
  %4 = extractvalue %struct.S %3, 0, 0
  %5 = extractvalue %struct.S %3, 0, 1
  %6 = extractvalue %struct.S %3, 0
  %7 = extractvalue [3 x float] %6, 2
  %8 = extractvalue %struct.S %3, 1
  %9 = fpext half %8 to float
  %10 = extractvalue %struct.S %3, 2
  %11 = extractvalue %struct.In %10, 0
  %12 = uitofp i16 %11 to float
  %13 = extractvalue %struct.In %10, 1, 0
  %14 = fpext half %13 to float
  %15 = extractvalue %struct.S %3, 2, 1, 1
  %16 = fpext half %15 to float
  %17 = getelementptr inbounds float, ptr addrspace(1) %0, i64 1
  store float %4, ptr addrspace(1) %17, align 4
  %18 = getelementptr inbounds float, ptr addrspace(1) %0, i64 2
  store float %5, ptr addrspace(1) %18, align 4
  %19 = getelementptr inbounds float, ptr addrspace(1) %0, i64 3
  store float %7, ptr addrspace(1) %19, align 4
  %20 = getelementptr inbounds float, ptr addrspace(1) %0, i64 4
  store float %9, ptr addrspace(1) %20, align 4
  %21 = getelementptr inbounds float, ptr addrspace(1) %0, i64 5
  store float %12, ptr addrspace(1) %21, align 4
  %22 = getelementptr inbounds float, ptr addrspace(1) %0, i64 6
  store float %14, ptr addrspace(1) %22, align 4
  %23 = getelementptr inbounds float, ptr addrspace(1) %0, i64 7
  store float %16, ptr addrspace(1) %23, align 4
  %24 = fptoui float %12 to i32
  %25 = sub i32 %24, 5
  %26 = zext i32 %25 to i64
  %27 = getelementptr inbounds [3 x <3 x half>], ptr addrspace(2) @table, i64 0, i64 %26
  %28 = load <3 x half>, ptr addrspace(2) %27, align 8
  %29 = extractelement <3 x half> %28, i64 1
  %30 = fpext half %29 to float
  %31 = getelementptr inbounds float, ptr addrspace(1) %0, i64 8
  store float %30, ptr addrspace(1) %31, align 4
  ret void
}

declare float @air.fast_sincos.f32(float, ptr)
declare <2 x half> @air.sincos.v2f16(<2 x half>, ptr)

!air.kernel = !{!14}
!air.version = !{!9}
!air.language_version = !{!10}

!9 = !{i32 2, i32 5, i32 0}
!10 = !{!"Metal", i32 3, i32 0, i32 0}
!14 = !{ptr @nestedret, !15, !16}
!15 = !{}
!16 = !{!17}
!17 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"data"}
