// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-schedule))' | FileCheck %s
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-schedule),lvx-emit-asm)' -o /dev/null | FileCheck %s --check-prefix=ASM
// RUN: %if lvx-mbr-as %{ mlir-opt %s --pass-pipeline='builtin.module(any(lvx-schedule),lvx-emit-asm)' -o /dev/null 2>/dev/null | %lvx_mbr_as - -o %t.o %} %else %{ true %}

// The bundler (lvx-mlir/docs/Bundling.md): list scheduling over a block's
// dependence DAG, with latencies from the generated LVXLatency.inc and
// bundle legality from the generated reservations. The inputs are already
// allocated (the pass runs after -lvx-allocate-registers), so every value
// is a physical register and dependences are facts about units.

// Two independent adds share a bundle; the add that reads both results
// follows one bundle later (addd writes in cycle 2, reads in cycle 1: RAW
// latency 1), and the return, whose operand is the result register, one
// more.
// CHECK-LABEL: lvx_func.func @independent
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 1 : i64}
// CHECK-NEXT: lvx_func.return {cycle = 2 : i64}
// ASM-LABEL: independent:
// ASM-NEXT: addd $r2 = $r0, $r1
// ASM-NEXT: addd $r3 = $r1, $r0
// ASM-NEXT: ;;
// ASM-NEXT: addd $r0 = $r2, $r3
// ASM-NEXT: ;;
// ASM-NEXT: ret
// ASM-NEXT: ;;
lvx_func.func @independent(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %s = lvx.addd %a, %b : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r2>
  %t = lvx.addd %b, %a : (!lvx.reg<r1>, !lvx.reg<r0>) -> !lvx.reg<r3>
  %u = lvx.addd %s, %t : (!lvx.reg<r2>, !lvx.reg<r3>) -> !lvx.reg<r0>
  lvx_func.return %u : !lvx.reg<r0>
}

// A load writes in cycle 4 and an add reads in cycle 1: the add waits three
// bundles. Nothing else fills the gap, so bundles 1 and 2 are empty -- the
// indices jump, and the emitter prints no empty bundle (the hardware
// interlocks; the schedule is what the timing says, not padding).
// CHECK-LABEL: lvx_func.func @load_latency
// CHECK-NEXT: lvx.ld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 3 : i64}
// CHECK-NEXT: lvx_func.return {cycle = 4 : i64}
lvx_func.func @load_latency(%p: !lvx.reg<r0>) -> !lvx.reg<r0> {
  %v = lvx.ld %p, 0 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r1>
  %w = lvx.addd %v, %v : (!lvx.reg<r1>, !lvx.reg<r1>) -> !lvx.reg<r0>
  lvx_func.return %w : !lvx.reg<r0>
}

// WAR is free: the add that overwrites r1 shares a bundle with the add that
// still reads the old r1 (reads precede writes in a bundle). WAW is not:
// the second writer of r2 is a bundle later. And a store reads its value a
// cycle late, so a writer of r1 does NOT share a bundle with a store of the
// old r1: the read in cycle 2 and the write in cycle 2 are a bundle apart.
// CHECK-LABEL: lvx_func.func @war_waw
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 0 : i64} : {{.*}} -> !lvx.reg<r3>
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 0 : i64} : {{.*}} -> !lvx.reg<r1>
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 0 : i64} : {{.*}} -> !lvx.reg<r2>
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 1 : i64} : {{.*}} -> !lvx.reg<r2>
// CHECK-NEXT: lvx.sd {{.*}} {cycle = 1 : i64}
lvx_func.func @war_waw(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) {
  %u = lvx.addd %v, %v : (!lvx.reg<r1>, !lvx.reg<r1>) -> !lvx.reg<r3>
  %a = lvx.addd %p, %p : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r1>
  %b = lvx.addd %p, %p : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r2>
  %c = lvx.addd %p, %p : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r2>
  lvx.sd %a, %p, 8 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  lvx.sd %c, %p, 16 : i64 : (!lvx.reg<r2>, !lvx.reg<r0>)
  lvx.sd %u, %p, 24 : i64 : (!lvx.reg<r3>, !lvx.reg<r0>)
  lvx_func.return
}

// CHECK-LABEL: lvx_func.func @store_war
// CHECK-NEXT: lvx.sd {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 1 : i64} : {{.*}} -> !lvx.reg<r1>
lvx_func.func @store_war(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) {
  lvx.sd %v, %p, 0 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  %a = lvx.addd %p, %p : (!lvx.reg<r0>, !lvx.reg<r0>) -> !lvx.reg<r1>
  lvx.sd %a, %p, 8 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  lvx_func.return
}

