// -lvx-unroll (lvx-csw/docs/lvx-mlir-unrolling.md): the factor chosen from
// the modulo scheduling bounds with the copies' accesses coalesced, the copies' induction folded into the
// displacements, the remainder of a constant and of a run-time trip count,
// and lvx.safelen divided by the factor.
//
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll))' | FileCheck %s --check-prefix=AUTO
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{coalesce=0}))' | FileCheck %s --check-prefix=NOCO
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=4}))' | FileCheck %s --check-prefix=LOOP
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=4 remainder=superblock}))' | FileCheck %s --check-prefix=SB
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=2 remainder=guard coalesce=0}))' | FileCheck %s --check-prefix=GUARD
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=2 remainder=guard coalesce=0},lvx-modulo-schedule{engine=dsp},lvx-pipeline))' | FileCheck %s --check-prefix=GPIPE
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=2 remainder=guard coalesce=0}))' -o /dev/null 2>&1 | FileCheck %s --check-prefix=REMARK
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=2},lvx-modulo-schedule{engine=dsp},lvx-pipeline))' | FileCheck %s --check-prefix=CPIPE
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-unroll{factor=2},lvx-modulo-schedule{engine=dsp inductive-relaxation=true},lvx-pipeline))' | FileCheck %s --check-prefix=RELAX

// AUTO-LABEL: lvx_func.func @saxpy
// AUTO: %[[STEP:.*]] = lvx.li 2 : i64
// AUTO: lvx_scf.for %{{.*}} to %{{.*}} step %[[STEP]]
// AUTO: %[[PX:.*]] = lvx.addx4d
// AUTO: lvx.lwz %[[PX]], 0
// AUTO: %[[PY:.*]] = lvx.addx4d
// AUTO: lvx.lwz %[[PY]], 0
// AUTO: lvx.sw %{{.*}}, %[[PY]], 0
// AUTO-NOT: lvx.addx4d
// AUTO: lvx.lwz %[[PX]], 4
// AUTO: lvx.lwz %[[PY]], 4
// AUTO: lvx.sw %{{.*}}, %[[PY]], 4
// AUTO-NEXT: {{^ *}$}}

// AUTO-LABEL: lvx_func.func @whole
// AUTO: %[[TWO:.*]] = lvx.li 2 : i64
// AUTO: lvx_scf.for %{{.*}} step %[[TWO]]
// AUTO: %[[Q:.*]] = lvx.lq %[[P:.*]], 0 : i64
// AUTO-NOT: lvx.ld
// AUTO: %[[V:.*]] = lvx.concat
// AUTO: lvx.sq %[[V]], %[[P]], 0 : i64
// AUTO-NOT: lvx.sd
// AUTO: lvx_func.return

// The same loop without coalescing: no factor beats the bound of 1.
// NOCO-LABEL: lvx_func.func @whole
// NOCO: %[[ONE:.*]] = lvx.li 1 : i64
// NOCO: lvx_scf.for %{{.*}} step %[[ONE]]
// NOCO-COUNT-1: lvx.ld
// NOCO: lvx_func.return

// 63 by 4: 15 trips to 60, then 60, 61 and 62 in straight line.
// LOOP-LABEL: lvx_func.func @constant_remainder
// LOOP: %[[END:.*]] = lvx.li 60 : i64
// LOOP: %[[FOUR:.*]] = lvx.li 4 : i64
// LOOP: %[[SUM:.*]] = lvx_scf.for %{{.*}} to %[[END]] : !lvx.reg step %[[FOUR]]
// LOOP-COUNT-4: lvx.ld
// LOOP: lvx_scf.yield
// LOOP: lvx.li 60 : i64
// LOOP: lvx.addd %[[SUM]]
// LOOP: lvx.li 61 : i64
// LOOP: lvx.li 62 : i64
// LOOP-NOT: lvx.li 63
// LOOP: lvx_func.return

// LOOP-LABEL: lvx_func.func @runtime
// LOOP: %[[N:.*]] = lvx.move %arg1
// LOOP: %[[M:.*]] = lvx.sbfd %{{.*}}, %[[N]]
// LOOP: %[[Q:.*]] = lvx.srsd_i %[[M]], 2
// LOOP: %[[SPAN:.*]] = lvx.slld_i %[[Q]], 2
// LOOP: %[[MID:.*]] = lvx.addd %{{.*}}, %[[SPAN]]
// LOOP: %[[MAIN:.*]] = lvx_scf.for %{{.*}} to %[[MID]]
// LOOP-COUNT-4: lvx.ld
// LOOP: lvx_scf.for %[[MID]] : !lvx.reg to %[[N]] : !lvx.reg step %{{.*}} iter_args(%[[MAIN]])
// LOOP-COUNT-1: lvx.ld
// LOOP: } {lvx.unroll_remainder}

