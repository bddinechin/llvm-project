; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s

; The bitwise operations are lane-blind, so a 128-bit vector AND/OR/XOR is the
; quadword andq/iorq/eorq at every lane shape, on both cores. They were Expand,
; which unrolled them lane by lane (a v16i8 xor was two eord and some forty
; andd/iord reassembling the bytes) and left an AND the legalizer made itself
; with nothing to select: validation's vwiden.c, where a promoted v4i16
; dot-product reduction zero-extends its lanes with a v4i32 `and' of a splat
; of 0xFFFF. The operands are loaded rather than passed, because a vector
; argument arrives as a bitcast i128 and the combiner hoists that bitcast
; through the logic op, so the vector op would never be seen.

define void @and_v4i32(ptr %p) {
; CHECK-LABEL: and_v4i32:
; CHECK-NOT:   andd
; CHECK:       andq
  %q = getelementptr <4 x i32>, ptr %p, i64 1
  %a = load <4 x i32>, ptr %p
  %b = load <4 x i32>, ptr %q
  %r = and <4 x i32> %a, %b
  store <4 x i32> %r, ptr %p
  ret void
}

define void @or_v8i16(ptr %p) {
; CHECK-LABEL: or_v8i16:
; CHECK-NOT:   iord
; CHECK:       iorq
  %q = getelementptr <8 x i16>, ptr %p, i64 1
  %a = load <8 x i16>, ptr %p
  %b = load <8 x i16>, ptr %q
  %r = or <8 x i16> %a, %b
  store <8 x i16> %r, ptr %p
  ret void
}

define void @xor_v16i8(ptr %p) {
; CHECK-LABEL: xor_v16i8:
; CHECK-NOT:   eord
; CHECK:       eorq
  %q = getelementptr <16 x i8>, ptr %p, i64 1
  %a = load <16 x i8>, ptr %p
  %b = load <16 x i8>, ptr %q
  %r = xor <16 x i8> %a, %b
  store <16 x i8> %r, ptr %p
  ret void
}

; The case that crashed: a splat of 0xFFFF is no makedp immediate, so it is a
; splatwq of a register and the AND is register-register.
define void @and_splat_v4i32(ptr %p) {
; CHECK-LABEL: and_splat_v4i32:
; CHECK:       splatwq
; CHECK:       andq
  %a = load <4 x i32>, ptr %p
  %r = and <4 x i32> %a, <i32 65535, i32 65535, i32 65535, i32 65535>
  store <4 x i32> %r, ptr %p
  ret void
}