// A store reads its value a cycle late (cycle 2): the store of a product
// (muld writes in cycle 3) is one bundle after it, not two -- GCC's
// "bypass", here just arithmetic.
// CHECK-LABEL: lvx_func.func @late_read
// CHECK-NEXT: lvx.muld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.sd {{.*}} {cycle = 1 : i64}
lvx_func.func @late_read(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) {
  %m = lvx.muld %v, %v : (!lvx.reg<r1>, !lvx.reg<r1>) -> !lvx.reg<r2>
  lvx.sd %m, %p, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r0>)
  lvx_func.return
}

// Resources: the bundle has one FULL unit and two LITE. Three fmuld (LITE)
// need two bundles; three LITE ops and a FULL op (divmodd) need two as
// well, the FULL taking a LITE and a TINY of its own. Memory: two stores
// to unknown addresses stay ordered (memw is one per bundle anyway).
// CHECK-LABEL: lvx_func.func @resources
// CHECK: lvx.fmuld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.fmuld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.fmuld {{.*}} {cycle = 1 : i64}
lvx_func.func @resources(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>) {
  %x = lvx.fmuld %a, %b : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r2>
  %y = lvx.fmuld %a, %b : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r3>
  %z = lvx.fmuld %a, %b : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r4>
  lvx.sd %x, %a, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r0>)
  lvx.sd %y, %a, 8 : i64 : (!lvx.reg<r3>, !lvx.reg<r0>)
  lvx.sd %z, %a, 16 : i64 : (!lvx.reg<r4>, !lvx.reg<r0>)
  lvx_func.return
}

// The format is chosen from the immediate: an offset of 8 fits signed 10
// (bare, one syllable), 100000 needs the 37-bit `.x` form (two syllables),
// and the scheduler records the choice so the ISSUE count it reserved is
// what the assembler will encode.
//
// Checked as "the wide one carries a format and the narrow one does not",
// rather than against the format's number.  `Format` is a generated enum and
// its values move with the description: the `.M` -> `.S` rename of the 55
// packed-immediate formats (lvx-mds e36d59f) shifted every slot by one and
// broke this test, which had pinned `format = 4`.  What the test is for is
// that a format is chosen at all, and only for the immediate that needs one.
// CHECK-LABEL: lvx_func.func @formats
// CHECK: lvx.ld %arg0, 100000 : i64 {cycle = 0 : i64, format = {{[0-9]+}} : i64}
// CHECK: lvx.ld %arg0, 8 : i64 {cycle = 0 : i64}
// CHECK-NOT: format
lvx_func.func @formats(%p: !lvx.reg<r0>) {
  %x = lvx.ld %p, 100000 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r1>
  %y = lvx.ld %p, 8 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_func.return
}

// -----

// BCU prefix sharing. A masked access is two syllables -- the `maskm` prefix
// in a BCU slot plus the access in an LSU slot -- but two masked ops whose
// mask register and modifier agree share the one prefix syllable, because the
// assembler merges them (`lvx_cond_insn_merge` ORs the second unit into the
// activate mask of the syllable already there). The bundler has to model that
// or it reserves a slot gas never uses. lvx-gcc does the same thing in
// `lvx_sched_dfa_new_cycle`, comparing the guard conditions with rtx_equal_p.
//
// What a bundle holds: 10 instructions (`LVX_MAXBUNDLEISSUE`) and 18 syllables
// (`LVX_MAXBUNDLEWORDS`). The 10 is the issue slots -- 2xBCU + 2xALU + 2xLSU +
// 2xEXT + 2xTINY -- and the 18 is those 10 instruction words plus at most 8
// IMMX syllables, which is IMMX's availability in Resource.yml. So
// words = issues + immx, and the 10 and the 8 imply the 18.
//
// Neither cap binds today, and no test here exercises them directly. TINY2 and
// TINY3 are not yet extracted from LSU0 and LSU1, so every LSU reservation
// also takes a `tiny`, and `tiny` (4) covers the ALU and LSU instructions
// together: 4 tiny + 2 bcu + 4 ext is itself 10, so the per-unit resources
// already imply both bundle caps. They become load-bearing after that
// extraction, which is why the bundler counts them even so.
//
// This also means prefix sharing is no longer observable through a bundle
// boundary. It used to be: an `ISSUE` resource capped a bundle at 8 syllables,
// and the two functions below came to 8 with a shared prefix and 9 with one
// each, so the second had to split. ISSUE is gone -- renamed IWORD then IMMX,
// narrowing to extension words only -- and 9 syllables is now simply legal.
// Both functions are one bundle, and what they pin is that the prefix
// accounting does not *over*-count: two distinct prefixes must not invent a
// bundle boundary that neither gas nor the resources ask for.
//
// Loads rather than stores because two stores are ordered against each other
// anyway -- the bundler has no alias analysis, so it never puts two writes in
// one bundle and the prefix count could not be what decided it.
//
// Each function returns a value computed in the bundle so that its `ret` lands
// in the next one: no control instruction has an entry in the generated
// reservations (`reservationOf` knows none of ret, goto, cb, call), so a
// terminator reserves nothing and would otherwise join the bundle it ends.