// The remainder as a superblock: three copies, copy j behind a dlez exit on
// n - mid - j, each exit leaving with the sum so far.
// SB-LABEL: lvx_func.func @runtime
// SB: %[[MAIN:.*]] = lvx_scf.for
// SB-NOT: lvx.unroll_remainder
// SB: lvx_scf.loop token(%[[L:.*]]) -> (!lvx.reg) {
// SB: %[[LEFT:.*]] = lvx.sbfd
// SB: lvx_scf.if dlez %[[LEFT]]
// SB-NEXT: lvx_scf.break [%[[L]]] %[[MAIN]]
// SB: %[[S0:.*]] = lvx.addd %[[MAIN]]
// SB: %[[LEFT1:.*]] = lvx.addd_i %[[LEFT]], -1
// SB: lvx_scf.if dlez %[[LEFT1]]
// SB-NEXT: lvx_scf.break [%[[L]]] %[[S0]]
// SB: %[[S1:.*]] = lvx.addd %[[S0]]
// SB: %[[LEFT2:.*]] = lvx.addd_i %[[LEFT]], -2
// SB: lvx_scf.if dlez %[[LEFT2]]
// SB-NEXT: lvx_scf.break [%[[L]]] %[[S1]]
// SB: %[[S2:.*]] = lvx.addd %[[S1]]
// SB: lvx_scf.break [%[[L]]] %[[S2]]

// remainder=guard: ceil(n / 2) trips and no remainder loop. Copy 1 is the
// dead one of the last trip when n is odd: its loads are `.s`, which cannot
// fault one element past the end, and its store is guarded on n - i - 1.
// GUARD-LABEL: lvx_func.func @saxpy_n
// GUARD: %[[M:.*]] = lvx.sbfd
// GUARD-NEXT: %[[M1:.*]] = lvx.addd_i %[[M]], 1
// GUARD-NEXT: lvx.srsd_i %[[M1]], 1
// GUARD: lvx_scf.for
// GUARD-NEXT: ^bb0(%[[I:.*]]: !lvx.reg):
// GUARD: lvx.lwz %{{.*}}, 0 :
// GUARD: lvx.sw %{{.*}}, 0 :
// GUARD: %[[LEFT:.*]] = lvx.sbfd %[[I]], %[[N:.*]] :
// GUARD-NEXT: %[[C:.*]] = lvx.addd_i %[[LEFT]], -1
// GUARD-NEXT: lvx.lwz s %{{.*}}, 4
// GUARD-NEXT: lvx.lwz s %{{.*}}, 4
// GUARD-NEXT: lvx.ffmaw
// GUARD-NEXT: lvx.guarded dgtz %[[C]] {lvx.tail_guard}
// GUARD-NEXT: lvx.sw %{{.*}}, 4
// GUARD-NOT: lvx.unroll_remainder
// GUARD: lvx_func.return
//
// Without lvx.ignore_fp_flags (LVX.h) the dead copy's `ffmaw` may not run:
// over the zeros of its `.s` loads, inf * 0 would raise invalid for an
// iteration that does not exist. So the same loop takes the remainder loop.
// The decline is a remark, since the output alone is remainder=loop's.
// REMARK-DAG: remark: remainder=guard declined: the body holds a loop-carried value; the remainder loop instead
// REMARK-DAG: remark: remainder=guard declined: the body holds an operation that may raise FP flags in a copy past the count; the remainder loop instead (lvx.ignore_fp_flags, -convert-to-lvx=ignore-fp-flags, lets it speculate)
//
// GUARD-LABEL: lvx_func.func @saxpy_n_flags
// GUARD-NOT: lvx.guarded
// GUARD: lvx.unroll_remainder
// GUARD: lvx_func.return
//
// A vector loop under its own tail mask takes the guard without
// lvx.ignore_fp_flags. In the dead copy the `taild` mask has no lane set:
// the masked store writes nothing and needs no guard (a guard and a `maskm`
// prefix cannot share an instruction), the masked loads touch no memory and
// return zeros, so they stay as they are rather than `.s`, and the FMA
// computes 0 * 3.0 + 0, an exact zero that raises no flag.
// GUARD-LABEL: lvx_func.func @vaxpy_tail
// GUARD: lvx_scf.for
// GUARD-NOT: {{lvx.guarded|masked_load u?s }}
// GUARD: lvx.masked_store {{.*}}lvx.tail_mask
// GUARD-NOT: {{lvx.guarded|masked_load u?s }}
// GUARD: lvx.masked_store
// GUARD-NOT: {{lvx.guarded|lvx.unroll_remainder}}
// GUARD: lvx_func.return
//
// The same loop scaled by an argument may not: 0 * inf raises invalid.
// REMARK-DAG: remark: remainder=guard declined: the body holds an operation that may raise FP flags in a copy past the count
// GUARD-LABEL: lvx_func.func @vaxpy_tail_arg
// GUARD-NOT: lvx.guarded
// GUARD: lvx.unroll_remainder
//
// A store under a mask that is not the loop's tail would need the guard as
// well as its `maskm` prefix.
// REMARK-DAG: remark: remainder=guard declined: the body holds a store under a mask other than the loop's tail; the remainder loop instead
//
// The run-time pipeline takes the guard for the loop tail's: the kernel,
// which holds no instance of the last trip, stores plain and neither
// computes nor carries the condition; the drains keep it.
// GPIPE-LABEL: lvx_func.func @saxpy_n
// GPIPE: lvx_scf.for {{.*}} iter_args(
// GPIPE-NOT: lvx.guarded
// GPIPE-NOT: lvx.sbfd
// GPIPE: } {lvx.kernel_period = 12 : i64}
// GPIPE: lvx.guarded dgtz
//
// And the kernel of the rounded-up tail-masked loop has no mask: the masks
// of the copies are the tail's, like the guards.
// GPIPE-LABEL: lvx_func.func @vaxpy_tail
// GPIPE: lvx_scf.for {{.*}} iter_args(
// GPIPE-NOT: {{taild|masked_}}
// GPIPE: } {lvx.kernel_period
// GPIPE: lvx.masked_store

