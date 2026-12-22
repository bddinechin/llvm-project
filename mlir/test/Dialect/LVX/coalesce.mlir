// -lvx-coalesce: adjacent 64-bit accesses into 128-bit ones, then adjacent
// 128-bit ones into 256-bit ones -- by default only where the merge lowers
// the modulo scheduling bound, i.e. where the LSUs or MEMW bind.
//
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-coalesce))' | FileCheck %s
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-coalesce{force=1}))' | FileCheck %s --check-prefix=FORCE

// The VEC=4 SAXPY body unrolled by 2: four `lq` and two `sq` a trip against
// two LSUs and one MEMW, ResMII 3. Merged, two `lo` and one `so`. The
// accumulators are tied to lanes 0 and 2 of the `y` quad, so the results
// are those lanes too and the stores merge.
// CHECK-LABEL: lvx_func.func @saxpy
// CHECK: lvx_scf.for
// CHECK: %[[X:.*]] = lvx.lo %{{.*}}, 0 : i64 {lvx.coalesced, lvx.object = array<i64: 0, 0>}
// CHECK: %[[X0:.*]] = lvx.lane %[[X]][0] : (!lvx.quad) -> !lvx.pair
// CHECK: %[[X1:.*]] = lvx.lane %[[X]][2] : (!lvx.quad) -> !lvx.pair
// CHECK: %[[Y:.*]] = lvx.lo %{{.*}}, 0 : i64 {lvx.coalesced, lvx.object = array<i64: 1, 1>}
// CHECK: %[[Y0:.*]] = lvx.lane %[[Y]][0]
// CHECK: %[[Y1:.*]] = lvx.lane %[[Y]][2]
// CHECK: %[[R0:.*]] = lvx.ffmawq %{{.*}}, %[[X0]], %[[Y0]]
// CHECK: %[[R1:.*]] = lvx.ffmawq %{{.*}}, %[[X1]], %[[Y1]]
// CHECK: %[[Q:.*]] = lvx.concat %[[R0]], %[[R1]] : (!lvx.pair, !lvx.pair) -> !lvx.quad
// CHECK: lvx.so %[[Q]], %{{.*}}, 0 : i64 {lvx.coalesced, lvx.object = array<i64: 1, 1>}
// CHECK-NOT: lvx.lq
// CHECK-NOT: lvx.sq
// CHECK-LABEL: lvx_func.func @sum4
lvx_func.func @saxpy(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %a: !lvx.reg<r2>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 8 : i64 : !lvx.reg
  %s = lvx.splatwq %a : (!lvx.reg<r2>) -> !lvx.pair
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vx0 = lvx.lq %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.pair
    %vy0 = lvx.lq %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg) -> !lvx.pair
    %vx1 = lvx.lq %px, 16 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.pair
    %vy1 = lvx.lq %py, 16 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg) -> !lvx.pair
    %r0 = lvx.ffmawq %s, %vx0, %vy0 : (!lvx.pair, !lvx.pair, !lvx.pair) -> !lvx.pair
    %r1 = lvx.ffmawq %s, %vx1, %vy1 : (!lvx.pair, !lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.sq %r0, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.pair, !lvx.reg)
    lvx.sq %r1, %py, 16 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.pair, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// Four `ld` of one array summed: the 64-bit rung makes two `lq`, the
