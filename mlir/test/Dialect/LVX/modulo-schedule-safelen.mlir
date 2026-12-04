// `lvx.safelen` in the modulo scheduler's memory arcs (ModuloScheduling.h,
// kSafelenAttr). The body loads, adds and stores, with no dependence test:
// the store and the load are assumed to touch the same element. Within an
// iteration the load precedes the store; across the back edge the store
// reaches the next iteration's load -- a BACKWARD arc, which is the one
// safelen bounds -- and that circuit is the period.
//
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp annotate-period=true}))' | FileCheck %s
//
// Without safelen the backward arc is at distance one, and the circuit
// load -> add -> store -> load sets the period: 3 + 1 + 1 cycles.
// CHECK-LABEL: lvx_func.func @plain
// CHECK: lvx.ii = 5 : i64
//
// safelen 4: the same circuit spread over four iterations, ceil(5 / 4).
// CHECK-LABEL: lvx_func.func @safelen4
// CHECK: lvx.ii = 2 : i64
//
// IVDEP: the backward arc leaves the graph; the forward ones, and the
// order within an iteration, stay. ResMII and the induction bound it.
// CHECK-LABEL: lvx_func.func @ivdep
// CHECK: lvx.ii = 1 : i64

lvx_func.func @plain(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @safelen4(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.safelen = 4 : i64}
  lvx_func.return
}

lvx_func.func @ivdep(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.safelen = 2147483647 : i64}
  lvx_func.return
}

// Two isolated objects (lvx.object, from -convert-to-lvx): the load and the
// store cannot meet, so neither the intra arc nor any cross arc is built.
// CHECK-LABEL: lvx_func.func @disjoint
// CHECK: lvx.ii = 1 : i64
lvx_func.func @disjoint(%base: !lvx.reg<r0>, %out: !lvx.reg<r1>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %q = lvx.addx8d %i, %out : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 {lvx.object = array<i64: 0, 1>} : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %q, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// The same object, or one side untagged: the arcs stay.
// CHECK-LABEL: lvx_func.func @same_object
// CHECK: lvx.ii = 5 : i64
lvx_func.func @same_object(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 {lvx.object = array<i64: 0, 1>} : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 8 : i64 {lvx.object = array<i64: 0, 1>} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}