// LOOP-LABEL: lvx_func.func @safelen
// LOOP: {lvx.safelen = 2 : i64}
// LOOP: {lvx.safelen = 2147483647 : i64}
// LOOP-NOT: lvx.safelen
// LOOP: lvx_func.return

// SAXPY: three accesses against two LSUs, ResMII 2 for 1.5 bundles of
// work; two copies are three bundles, so `factor` = 0 picks 2. The two
// copies share their address registers, the second at displacement 4.
lvx_func.func @saxpy(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %a: !lvx.reg<r2>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %vx = lvx.lwz %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.reg
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vy = lvx.lwz %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg) -> !lvx.reg
    %r = lvx.ffmaw %a, %vx, %vy : (!lvx.reg<r2>, !lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sw %r, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// One load and one store against two LSUs: ResMII 1 is already whole, and
// no factor beats it -- unless the copies coalesce (-lvx-coalesce): two
// copies are one `lq` and one `sq`, the same two LSU slots for two
// iterations, so `factor` = 0 picks 2.
lvx_func.func @whole(%x: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %v, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sd %s, %p, 0 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// A carried sum over 63 elements by 2: 31 trips of two copies, then the
// 63rd element in straight line at index 62, reading the loop's result.
lvx_func.func @constant_remainder(%x: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 63 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  %z = lvx.li 0 : i64 : !lvx.reg
  %r = lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg iter_args(%z) : (!lvx.reg) -> (!lvx.reg) {
  ^bb0(%i: !lvx.reg, %acc: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %acc, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx_scf.yield %s : !lvx.reg
  }
  %o = lvx.move %r : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %o : !lvx.reg<r0>
}

// The same sum over a run-time count, by 4.
lvx_func.func @runtime(%x: !lvx.reg<r0>, %n: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r1>) -> !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  %z = lvx.li 0 : i64 : !lvx.reg
  %r = lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg iter_args(%z) : (!lvx.reg) -> (!lvx.reg) {
  ^bb0(%i: !lvx.reg, %acc: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %s = lvx.addd %acc, %v : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx_scf.yield %s : !lvx.reg
  }
  %o = lvx.move %r : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %o : !lvx.reg<r0>
}

// safelen by 4: 8 becomes 2, IVDEP's sentinel stays, 5 drops below 2.
lvx_func.func @safelen(%x: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 64 : i64 : !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    lvx.sd %v, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.safelen = 8 : i64}
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    lvx.sd %v, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.safelen = 2147483647 : i64}
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %p = lvx.addx8d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.ld %p, 0 : i64 : (!lvx.reg) -> !lvx.reg
    lvx.sd %v, %p, 8 : i64 : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.safelen = 5 : i64}
  lvx_func.return
}

