// The memory objects -convert-to-lvx tags each access with (MemoryObjects.h),
// for the schedulers, which see only base registers.
//
// RUN: mlir-opt %s -convert-to-lvx | FileCheck %s
// RUN: mlir-opt %s -convert-to-lvx=assume-distinct-memrefs=true | FileCheck %s --check-prefix=ASSUME

// Two plain arguments: traced, not isolated -- nobody vouched for them --
// so no pair can be disjoint, and nothing is tagged. With
// assume-distinct-memrefs, both isolated.
// CHECK-LABEL: lvx_func.func @plain
// CHECK-NOT: lvx.object
// CHECK: lvx_func.return
// ASSUME-LABEL: lvx_func.func @plain
// ASSUME: lvx.lwz {{.*}}lvx.object = array<i64: 0, 1>
// ASSUME: lvx.sw {{.*}}lvx.object = array<i64: 1, 1>
func.func @plain(%a: memref<64xf32>, %b: memref<64xf32>, %i: index) {
  %v = memref.load %a[%i] : memref<64xf32>
  memref.store %v, %b[%i] : memref<64xf32>
  return
}

// Cray's assert noalias on one argument isolates it.
// CHECK-LABEL: lvx_func.func @asserted
// CHECK: lvx.lwz {{.*}}lvx.object = array<i64: 0, 0>
// CHECK: lvx.sw {{.*}}lvx.object = array<i64: 1, 1>
func.func @asserted(%a: memref<64xf32>, %b: memref<64xf32> {lvx.assert_noalias},
                    %i: index) {
  %v = memref.load %a[%i] : memref<64xf32>
  memref.store %v, %b[%i] : memref<64xf32>
  return
}

// distinct_objects: two arguments asserted disjoint from each other, which
// emits nothing; each access also names its own argument's object.
// CHECK-LABEL: lvx_func.func @pair
// CHECK-NOT: distinct_objects
// CHECK: lvx.lwz {{.*}}lvx.distinct = array<i64: 1, 0>, lvx.object = array<i64: 0, 0>
// CHECK: lvx.sw {{.*}}lvx.distinct = array<i64: 1, 1>, lvx.object = array<i64: 2, 0>
func.func @pair(%a: memref<64xf32>, %b: memref<64xf32>, %i: index) {
  %x, %y = memref.distinct_objects %a, %b : memref<64xf32>, memref<64xf32>
  %v = memref.load %x[%i] : memref<64xf32>
  memref.store %v, %y[%i] : memref<64xf32>
  return
}

// A memref the chain cannot trace (a loop's iter_arg) carries no tag, even
// in a function where another access is isolated.
// CHECK-LABEL: lvx_func.func @untraced
// CHECK: lvx.sw {{.*}}lvx.object = array<i64: 0, 1>
// CHECK: lvx.sw
// CHECK-NOT: lvx.object
// CHECK: lvx_scf.yield
func.func @untraced(%a: memref<64xf32> {lvx.assert_noalias}, %v: f32,
                    %i: index) {
  memref.store %v, %a[%i] : memref<64xf32>
  %c0 = arith.constant 0 : index
  %c1 = arith.constant 1 : index
  %c4 = arith.constant 4 : index
  %r = scf.for %k = %c0 to %c4 step %c1 iter_args(%m = %a) -> (memref<64xf32>) {
    memref.store %v, %m[%i] : memref<64xf32>
    scf.yield %m : memref<64xf32>
  }
  return
}
