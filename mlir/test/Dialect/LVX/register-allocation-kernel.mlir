// RUN: mlir-opt %s --pass-pipeline='builtin.module(any(lvx-allocate-registers))' | FileCheck %s

// Kernel occupancy (RegisterAllocation.cpp, KernelOccupancy): in a
// software-pipelined kernel the allocator prefers, among the registers free
// in program order, one whose holders' cycles (modulo the period) this value
// does not share. That alone let a short value sit inside a long one's
// latency shadow: here `a` is issued at 0 and written and read at 4, and `b`
// is issued at 1, written at 3 and read at 3. Their cells {4} and {3} are
// disjoint, and `b` follows `a`'s last reader in program order, so the
// program-order scan gives it `a`'s register. But the bundler keeps program
// order: `b` after `a`'s reader writes after that read, so it would be
// delayed past cycle 4, and its reader with it. A later value must also
// write after an earlier one's last read, in kernel cycles. So `b` takes
// another register.
// CHECK-LABEL: lvx_func.func @shadow
// CHECK: lvx.lwz {{.*}} -> !lvx.reg<[[A:r[0-9]+]]>
// CHECK-NOT: lvx.addd_i {{.*}} -> !lvx.reg<[[A]]>
// CHECK: lvx.addd_i {{.*}} -> !lvx.reg<r{{[0-9]+}}>
lvx_func.func @shadow(%x: !lvx.reg<r0>, %y: !lvx.reg<r1>, %n: !lvx.reg<r2>) {
  %lo = lvx.li 0 : i64 : !lvx.reg
  %hi = lvx.move %n : (!lvx.reg<r2>) -> !lvx.reg
  %st = lvx.li 1 : i64 : !lvx.reg
  lvx_scf.for %lo : !lvx.reg to %hi : !lvx.reg step %st : !lvx.reg {
  ^bb0(%i: !lvx.reg):
    %a = lvx.lwz %x, 0 : i64 {lvx.kernel_cycle = 0 : i64} : (!lvx.reg<r0>) -> !lvx.reg
    lvx.sw %a, %y, 0 : i64 {lvx.kernel_cycle = 2 : i64} : (!lvx.reg, !lvx.reg<r1>)
    %b = lvx.addd_i %i, 1 : i64 {lvx.kernel_cycle = 1 : i64} : (!lvx.reg) -> !lvx.reg
    %p = lvx.addx4d %b, %y {lvx.kernel_cycle = 2 : i64} : (!lvx.reg, !lvx.reg<r1>) -> !lvx.reg
    lvx.sw %b, %p, 0 : i64 {lvx.kernel_cycle = 4 : i64} : (!lvx.reg, !lvx.reg)
    lvx_scf.yield
  } {lvx.kernel_period = 6 : i64}
  lvx_func.return
}