// 128-bit one a `lo`, each value a lane of a lane. But the four loads (2 a
// slot on the LSUs) tie with the five TINY-class ALU ops (2 a slot on the
// four TINY slots): the merge leaves the bound at 2, and the default keeps
// the loads apart.
// CHECK-COUNT-4: lvx.ld
// CHECK-NOT: lvx.lo
// CHECK: lvx_scf.yield
// FORCE-LABEL: lvx_func.func @sum4
// FORCE: %[[O:.*]] = lvx.lo %{{.*}}, 0 : i64
// FORCE: %[[P0:.*]] = lvx.lane %[[O]][0] : (!lvx.quad) -> !lvx.pair
// FORCE: %[[P1:.*]] = lvx.lane %[[O]][2] : (!lvx.quad) -> !lvx.pair
// FORCE-DAG: lvx.lane %[[P0]][0] : (!lvx.pair) -> !lvx.reg
// FORCE-DAG: lvx.lane %[[P0]][1] : (!lvx.pair) -> !lvx.reg
// FORCE-DAG: lvx.lane %[[P1]][0] : (!lvx.pair) -> !lvx.reg
// FORCE-DAG: lvx.lane %[[P1]][1] : (!lvx.pair) -> !lvx.reg
// FORCE-NOT: lvx.ld
// FORCE: lvx_scf.yield
lvx_func.func @sum4(%x: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 4 : i64 : !lvx.reg
  %z = lvx.li 0 : i64 : !lvx.reg
  %r = lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg iter_args(%z) : (!lvx.reg) -> (!lvx.reg) {
  ^bb0(%i: !lvx.reg, %acc: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v0 = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %v1 = lvx.ld %p, 8 : i64 : (!lvx.reg) -> !lvx.reg
    %v2 = lvx.ld %p, 16 : i64 : (!lvx.reg) -> !lvx.reg
    %v3 = lvx.ld %p, 24 : i64 : (!lvx.reg) -> !lvx.reg
    %s0 = lvx.addd %v0, %v1 : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %s1 = lvx.addd %v2, %v3 : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %s2 = lvx.addd %s0, %s1 : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %s = lvx.addd %acc, %s2 : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx_scf.yield %s : !lvx.reg
  }
  %o = lvx.move %r : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %o : !lvx.reg<r0>
}

// Two `lq` against a long chain of ALU work: the LSUs do not bind, so the
// default leaves the loads apart and `force` merges them.
// CHECK-LABEL: lvx_func.func @alu_bound
// CHECK-COUNT-2: lvx.lq
// CHECK-NOT: lvx.lo
// FORCE-LABEL: lvx_func.func @alu_bound
// FORCE: lvx.lo
// FORCE-NOT: lvx.lq
lvx_func.func @alu_bound(%x: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %a = lvx.lq %p, 0 : i64 : (!lvx.reg) -> !lvx.pair
    %b = lvx.lq %p, 16 : i64 : (!lvx.reg) -> !lvx.pair
    %c = lvx.fmulwq %a, %b : (!lvx.pair, !lvx.pair) -> !lvx.pair
    %d = lvx.fmulwq %c, %c : (!lvx.pair, !lvx.pair) -> !lvx.pair
    %e = lvx.fmulwq %d, %d : (!lvx.pair, !lvx.pair) -> !lvx.pair
    %f = lvx.fmulwq %e, %e : (!lvx.pair, !lvx.pair) -> !lvx.pair
    %g = lvx.fmulwq %f, %f : (!lvx.pair, !lvx.pair) -> !lvx.pair
    %h = lvx.fmulwq %g, %g : (!lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.sq %h, %p, 64 : i64 : (!lvx.pair, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// A store between the two loads that may reach the later one's bytes (no
// object tags, another base): the merge would move that load above it.
// FORCE-LABEL: lvx_func.func @blocked
// FORCE-COUNT-2: lvx.lq
// FORCE-NOT: lvx.lo
lvx_func.func @blocked(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %a = lvx.lq %p, 0 : i64 : (!lvx.reg) -> !lvx.pair
    lvx.sq %a, %y, 0 : i64 : (!lvx.pair, !lvx.reg<r1>)
    %b = lvx.lq %p, 16 : i64 : (!lvx.reg) -> !lvx.pair
    lvx.sq %b, %y, 64 : i64 : (!lvx.pair, !lvx.reg<r1>)
    lvx_scf.yield
  }
  lvx_func.return
}
