//===- Passes.td - LVX dialect transform pass definitions ---*- tablegen -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_TRANSFORMS_PASSES
#define MLIR_DIALECT_LVX_TRANSFORMS_PASSES

include "mlir/Pass/PassBase.td"

def LVXAllocateRegistersPass
    : Pass<"lvx-allocate-registers", "::mlir::lvx_func::FuncOp"> {
  let summary = "Assign physical registers via linear scan, with spilling";
  let description = [{
    Steps 2 and 3 of the linear-scan register allocator described in
    lvx-mlir/docs/RegisterAllocation.md (Poletto & Sarkar, TOPLAS 1999, Fig. 1):
    runs `LVXLiveIntervals` (Step 1) to compute live intervals, coalesces
    each `lvx_scf.for` loop-carried channel (init operand / body iter_arg /
    yield operand / result) into a single allocation item, restricts
    register choice to callee-saved registers for any item whose range
    strictly straddles an `lvx_func.call`, then runs the standard
    increasing-start-order scan with `ExpireOldIntervals`, assigning each
    unfixed item the first free register in a fixed preference order --
    falling back to `SpillAtInterval` (spilling whichever of the current
    item or the furthest-ending spillable active item lives longer) when
    none is free.

    Spilled values are memory-resident for their whole original interval
    (no live-range splitting): a spill store is inserted right after the
    value's definition, and a fresh reload right before each use, using a
    small reserved scratch-register pool disjoint from the general
    allocatable one. A stack-pointer-relative prologue/epilogue is emitted
    automatically whenever at least one spill occurs. Two cases remain a
    hard error rather than being spilled: a coalesced `lvx_scf.for`
    loop-carried channel (not yet implemented), and a single instruction
    needing more simultaneously-reloaded operands than the scratch pool
    holds (realistically only `lvx_func.call` with many spilled
    arguments). Every successfully assigned or already-ABI-pinned value
    has its `!lvx.reg` type rewritten in place to `!lvx.reg<rN>`.
  }];
  let options = [
    Option<"maxRegisters", "max-registers", "unsigned", /*default=*/"59",
           "Size of the allocatable register pool, counted from the start "
           "of the fixed preference order. Exists so lit tests can force "
           "spilling (or, at the extreme, the remaining hard-error paths) "
           "without hand-writing dozens of live values; the real pool "
           "(all GPRs except the reserved R12/R13 and the 3 spill-scratch "
           "registers) is 59.">,
  ];
}