// CHECK-LABEL: lvx_func.func @one_prefix
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx_func.return {cycle = 1
lvx_func.func @one_prefix(%s: !lvx.reg<r1>, %m: !lvx.reg<r2>,
                          %p: !lvx.reg<r4>, %q: !lvx.reg<r5>) -> !lvx.reg<r0> {
  %a = lvx.addd_i %s, 305419896 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r0>
  %b = lvx.addd_i %s, 81985529216486895 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r7>
  %x = lvx.masked_load %m, %p, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r4>) -> !lvx.pair<r14r15>
  %y = lvx.masked_load %m, %q, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r5>) -> !lvx.pair<r16r17>
  lvx_func.return %a : !lvx.reg<r0>
}

// -----

// Two different mask registers, so two prefix syllables rather than one: 4
// instructions + 2 prefixes = 6 issues, and 9 syllables (the two adds carry
// immediates too wide for the bare format, so `chooseFormat` gives them
// ALU_TINY.X at 2 syllables and ALU_TINY.Y at 3). Both are inside 10 and 18,
// and tiny is 4/4 with lsu 2/2 and bcu 2/2 -- everything exactly fits, so this
// is one bundle. Under the old 8-syllable ISSUE cap the 9th syllable split it.
// CHECK-LABEL: lvx_func.func @two_prefixes
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx_func.return {cycle = 1
lvx_func.func @two_prefixes(%s: !lvx.reg<r1>, %m: !lvx.reg<r2>, %n: !lvx.reg<r3>,
                            %p: !lvx.reg<r4>, %q: !lvx.reg<r5>) -> !lvx.reg<r0> {
  %a = lvx.addd_i %s, 305419896 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r0>
  %b = lvx.addd_i %s, 81985529216486895 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r7>
  %x = lvx.masked_load %m, %p, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r4>) -> !lvx.pair<r14r15>
  %y = lvx.masked_load %n, %q, 0 : i64 : (!lvx.reg<r3>, !lvx.reg<r5>) -> !lvx.pair<r16r17>
  lvx_func.return %a : !lvx.reg<r0>
}

// -----

// The limit that does bind a masked access: LSU, 2 per bundle. A third masked
// load moves to the next bundle, and it is `lsu` that moves it, not the prefix
// count -- the same split happens when all three share one mask register and
// there is only one prefix syllable between them. Worth pinning separately so
// a future change to the prefix accounting cannot be mistaken for this.
// CHECK-LABEL: lvx_func.func @lsu_bound
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx.masked_load {{.*}}cycle = 0
// CHECK: lvx.masked_load {{.*}}cycle = 1
lvx_func.func @lsu_bound(%s: !lvx.reg<r1>, %m: !lvx.reg<r2>, %p: !lvx.reg<r4>,
                         %q: !lvx.reg<r5>, %t: !lvx.reg<r8>) -> !lvx.reg<r0> {
  %a = lvx.addd_i %s, 305419896 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r0>
  %x = lvx.masked_load %m, %p, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r4>) -> !lvx.pair<r14r15>
  %y = lvx.masked_load %m, %q, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r5>) -> !lvx.pair<r16r17>
  %z = lvx.masked_load %m, %t, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r8>) -> !lvx.pair<r18r19>
  lvx_func.return %a : !lvx.reg<r0>
}

// -----

// A fifth does not fit, and the reason is `tiny`, not `IMMX`: five ALU ops
// want five of the four TINY slots. On this machine IMMX binds only with a
// `BCU2_X` in the bundle -- 1 IMMX and no TINY slot, availability 2, so the
// reachable ceiling is 10 against an availability of 8.
// CHECK-LABEL: lvx_func.func @tiny_budget
// CHECK: lvx.addd_i {{.*}}cycle = 0
// CHECK: lvx.addd_i {{.*}}cycle = 0
// CHECK: lvx.addd_i {{.*}}cycle = 0
// CHECK: lvx.addd_i {{.*}}cycle = 0
// CHECK: lvx.addd_i {{.*}}cycle = 1
lvx_func.func @tiny_budget(%s: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %a = lvx.addd_i %s, 1 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r0>
  %b = lvx.addd_i %s, 2 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r7>
  %c = lvx.addd_i %s, 3 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r8>
  %d = lvx.addd_i %s, 4 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r9>
  %e = lvx.addd_i %s, 5 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r10>
  lvx_func.return %a : !lvx.reg<r0>
}

