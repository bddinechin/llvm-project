// The address analysis in the modulo scheduler's memory arcs
// (AddressAnalysis.h; lvx-csw/docs/lvx-mlir-memory-aliasing.md §4, §6.2).
// Each body loads, adds and stores through one base, with no lvx.safelen and
// no memory-object tags: only the addresses can tell the arcs apart. The
// circuit load -> add -> store -> load costs 3 + 1 + 1 cycles, so a backward
// arc at distance d gives a period of ceil(5 / d), and none at all leaves
// ResMII and the induction, 1.
//
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp annotate-period=true}))' | FileCheck %s
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-modulo-schedule{engine=dsp annotate-period=true address-analysis=false}))' | FileCheck %s --check-prefix=OFF

// x[i] += x[i]: the load and the store meet within an iteration only. The
// intra arc stays; no cross arc exists in either direction.
// CHECK-LABEL: lvx_func.func @same_element
// CHECK: lvx.ii = 1 : i64
// Without the analysis, the conservative distance-one circuit.
// OFF-LABEL: lvx_func.func @same_element
// OFF: lvx.ii = 5 : i64

// x[i+3] = f(x[i]): the store reaches the load three iterations on.
// CHECK-LABEL: lvx_func.func @distance3
// CHECK: lvx.ii = 2 : i64

// The same, in a loop of three iterations: a distance the loop never
// reaches is no dependence.
// CHECK-LABEL: lvx_func.func @beyond_trip
// CHECK: lvx.ii = 1 : i64

// x[i+10]: beyond kMaxMemoryDistance, the arc is dropped and the ladder
// keeps fewer than ten iterations in flight.
// CHECK-LABEL: lvx_func.func @far
// CHECK: lvx.ii = 1 : i64

// The load advances 8 bytes an iteration, the store 16: they meet
// periodically, which is not decided, so the arcs are the conservative ones
// at distance one.
// CHECK-LABEL: lvx_func.func @strides_differ
// CHECK: lvx.ii = 5 : i64

// A loop-invariant address read and written every iteration: it meets
// itself at every distance, distance one included. The circuit's five
// cycles then hold the whole body in one stage, so the loop is left
// unpipelined and unannotated -- without the arc it would pipeline at II 1.
// CHECK-LABEL: lvx_func.func @invariant
// CHECK-NOT: lvx.ii
// CHECK-LABEL: lvx_func.func @quad_in_place

// 128-bit accesses at stride 16: the pair of lanes read and written in
// place, at stride 16 -- the same element, so no cross arc.
// CHECK: lvx.ii = 1 : i64

// 128-bit accesses at stride 8: each touches the next iteration's first
// half, so the store reaches the next load.
// CHECK-LABEL: lvx_func.func @overlapping_quads
// CHECK: lvx.ii = 5 : i64

lvx_func.func @same_element(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 0 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @distance3(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 24 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @beyond_trip(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 3 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 24 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @far(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 80 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @strides_differ(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %q = lvx.addx16d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %q, 0 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @invariant(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %v = lvx.ld %base, 0 : i64 : (!lvx.reg<r0>) -> !lvx.reg
    %s = lvx.addd %v, %i : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %base, 0 : i64 : (!lvx.reg, !lvx.reg<r0>)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @quad_in_place(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx16d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.lq %p, 0 : i64 : (!lvx.reg) -> !lvx.pair
    %s = lvx.adddp %v, %v : (!lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.sq %s, %p, 0 : i64 : (!lvx.pair, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @overlapping_quads(%base: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %base : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.lq %p, 0 : i64 : (!lvx.reg) -> !lvx.pair
    %s = lvx.adddp %v, %v : (!lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.sq %s, %p, 0 : i64 : (!lvx.pair, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}