def LVXSCFToCFPass
    : Pass<"lvx-scf-to-cf", "::mlir::lvx_func::FuncOp"> {
  let summary = "Lower lvx_scf.for to lvx_cf branches or a hardware loop, after allocation";
  let dependentDialects = ["lvx_cf::LVXCFDialect"];
  let description = [{
    See lvx-mlir/docs/AssemblyEmission.md ("lvx-scf-to-cf: lowering after
    allocation") and lvx-mlir/docs/HardwareLoops.md. Must run strictly after
    `-lvx-allocate-registers`: real assembly has no structured loops, but
    the allocator's loop-carried coalescing needs `lvx_scf.for` intact, so
    this pass exists to lower it only once allocation is done. Eligible
    loops (constant step 1, no nested `lvx_scf.for`) lower to a hardware
    zero-overhead loop (`lvx_cf.loopdo`, real `LOOPDO` opcode); everything
    else falls back to ordinary `lvx_cf` branches. Either way, the
    brand-new values this pass introduces reuse Step 3's reserved
    spill-scratch registers rather than going through a fresh allocation
    decision -- this pass is not meant to run at any other pipeline point.
  }];
}

def LVXIfConvertPass
    : Pass<"lvx-if-convert", "::mlir::lvx_func::FuncOp"> {
  let summary = "Replace a small scf.if with `guard`-predicated instructions";
  let description = [{
    If-conversion for the `GUARD` BCU prefix, the same transformation
    lvx-gcc does in CE2/CE3 (see `lvx_ifcvt_*` in `lvx.cc`). A branch
    around a short arm becomes straight-line code in which each remaining
    instruction carries `guard.<cond> $rN?`, so the arm's work can be
    bundled with the code around it instead of costing a taken branch.

    An **optimization, not an enabling pass**: what it declines is left as
    `scf.if` for `-convert-scf-to-cf` to turn into an ordinary branch
    diamond, which `-convert-to-lvx` already lowers. That is why this is a
    separate pass and not a pattern inside `-convert-to-lvx`, whose
    `applyFullConversion` cannot let a pattern decline on cost grounds
    without failing the whole conversion.

    It runs **after** `-convert-to-lvx`, on the branch form, which is where
    lvx-gcc's CE3 runs too. The structured form looks easier -- `scf.if`'s
    arms are explicit regions and no diamond has to be recognized -- and is
    wrong, because a store's address arithmetic does not exist yet: the
    conversion materializes `lvx.li`/`muld`/`addd` where the store is, so an
    arm holding one store would become a guard over four ops, three of them
    pure and needlessly predicated. After the lowering those three are
    ordinary speculation candidates.

    Two decisions, lvx-gcc's:

    1. **Speculate what is free.** An op with no memory effects that is
       safe to speculate runs unconditionally, outside the guard, costing
       no prefix syllable at all. This is CE3's rule ("a non-memory,
       non-trapping insn whose destination is dead after the block"), and
       it is why the `lvx.guarded` body can be restricted to result-less
       ops: what has a result and is worth having is hoisted, not guarded.
    2. **Convert only what is short enough.** `max-guarded` bounds the ops
       left to guard across both arms, the analogue of GCC's
       `MAX_CONDITIONAL_EXECUTE`: past that, the branch is cheaper than
       predicating every syllable of a long arm.

    Declines, each leaving the branch alone: a value crossing an edge or a
    join taking arguments (that is a phi, so a select, which is one
    instruction and better), an already-guarded op, a call (**a BCU
    instruction cannot be guarded** -- the prefix is itself a BCU syllable),
    or an op that is neither free to speculate nor result-less.

    **Run `-cse` after it.** Speculating hoists each arm's ops into the
    common block, and two arms very often compute the same address, so the
    hoist creates duplicates that no earlier `-cse` can see.

    It only ever sees arms that genuinely differ: `-lvx-combine`'s region
    simplification merges two blocks holding the same sequence of ops first,
    promoting every operand they differ in to a block argument. That is the
    right division of labour -- one block plus phis is the select shape, and
    a select is one instruction -- and it means the `max-guarded` budget is
    never spent on a symmetric diamond.
  }];
  let options = [
    Option<"maxGuarded", "max-guarded", "unsigned", /*default=*/"4",
           "Most instructions left to guard, across both arms, before the "
           "branch is kept instead">,
  ];
  let dependentDialects = ["::mlir::lvx::LVXDialect",
                           "lvx_cf::LVXCFDialect"];
}

def LVXAffineSafelenPass
    : Pass<"lvx-affine-safelen", "::mlir::func::FuncOp"> {
  let summary = "Give each affine.for the `lvx.safelen` its dependences allow";
  let description = [{
    IVDEP from the affine dependence test, for the modulo scheduler, which
    sees the loop only after `-convert-to-lvx` and has no dependence test of
    its own. `lvx.safelen` is the smallest distance of a lexically BACKWARD
    loop-carried memory dependence -- the longest vector the loop can be
    executed in -- and 2147483647 (GCC's `#pragma GCC ivdep`) when there is
    none. Lexically forward dependences are not counted and not claimed
    absent: IVDEP is not independent iterations. Run it before
    `-affine-super-vectorize` and `-lower-affine`, which carry the attribute.
    A safelen already on a loop is kept when it is larger.

    Two accesses through DIFFERENT memrefs are independent only when they
    provably reach disjoint storage (MemoryObjects.h): distinct allocations,
    an argument carrying `lvx.assert_noalias`, or different results of one
    `memref.distinct_objects`; otherwise a backward dependence at distance one
    is assumed. The affine test itself takes any two distinct memref values
    to be disjoint -- views of one buffer included -- which this does not.
    `assume-distinct-memrefs` restores that premise for arguments: every
    memref argument is then taken to be isolated, but two views of one
    object still are not disjoint.
  }];
  let options = [
    Option<"assumeDistinctMemrefs", "assume-distinct-memrefs", "bool",
           /*default=*/"true",
           "Take every memref argument to reach storage no other argument "
           "reaches, as the affine analysis and vectorizer do">,
  ];
  let dependentDialects = ["::mlir::affine::AffineDialect"];
}

def LVXLowerVectorTransfersPass
    : Pass<"lvx-lower-vector-transfers", "::mlir::func::FuncOp"> {
  let summary = "Hoist loop-carried vector transfers into iter_args, then lower the rest to load/store/broadcast";
  let description = [{
    The bridge between an upstream vectorizer and `-convert-to-lvx`. The
    affine super-vectorizer (`-affine-super-vectorize`) leaves a matmul's
    accumulator as a `vector.transfer_read`/`transfer_write` pair on the
    output memref inside the reduction loop, and reads the broadcast
    operand through a permutation map; `-convert-to-lvx` takes only
    `vector.load`/`store`/`broadcast`/`fma`. This pass runs, in order:

    1. `linalg::hoistRedundantVectorTransfers`: a transfer_read/write pair
       on a loop-invariant address, with no other access to that memref in
       the loop, becomes a loop-carried `scf.for` iter_arg -- the
       register-promoted accumulator the hand-written `mymma_vec*.mlir`
       spell directly. As upstream says of it, this assumes the memrefs
       accessed in the loop do not alias one another, which is what
       `linalg` ins/outs already promise.
    2. The upstream transfer lowering patterns: permutation maps with
       broadcast dimensions become a rank-reduced read plus
       `vector.broadcast`, a 0-d read becomes a `memref.load`, and an
       in-bounds identity transfer becomes `vector.load`/`vector.store`.

    Run `-canonicalize` after it: the padding constants (`ub.poison`) are
    dead, and a loop the vector width made single-trip folds away.
  }];
  let dependentDialects = ["::mlir::memref::MemRefDialect",
                           "::mlir::scf::SCFDialect",
                           "::mlir::vector::VectorDialect"];
}

def LVXUncachedLoadsPass : Pass<"lvx-uncached-loads", "::mlir::lvx_func::FuncOp"> {
  let summary = "Mark loop-variant loads uncached (`variant` `.u`)";
  let description = [{
    A load whose address varies with the loop reads its cache line once, so
    L1 buys it nothing and the traffic evicts what other code reuses. The ISA
    says so with the `variant` modifier's `.u`, which carries `MemoryLevel=2`
    in the description and commits at SR ("stream return") -- fifteen cycles
    against a cached load's three.

    That latency is the reason this matters beyond cache policy: fifteen
    cycles of memory inside a loop body cannot be hidden within one
    iteration, which is precisely what software pipelining is for. Modelling
    every load as an L1 hit made the kernels look like they had nothing to
    gain from it.

    `.u` and not the speculative `.us`: the speculative forms are
    *dismissible*, dropping a fault the access should have taken, and these
    loads run in iterations that were going to run anyway.

    Must run after `-loop-invariant-code-motion`, which is what makes
    "defined inside the loop body" mean "loop-variant", and before
    `-lvx-schedule`, which is what reads the modifier's cost. A load that
    already carries a `variant` is left alone, so a deliberate choice
    upstream survives. See lvx-mlir/docs/SoftwarePipelining.md §11.
  }];
}

def LVXCombinePass : Pass<"lvx-combine"> {
  let summary = "Peephole-combine lvx operations into stronger ones";
  let description = [{
    Greedy pattern rewriting over the `lvx` dialect only: every pattern
    rewrites `lvx` to `lvx`, so this pass cannot produce illegal IR and is
    safe to omit -- the pipeline still works without it, just with more
    instructions. Correctness lives in `-convert-to-lvx`; quality lives
    here. See lvx-mlir/docs/InstructionSelection.md.

    Must run after `-convert-to-lvx` (the patterns match `lvx` ops) and
    before `-lvx-allocate-registers` (combining changes which values are
    live). `-cse` afterwards is worthwhile: folding exposes new common
    subexpressions.

    Two families today, both on address arithmetic -- the shape every affine
    array index has. `addd(muld(x, 2^n), b)` becomes `addx<2^n>d(x, b)` for
    the scales the ADDX family encodes (2 through 64), removing the multiply
    and the add. What that cannot reach, `muld(x, 2^n)` becomes `slld_i(x,
    n)`: a byte stride is usually past 64, and the shift is a cycle shorter
    than the multiply and on the more plentiful unit. The second declines
    wherever the first applies, so the better fold always wins. Both have a
    32-bit twin.
  }];
  let dependentDialects = ["::mlir::lvx::LVXDialect"];
}

def LVXSchedulePass : Pass<"lvx-schedule", "::mlir::lvx_func::FuncOp"> {
  let summary = "Bundle each block's ops by list scheduling, after allocation";
  let description = [{
    lvx-mlir/docs/Bundling.md. Runs after `-lvx-allocate-registers` and
    `-lvx-scf-to-cf`, on blocks of ops over physical registers: builds each
    block's dependence DAG (register RAW/WAR/WAW over units with latencies
    from the generated LVXLatency.inc, memory ordering, barriers), then
    places ops one bundle at a time by longest-path priority, a bundle being
    legal when no resource of the generated LVXScheduling.inc reservations
    is oversubscribed -- the same counted check `lvx-mbr-as` applies. An op
    with an immediate and no `format` gets one chosen from the immediate's
    value (LVXImmediates.inc), since the ISSUE count depends on it.

    The result is a `cycle` attribute on every op -- its issue cycle relative
    to the block's start -- and the block reordered by it; `-lvx-emit-asm`
    closes a bundle where the cycle changes, printing `;;  # (end cycle N)`.
    Without the attribute the emitter prints one bundle per op, as before
    this pass.

    Two accesses are ordered unless the memory-object tags separate them
    (MemoryObjects.h) or their addresses provably do not overlap: the same
    symbolic part, offsets and footprints apart (AddressAnalysis.h, at
    distance 0 -- one execution of the block).
  }];
  let options = [
    Option<"addressAnalysis", "address-analysis", "bool", /*default=*/"true",
           "Leave unordered two accesses whose addresses provably do not "
           "overlap; off, every pair the tags do not separate is ordered">,
  ];
}

def LVXEmitAsmPass : Pass<"lvx-emit-asm", "::mlir::ModuleOp"> {
  let summary = "Print real LVX assembly text for every lvx_func.func";
  let description = [{
    See lvx-mlir/docs/AssemblyEmission.md. Must run after
    `-lvx-allocate-registers` and `-lvx-scf-to-cf` (every value needs a
    pinned `!lvx.reg<rN>` type, and there must be no structured
    `lvx_scf.for` left). Prints to stdout; combine with `-o /dev/null` to
    discard the normal (unchanged) IR dump this pass leaves behind. Two op
    families are an explicit, documented hard error rather than silently
    wrong output -- see "Scope: supported ops" in the design doc.
  }];
}

#endif // MLIR_DIALECT_LVX_TRANSFORMS_PASSES

def LVXPipelinePass
    : Pass<"lvx-pipeline", "::mlir::lvx_func::FuncOp"> {
  let summary = "Software pipeline an `lvx_scf.for` from a modulo schedule";
  let description = [{
    Builds the software pipeline a modulo schedule describes. The schedule is
    the whole input -- `lvx.date` on each body operation, `lvx.ii` on the
    loop -- and the stages, the kernel unrolling and the code are derived from
    it, after [PaCT97] as LVX GCC's construction implements it: instances
    walked in (date, iteration, body position) order, a virtual loopback after
    the body at phase 0, the kernel the `kunroll * II` cycles ending at
    ITER_SLOT, and the drain of the exit taken. See
    lvx-mlir/docs/SoftwarePipelining.md and
    lvx-csw/docs/mlir-pipeliner-design.md §1b.

    Modulo variable expansion is unrolling in SSA: every instance defines a
    fresh value, and a value crossing the kernel's back edge is an `iter_arg`
    yielded a fresh instance, never another `iter_arg`. `kunroll` is the
    fewest copies, rounded up to a power of two, for which each read of a
    value -- a tie's result counting as a reader of its tied operand -- comes
    before the instance that reuses its register.

    With constant bounds the exit taken is decided at compile time: the
    prologue, a kernel loop of whole trips, the leading part of one more trip
    up to the exit, and that exit's drain. A trip count shorter than the
    pipeline exits from the prologue.

    With a run-time trip count M the construction is LVX GCC's, in one
    `lvx_scf.loop` whose breaks are the exits: a zero test; the prologue,
    each of its loopback instances a counted exit to its own drain;
    `T = (M - 1 - L0) >> log2 K` trips of an exit-free kernel; the remainder
    copy, whose K - 1 non-closing loopback instances exit on
    `(M - 1 - L0) & (K - 1)`; and the main drain, which its closing instance
    falls into. L0 is the loopbacks the prologue holds. At K = 1 there is no
    remainder copy. The step must be a constant power of two.

    A bare `lvx.stage` per operation, with no `lvx.ii`, is read as a date at
    an initiation interval of one, for hand-written tests.

    Allocation decides feasibility, and failure is an outcome: a schedule
    whose pipeline allocates worse than the loop it replaces -- more spills,
    or a kernel value that cannot be kept free in its own cycles -- leaves
    the loop as it was, with a remark. A schedule the construction refuses
    is an error.
  }];
  let options = [
    Option<"maxRegisters", "max-registers", "unsigned", /*default=*/"59",
           "The allocatable pool the feasibility test allocates against; "
           "the same knob as -lvx-allocate-registers'">,
    Option<"unmaskTail", "unmask-tail", "bool", /*default=*/"true",
           "Issue the loop-tail-masked accesses of the kernel unmasked when "
           "no kernel instance is of the last iteration (false keeps every "
           "mask, the before of a measurement)">,
    Option<"inductiveRelaxation", "inductive-relaxation", "bool",
           /*default=*/"false",
           "Inductive relaxation (PaCT 1997 section 4): the kernel's "
           "accesses whose addresses differ by constants read one pointer, "
           "bumped once a trip, their displacements absorbing the "
           "difference. Also set on a loop by -lvx-modulo-schedule's option "
           "of the same name">,
  ];
}

def LVXDecomposedPipelinePass
    : Pass<"lvx-decomposed-pipeline", "::mlir::lvx_func::FuncOp"> {
  let summary = "Assign pipeline stages by decomposed software pipelining";
  let description = [{
    Gasperoni & Schwiegelshohn's decomposition, as stated in Dupont de
    Dinechin's habilitation §2.3.1: fix each operation's stage from a
    *resource-free* schedule at the recurrence-bound period, then let an
    ordinary acyclic scheduler place the rest.

    Only the first half is a pass. Once `-lvx-pipeline` has emitted the
    kernel, every value crossing a trip arrives through an `iter_arg`, so the
    kernel block's dependence DAG is already the acyclified graph the second
    half wants -- and `-lvx-schedule` list-schedules a block against the real
    reservation tables. The decomposition falls out of the pass order.

    Writes the resource-free schedule as the modulo schedule `-lvx-pipeline`
    consumes: `lvx.date` on each body operation, from zero, and `lvx.ii` on
    the loop. A loop whose schedule spans one stage is left unannotated.
    See lvx-mlir/docs/SoftwarePipelining.md.

    The period is searched upward from max(RecMII, ResMII), at most eight
    past it, until the pipeline the schedule describes allocates
    (`lvx::pipelineAllocates`, the back half's feasibility test). A loop
    with no such period is left unannotated, with a remark, and stays
    unpipelined.

    This is `-lvx-modulo-schedule{engine=dsp}`: DSP is one engine of the
    modulo scheduling framework, which owns the graph, the bounds, the
    ladder and acceptance (ModuloScheduling.h).
  }];
  let options = [
    Option<"annotatePeriod", "annotate-period", "bool", /*default=*/"false",
           "Also record the period as `lvx.period` on the loop, for tests">,
    Option<"inductiveRelaxation", "inductive-relaxation", "bool",
           /*default=*/"true",
           "As -lvx-modulo-schedule's: inductive relaxation where it "
           "schedules no worse">,
    Option<"maxRegisters", "max-registers", "unsigned", /*default=*/"59",
           "The allocatable pool the feasibility test allocates against; "
           "the same knob as -lvx-allocate-registers'">,
  ];
}

def LVXUnrollPass : Pass<"lvx-unroll", "::mlir::lvx_func::FuncOp"> {
  let summary = "Unroll innermost loops before software pipelining";
  let description = [{
    Unrolls each innermost `lvx_scf.for` by a power of two, before
    `-lvx-modulo-schedule`, for the two reasons lvx-csw/docs/
    lvx-mlir-unrolling.md gives: a ResMII that is fractional -- six TINY
    operations against an availability of four leave a quarter of a bundle
    idle every iteration, which two copies recover -- and adjacent stride-one
    accesses that a later step coalesces into their wider forms.

    `factor` = 0 (the default) chooses: the loop is unrolled by 2, 4, ... up
    to `max-factor`, each candidate's modulo scheduling problem is built
    exactly as `-lvx-modulo-schedule` will build it, and the factor whose
    max(RecMII, ResMII) per original iteration is lowest wins, the smaller
    factor on a tie; 1 when nothing beats the loop as it is. A nonzero
    `factor` forces it, wherever the loop allows.

    The copies are chained through the iter_args. Copy k reads the induction
    plus k * step, and the `addd`-immediate that is goes through the address
    arithmetic into the access's displacement wherever the result fits the
    10-bit form, so the copies share their address registers and the unrolled
    body pays for one induction, not k. The remainder: with a constant trip
    count, trip mod factor straight-line copies after the loop; with a
    run-time one, by `remainder`. `loop` (the default) keeps the original
    loop as the remainder loop, marked `lvx.unroll_remainder` and left alone
    by the pipeliner. `superblock` expands the remainder into factor - 1
    copies of the body in one `lvx_scf.loop`, copy j behind a `dlez` exit on
    ub - (mid + j * step): one block with forward exits, for the acyclic
    scheduler. `guard` leaves no remainder: the unrolled loop runs
    ceil(trip / factor) times, and copy j >= 1 is the dead copy of the last
    trip when the count is short -- its stores `lvx.guarded dgtz` on
    (ub - iv) - j * step, its loads made speculative (`.s`, `.us`), which do
    not fault one element past the end. `-lvx-pipeline` treats that guard as
    the loop tail's, as it does a `taild` mask: the kernel holds no instance
    of the last iteration and issues the stores plain. A loop with
    `iter_args`, or a side effect with a result, takes `loop` instead: a guard
    holds no result, so a dead copy would update the carried value. The dead
    copy's other ops still execute, so a body with an FP op that may raise
    IEEE flags takes `loop` too, unless the module carries
    `lvx.ignore_fp_flags` (`-convert-to-lvx{ignore-fp-flags=true}`, LVX.h).
    `lvx.safelen` s becomes floor(s / factor), the IVDEP sentinel
    kept and a result below 2 dropped (memory aliasing
    note, section 5.1).
  }];
  let options = [
    Option<"factor", "factor", "unsigned", /*default=*/"0",
           "Unroll by this power of two; 0 chooses from the modulo "
           "scheduling bounds">,
    Option<"maxFactor", "max-factor", "unsigned", /*default=*/"4",
           "The largest factor `factor` = 0 tries">,
    Option<"maxOps", "max-ops", "unsigned", /*default=*/"256",
           "No unrolled body larger than this many operations">,
    Option<"remainder", "remainder", "std::string", /*default=*/"\"loop\"",
           "A run-time count's remainder: `loop`, the original loop marked "
           "lvx.unroll_remainder, `superblock`, factor - 1 copies of the "
           "body in one lvx_scf.loop, each behind its exit test, or `guard`, "
           "none: ceil(trip / factor) trips, the tail copies' stores guarded "
           "and their loads speculative">,
    Option<"addressAnalysis", "address-analysis", "bool",
           /*default=*/"true",
           "Build the candidates' problems with the address analysis, as "
           "-lvx-modulo-schedule does by default">,
    Option<"coalesce", "coalesce", "bool", /*default=*/"true",
           "Merge adjacent 64- and 128-bit loads and stores of the unrolled "
           "body into wider ones where that lowers the bound (-lvx-coalesce), "
           "and choose the factor with the merge applied">,
  ];
  let dependentDialects = ["::mlir::lvx::LVXDialect",
                           "::mlir::lvx_scf::LVXSCFDialect"];
}

def LVXCoalescePass : Pass<"lvx-coalesce", "::mlir::lvx_func::FuncOp"> {
  let summary = "Merge adjacent 64/128-bit accesses into wider ones";
  let description = [{
    In each innermost `lvx_scf.for`, two `ld` on one base at displacements d
    and d + 8 become one `lq` and two `lvx.lane` views, then two `lq` at d
    and d + 16 one `lo`; two such stores become one `lvx.concat` and the
    wider store. `ld`/`lq`/`lo` reserve the same (one LSU slot and the
    auxiliary write port), as do `sd`/`sq`/`so` (plus MEMW, of which a
    bundle has one), with the same latencies, so each merge halves the
    loop's LSU and MEMW demand.

    That is worth something only where one of them binds, and the merged
    form constrains the register allocator, so a loop is coalesced only when
    the merge lowers its modulo scheduling bound, max(RecMII, ResMII), tried
    on a copy first. `force` coalesces whatever is legal.

    Legal: the same variant and memory tags; no access between the two that
    may touch the bytes the merge moves (the object tags, and the address
    analysis within one execution of the block); halves the allocator can
    place -- see Coalesce.cpp. `-lvx-unroll` applies the same merge to its
    copies by default (`coalesce`).
  }];
  let options = [
    Option<"force", "force", "bool", /*default=*/"false",
           "Coalesce whatever is legal, whether or not it lowers the bound">,
    Option<"addressAnalysis", "address-analysis", "bool",
           /*default=*/"true",
           "Use the address analysis for the memory order, and for the "
           "bounds">,
  ];
  let dependentDialects = ["::mlir::lvx::LVXDialect"];
}

def LVXModuloSchedulePass
    : Pass<"lvx-modulo-schedule", "::mlir::lvx_func::FuncOp"> {
  let summary = "Modulo-schedule innermost loops with a chosen engine";
  let description = [{
    The modulo scheduling framework, after LVX GCC's late modulo scheduling
    (lvx-gcc config/lvx/lvx-lms.h): the framework builds the dependence
    graph over the loop body once -- every arc a latency and an iteration
    distance -- computes RecMII and ResMII, and walks the II ladder from
    max(RecMII, ResMII), at most eight past it. At each II it asks the
    ENGINE for dates, and accepts them only if they satisfy every arc, the
    modulo reservation table when the engine claims to honour it, and the
    back half: modulo variable expansion, register allocation and the
    pipeline construction (`lvx::pipelineAllocates`). The first accepted
    schedule is written as `lvx.date`/`lvx.ii` for `-lvx-pipeline`.

    Two engines:

    - `dsp`, decomposed software pipelining: PLC's resource-free schedule,
      the resources left to `-lvx-schedule`. `-lvx-decomposed-pipeline` is
      this engine.
    - `rcms`, resource-constrained modulo scheduling as the time-indexed
      integer program (2.17) of Dupont de Dinechin's habilitation, with the
      minimum cumulative register lifetime as objective by default, each
      value weighted by its tuple width. The model is written as CPLEX LP and
      solved by an external program, `rcms-solver`, called as
      `<solver> <model.lp> <solution> <seconds>` and answering a STATUS line
      and name/value pairs -- the contract lvx-gcc's wrappers in
      lvx-csw/validation/cms speak. With `fallback`, a loop RCMS cannot
      schedule is given DSP's schedule.

    See lvx-mlir/docs/SoftwarePipelining.md §8, step 6.
  }];
  let options = [
    Option<"engine", "engine", "std::string", /*default=*/"\"dsp\"",
           "The engine that chooses dates: dsp or rcms">,
    Option<"maxRegisters", "max-registers", "unsigned", /*default=*/"59",
           "The allocatable pool the feasibility test allocates against; "
           "the same knob as -lvx-allocate-registers'">,
    Option<"annotatePeriod", "annotate-period", "bool", /*default=*/"false",
           "Also record the period as `lvx.period` on the loop, for tests">,
    Option<"fallback", "fallback", "bool", /*default=*/"true",
           "When rcms finds no schedule, ask dsp">,
    Option<"addressAnalysis", "address-analysis", "bool", /*default=*/"true",
           "Exact memory distances from the accesses' affine addresses; "
           "off, any two accesses the memory-object tags do not separate "
           "conflict at distance one">,
    Option<"keepDates", "keep-dates", "bool", /*default=*/"true",
           "Have the kernel keep the dates of an engine whose dates fit "
           "the reservation table, through -lvx-schedule; off, they are "
           "a staging only, as DSP's are">,
    Option<"rcmsSolver", "rcms-solver", "std::string", /*default=*/"\"\"",
           "The program that solves one model: <solver> <model.lp> "
           "<solution> <seconds>">,
    Option<"rcmsSeconds", "rcms-seconds", "unsigned", /*default=*/"10",
           "The time limit handed to the solver for one model">,
    Option<"rcmsDir", "rcms-dir", "std::string", /*default=*/"\"\"",
           "Keep each model and its solution in this directory">,
    Option<"rcmsMargin", "rcms-margin", "unsigned", /*default=*/"1",
           "Intervals of slack above the critical path in the horizon">,
    Option<"rcmsObjective", "rcms-objective", "unsigned", /*default=*/"2",
           "0 feasibility, 1 the makespan, 2 the minimum cumulative "
           "register lifetime, 3 the minimum maximum register pressure "
           "(MMRP), 4 MMRP then MCRL">,
    Option<"rcmsMaxPressure", "rcms-max-pressure", "std::string",
           /*default=*/"\"\"",
           "Bound the register pressure under any objective: a number, or "
           "`pool` for max-registers less what is live through the loop; "
           "empty for no bound">,
    Option<"rcmsDeps", "rcms-deps", "std::string",
           /*default=*/"\"disaggregated\"",
           "The dependence and lifetime rows: aggregated (one per arc) or "
           "disaggregated (one per arc and date, LAO's default), as lvx-gcc's "
           "-mlms-rcms-deps">,
    Option<"inductiveRelaxation", "inductive-relaxation", "bool",
           /*default=*/"true",
           "Inductive relaxation, as lvx-gcc's -mlms-inductive-relaxation: "
           "addresses of the induction order no access and hold no register "
           "in the schedule, and the kernel reads one pointer per address "
           "stream. Kept for a loop only where its schedule is no longer "
           "than the plain one">,
  ];
}
