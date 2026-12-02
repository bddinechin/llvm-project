; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s

; The integer <-> FP lane conversions are Expand: unrolled to the scalar
; float*/fixed* per lane. lvx-2's packed floatdp/floatudp/fixeddp/fixedudp have
; no pattern yet, and Legal-by-default left a v2f64 uint_to_fp with nothing to
; select -- validation's condadd.c, through `uitofp <2 x i32>', once the vector
; AND that used to scalarize it by accident became Legal.

define void @u32_to_f64(ptr %p, ptr %q) {
; CHECK-LABEL: u32_to_f64:
; CHECK:       floatud
; CHECK:       floatud
  %a = load <2 x i32>, ptr %p
  %r = uitofp nneg <2 x i32> %a to <2 x double>
  store <2 x double> %r, ptr %q
  ret void
}

define void @s64_to_f64(ptr %p) {
; CHECK-LABEL: s64_to_f64:
; CHECK:       floatd
; CHECK:       floatd
  %a = load <2 x i64>, ptr %p
  %r = sitofp <2 x i64> %a to <2 x double>
  store <2 x double> %r, ptr %p
  ret void
}

define void @f64_to_u64(ptr %p) {
; CHECK-LABEL: f64_to_u64:
; CHECK:       fixedud
; CHECK:       fixedud
  %a = load <2 x double>, ptr %p
  %r = fptoui <2 x double> %a to <2 x i64>
  store <2 x i64> %r, ptr %p
  ret void
}
