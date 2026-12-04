// `-lvx-affine-safelen`: IVDEP from the affine dependence test, and the
// passes that carry it to the `lvx_scf.for` the modulo scheduler reads.
//
// RUN: mlir-opt %s -lvx-affine-safelen | FileCheck %s
// RUN: mlir-opt %s -lvx-affine-safelen -lower-affine | FileCheck %s --check-prefix=SCF
// RUN: mlir-opt %s -lvx-affine-safelen -affine-super-vectorize="virtual-vector-size=4" | FileCheck %s --check-prefix=VEC
//
// safelen is the smallest distance of a lexically BACKWARD dependence, the
// longest vector the loop executes in; a FORWARD dependence is not counted,
// whatever its distance, and IVDEP (2147483647) does not say the iterations
// are independent.

// Independent iterations: IVDEP, and the vectorizer and -lower-affine keep it.
// CHECK-LABEL: func.func @copy
// CHECK: } {lvx.safelen = 2147483647 : i64}
// SCF-LABEL: func.func @copy
// SCF: } {lvx.safelen = 2147483647 : i64}
// VEC-LABEL: func.func @copy
// VEC: affine.for %{{.*}} step 4 {
// VEC: } {lvx.safelen = 2147483647 : i64}
func.func @copy(%a: memref<64xf32>, %b: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %b[%i] : memref<64xf32>
    affine.store %v, %a[%i] : memref<64xf32>
  }
  return
}

// a[i] = a[i+4]: the read of iteration i precedes the write of iteration
// i+4 to the same element, an anti dependence at distance 4 -- but FORWARD,
// load before store, so it vectorizes at any width: IVDEP, although the
// iterations are not independent.
// CHECK-LABEL: func.func @forward_anti
// CHECK: } {lvx.safelen = 2147483647 : i64}
func.func @forward_anti(%a: memref<68xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %a[%i + 4] : memref<68xf32>
    affine.store %v, %a[%i] : memref<68xf32>
  }
  return
}

// a[i+1] = x; y = a[i]: the store of iteration i reaches the load of
// iteration i+1, a flow dependence at distance 1 -- FORWARD again.
// CHECK-LABEL: func.func @forward_flow
// CHECK: } {lvx.safelen = 2147483647 : i64}
func.func @forward_flow(%a: memref<65xf32>, %b: memref<64xf32>, %x: f32) {
  affine.for %i = 0 to 64 {
    affine.store %x, %a[%i + 1] : memref<65xf32>
    %v = affine.load %a[%i] : memref<65xf32>
    affine.store %v, %b[%i] : memref<64xf32>
  }
  return
}

// a[i+4] = a[i]: the store of iteration i reaches the load of iteration i+4,
// and the load comes first: BACKWARD at distance 4, safelen 4.
// CHECK-LABEL: func.func @backward4
// CHECK: } {lvx.safelen = 4 : i64}
// SCF-LABEL: func.func @backward4
// SCF: } {lvx.safelen = 4 : i64}
func.func @backward4(%a: memref<68xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %a[%i] : memref<68xf32>
    affine.store %v, %a[%i + 4] : memref<68xf32>
  }
  return
}

// a[i+1] = a[i]: backward at distance 1, a true recurrence: no attribute.
// CHECK-LABEL: func.func @backward1
// CHECK-NOT: lvx.safelen
// CHECK: return
func.func @backward1(%a: memref<65xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %a[%i] : memref<65xf32>
    affine.store %v, %a[%i + 1] : memref<65xf32>
  }
  return
}

// A store to one element every iteration, then a load of it: the store
// reaching the next iteration's load is forward, and the store's output
// dependence on itself is no obstacle -- but the load must also precede the
// NEXT iteration's store, an anti dependence backward at distance 1. No
// attribute: a backward dependence hides behind every forward one here.
// CHECK-LABEL: func.func @same_element
// CHECK-NOT: lvx.safelen
// CHECK: return
func.func @same_element(%a: memref<1xf32>, %b: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %b[%i] : memref<64xf32>
    affine.store %v, %a[0] : memref<1xf32>
    %w = affine.load %a[0] : memref<1xf32>
    affine.store %w, %b[%i] : memref<64xf32>
  }
  return
}

