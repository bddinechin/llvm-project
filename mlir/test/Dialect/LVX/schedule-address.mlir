// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-schedule))' | FileCheck %s
// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-schedule{address-analysis=false}))' | FileCheck %s --check-prefix=OFF

// The bundler's memory edges and the address analysis (AddressAnalysis.h,
// at distance 0: one execution of the block). Two accesses through the same
// base are ordered only when their footprints can overlap; nothing else
// separates them here -- there are no memory-object tags.

// A store and a load eight bytes apart through one base: disjoint, so the
// load issues beside the store. Without the analysis it waits a bundle.
// CHECK-LABEL: lvx_func.func @apart
// CHECK: lvx.sd {{.*}} {cycle = 0 : i64}
// CHECK: lvx.ld {{.*}} {cycle = 0 : i64}
// OFF-LABEL: lvx_func.func @apart
// OFF: lvx.sd {{.*}} {cycle = 0 : i64}
// OFF: lvx.ld {{.*}} {cycle = 1 : i64}
lvx_func.func @apart(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) -> !lvx.reg<r2> {
  lvx.sd %v, %p, 0 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  %w = lvx.ld %p, 8 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_func.return %w : !lvx.reg<r2>
}

// Four bytes apart, eight wide: they overlap, and the order stays.
// CHECK-LABEL: lvx_func.func @overlapping
// CHECK: lvx.sd {{.*}} {cycle = 0 : i64}
// CHECK: lvx.ld {{.*}} {cycle = 1 : i64}
lvx_func.func @overlapping(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>) -> !lvx.reg<r2> {
  lvx.sd %v, %p, 0 : i64 : (!lvx.reg<r1>, !lvx.reg<r0>)
  %w = lvx.ld %p, 4 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_func.return %w : !lvx.reg<r2>
}

// The footprint is the memory side from LVXMemoryAccess.inc: a 16-byte `sq`
// at 0 covers the doubleword at 8.
// CHECK-LABEL: lvx_func.func @wide_store
// CHECK: lvx.sq {{.*}} {cycle = 0 : i64}
// CHECK: lvx.ld {{.*}} {cycle = 1 : i64}
lvx_func.func @wide_store(%p: !lvx.reg<r0>, %v: !lvx.pair<r2r3>) -> !lvx.reg<r4> {
  lvx.sq %v, %p, 0 : i64 : (!lvx.pair<r2r3>, !lvx.reg<r0>)
  %w = lvx.ld %p, 8 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r4>
  lvx_func.return %w : !lvx.reg<r4>
}

// Different bases: nothing relates them, and the order stays.
// CHECK-LABEL: lvx_func.func @two_bases
// CHECK: lvx.sd {{.*}} {cycle = 0 : i64}
// CHECK: lvx.ld {{.*}} {cycle = 1 : i64}
lvx_func.func @two_bases(%p: !lvx.reg<r0>, %q: !lvx.reg<r1>, %v: !lvx.reg<r2>) -> !lvx.reg<r3> {
  lvx.sd %v, %p, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r0>)
  %w = lvx.ld %q, 8 : i64 : (!lvx.reg<r1>) -> !lvx.reg<r3>
  lvx_func.return %w : !lvx.reg<r3>
}

// Through an address computed in the block: `addx8d i, p` and `addx8d j, p`
// with different indices are not comparable (different atoms), but two
// accesses through the same computed address are, at their offsets.
// CHECK-LABEL: lvx_func.func @computed
// CHECK: lvx.sd {{.*}} {cycle = 1 : i64}
// CHECK: lvx.ld {{.*}} {cycle = 1 : i64}
lvx_func.func @computed(%p: !lvx.reg<r0>, %i: !lvx.reg<r1>, %v: !lvx.reg<r2>) -> !lvx.reg<r4> {
  %a = lvx.addx8d %i, %p : (!lvx.reg<r1>, !lvx.reg<r0>) -> !lvx.reg<r3>
  lvx.sd %v, %a, 0 : i64 : (!lvx.reg<r2>, !lvx.reg<r3>)
  %w = lvx.ld %a, 8 : i64 : (!lvx.reg<r3>) -> !lvx.reg<r4>
  lvx_func.return %w : !lvx.reg<r4>
}

// The frame (MemoryObjects.h, kFrameAttr): a spill store through the frame
// base and a load through an argument pointer nothing vouched for. The
// argument cannot reach the frame, so the load issues beside the store;
// without the tag the two different bases keep them ordered.
// CHECK-LABEL: lvx_func.func @frame_vs_argument
// CHECK: lvx.sd {{.*}} {cycle = 0 : i64
// CHECK: lvx.ld {{.*}} {cycle = 0 : i64}
lvx_func.func @frame_vs_argument(%p: !lvx.reg<r0>, %v: !lvx.reg<r1>, %sp: !lvx.reg<r12>) -> !lvx.reg<r2> {
  lvx.sd %v, %sp, 16 : i64 {lvx.frame} : (!lvx.reg<r1>, !lvx.reg<r12>)
  %w = lvx.ld %p, 0 : i64 : (!lvx.reg<r0>) -> !lvx.reg<r2>
  lvx_func.return %w : !lvx.reg<r2>
}

