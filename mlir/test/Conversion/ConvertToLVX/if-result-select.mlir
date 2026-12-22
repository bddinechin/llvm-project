// RUN: mlir-opt %s -split-input-file -convert-to-lvx -verify-diagnostics | FileCheck %s --check-prefix=KEEP

// A result-carrying `scf.if` is a select at the join. Upstream's
// `-canonicalize` makes one only when the yielded values come from outside
// the arms; -convert-to-lvx first hoists arm ops that can run
// unconditionally, so arms that compute their results lower too. FP arms:
// if-result-select-fp.mlir.

// Integer arms: hoisted, then one cmoved.
// KEEP-LABEL: lvx_func.func @int_arms
// KEEP-NOT: lvx_cf.cond_br
// KEEP-DAG: lvx.addw
// KEEP-DAG: lvx.sbfw
// KEEP: lvx.cmoved wnez
func.func @int_arms(%c: i1, %x: i32, %y: i32) -> i32 {
  %r = scf.if %c -> i32 {
    %s = arith.addi %x, %y : i32
    scf.yield %s : i32
  } else {
    %d = arith.subi %x, %y : i32
    scf.yield %d : i32
  }
  return %r : i32
}

// -----

// A constant in one arm and an outside value in the other.
// KEEP-LABEL: lvx_func.func @const_arm
// KEEP: lvx.li 0
// KEEP: lvx.cmoved wnez
func.func @const_arm(%c: i1, %x: i32) -> i32 {
  %r = scf.if %c -> i32 {
    scf.yield %x : i32
  } else {
    %z = arith.constant 0 : i32
    scf.yield %z : i32
  }
  return %r : i32
}

// -----

// Nested: the inner scf.if becomes a select first, then hoists out of the
// outer one.
// KEEP-LABEL: lvx_func.func @nested
// KEEP-NOT: scf.if
// KEEP-COUNT-2: lvx.cmoved wnez
func.func @nested(%c: i1, %d: i1, %x: i32, %y: i32) -> i32 {
  %r = scf.if %c -> i32 {
    %i = scf.if %d -> i32 {
      %s = arith.addi %x, %y : i32
      scf.yield %s : i32
    } else {
      scf.yield %y : i32
    }
    scf.yield %i : i32
  } else {
    scf.yield %x : i32
  }
  return %r : i32
}

// -----

// Division may trap, so it stays behind the branch under either setting.
func.func @div_arm(%c: i1, %x: i32, %y: i32) -> i32 {
  // expected-error @+2 {{an scf.if with results is lowered only as arith.select}}
  // expected-error @+1 {{failed to legalize operation 'scf.if'}}
  %r = scf.if %c -> i32 {
    // expected-note @+1 {{this 'arith.divsi'}}
    %q = arith.divsi %x, %y : i32
    scf.yield %q : i32
  } else {
    scf.yield %x : i32
  }
  return %r : i32
}
