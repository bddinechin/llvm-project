; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s

; A vector chosen by a SCALAR comparison is SELECT_CC, whose action is read
; off the result type: expanded to the compare and then the select, as for
; every scalar and i128. Every vector type used to be left Legal except v4i64,
; and isel had nothing for it (SIMDe's minnm and set_lane).

; CHECK-LABEL: self:
; CHECK:       fcompd
; CHECK-NOT:   select_cc
define <2 x double> @self(double %a, double %b, <2 x double> %x, <2 x double> %y) {
  %c = fcmp oeq double %a, %b
  %r = select i1 %c, <2 x double> %x, <2 x double> %y
  ret <2 x double> %r
}

; CHECK-LABEL: seli:
; CHECK:       compd
define <2 x double> @seli(i64 %a, <2 x double> %x, <2 x double> %y) {
  %c = icmp eq i64 %a, 0
  %r = select i1 %c, <2 x double> %x, <2 x double> %y
  ret <2 x double> %r
}

; CHECK-LABEL: sel4i32:
; CHECK:       compd
define <4 x i32> @sel4i32(i64 %a, i64 %b, <4 x i32> %x, <4 x i32> %y) {
  %c = icmp slt i64 %a, %b
  %r = select i1 %c, <4 x i32> %x, <4 x i32> %y
  ret <4 x i32> %r
}
