// RUN: mlir-opt %s -convert-to-lvx -verify-diagnostics
// RUN: mlir-opt %s "-convert-to-lvx=ignore-fp-flags=true" | FileCheck %s

// FP arms may raise sticky IEEE flags for the arm not taken, so by default
// they are not hoisted and the scf.if is refused with the op named; under
// ignore-fp-flags they hoist and the result is one cmoved.
// CHECK-LABEL: lvx_func.func @fp_arms
// CHECK-NOT: scf.if
// CHECK-DAG: lvx.faddw
// CHECK-DAG: lvx.fmulw
// CHECK: lvx.cmoved wnez
func.func @fp_arms(%c: i1, %x: f32, %y: f32) -> f32 {
  // expected-error @+2 {{an scf.if with results is lowered only as arith.select}}
  // expected-error @+1 {{failed to legalize operation 'scf.if'}}
  %r = scf.if %c -> f32 {
    // expected-note @+1 {{this 'arith.addf'}}
    %s = arith.addf %x, %y : f32
    scf.yield %s : f32
  } else {
    %m = arith.mulf %x, %y : f32
    scf.yield %m : f32
  }
  return %r : f32
}
