// The system-register operand of `get` and `set` is the union of the
// RegClasses their Formats encode, not the whole system-register file
// (lvx-csw/docs/handoff-mlir-sfr-operand-classes.md): GET 17 of the 64,
// SET 16 -- the sets gas accepts, register for register. Outside it an op
// would be accepted here, printed by -lvx-emit-asm and rejected by the
// assembler. GET reads pc, ra, cs, ls, le, lc, pm0-pm7, ixc, srhpc and frcc;
// SET writes the same less $pc. The rejected registers: an unnamed $res1 for
// both, and $pc for set.
//
// Since lvx-mds 89bde3b (the CSR namespace, docs/adr/0001-0011) the file is
// 64 registers, not 192, and `wfxl`, `wfxm` and `rswap` are gone: a system
// register is reached through the CSR instructions.
//
// RUN: mlir-opt %s -split-input-file -verify-diagnostics | FileCheck %s

// CHECK-LABEL: func.func @accepted
// CHECK: lvx.get %{{.*}} : (!lvx.reg<cs>) -> !lvx.reg
// CHECK: lvx.get %{{.*}} : (!lvx.reg<pc>) -> !lvx.reg
// CHECK: lvx.set %{{.*}} : (!lvx.reg) -> !lvx.reg<ra>
func.func @accepted(%cs: !lvx.reg<cs>, %pc: !lvx.reg<pc>, %v: !lvx.reg) {
  %0 = lvx.get %cs : (!lvx.reg<cs>) -> !lvx.reg
  %1 = lvx.get %pc : (!lvx.reg<pc>) -> !lvx.reg
  %2 = lvx.set %v : (!lvx.reg) -> !lvx.reg<ra>
  return
}

// -----

func.func @get_res1(%s: !lvx.reg<res1>) {
  // expected-error @+1 {{operand #0 must be a pinned system register `get` can encode (17 of 64)}}
  %0 = lvx.get %s : (!lvx.reg<res1>) -> !lvx.reg
  return
}

// -----

// A system register is never allocated, so an unpinned one names nothing.
func.func @get_unpinned(%s: !lvx.reg) {
  // expected-error @+1 {{operand #0 must be a pinned system register `get` can encode (17 of 64)}}
  %0 = lvx.get %s : (!lvx.reg) -> !lvx.reg
  return
}

// -----

func.func @set_pc(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `set` can encode (16 of 64)}}
  %0 = lvx.set %v : (!lvx.reg) -> !lvx.reg<pc>
  return
}

// -----

func.func @set_res1(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `set` can encode (16 of 64)}}
  %0 = lvx.set %v : (!lvx.reg) -> !lvx.reg<res1>
  return
}
