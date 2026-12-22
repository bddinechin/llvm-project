// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-allocate-registers))' | FileCheck %s

// Straight-line code, and what it exercises is the lifetime convention: a
// value occupies its register from one cycle *after* its defining op to the
// op that last reads it, so an operand dying at op n and the result of op n
// share a register (lvx-mlir/docs/RegisterAllocation.md, "The lifetime
// convention"). Every copy in this function is therefore gone -- both ABI
// copy-ins and the copy into the pinned return register became identities
// and the sweep deleted them, leaving `addd` and `muld` over r0/r1 alone.
//
// Until 2026-10-14 that reuse happened only against a *fixed* interval, the
// rest of the allocator modelling every definition as an early clobber; LVX
// has no early-clobber operation, and every read in a bundle precedes every
// write, so the exception became the rule.
// CHECK-LABEL: lvx_func.func @straight
// CHECK-NEXT: %0 = lvx.addd %arg0, %arg1 : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r1>
// CHECK-NEXT: %1 = lvx.muld %0, %arg0 : (!lvx.reg<r1>, !lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %1 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @straight(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.addd %0, %1 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %3 = lvx.muld %2, %0 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %4 = lvx.move %3 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %4 : !lvx.reg<r0>
}

// A branch diamond: `%ov`/`%0` passes through `^bb1` with no direct
// reference in it and must keep one register the whole way through.
// CHECK-LABEL: lvx_func.func @branches
// CHECK-NEXT: lvx_cf.cond_br wnez %arg1 : !lvx.reg<r1>, ^bb1, ^bb2
// CHECK-NEXT: ^bb1:  // pred: ^bb0
// CHECK-NEXT: lvx_cf.br ^bb2
// CHECK-NEXT: ^bb2:  // 2 preds: ^bb0, ^bb1
// CHECK-NEXT: %0 = lvx.addd %arg0, %arg0 : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %0 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @branches(%a: !lvx.reg<r0>, %cond: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %ov = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %c = lvx.move %cond : (!lvx.reg<r1>) -> !lvx.reg
  lvx_cf.cond_br wnez %c : !lvx.reg, ^bb1, ^bb2
^bb1:
  lvx_cf.br ^bb2
^bb2:
  %r = lvx.addd %ov, %ov : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %p = lvx.move %r : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// A `lvx_cf.br` carrying a block argument -- mirrors the shape
// `-convert-to-lvx`'s `FuncFuncToLVX` pattern always produces for a
// function's entry block (copy ABI args in, then branch into the real
// body block). The branch operand (`%0`) and the destination block
// argument (`^bb1`'s own `%1`) are two distinct SSA values with no
// explicit use connecting them beyond the branch edge itself -- they must
// still be coalesced into the same register, or the branch becomes
// unrepresentable in real assembly (no move mechanism exists for a plain
// `goto`). This is not hypothetical: this exact shape produced a
// type-mismatch verifier error the first time a real
// `-convert-to-lvx`-produced kernel was ever run through this pass end to
// end (lvx-mlir/docs/EndToEndValidation.md) -- every prior hand-written test
// happened to only use argument-less blocks for `lvx_cf.br`.
// CHECK-LABEL: lvx_func.func @branch_args
// CHECK-NEXT: lvx_cf.br ^bb1(%arg0 : !lvx.reg<r0>)
// CHECK-NEXT: ^bb1(%0: !lvx.reg<r0>):  // pred: ^bb0
// CHECK-NEXT: lvx_func.return %0 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @branch_args(%a: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  lvx_cf.br ^bb1(%0 : !lvx.reg)
^bb1(%1: !lvx.reg):
  %2 = lvx.move %1 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %2 : !lvx.reg<r0>
}

