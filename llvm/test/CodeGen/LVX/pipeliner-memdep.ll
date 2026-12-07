; REQUIRES: asserts
; RUN: llc -mtriple=lvx-mbr -O2 -lvx-pipeliner -pipeliner-mve-cg \
; RUN:   -pipeliner-max-stages=12 -debug-only=pipeliner -verify-machineinstrs \
; RUN:   < %s -o /dev/null 2>&1 | FileCheck %s

; y[i] = k * x[i] + y[i] with x and y noalias: the store to y[i] and the next
; iteration's load of y[i+1] share a base and step by 8, so
; getMemOperandsWithOffsetWidth plus getIncrementValue let the pipeliner prove
; them apart, and the only recurrences left are the inductions. (Without
; noalias, store y[i] -> load x[i+1] is a genuine may-alias recurrence through
; the 16-cycle uncached load, and rec stays 19 -- gcc needs restrict too.)

; CHECK:     Overlap check:
; CHECK:       BaseMI: SD_SSBO 0
; CHECK-NEXT:    Base + 0 + I * 8, Len: 8
; CHECK:     MII = {{[0-9]+}} MAX_II = {{[0-9]+}} (rec=1,
; CHECK:     Schedule Found? 1
define void @axpy(ptr noalias %y, ptr addrspace(1) noalias %x, i64 %k, i64 %n) {
entry:
  %c = icmp sgt i64 %n, 0
  br i1 %c, label %loop, label %exit
loop:
  %i = phi i64 [ 0, %entry ], [ %i1, %loop ]
  %px = getelementptr i64, ptr addrspace(1) %x, i64 %i
  %py = getelementptr i64, ptr %y, i64 %i
  %vx = load i64, ptr addrspace(1) %px
  %vy = load i64, ptr %py
  %m = mul i64 %vx, %k
  %s = add i64 %m, %vy
  store i64 %s, ptr %py
  %i1 = add i64 %i, 1
  %d = icmp eq i64 %i1, %n
  br i1 %d, label %exit, label %loop
exit:
  ret void
}
