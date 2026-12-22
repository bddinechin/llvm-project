// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-allocate-registers{max-registers=1}))' | FileCheck %s

// Straight-line code with the allocatable pool artificially shrunk to 1
// register (test-only `max-registers` option), forcing Step 3's spill path
// for every non-ABI-pinned value. The prologue subtracts the sum of all
// spill slots (16 = two 8-byte slots for `%0` and `%2`) from the stack
// pointer; the epilogue adds it back before the return. Each spilled value
// is stored once, right after its def, and reloaded independently at each
// of its uses (e.g. `%0` is reloaded separately for the `addd` and the
// `muld`, since those are two different consuming ops).
// CHECK-LABEL: lvx_func.func @straight
// CHECK-NEXT: %0 = lvx.sp : !lvx.reg<r12>
// CHECK-NEXT: %1 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %2 = lvx.sbfd %1, %0 : (!lvx.reg<r61>, !lvx.reg<r12>) -> !lvx.reg<r12>
// CHECK-NEXT: %3 = lvx.move %arg0 : (!lvx.reg<r0>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx.sd %3, %2, 0 : i64 {lvx.frame} : (!lvx.reg<r61>, !lvx.reg<r12>)
// CHECK-NEXT: %4 = lvx.move %arg1 : (!lvx.reg<r1>) -> !lvx.reg<r0>
// CHECK-NEXT: %5 = lvx.ld %2, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %6 = lvx.addd %5, %4 : (!lvx.reg<r61>, !lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: %7 = lvx.ld %2, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %8 = lvx.muld %6, %7 : (!lvx.reg<r0>, !lvx.reg<r61>) -> !lvx.reg<r0>
// CHECK-NEXT: %9 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %10 = lvx.addd %2, %9 : (!lvx.reg<r12>, !lvx.reg<r61>) -> !lvx.reg<r12>
// CHECK-NEXT: lvx_func.return %8 : !lvx.reg<r0>
// CHECK-NEXT: }
// The `mv` into the pinned return register is gone: %9 was placed in r0, so
// the copy was `copyd $r0 = $r0` and the identity sweep removed it.
lvx_func.func @straight(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.addd %0, %1 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %3 = lvx.muld %2, %0 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %4 = lvx.move %3 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %4 : !lvx.reg<r0>
}

// A branch diamond with two `lvx_func.return`s: the epilogue (stack-pointer
// restore) must be inserted before *both* of them, not just one, and each
// spilled value reloaded independently in whichever branch actually uses
// it -- the value stored at offset 8 is only reloaded in `^bb1`, the one at
// offset 16 only in `^bb2`.
// CHECK-LABEL: lvx_func.func @branches
// CHECK-NEXT: %0 = lvx.sp : !lvx.reg<r12>
// CHECK-NEXT: %1 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %2 = lvx.sbfd %1, %0 : (!lvx.reg<r61>, !lvx.reg<r12>) -> !lvx.reg<r12>
// CHECK-NEXT: %3 = lvx.move %arg1 : (!lvx.reg<r1>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx.sd %3, %2, 0 : i64 {lvx.frame} : (!lvx.reg<r61>, !lvx.reg<r12>)
// CHECK-NEXT: %4 = lvx.addd %arg0, %arg0 : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx.sd %4, %2, 8 : i64 {lvx.frame} : (!lvx.reg<r61>, !lvx.reg<r12>)
// CHECK-NEXT: %5 = lvx.ld %2, 8 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %6 = lvx.muld %arg0, %5 : (!lvx.reg<r0>, !lvx.reg<r61>) -> !lvx.reg<r0>
// CHECK-NEXT: %7 = lvx.ld %2, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx_cf.cond_br wnez %7 : !lvx.reg<r61>, ^bb1, ^bb2
// CHECK-NEXT: ^bb1:  // pred: ^bb0
// CHECK-NEXT: %8 = lvx.ld %2, 8 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %9 = lvx.move %8 : (!lvx.reg<r61>) -> !lvx.reg<r0>
// CHECK-NEXT: %10 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %11 = lvx.addd %2, %10 : (!lvx.reg<r12>, !lvx.reg<r61>) -> !lvx.reg<r12>
// CHECK-NEXT: lvx_func.return %9 : !lvx.reg<r0>
// CHECK-NEXT: ^bb2:  // pred: ^bb0
// CHECK-NEXT: %12 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %13 = lvx.addd %2, %12 : (!lvx.reg<r12>, !lvx.reg<r61>) -> !lvx.reg<r12>
// CHECK-NEXT: lvx_func.return %6 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @branches(%a: !lvx.reg<r0>, %cond: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %cond : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.addd %0, %0 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %3 = lvx.muld %0, %2 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  lvx_cf.cond_br wnez %1 : !lvx.reg, ^bb1, ^bb2
^bb1:
  %p1 = lvx.move %2 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p1 : !lvx.reg<r0>
^bb2:
  %p2 = lvx.move %3 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p2 : !lvx.reg<r0>
}