// A hardware loop's back edge is not in the CFG: `lvx_cf.loopend` branches to
// the exit, the carried value arrives as a block argument fed only by the
// preheader, and the next trip reads what this trip wrote only because the
// allocator gave them one register. So the dependence from `muld`'s r2 to the
// `addd` that reads r2 at the top of the next trip exists nowhere in the DAG,
// and the scheduler has to put it there. Here it has slack to spend: the
// `addd` is ready in cycle 0 and gains nothing by being there, so holding it
// to cycle 1 takes the trip from 5 cycles to 4 with the same bundles. The
// bundle count is not the trip cost, and `lvx.body_cycles` is the cost.
// CHECK-LABEL: lvx_func.func @carried_slack
// CHECK: lvx.ld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.ld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.addd {{.*}} {cycle = 1 : i64}
// CHECK-NEXT: lvx.muld {{.*}} {cycle = 3 : i64}
// CHECK-NEXT: lvx_cf.loopend ^bb2 {cycle = 3 : i64, lvx.body_cycles = 4 : i64}
// ASM-LABEL: carried_slack:
// ASM: ld $r3 = 0[$r0]
// ASM-NEXT: ld $r4 = 8[$r0]
// ASM-NEXT: ;;
// ASM-NEXT: addd $r6 = $r2, $r0
// ASM-NEXT: ;;
// ASM-NEXT: muld $r2 = $r3, $r4
// ASM-NEXT: ;;
// ASM-NEXT: # end of hardware loop body -- LOOPDO back-edge is implicit; 4 cycles per trip
lvx_func.func @carried_slack(%p: !lvx.reg<r0>, %c: !lvx.reg<r1>, %x: !lvx.reg<r2>) {
  lvx_cf.loopdo %c : !lvx.reg<r1>, ^bb1(%x : !lvx.reg<r2>), ^bb2
^bb1(%acc: !lvx.reg<r2>):
  %u = lvx.addd %acc, %p : (!lvx.reg<r2>, !lvx.reg<r0>) -> !lvx.reg<r6>
  %a = lvx.ld %p, 0 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r3>
  %b = lvx.ld %p, 8 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r4>
  %m = lvx.muld %a, %b : (!lvx.reg<r3>, !lvx.reg<r4>) -> !lvx.reg<r2>
  lvx_cf.loopend ^bb2
^bb2:
  lvx_func.return
}

// And when there is no slack, the number is the point. `ld` -> `addd` -> `sd`
// -> the next trip's `ld` is a real recurrence: three cycles for the load, one
// for the add, one for the store-to-load serialisation, so a trip costs five
// whatever the schedule does, over three bundles. Nothing moves, and the
// comment says five. The load reads the element just stored: through `p+8`
// it would touch no byte of the store, and the bundler's address analysis
// (AddressAnalysis.h) would rightly let it issue first.
// CHECK-LABEL: lvx_func.func @carried_recurrence
// CHECK: lvx.addd {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.sd {{.*}} {cycle = 1 : i64}
// CHECK-NEXT: lvx.ld {{.*}} {cycle = 2 : i64}
// CHECK-NEXT: lvx_cf.loopend ^bb2 {cycle = 2 : i64, lvx.body_cycles = 5 : i64}
// ASM-LABEL: carried_recurrence:
// ASM: # end of hardware loop body -- LOOPDO back-edge is implicit; 5 cycles per trip
lvx_func.func @carried_recurrence(%p: !lvx.reg<r0>, %c: !lvx.reg<r1>, %x: !lvx.reg<r2>) {
  lvx_cf.loopdo %c : !lvx.reg<r1>, ^bb1(%x : !lvx.reg<r2>), ^bb2
^bb1(%acc: !lvx.reg<r2>):
  %u = lvx.addd %acc, %p : (!lvx.reg<r2>, !lvx.reg<r0>) -> !lvx.reg<r6>
  lvx.sd %u, %p, 0 : i64 : (!lvx.reg<r6>, !lvx.reg<r0>)
  %v = lvx.ld %p, 0 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_cf.loopend ^bb2
^bb2:
  lvx_func.return
}

