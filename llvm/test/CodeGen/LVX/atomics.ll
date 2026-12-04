; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s

; The atomics. The ISA has every read-modify-write the C and LLVM atomics need
; at byte, half word, word and double word, so each one is one instruction:
; al<op> when the old value is used, as<op> when it is not. Compare-and-swap is
; the VALUED acswap (.v), whose pair operand holds the new value in its low
; register and the expected one in its high register, and it reaches 128 bits.
; Ordering is fences around a monotonic access: acquire fence.r after,
; release fence.w before, seq_cst the full fence on both sides.

; CHECK-LABEL: add8:
; CHECK-NOT: fence
; CHECK: aladdb [$r0] = $r1
define i8 @add8(ptr %p, i8 %v) {
  %r = atomicrmw add ptr %p, i8 %v monotonic
  ret i8 %r
}

; No atomic subtract: the add of the negation.
; CHECK-LABEL: sub64:
; CHECK: negd [[N:\$r[0-9]+]] = $r1
; CHECK: fence
; CHECK: aladdd [$r0] = [[N]]
; CHECK: fence
define i64 @sub64(ptr %p, i64 %v) {
  %r = atomicrmw sub ptr %p, i64 %v seq_cst
  ret i64 %r
}

; CHECK-LABEL: min16:
; CHECK: alminh [$r0] = $r1
; CHECK-NEXT: ;;
; CHECK-NEXT: fence.r
define i16 @min16(ptr %p, i16 %v) {
  %r = atomicrmw min ptr %p, i16 %v acquire
  ret i16 %r
}

; CHECK-LABEL: umax32:
; CHECK: fence.w
; CHECK-NEXT: ;;
; CHECK-NEXT: almaxuw [$r0] = $r1
define i32 @umax32(ptr %p, i32 %v) {
  %r = atomicrmw umax ptr %p, i32 %v release
  ret i32 %r
}

; usub_sat is aldus, `old >= v ? old - v : 0'.
; CHECK-LABEL: dus8:
; CHECK: aldusb [$r0] = $r1
define i8 @dus8(ptr %p, i8 %v) {
  %r = atomicrmw usub_sat ptr %p, i8 %v monotonic
  ret i8 %r
}

; aswap returns the old value; the offset folds into the .O form.
; CHECK-LABEL: xchg32:
; CHECK: aswapw 12[$r0] = $r1
define i32 @xchg32(ptr %p, i32 %v) {
  %q = getelementptr i32, ptr %p, i64 3
  %r = atomicrmw xchg ptr %q, i32 %v monotonic
  ret i32 %r
}

; The old value unused: the as<op> form, which writes no register.
; CHECK-LABEL: nofetch:
; CHECK: asaddw [$r0] = $r1
; CHECK: asminud [$r2] = $r3
; CHECK: asdush [$r0] = $r1
; CHECK-NOT: al
; CHECK: ret
define void @nofetch(ptr %p, i32 %v, ptr %q, i64 %w) {
  %a = atomicrmw add ptr %p, i32 %v monotonic
  %b = atomicrmw umin ptr %q, i64 %w monotonic
  %t = trunc i32 %v to i16
  %c = atomicrmw usub_sat ptr %p, i16 %t monotonic
  ret void
}

; No nand instruction: a loop on the valued compare-and-swap.
; CHECK-LABEL: nand8:
; CHECK: alb
; CHECK: nandd
; CHECK: acswapb.v
; CHECK: ccb.dne
define i8 @nand8(ptr %p, i8 %v) {
  %r = atomicrmw nand ptr %p, i8 %v monotonic
  ret i8 %r
}

; The pair: new value low ($r2), expected high ($r3).
; CHECK-LABEL: cas8:
; CHECK: fence
; CHECK: andd $r3 = $r1, 255
; CHECK: acswapb.v $r0, [$r0] = $r2r3
; CHECK: fence
; CHECK: compd.eq $r0 = $r0, $r3
define i1 @cas8(ptr %p, i8 %e, i8 %d) {
  %r = cmpxchg ptr %p, i8 %e, i8 %d seq_cst monotonic
  %s = extractvalue {i8, i1} %r, 1
  ret i1 %s
}

; CHECK-LABEL: cas128:
; CHECK: acswapq.v $r0r1, [$r0] = $r4r5r6r7
define i128 @cas128(ptr %p, i128 %e, i128 %d) {
  %r = cmpxchg ptr %p, i128 %e, i128 %d seq_cst monotonic
  %s = extractvalue {i128, i1} %r, 0
  ret i128 %s
}

; CHECK-LABEL: ld32:
; CHECK: alw $r0 = [$r0]
; CHECK: fence
define i32 @ld32(ptr %p) {
  %r = load atomic i32, ptr %p seq_cst, align 4
  ret i32 %r
}

; CHECK-LABEL: st16:
; CHECK: fence.w
; CHECK: ash [$r0] = $r1
define void @st16(ptr %p, i16 %v) {
  store atomic i16 %v, ptr %p release, align 2
  ret void
}

; No 128-bit atomic load: a compare-and-swap of zero with zero.
; CHECK-LABEL: ld128:
; CHECK: acswapq.v
; CHECK: fence.r
define i128 @ld128(ptr %p) {
  %r = load atomic i128, ptr %p acquire, align 16
  ret i128 %r
}
