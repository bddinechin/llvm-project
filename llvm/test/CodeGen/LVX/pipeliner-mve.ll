; RUN: llc -mtriple=lvx-mbr -O2 -lvx-pipeliner -pipeliner-force-issue-width=10 \
; RUN:   -pipeliner-mve-cg -pipeliner-max-stages=12 -verify-machineinstrs < %s \
; RUN:   | FileCheck %s
; RUN: llc -mtriple=lvx-mbr -O2 < %s | FileCheck %s --check-prefix=OFF

; Swing modulo scheduling (opt-in, -lvx-pipeliner) of a sum over uncached
; (addrspace 1, ld.u) memory. A 16-cycle load at II=1..2 needs many stages,
; and the MVE expander unrolls the kernel instead of rotating registers
; through copies -- a copy reads its source, and reading a load still in
; flight stalls the core. The kernel's exit is a ladder of compd tests on the
; cloned counter update, or'ed and tested by one cb.deqz.

; CHECK-LABEL: sum:
; CHECK:       ld.u
; CHECK:       ld.u
; CHECK:       ld.u
; CHECK:       ld.u
; CHECK:       compd.eq
; CHECK:       iord
; CHECK:       cb.deqz
; OFF-LABEL:   sum:
; OFF-NOT:     compd.eq
; OFF:         ret
define i64 @sum(ptr addrspace(1) %p, i64 %n) {
entry:
  %c = icmp sgt i64 %n, 0
  br i1 %c, label %loop, label %exit
loop:
  %i = phi i64 [ 0, %entry ], [ %i1, %loop ]
  %s = phi i64 [ 0, %entry ], [ %s1, %loop ]
  %a = getelementptr i64, ptr addrspace(1) %p, i64 %i
  %v = load i64, ptr addrspace(1) %a
  %s1 = add i64 %s, %v
  %i1 = add i64 %i, 1
  %d = icmp eq i64 %i1, %n
  br i1 %d, label %exit, label %loop
exit:
  %r = phi i64 [ 0, %entry ], [ %s1, %loop ]
  ret i64 %r
}
