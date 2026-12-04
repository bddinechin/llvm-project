; RUN: llc -mtriple=lvx-mbr -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=lvx-mbr -emulated-tls < %s | FileCheck %s --check-prefix=EMU

; Thread-local storage. LVX has one model, local-exec: $r13 is the thread
; pointer, and a TLS symbol's address is $r13 plus @tlsle(sym), a signed 32-bit
; link-time offset -- what lvx-gcc emits. Every IR model lands there, extern
; variables included, since a bare-metal program is one static module.

@x = thread_local global i32 0, align 4
@arr = thread_local global [10 x i64] zeroinitializer, align 8
@ext = external thread_local global i32, align 4

; CHECK-LABEL: px:
; CHECK:       addd $r0 = $r13, @tlsle(x)
; EMU-LABEL:   px:
; EMU:         __emutls_get_address
; EMU-NOT:     @tlsle
define ptr @px() {
  ret ptr @x
}

; CHECK-LABEL: ldx:
; CHECK:       addd [[A:\$r[0-9]+]] = $r13, @tlsle(x)
; CHECK:       lwz $r0 = 0[[[A]]]
define i32 @ldx() {
  %v = load i32, ptr @x
  ret i32 %v
}

; The constant offset stays outside the operator, as gcc prints it.
; CHECK-LABEL: st3:
; CHECK:       addd [[A:\$r[0-9]+]] = $r13, @tlsle(arr)
; CHECK:       sd 24[[[A]]] = $r0
define void @st3(i64 %v) {
  %p = getelementptr [10 x i64], ptr @arr, i64 0, i64 3
  store i64 %v, ptr %p
  ret void
}

; CHECK-LABEL: ge:
; CHECK:       addd [[A:\$r[0-9]+]] = $r13, @tlsle(ext)
define i32 @ge() {
  %v = load i32, ptr @ext
  ret i32 %v
}
