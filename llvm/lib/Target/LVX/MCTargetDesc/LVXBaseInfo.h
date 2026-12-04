//===-- LVXBaseInfo.h - Top level definitions for LVX MC ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Enums shared between code generation and the MC layer, kept apart from
// LVXMCTargetDesc.h because that one pulls in the generated register and
// instruction enums, which cannot be included twice.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_LVX_MCTARGETDESC_LVXBASEINFO_H
#define LLVM_LIB_TARGET_LVX_MCTARGETDESC_LVXBASEINFO_H

#include <cstdint>

namespace llvm {

// Thread-local storage. LVX has one TLS model, local-exec: $r13 is the
// thread pointer and a TLS symbol's address is $r13 plus its @tlsle offset,
// a signed 32-bit link-time constant (R_LVX_S32_TLS_LE_LO5/UP27), which is
// what lvx-gcc emits too. The target flag marks the MachineOperand; the
// specifier is what LVXMCAsmInfo prints as @tlsle(sym).
namespace LVXII {
enum TOF : unsigned { MO_NO_FLAG = 0, MO_TLSLE = 1 };
} // namespace LVXII
namespace LVX {
enum Specifier : uint16_t { S_None = 0, S_TLSLE = 1 };
} // namespace LVX

} // end namespace llvm

#endif
