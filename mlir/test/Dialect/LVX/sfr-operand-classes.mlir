// The system-register operand of `get`, `set`, `wfxl` and `wfxm` is the union
// of the RegClasses their Formats encode, not the whole SFR file: GET 109 of
// the 192 system registers, SET 108, WFXL and WFXM 43 -- the sets gas accepts,
// register for register (lvx-csw/docs/handoff-mlir-sfr-operand-classes.md).
// Outside it an op would be accepted here, printed by -lvx-emit-asm and
// rejected by the assembler. The rejected registers are GCC's
// (gcc.target/lvx/sfr-builtin-class.c): $res176 for all four, $syow for get,
// $pc for set, and $ra for the WFX pair -- legal for set, not for wfxl.
// `rswap` takes all 192 and is unconstrained.
//
// RUN: mlir-opt %s -split-input-file -verify-diagnostics | FileCheck %s

// CHECK-LABEL: func.func @accepted
// CHECK: lvx.get %{{.*}} : (!lvx.reg<cs>) -> !lvx.reg
// CHECK: lvx.set %{{.*}} : (!lvx.reg) -> !lvx.reg<ra>
// CHECK: lvx.wfxl %{{.*}} : (!lvx.reg) -> !lvx.reg<ps>
// CHECK: lvx.wfxm %{{.*}} : (!lvx.reg) -> !lvx.reg<ps>
// CHECK: lvx.rswap %{{.*}}, %{{.*}} : (!lvx.reg, !lvx.reg<res176>) -> (!lvx.reg, !lvx.reg<res176>)
func.func @accepted(%cs: !lvx.reg<cs>, %v: !lvx.reg, %res: !lvx.reg<res176>) {
  %0 = lvx.get %cs : (!lvx.reg<cs>) -> !lvx.reg
  %1 = lvx.set %v : (!lvx.reg) -> !lvx.reg<ra>
  %2 = lvx.wfxl %v : (!lvx.reg) -> !lvx.reg<ps>
  %3 = lvx.wfxm %v : (!lvx.reg) -> !lvx.reg<ps>
  %4:2 = lvx.rswap %v, %res : (!lvx.reg, !lvx.reg<res176>) -> (!lvx.reg, !lvx.reg<res176>)
  return
}

// -----

func.func @get_syow(%s: !lvx.reg<syow>) {
  // expected-error @+1 {{operand #0 must be a pinned system register `get` can encode (109 of 192)}}
  %0 = lvx.get %s : (!lvx.reg<syow>) -> !lvx.reg
  return
}

// -----

func.func @get_res176(%s: !lvx.reg<res176>) {
  // expected-error @+1 {{operand #0 must be a pinned system register `get` can encode (109 of 192)}}
  %0 = lvx.get %s : (!lvx.reg<res176>) -> !lvx.reg
  return
}

// -----

// A system register is never allocated, so an unpinned one names nothing.
func.func @get_unpinned(%s: !lvx.reg) {
  // expected-error @+1 {{operand #0 must be a pinned system register `get` can encode (109 of 192)}}
  %0 = lvx.get %s : (!lvx.reg) -> !lvx.reg
  return
}

// -----

func.func @set_pc(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `set` can encode (108 of 192)}}
  %0 = lvx.set %v : (!lvx.reg) -> !lvx.reg<pc>
  return
}

// -----

func.func @set_res176(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `set` can encode (108 of 192)}}
  %0 = lvx.set %v : (!lvx.reg) -> !lvx.reg<res176>
  return
}

// -----

func.func @wfxl_ra(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `wfxl` can encode (43 of 192)}}
  %0 = lvx.wfxl %v : (!lvx.reg) -> !lvx.reg<ra>
  return
}

// -----

func.func @wfxl_res176(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `wfxl` can encode (43 of 192)}}
  %0 = lvx.wfxl %v : (!lvx.reg) -> !lvx.reg<res176>
  return
}

// -----

func.func @wfxm_ra(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `wfxm` can encode (43 of 192)}}
  %0 = lvx.wfxm %v : (!lvx.reg) -> !lvx.reg<ra>
  return
}

// -----

func.func @wfxm_res176(%v: !lvx.reg) {
  // expected-error @+1 {{result #0 must be a pinned system register `wfxm` can encode (43 of 192)}}
  %0 = lvx.wfxm %v : (!lvx.reg) -> !lvx.reg<res176>
  return
}
