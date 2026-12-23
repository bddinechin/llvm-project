// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp inductive-relaxation=false},lvx-pipeline))' | FileCheck %s
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp inductive-relaxation=false},lvx-pipeline))' | FileCheck %s --check-prefix=TAGS
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp inductive-relaxation=false}))' -debug-only=lvx-modulo-schedule 2>&1 >/dev/null | FileCheck %s --check-prefix=ARCS
// REQUIRES: asserts

// A guarded instruction in a pipelined loop. `lvx.guarded` passes only its
// condition as an operand: the store's value and address are captured by its
// region. Every walk over `getOperands()` saw the condition and nothing else,
// so the dependence graph had no arc from the `addw` or the `addx4d` to the
// store, and the pipeline's clones kept reading the original loop's values --
// `-lvx-modulo-schedule`'s trial construction aborted with "operation
// destroyed but still has uses". `forEachRead` (Pipeline.h) walks both.
//
// The guard here is loop-invariant, not the loop tail's, so every instance
// stays guarded: in the prologue, the kernel and the drain alike.

// ARCS: lvx-modulo-schedule: dsp: 5 operations and the induction, 8 arcs

// Each kernel access carries lvx.kernel_access = [class, offset, width],
// for the bundler: the `x` loads are one class, the guarded `y` stores
// another -- a guard has the store's address -- and an instance's offset is
// its iteration in the window times the stride, 4 bytes.
// TAGS-LABEL: lvx_func.func @guarded_store
// TAGS: lvx_scf.for {{.*}} iter_args(
// TAGS: lvx.lwz %{{.*}} {lvx.kernel_access = array<i64: 0, 16, 4>
// TAGS: lvx.guarded wnez %arg2 {lvx.kernel_access = array<i64: 1, 4, 4>
// TAGS: lvx.lwz %{{.*}} {lvx.kernel_access = array<i64: 0, 20, 4>

// At II = 1, as the same loop with a plain store: kunroll 8, each kernel
// store still guarded and reading the kernel's own values -- an iter_arg or
// an instance issued in the kernel, never the original body's.
// CHECK-LABEL: lvx_func.func @guarded_store
// CHECK: lvx_scf.for {{.*}} iter_args(
// CHECK-NEXT: ^bb0(
// CHECK: lvx.guarded wnez %arg2 {lvx.kernel_access = array<i64: 1, 0, 4>, lvx.kernel_cycle = 0 : i64}
// CHECK-NEXT: lvx.sw %arg{{[0-9]+}}, %arg{{[0-9]+}}, 0
// CHECK-COUNT-7: lvx.guarded wnez %arg2 {lvx.kernel_access = array<i64: 1, {{[0-9]+}}, 4>, lvx.kernel_cycle
// CHECK: lvx_scf.yield
// CHECK-NEXT: } {lvx.kernel_period = 8 : i64}
// CHECK: lvx.guarded wnez %arg2 : !lvx.reg<r2> {
// CHECK-NEXT: lvx.sw %{{[0-9]+}}#6, %{{[0-9]+}}#0, 0
lvx_func.func @guarded_store(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %c: !lvx.reg<r2>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %v = lvx.lwz %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.reg
    %w = lvx.addw %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.guarded wnez %c : !lvx.reg<r2> {
      lvx.sw %w, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg)
    }
    lvx_scf.yield
  }
  lvx_func.return
}