lvx_func.func @saxpy_n(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %a: !lvx.reg<r2>, %n: !lvx.reg<r3>) attributes {lvx.ignore_fp_flags} {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r3>) -> !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %vx = lvx.lwz %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.reg
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vy = lvx.lwz %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg) -> !lvx.reg
    %r = lvx.ffmaw %a, %vx, %vy : (!lvx.reg<r2>, !lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sw %r, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @saxpy_n_flags(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %a: !lvx.reg<r2>, %n: !lvx.reg<r3>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r3>) -> !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %vx = lvx.lwz %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg) -> !lvx.reg
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vy = lvx.lwz %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg) -> !lvx.reg
    %r = lvx.ffmaw %a, %vx, %vy : (!lvx.reg<r2>, !lvx.reg, !lvx.reg) -> !lvx.reg
    lvx.sw %r, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

// A loop under its own tail mask is unrolled as lvx-gcc unfolds, under the
// default remainder too: ceil(m / 4) trips and no remainder loop. The last
// trip's copies past the count are disabled by their own masks, which have
// no lane set there, so nothing is guarded; the masks are marked as the
// tail's for -lvx-pipeline, whose kernel drops them.
// LOOP-LABEL: lvx_func.func @vaxpy_tail
// LOOP: %[[M:.*]] = lvx.srsd_i
// LOOP-NEXT: %[[M3:.*]] = lvx.addd_i %[[M]], 3
// LOOP-NEXT: lvx.srsd_i %[[M3]], 2
// LOOP: lvx_scf.for
// LOOP-NOT: lvx.guarded
// LOOP: lvx.masked_store {{.*}}lvx.tail_mask
// LOOP-NOT: {{lvx.guarded|lvx.unroll_remainder}}
// LOOP: lvx_func.return
//
// Coalesced, copies k and k + 1 are one 256-bit access under the union of
// their masks, `taild.v8` on copy k's operands, widened as theirs were; the
// kernel then issues them as plain `lo`/`so`, as the remainder form's
// unmasked copies are.
// CPIPE-LABEL: lvx_func.func @vaxpy_tail
// CPIPE: lvx.taild v8
// CPIPE: lvx_scf.for {{.*}} iter_args(
// CPIPE-NOT: {{taild|masked_|lvx.lq |lvx.sq }}
// CPIPE: lvx.so
// CPIPE-NOT: {{taild|masked_|lvx.lq |lvx.sq }}
// CPIPE: } {lvx.kernel_period
// CPIPE: lvx.masked_store {{.*}} : (!lvx.quad
//
// Inductive relaxation: the kernel's x and y accesses each read one pointer,
// an iter_arg bumped once a trip by the trip's 4 iterations of 32 bytes,
// their displacements absorbing how far each is from it -- no `addx4d` of
// the induction in the kernel, and an access after the bump reads the bumped
// pointer, a trip's stride less.
// Charged for that, the schedule reaches II 2 against the plain 3: a kernel
// period of 8 cycles for four iterations, where the plain one takes 12.
// RELAX-LABEL: lvx_func.func @vaxpy_tail
// RELAX: lvx_scf.for {{.*}} iter_args(
// RELAX-NEXT: ^bb0({{.*}}, %[[Y:arg[0-9]+]]: !lvx.reg, %[[X:arg[0-9]+]]: !lvx.reg):
// RELAX-NOT: {{addx4d|taild|masked_}}
// RELAX: lvx.so %{{.*}}, %[[Y]], 0
// RELAX: lvx.lo %[[X]], 32
// RELAX: lvx.lo %[[Y]], 160
// RELAX-NOT: addx4d
// RELAX: %[[X1:.*]] = lvx.addd_i %[[X]], 128
// RELAX: lvx.lo %[[X1]], 0
// RELAX: %[[Y1:.*]] = lvx.addd_i %[[Y]], 128
// RELAX: lvx.lo %[[Y1]], 128
// RELAX-NOT: addx4d
// RELAX: lvx_scf.yield {{.*}}, %[[Y1]], %[[X1]] :
// RELAX: } {lvx.kernel_period = 8 : i64}
//
// Where a copy past the count could raise a flag -- the scale is an
// argument, and 0 * inf is invalid -- the unrolled loop runs full iterations
// only, floor(n / 4) of them rounded down to the factor (no `addd_i 3`
// before the shift), so its copies load and store unmasked and the mask
// chains are gone; the remainder loop, at most four iterations of which the
// last may be partial, keeps them.
// LOOP-LABEL: lvx_func.func @vaxpy_tail_arg
// LOOP: %[[D:.*]] = lvx.sbfd
// LOOP-NEXT: lvx.srsd_i %[[D]], 2
// LOOP: lvx_scf.for
// LOOP-NOT: {{taild|masked_|lvx.unroll_remainder}}
// LOOP: lvx.s{{[qo]}}
// LOOP-NOT: {{taild|masked_|lvx.unroll_remainder}}
// LOOP: lvx_scf.for
// LOOP: lvx.taild
// LOOP: lvx.masked_store
// LOOP: } {lvx.unroll_remainder}
//
// A constant count, 29 elements by 4 lanes and by 4 copies: seven full
// iterations make one unrolled trip, unmasked, and the four left -- three
// full, then the partial one at 28 -- are straight-line copies keeping the
// mask.
// LOOP-LABEL: lvx_func.func @vtail29
// LOOP: lvx_scf.for
// LOOP-NOT: {{taild|masked_}}
// LOOP: lvx.so {{.*}}, 32 :
// LOOP-COUNT-4: lvx.masked_store
// LOOP-NOT: lvx_scf.for
// LOOP: lvx_func.return