// `lvx_scf.for`: the loop-carried channel (`%init` -> `%acc` -> `%use` ->
// the op's own result `%r`) must all end up pinned to the *same* physical
// register, per `ForOp`'s own verifier -- this is the coalescing rule from
// lvx-mlir/docs/RegisterAllocation.md ("Loop-carried register coalescing").
// CHECK-LABEL: lvx_func.func @loop
// CHECK-NEXT: %0 = lvx.li 0 : i64 : !lvx.reg<r1>
// CHECK-NEXT: %1 = lvx.li 10 : i64 : !lvx.reg<r2>
// CHECK-NEXT: %2 = lvx.li 1 : i64 : !lvx.reg<r3>
// CHECK-NEXT: %3 = lvx.li 0 : i64 : !lvx.reg<r4>
// CHECK-NEXT: %4 = lvx_scf.for %0 : !lvx.reg<r1> to %1 : !lvx.reg<r2> step %2 : !lvx.reg<r3> iter_args(%3) : (!lvx.reg<r4>) -> (!lvx.reg<r4>) {
// CHECK-NEXT: ^bb0(%arg1: !lvx.reg<r1>, %arg2: !lvx.reg<r4>):
// CHECK-NEXT: %6 = lvx.addd %arg2, %arg0 : (!lvx.reg<r4>, !lvx.reg<r0>) -> !lvx.reg<r4>
// CHECK-NEXT: lvx_scf.yield %6 : !lvx.reg<r4>
// CHECK-NEXT: }
// CHECK-NEXT: %5 = lvx.move %4 : (!lvx.reg<r4>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %5 : !lvx.reg<r0>
// CHECK-NEXT: }
// CHECK-NEXT: lvx_func.func private @callee(!lvx.reg<r0>) -> !lvx.reg<r0>
lvx_func.func @loop(%a: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %ov = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %lb = lvx.li 0 : i64 : !lvx.reg
  %ub = lvx.li 10 : i64 : !lvx.reg
  %step = lvx.li 1 : i64 : !lvx.reg
  %init = lvx.li 0 : i64 : !lvx.reg
  %r = lvx_scf.for %lb : !lvx.reg to %ub : !lvx.reg step %step : !lvx.reg iter_args(%init) : (!lvx.reg) -> (!lvx.reg) {
  ^bb0(%iv: !lvx.reg, %acc: !lvx.reg):
    %use = lvx.addd %acc, %ov : (!lvx.reg, !lvx.reg) -> !lvx.reg
    lvx_scf.yield %use : !lvx.reg
  }
  %p = lvx.move %r : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// `%live` is defined before the call and used after it, so it must not
// land in a caller-saved register -- it should be forced into the first
// callee-saved candidate (r14), per the "Call clobbering" mechanism.
//
// `@caller` itself executes a call, so it's non-leaf and gets a
// prologue/epilogue purely for $ra even though nothing is spilled here
// (lvx-mlir/docs/RegisterAllocation.md, "Return-address save/restore"): $ra is
// snapshotted (`lvx.get` off an `lvx.reg_live_in : !lvx.reg<ra>`, then
// `lvx.sd`, both r61) right after the frame is established, and restored
// (`lvx.ld` + `lvx.set`) right before the epilogue's stack-pointer restore
// -- otherwise `@callee`'s own `call` would silently overwrite `@caller`'s
// $ra before its own `ret` uses it. Those two were the hand-written
// `lvx.getra`/`lvx.setra` pseudos until the register enum could name a
// system register (design document O5); they are generated ops now, and
// `lvx.set`'s result IS $ra rather than the op having none.
//
// This also exercises the callee-saved save/restore: `%live` above is
// forced into r14, which is callee-saved, so the caller's own r14 has to
// be preserved. The frame therefore needs 16 bytes, not 8 -- slot 0 for
// $ra, slot 8 for r14 -- rounded up to 32 so the stack pointer stays 32-byte
// aligned, and the prologue names the incoming register with
// `lvx.reg_live_in` (which emits nothing) so an ordinary `lvx.sd` can
// store it. The restore is that same `lvx.ld` -- whose *result* typed
// !lvx.reg<r14> already is `ld $r14 = 8[$r12]` -- followed by
// `lvx.reg_live_out`, which also emits nothing and says only that r14 must
// hold that value on exit. That one is load-bearing: nothing consumes the
// load's result, and `lvx.ld` declares MemoryEffects<[MemRead]>, so without
// it `-canonicalize` deletes the restore as a trivially dead read. Until
// the save/restore pair was added at all,
// `@caller` clobbered its caller's r14 outright -- an ABI violation
// against any lvx-gcc-compiled caller.
// CHECK-LABEL: lvx_func.func @caller
// CHECK-NEXT: %0 = lvx.sp : !lvx.reg<r12>
// CHECK-NEXT: %1 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %2 = lvx.sbfd %1, %0 : (!lvx.reg<r61>, !lvx.reg<r12>) -> !lvx.reg<r12>
// CHECK-NEXT: %3 = lvx.reg_live_in : !lvx.reg<ra>
// CHECK-NEXT: %4 = lvx.get %3 : (!lvx.reg<ra>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx.sd %4, %2, 0 : i64 {lvx.frame} : (!lvx.reg<r61>, !lvx.reg<r12>)
// CHECK-NEXT: %5 = lvx.reg_live_in : !lvx.reg<r14>
// CHECK-NEXT: lvx.sd %5, %2, 8 : i64 {lvx.frame} : (!lvx.reg<r14>, !lvx.reg<r12>)
// CHECK-NEXT: %6 = lvx.move %arg0 : (!lvx.reg<r0>) -> !lvx.reg<r14>
// CHECK-NEXT: %7 = lvx_func.call @callee(%arg0) : (!lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: %8 = lvx.addd %6, %7 : (!lvx.reg<r14>, !lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: %9 = lvx.ld %2, 8 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r14>
// CHECK-NEXT: lvx.reg_live_out %9 : !lvx.reg<r14>
// CHECK-NEXT: %10 = lvx.ld %2, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %11 = lvx.set %10 : (!lvx.reg<r61>) -> !lvx.reg<ra>
// CHECK-NEXT: %12 = lvx.li 32 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %13 = lvx.addd %2, %12 : (!lvx.reg<r12>, !lvx.reg<r61>) -> !lvx.reg<r12>
// CHECK-NEXT: lvx_func.return %8 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func private @callee(!lvx.reg<r0>) -> !lvx.reg<r0>
lvx_func.func @caller(%a: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %live = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %r = lvx_func.call @callee(%a) : (!lvx.reg<r0>) -> !lvx.reg<r0>
  %use = lvx.addd %live, %r : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
  %p = lvx.move %use : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// `lvx.ffmad`/`lvx.ffmsd`/`lvx.ffmaw`/`lvx.ffmsw` have no separate
// destination register on real hardware -- the `c` operand and the op's
// own result must be coalesced into one physical register
// (lvx-mlir/docs/RegisterAllocation.md, "`ffma`/`ffms` accumulator
// coalescing"). `%2` (the accumulator) is *also* read after the ffma, so
// `insertFmaAccumulatorPreservingCopies` inserts a copy -- and the copy
// goes into the **ffma**, not into the other reader.
//
// That direction matters. Copying for the *reader* only works when every
// other reader follows the ffma, because the copy must sit where `c` is
// still intact, i.e. immediately before it. A reader placed earlier would
// be rewired to a value defined after it (`operand #N does not dominate
// this use`), and a reader inside a loop would silently read the
// overwritten register on its next iteration. Copying into the ffma leaves
// `%2` untouched for every reader, whatever its position; the value
// overwritten in place is `%3`, which has exactly one reader.
//
// So `%3`/`%4` share `r2` -- accumulator and result, as the hardware
// requires -- while `%5` still reads `%2` in `r1`, the pre-ffma value.
// CHECK-LABEL: lvx_func.func @ffma_preserve
// CHECK-NEXT: %0 = lvx.move %arg2 : (!lvx.reg<r2>) -> !lvx.reg<r3>
// CHECK-NEXT: %1 = lvx.ffmad %arg0, %arg1, %0 : (!lvx.reg<r0>, !lvx.reg<r1>, !lvx.reg<r3>) -> !lvx.reg<r3>
// CHECK-NEXT: %2 = lvx.addd %1, %arg2 : (!lvx.reg<r3>, !lvx.reg<r2>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %2 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @ffma_preserve(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>, %acc: !lvx.reg<r2>) -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.move %acc : (!lvx.reg<r2>) -> !lvx.reg
  %3 = lvx.ffmad %0, %1, %2 : (!lvx.reg, !lvx.reg, !lvx.reg) -> !lvx.reg
  %4 = lvx.addd %3, %2 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %p = lvx.move %4 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// The accumulator read *before* the ffma. This is the case the original
// copy-the-reader scheme could not express: the copy has to sit immediately
// before the ffma, so redirecting an earlier reader to it produced
// `operand #1 does not dominate this use` and the pass failed outright.
// Copying into the ffma instead leaves the earlier reader alone.
// CHECK-LABEL: lvx_func.func @ffma_accumulator_read_earlier
// CHECK-NEXT: %0 = lvx.faddd %arg0, %arg1 : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r2>
// CHECK-NEXT: %1 = lvx.ffmad %0, %arg0, %arg1 : (!lvx.reg<r2>, !lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r1>
// CHECK-NEXT: %2 = lvx.move %1 : (!lvx.reg<r1>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %2 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @ffma_accumulator_read_earlier(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>)
    -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.faddd %0, %1 : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %3 = lvx.ffmad %2, %0, %1 : (!lvx.reg, !lvx.reg, !lvx.reg) -> !lvx.reg
  %p = lvx.move %3 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// `cmoved` is a predicated in-place move: `cmoved.cond $rZ? $rW = $rY` leaves
// the destination alone when the guard fails, so the destination's prior value
// is live into the op. The dialect models that as a 3-operand select, which is
// what SSA requires, and operand #2 (the false-case value) must therefore land
// in the result's register -- the same tie `ffma`'s accumulator has, and for
// the same reason. Before this, `cmoved` was declared but not emittable at all.
// CHECK-LABEL: lvx_func.func @cmove_tied
// CHECK-NEXT: %0 = lvx.cmoved dnez %arg0, %arg1, %arg2 : (!lvx.reg<r0>, !lvx.reg<r1>, !lvx.reg<r2>) -> !lvx.reg<r2>
// CHECK-NEXT: %1 = lvx.move %0 : (!lvx.reg<r2>) -> !lvx.reg<r0>
// CHECK-NEXT: lvx_func.return %1 : !lvx.reg<r0>
// CHECK-NEXT: }
lvx_func.func @cmove_tied(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>, %c: !lvx.reg<r2>)
    -> !lvx.reg<r0> {
  %0 = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %1 = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %2 = lvx.move %c : (!lvx.reg<r2>) -> !lvx.reg
  %3 = lvx.cmoved dnez %0, %1, %2 : (!lvx.reg, !lvx.reg, !lvx.reg) -> !lvx.reg
  %p = lvx.move %3 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}

// Callee-saved registers are saved and restored as few at a time as the
// aligned tuples allow (lvx-gcc packs them the same way). Six values live
// across the call take r14 and r18-r22: r14 is saved alone (r15 is
// caller-saved), r18r19 by one `sq`, and r20-r23 by one `so` -- r23 is not
// used, but r20/r21 and r22 fill both halves of the quad, and restoring an
// untouched callee-saved register gives the caller back the value it
// already holds. Each store reads its tuple through an `lvx.concat` of
// `lvx.reg_live_in`s, and each `lq`/`lo` restore is split by `lvx.lane`s
// into one `lvx.reg_live_out` per register; all four pseudos emit nothing.
// The slots need 8 + 8 + 16 + 32 = 64 bytes, already a multiple of 32.
// CHECK-LABEL: lvx_func.func @packed
// CHECK-NEXT: %0 = lvx.sp : !lvx.reg<r12>
// CHECK-NEXT: %1 = lvx.li 64 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %2 = lvx.sbfd %1, %0 : (!lvx.reg<r61>, !lvx.reg<r12>) -> !lvx.reg<r12>
// CHECK-NEXT: %3 = lvx.reg_live_in : !lvx.reg<ra>
// CHECK-NEXT: %4 = lvx.get %3 : (!lvx.reg<ra>) -> !lvx.reg<r61>
// CHECK-NEXT: lvx.sd %4, %2, 0 : i64 {lvx.frame} : (!lvx.reg<r61>, !lvx.reg<r12>)
// CHECK-NEXT: %5 = lvx.reg_live_in : !lvx.reg<r14>
// CHECK-NEXT: lvx.sd %5, %2, 8 : i64 {lvx.frame} : (!lvx.reg<r14>, !lvx.reg<r12>)
// CHECK-NEXT: %6 = lvx.reg_live_in : !lvx.reg<r18>
// CHECK-NEXT: %7 = lvx.reg_live_in : !lvx.reg<r19>
// CHECK-NEXT: %8 = lvx.concat %6, %7 : (!lvx.reg<r18>, !lvx.reg<r19>) -> !lvx.pair<r18r19>
// CHECK-NEXT: lvx.sq %8, %2, 16 : i64 {lvx.frame} : (!lvx.pair<r18r19>, !lvx.reg<r12>)
// CHECK-NEXT: %9 = lvx.reg_live_in : !lvx.reg<r20>
// CHECK-NEXT: %10 = lvx.reg_live_in : !lvx.reg<r21>
// CHECK-NEXT: %11 = lvx.reg_live_in : !lvx.reg<r22>
// CHECK-NEXT: %12 = lvx.reg_live_in : !lvx.reg<r23>
// CHECK-NEXT: %13 = lvx.concat %9, %10, %11, %12 : (!lvx.reg<r20>, !lvx.reg<r21>, !lvx.reg<r22>, !lvx.reg<r23>) -> !lvx.quad<r20r21r22r23>
// CHECK-NEXT: lvx.so %13, %2, 32 : i64 {lvx.frame} : (!lvx.quad<r20r21r22r23>, !lvx.reg<r12>)
// CHECK-NEXT: %14 = lvx.move %arg0 : (!lvx.reg<r0>) -> !lvx.reg<r14>
// CHECK-NEXT: %15 = lvx.move %arg1 : (!lvx.reg<r1>) -> !lvx.reg<r18>
// CHECK-NEXT: %16 = lvx.move %arg2 : (!lvx.reg<r2>) -> !lvx.reg<r19>
// CHECK-NEXT: %17 = lvx.move %arg3 : (!lvx.reg<r3>) -> !lvx.reg<r20>
// CHECK-NEXT: %18 = lvx.move %arg4 : (!lvx.reg<r4>) -> !lvx.reg<r21>
// CHECK-NEXT: %19 = lvx.move %arg5 : (!lvx.reg<r5>) -> !lvx.reg<r22>
// CHECK-NEXT: %20 = lvx_func.call @callee(%arg0) : (!lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: %21 = lvx.addd %14, %20 : (!lvx.reg<r14>, !lvx.reg<r0>) -> !lvx.reg<r0>
// CHECK-NEXT: %22 = lvx.addd %21, %15 : (!lvx.reg<r0>, !lvx.reg<r18>) -> !lvx.reg<r0>
// CHECK-NEXT: %23 = lvx.addd %22, %16 : (!lvx.reg<r0>, !lvx.reg<r19>) -> !lvx.reg<r0>
// CHECK-NEXT: %24 = lvx.addd %23, %17 : (!lvx.reg<r0>, !lvx.reg<r20>) -> !lvx.reg<r0>
// CHECK-NEXT: %25 = lvx.addd %24, %18 : (!lvx.reg<r0>, !lvx.reg<r21>) -> !lvx.reg<r0>
// CHECK-NEXT: %26 = lvx.addd %25, %19 : (!lvx.reg<r0>, !lvx.reg<r22>) -> !lvx.reg<r0>
// CHECK-NEXT: %27 = lvx.ld %2, 8 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r14>
// CHECK-NEXT: lvx.reg_live_out %27 : !lvx.reg<r14>
// CHECK-NEXT: %28 = lvx.lq %2, 16 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.pair<r18r19>
// CHECK-NEXT: %29 = lvx.lane %28[0] : (!lvx.pair<r18r19>) -> !lvx.reg<r18>
// CHECK-NEXT: lvx.reg_live_out %29 : !lvx.reg<r18>
// CHECK-NEXT: %30 = lvx.lane %28[1] : (!lvx.pair<r18r19>) -> !lvx.reg<r19>
// CHECK-NEXT: lvx.reg_live_out %30 : !lvx.reg<r19>
// CHECK-NEXT: %31 = lvx.lo %2, 32 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.quad<r20r21r22r23>
// CHECK-NEXT: %32 = lvx.lane %31[0] : (!lvx.quad<r20r21r22r23>) -> !lvx.reg<r20>
// CHECK-NEXT: lvx.reg_live_out %32 : !lvx.reg<r20>
// CHECK-NEXT: %33 = lvx.lane %31[1] : (!lvx.quad<r20r21r22r23>) -> !lvx.reg<r21>
// CHECK-NEXT: lvx.reg_live_out %33 : !lvx.reg<r21>
// CHECK-NEXT: %34 = lvx.lane %31[2] : (!lvx.quad<r20r21r22r23>) -> !lvx.reg<r22>
// CHECK-NEXT: lvx.reg_live_out %34 : !lvx.reg<r22>
// CHECK-NEXT: %35 = lvx.lane %31[3] : (!lvx.quad<r20r21r22r23>) -> !lvx.reg<r23>
// CHECK-NEXT: lvx.reg_live_out %35 : !lvx.reg<r23>
// CHECK-NEXT: %36 = lvx.ld %2, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r61>
// CHECK-NEXT: %37 = lvx.set %36 : (!lvx.reg<r61>) -> !lvx.reg<ra>
// CHECK-NEXT: %38 = lvx.li 64 : i64 : !lvx.reg<r61>
// CHECK-NEXT: %39 = lvx.addd %2, %38 : (!lvx.reg<r12>, !lvx.reg<r61>) -> !lvx.reg<r12>
// CHECK-NEXT: lvx_func.return %26 : !lvx.reg<r0>
// CHECK-NEXT: }
// CHECK-NEXT: }
lvx_func.func @packed(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>, %c: !lvx.reg<r2>,
                      %d: !lvx.reg<r3>, %e: !lvx.reg<r4>, %f: !lvx.reg<r5>)
    -> !lvx.reg<r0> {
  %la = lvx.move %a : (!lvx.reg<r0>) -> !lvx.reg
  %lb = lvx.move %b : (!lvx.reg<r1>) -> !lvx.reg
  %lc = lvx.move %c : (!lvx.reg<r2>) -> !lvx.reg
  %ld = lvx.move %d : (!lvx.reg<r3>) -> !lvx.reg
  %le = lvx.move %e : (!lvx.reg<r4>) -> !lvx.reg
  %lf = lvx.move %f : (!lvx.reg<r5>) -> !lvx.reg
  %r = lvx_func.call @callee(%a) : (!lvx.reg<r0>) -> !lvx.reg<r0>
  %s1 = lvx.addd %la, %r : (!lvx.reg, !lvx.reg<r0>) -> !lvx.reg
  %s2 = lvx.addd %s1, %lb : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %s3 = lvx.addd %s2, %lc : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %s4 = lvx.addd %s3, %ld : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %s5 = lvx.addd %s4, %le : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %s6 = lvx.addd %s5, %lf : (!lvx.reg, !lvx.reg) -> !lvx.reg
  %p = lvx.move %s6 : (!lvx.reg) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}
