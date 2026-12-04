; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s

; Byte swap is one SBMM8D with the anti-diagonal byte matrix, as lvx-gcc
; emits it. The narrower swaps are promoted to it and shifted down.

; CHECK-LABEL: bs64:
; CHECK:       sbmm8d $r0 = $r0, 72624976668147840
define i64 @bs64(i64 %x) {
  %r = call i64 @llvm.bswap.i64(i64 %x)
  ret i64 %r
}

; CHECK-LABEL: bs32:
; CHECK:       sbmm8d [[R:\$r[0-9]+]] = $r0, 72624976668147840
; CHECK:       srld $r0 = [[R]], 32
define i32 @bs32(i32 %x) {
  %r = call i32 @llvm.bswap.i32(i32 %x)
  ret i32 %r
}

; CHECK-LABEL: bs16:
; CHECK:       sbmm8d [[R:\$r[0-9]+]] = $r0, 72624976668147840
; CHECK:       srld $r0 = [[R]], 48
define i16 @bs16(i16 %x) {
  %r = call i16 @llvm.bswap.i16(i16 %x)
  ret i16 %r
}

declare i64 @llvm.bswap.i64(i64)
declare i32 @llvm.bswap.i32(i32)
declare i16 @llvm.bswap.i16(i16)