// A store to one element alone: only its output dependence on itself, which
// vector execution preserves and the scheduler keeps as its own arc. IVDEP.
// CHECK-LABEL: func.func @last_value
// CHECK: } {lvx.safelen = 2147483647 : i64}
func.func @last_value(%a: memref<1xf32>, %b: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %b[%i] : memref<64xf32>
    affine.store %v, %a[0] : memref<1xf32>
  }
  return
}

// The accumulator through memory: the load precedes the store, so the
// store reaches the next iteration's load backward, at distance 1.
// CHECK-LABEL: func.func @accumulate
// CHECK-NOT: lvx.safelen
// CHECK: return
func.func @accumulate(%a: memref<1xf32>, %b: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %s = affine.load %a[0] : memref<1xf32>
    %v = affine.load %b[%i] : memref<64xf32>
    %t = arith.addf %s, %v : f32
    affine.store %t, %a[0] : memref<1xf32>
  }
  return
}

// A safelen written in the source is kept when the proof finds less, and
// the proof kept when it finds more.
// CHECK-LABEL: func.func @given
// CHECK: } {lvx.safelen = 8 : i64}
func.func @given(%a: memref<68xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %a[%i] : memref<68xf32>
    affine.store %v, %a[%i + 4] : memref<68xf32>
  } {lvx.safelen = 8 : i64}
  return
}

// A call may touch anything: no attribute.
// CHECK-LABEL: func.func @opaque
// CHECK-NOT: lvx.safelen
// CHECK: return
func.func private @g()
func.func @opaque(%a: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %a[%i] : memref<64xf32>
    func.call @g() : () -> ()
    affine.store %v, %a[%i] : memref<64xf32>
  }
  return
}

// Two views of ONE buffer, a[i] read and a[i+1] written: the affine test
// calls them independent for being different memref values, but the
// storage is shared, and the store reaches the next iteration's load,
// backward at distance 1. No attribute, assumption or not.
// CHECK-LABEL: func.func @views
// CHECK-NOT: lvx.safelen
// CHECK: return
func.func @views(%a: memref<65xf32>) {
  %s0 = memref.subview %a[0] [64] [1] : memref<65xf32> to memref<64xf32, strided<[1]>>
  %s1 = memref.subview %a[1] [64] [1] : memref<65xf32> to memref<64xf32, strided<[1], offset: 1>>
  affine.for %i = 0 to 64 {
    %v = affine.load %s0[%i] : memref<64xf32, strided<[1]>>
    affine.store %v, %s1[%i] : memref<64xf32, strided<[1], offset: 1>>
  }
  return
}

// Without the assumption, two arguments are disjoint only when asserted.
// RUN: mlir-opt %s -lvx-affine-safelen=assume-distinct-memrefs=false | FileCheck %s --check-prefix=NOASSUME
// NOASSUME-LABEL: func.func @copy
// NOASSUME-NOT: lvx.safelen
// NOASSUME: return
// NOASSUME-LABEL: func.func @views
// NOASSUME-NOT: lvx.safelen
// NOASSUME: return
// NOASSUME-LABEL: func.func @copy_asserted
// NOASSUME: } {lvx.safelen = 2147483647 : i64}
// NOASSUME-LABEL: func.func @copy_distinct
// NOASSUME: } {lvx.safelen = 2147483647 : i64}
func.func @copy_asserted(%a: memref<64xf32> {lvx.assert_noalias},
                         %b: memref<64xf32>) {
  affine.for %i = 0 to 64 {
    %v = affine.load %b[%i] : memref<64xf32>
    affine.store %v, %a[%i] : memref<64xf32>
  }
  return
}
func.func @copy_distinct(%a0: memref<64xf32>, %b0: memref<64xf32>) {
  %a, %b = memref.distinct_objects %a0, %b0 : memref<64xf32>, memref<64xf32>
  affine.for %i = 0 to 64 {
    %v = affine.load %b[%i] : memref<64xf32>
    affine.store %v, %a[%i] : memref<64xf32>
  }
  return
}
