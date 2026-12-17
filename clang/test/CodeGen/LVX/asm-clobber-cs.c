// RUN: %clang_cc1 -triple lvx-mbr -emit-llvm -o - %s | FileCheck %s

// $cs, where every FP instruction merges its exception flags, is a clobber
// an asm statement can name, spelled with or without lvx-gcc's '$' prefix.

// CHECK-LABEL: @clear_flags
// CHECK: call i64 asm sideeffect "fsflags $0", "=r,0,~{cs}"
void clear_flags(void) {
  unsigned long v = 0;
  __asm__ volatile("fsflags %0" : "+r"(v) : : "$cs");
}

// CHECK-LABEL: @clear_flags_bare
// CHECK: call i64 asm sideeffect "fsflags $0", "=r,0,~{cs}"
void clear_flags_bare(void) {
  unsigned long v = 0;
  __asm__ volatile("fsflags %0" : "+r"(v) : : "cs");
}