// A guarded op wraps its instruction in a region whose block is a bare op
// list with no terminator, and the pass schedules every block it walks. That
// is a real shape -- `-lvx-if-convert` emits it -- and `Block::getTerminator`
// asserts on it, so anything asking what a block's terminator is has to ask
// whether it has one first.
// CHECK-LABEL: lvx_func.func @guarded_region
// CHECK-NEXT: lvx.compd eq {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx.guarded wnez {{.*}} {cycle = 1 : i64}
// CHECK-NEXT: lvx.sd
// ASM-LABEL: guarded_region:
// ASM-NEXT: compd.eq $r61 = $r0, $r1
// ASM-NEXT: ;;
// ASM-NEXT: guard.wnez $r61?{{[[:space:]]+}}sd 0[$r0] = $r1
// ASM-NEXT: ret
// ASM-NEXT: ;;
lvx_func.func @guarded_region(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) {
  %c = lvx.compd eq %p, %v : (!lvx.reg<r0>, !lvx.reg<r1>) -> !lvx.reg<r61>
  lvx.guarded wnez %c : !lvx.reg<r61> {
    lvx.sd %v, %p, 0 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  }
  lvx_func.return
}

// A branch does not read the registers it forwards to a successor: the
// allocator has already coalesced each one onto the destination block
// argument's register -- `-lvx-emit-asm`'s `checkBranchOperands` is a hard
// error otherwise -- so the register holds the value and the branch does
// nothing with it. Modelling them as reads held the producer a full latency
// before the branch, which here would put the `goto` two cycles after the
// `muld` instead of in its bundle.
//
// Dropping that edge lets the producer's remaining latency *dangle*: a
// pending latency carried past the end of the scheduling region, paid by
// whoever reads the register in a later block. LVX interlocks, so a dangle is
// never a wrong answer, only an unpaid cost -- and for a loop the later block
// is the same loop's next trip, so `cyclicBound` pays it back against the
// whole cycle.
//
// What the cycle costs is the bundles *plus the taken branches*: the header's
// conditional and the latch's unconditional are taken every trip, and the
// pipeline refills before the target issues. `Processor@minTaken` is 2 and a
// conditional costs one more, so this loop is 2 + 3 + 1 + 2 = 8 cycles for a
// one-instruction body -- which is what a hardware loop exists to avoid, and
// most of why `-lvx-scf-to-cf` prefers LOOPDO.
//
// Those same cycles *absorb* the dangle, because a latency pending while the
// pipeline refills is a latency elapsing: `muld` writes in cycle 3 and the
// next trip's `compd` reads in cycle 1, which the eight cycles cover with one
// to spare, so nothing is owed. A dangle never goes negative -- covered is
// covered, and credit is not a thing.
// CHECK-LABEL: lvx_func.func @dangling_latency
// CHECK: lvx.compd lt {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx_cf.cond_br {{.*}} {cycle = 1 : i64}
// CHECK: lvx.muld {{.*}} {cycle = 0 : i64}
// CHECK-NEXT: lvx_cf.br ^bb1({{.*}}) {cycle = 0 : i64, lvx.loop_cycles = 8 : i64}
// ASM-LABEL: dangling_latency:
// ASM: compd.lt $r61 = $r2, $r1
// ASM-NEXT: ;;
// ASM-NEXT: cb.wnez $r61? .LBB{{[0-9]+}}
// ASM-NEXT: ;;
// ASM-NEXT: goto .LBB{{[0-9]+}}
// ASM-NEXT: ;;
// ASM: muld $r2 = $r2, $r0
// ASM-NEXT: goto .LBB{{[0-9]+}}
// ASM-NEXT: ;;
// ASM-NEXT: # 8 cycles per trip of this loop
lvx_func.func @dangling_latency(%a: !lvx.reg<r0>, %b: !lvx.reg<r1>) -> !lvx.reg<r0> {
  %init = lvx.li 0 : i64 : !lvx.reg<r2>
  lvx_cf.br ^bb1(%init : !lvx.reg<r2>)
^bb1(%acc: !lvx.reg<r2>):
  %c = lvx.compd lt %acc, %b : (!lvx.reg<r2>, !lvx.reg<r1>) -> !lvx.reg<r61>
  lvx_cf.cond_br wnez %c : !lvx.reg<r61>, ^bb2(%acc : !lvx.reg<r2>), ^bb3(%acc : !lvx.reg<r2>)
^bb2(%x: !lvx.reg<r2>):
  %m = lvx.muld %x, %a : (!lvx.reg<r2>, !lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_cf.br ^bb1(%m : !lvx.reg<r2>)
^bb3(%r: !lvx.reg<r2>):
  %p = lvx.move %r : (!lvx.reg<r2>) -> !lvx.reg<r0>
  lvx_func.return %p : !lvx.reg<r0>
}