// Two frame slots: the same base, told apart by their offsets; the same
// slot stays ordered.
// CHECK-LABEL: lvx_func.func @frame_slots
// CHECK: lvx.sd {{.*}} {cycle = 0 : i64
// CHECK: lvx.ld {{.*}}, 8 : i64 {cycle = 0 : i64
// CHECK: lvx.ld {{.*}}, 0 : i64 {cycle = 1 : i64
lvx_func.func @frame_slots(%v: !lvx.reg<r1>, %sp: !lvx.reg<r12>) -> !lvx.reg<r2> {
  lvx.sd %v, %sp, 0 : i64 {lvx.frame} : (!lvx.reg<r1>, !lvx.reg<r12>)
  %a = lvx.ld %sp, 8 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r2>
  %b = lvx.ld %sp, 0 : i64 {lvx.frame} : (!lvx.reg<r12>) -> !lvx.reg<r3>
  %s = lvx.addd %a, %b : (!lvx.reg<r2>, !lvx.reg<r3>) -> !lvx.reg<r2>
  lvx_func.return %s : !lvx.reg<r2>
}

// A pipelined kernel's accesses carry lvx.kernel_access = [class, offset,
// width] from -lvx-pipeline (ModuloScheduling.h). After allocation their
// bases are mostly block arguments carried from the previous trip, as %p and
// %q are here: unrelated to this walk. One class with disjoint bytes is
// apart, so the load issues beside the store -- under either analysis
// setting, the tags being the pipeliner's proof, not this walk's.
// CHECK-LABEL: lvx_func.func @kernel_apart
// CHECK: lvx.sw {{.*}}cycle = 0 : i64
// CHECK: lvx.lwz {{.*}}cycle = 0 : i64
// OFF-LABEL: lvx_func.func @kernel_apart
// OFF: lvx.sw {{.*}}cycle = 0 : i64
// OFF: lvx.lwz {{.*}}cycle = 0 : i64
lvx_func.func @kernel_apart(%p: !lvx.reg<r0>, %q: !lvx.reg<r1>, %v: !lvx.reg<r2>) -> !lvx.reg<r3> {
  lvx.sw %v, %p, 0 : i64 {lvx.kernel_access = array<i64: 1, 0, 4>} : (!lvx.reg<r2>, !lvx.reg<r0>)
  %w = lvx.lwz %q, 0 : i64 {lvx.kernel_access = array<i64: 1, 16, 4>} : (!lvx.reg<r1>) -> !lvx.reg<r3>
  lvx_func.return %w : !lvx.reg<r3>
}

// The same class, overlapping bytes: the order stays.
// CHECK-LABEL: lvx_func.func @kernel_overlap
// CHECK: lvx.sw {{.*}}cycle = 0 : i64
// CHECK: lvx.lwz {{.*}}cycle = 1 : i64
lvx_func.func @kernel_overlap(%p: !lvx.reg<r0>, %q: !lvx.reg<r1>, %v: !lvx.reg<r2>) -> !lvx.reg<r3> {
  lvx.sw %v, %p, 0 : i64 {lvx.kernel_access = array<i64: 1, 16, 4>} : (!lvx.reg<r2>, !lvx.reg<r0>)
  %w = lvx.lwz %q, 0 : i64 {lvx.kernel_access = array<i64: 1, 16, 4>} : (!lvx.reg<r1>) -> !lvx.reg<r3>
  lvx_func.return %w : !lvx.reg<r3>
}

// Different classes say nothing: different symbols or strides may meet.
// CHECK-LABEL: lvx_func.func @kernel_other_class
// CHECK: lvx.sw {{.*}}cycle = 0 : i64
// CHECK: lvx.lwz {{.*}}cycle = 1 : i64
lvx_func.func @kernel_other_class(%p: !lvx.reg<r0>, %q: !lvx.reg<r1>, %v: !lvx.reg<r2>) -> !lvx.reg<r3> {
  lvx.sw %v, %p, 0 : i64 {lvx.kernel_access = array<i64: 0, 0, 4>} : (!lvx.reg<r2>, !lvx.reg<r0>)
  %w = lvx.lwz %q, 0 : i64 {lvx.kernel_access = array<i64: 1, 16, 4>} : (!lvx.reg<r1>) -> !lvx.reg<r3>
  lvx_func.return %w : !lvx.reg<r3>
}