lvx_func.func @vaxpy_tail(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %n: !lvx.reg<r2>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r2>) -> !lvx.reg
  %st = lvx.li 4 : i64 : !lvx.reg
  %z = lvx.li 0 : i64 : !lvx.reg
  %c = lvx.li 3.000000e+00 : f32 : !lvx.reg
  %k = lvx.splatwq %c : (!lvx.reg) -> !lvx.pair
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %left = lvx.sbfd %i, %hi : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %pos = lvx.maxd_i %left, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %t = lvx.taild v4 %z, %pos : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %m = lvx.extb4d %t : (!lvx.reg) -> !lvx.reg
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %vx = lvx.masked_load %m, %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg, !lvx.reg) -> !lvx.pair
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vy = lvx.masked_load %m, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg) -> !lvx.pair
    %r = lvx.ffmawq %k, %vx, %vy : (!lvx.pair, !lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.masked_store %r, %m, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.pair, !lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @vaxpy_tail_arg(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %n: !lvx.reg<r2>, %a: !lvx.reg<r3>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r2>) -> !lvx.reg
  %st = lvx.li 4 : i64 : !lvx.reg
  %z = lvx.li 0 : i64 : !lvx.reg
  %k = lvx.splatwq %a : (!lvx.reg<r3>) -> !lvx.pair
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %left = lvx.sbfd %i, %hi : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %pos = lvx.maxd_i %left, 0 : i64 : (!lvx.reg) -> !lvx.reg
    %t = lvx.taild v4 %z, %pos : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %m = lvx.extb4d %t : (!lvx.reg) -> !lvx.reg
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %vx = lvx.masked_load %m, %px, 0 : i64 {lvx.object = array<i64: 0, 0>} : (!lvx.reg, !lvx.reg) -> !lvx.pair
    %py = lvx.addx4d %i, %y : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    %vy = lvx.masked_load %m, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.reg, !lvx.reg) -> !lvx.pair
    %r = lvx.ffmawq %k, %vx, %vy : (!lvx.pair, !lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.masked_store %r, %m, %py, 0 : i64 {lvx.object = array<i64: 1, 1>} : (!lvx.pair, !lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @masked_other(%x: !lvx.reg<r0>, %n: !lvx.reg<r1>, %m: !lvx.reg<r2>) attributes {lvx.ignore_fp_flags} {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r1>) -> !lvx.reg
  %st = lvx.li 4 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.lq %px, 0 : i64 : (!lvx.reg) -> !lvx.pair
    lvx.masked_store %v, %m, %px, 16 : i64 : (!lvx.pair, !lvx.reg<r2>, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}

lvx_func.func @vtail29(%x: !lvx.reg<r0>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.li 29 : i64 : !lvx.reg
  %st = lvx.li 4 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %t = lvx.taild v4 %i, %hi : (!lvx.reg, !lvx.reg) -> !lvx.reg
    %m = lvx.extb4d %t : (!lvx.reg) -> !lvx.reg
    %px = lvx.addx4d %i, %x : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
    %v = lvx.masked_load %m, %px, 0 : i64 : (!lvx.reg, !lvx.reg) -> !lvx.pair
    %w = lvx.faddwq %v, %v : (!lvx.pair, !lvx.pair) -> !lvx.pair
    lvx.masked_store %w, %m, %px, 0 : i64 : (!lvx.pair, !lvx.reg, !lvx.reg)
    lvx_scf.yield
  }
  lvx_func.return
}
