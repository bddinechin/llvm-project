// RUN: mlir-opt %s -convert-to-lvx | FileCheck %s --check-prefix=KEEP
// RUN: mlir-opt %s "-convert-to-lvx=ignore-fp-flags=true" | FileCheck %s --check-prefix=IGNORE

// `ignore-fp-flags` is GCC's -fno-trapping-math: it marks the module with
// lvx.ignore_fp_flags (LVX.h), under which an FP op that may raise IEEE flags
// is speculatable -- if-conversion, LICM and -lvx-unroll{remainder=guard}'s
// dead copies may run it where the program would not. By default the flags
// are kept, and the module carries nothing.
// KEEP-NOT: lvx.ignore_fp_flags
// IGNORE: module attributes {lvx.ignore_fp_flags}
// KEEP-LABEL: lvx_func.func @mul
// IGNORE-LABEL: lvx_func.func @mul
func.func @mul(%a: f32, %b: f32) -> f32 {
  %0 = arith.mulf %a, %b : f32
  return %0 : f32
}
