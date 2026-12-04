//===--- BuiltinsLVX.td - LVX Builtin function database ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The LVX target builtins, named as lvx-gcc's lvx-builtins.def names them so
// that the same source compiles under either compiler.
//
// Only the scalar ones are here. The vector builtins are gated on lvx-2 in
// GCC's table too, and they need vector types in a prototype, which is a
// separate piece of work; a program using one under -mcpu=lvx-2 gets an
// "unknown builtin" rather than wrong code.
//
//===----------------------------------------------------------------------===//

include "clang/Basic/BuiltinsBase.td"

class LVXBuiltin<string prototype> : TargetBuiltin {
  let Prototype = prototype;
  // Pure and never trapping: these are single ALU instructions that read
  // their operands and write a register.
  let Attributes = [NoThrow, Const];
}

//===----------------------------------------------------------------------===//
// Minimum and maximum
//
// LVX has BOTH IEEE families and the names are the trap, so they are spelled
// out here rather than left to a reader's assumption:
//
//   fmin/fmax     754-2019 minimum/maximum -- PROPAGATE a NaN operand
//   fminn/fmaxn   754-2008 minNum/maxNum   -- return the NUMERIC operand,
//                                             which is what C's fmin/fmax
//                                             and LLVM's fminnum require
//
// Every non-NaN input gives the same answer from both, so a wrong pairing
// survives ordinary testing -- lvx-gcc emitted fmind for C's fmin until
// 2026-08-04. validation/tests/ir/minmax-nan.ll pins it on the ISS.
//===----------------------------------------------------------------------===//

// TAILD -- the tail mask of a loop's last iteration, bit per lane. Spelled as
// lvx-gcc spells it, the lane count being a string (".v1" .. ".v128") because
// it is an instruction modifier: a plain integer would invite a run-time value,
// and ".v3" has to be a diagnostic rather than a silent round-down.
def TailD : LVXBuiltin<"unsigned long int(unsigned long int, unsigned long int, char const*)"> {
  let Spellings = ["__builtin_lvx_taild"];
}

// STSUD -- one step of a restoring unsigned division,
// (y >=u z) ? ((y - z) << 1) | 1 : y << 1, where the SECOND argument is the
// running remainder and the first the divisor: the arithmetic reads in the
// opposite order from the mnemonic's "stsud $rW = $rZ, $rY". Same spelling and
// same argument order as lvx-gcc's, so a divider compiles with either
// compiler. Restored to the ISA on 2026-10-09; the vector members of the family
// (stsudp/stsudq/stsuwq/stsuho) are lvx-2-only and are not here -- an lvx-2-only
// instruction cannot be named from the shared hand-written half of the back end,
// so they wait on MDS generating their patterns.
def StsuD : LVXBuiltin<"unsigned long int(unsigned long int, unsigned long int)"> {
  let Spellings = ["__builtin_lvx_stsud"];
}

def FMinH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fminh"];
}
def FMinNH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fminnh"];
}
def FMaxH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fmaxh"];
}
def FMaxNH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fmaxnh"];
}

def FMinW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fminw"];
}
def FMinNW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fminnw"];
}
def FMaxW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fmaxw"];
}
def FMaxNW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fmaxnw"];
}

def FMinD : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fmind"];
}
def FMinND : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fminnd"];
}
def FMaxD : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fmaxd"];
}
def FMaxND : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fmaxnd"];
}

//===----------------------------------------------------------------------===//
// Sign manipulation
//
//   copysign<w>   copysign(a, b)
//   copysignn<w>  copysign(a, -b)  -- the sign taken NEGATED, which is what
//                                     lvx-gcc's lvx_fsignn<suffix> pattern
//                                     spells as (copysign a (neg b))
//   xorsign<w>    a with its sign XORed with b's; scalar forms are the
//                 vector family's, so only the vector builtins exist
//===----------------------------------------------------------------------===//

def FSignCH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fsignch"];
}
def FSignNH : LVXBuiltin<"_Float16(_Float16, _Float16)"> {
  let Spellings = ["__builtin_lvx_fsignnh"];
}
def FSignCW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fsigncw"];
}
def FSignNW : LVXBuiltin<"float(float, float)"> {
  let Spellings = ["__builtin_lvx_fsignnw"];
}
def FSignCD : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fsigncd"];
}
def FSignND : LVXBuiltin<"double(double, double)"> {
  let Spellings = ["__builtin_lvx_fsignnd"];
}

//===----------------------------------------------------------------------===//
// The vector sign family
//
// Same meanings as the scalar ones above, one lane at a time. The names carry
// the lane shape: WQ = 4x32 and HO = 8x16 and DP = 2x64 at 128 bits, WO = 8x32
// and DQ = 4x64 at 256 bits (issued as two 128-bit halves).
//
// xorsign has no scalar form to mirror: `a` with its sign bit XORed with b's.
// It is a bitwise operation, not `copysign(a, a*b)` -- those agree on every
// finite value but not on a NaN, whose sign the multiply does not carry.
//===----------------------------------------------------------------------===//

def FSignCWQ : LVXBuiltin<"_Vector<4, float>(_Vector<4, float>, _Vector<4, float>)"> {
  let Spellings = ["__builtin_lvx_fsigncwq"];
}
def FSignNWQ : LVXBuiltin<"_Vector<4, float>(_Vector<4, float>, _Vector<4, float>)"> {
  let Spellings = ["__builtin_lvx_fsignnwq"];
}
def FSignCHO : LVXBuiltin<"_Vector<8, _Float16>(_Vector<8, _Float16>, _Vector<8, _Float16>)"> {
  let Spellings = ["__builtin_lvx_fsigncho"];
}
def FSignCDP : LVXBuiltin<"_Vector<2, double>(_Vector<2, double>, _Vector<2, double>)"> {
  let Spellings = ["__builtin_lvx_fsigncdp"];
}
def FSignCWO : LVXBuiltin<"_Vector<8, float>(_Vector<8, float>, _Vector<8, float>)"> {
  let Spellings = ["__builtin_lvx_fsigncwo"];
}
def FSignCDQ : LVXBuiltin<"_Vector<4, double>(_Vector<4, double>, _Vector<4, double>)"> {
  let Spellings = ["__builtin_lvx_fsigncdq"];
}
def FSignNDQ : LVXBuiltin<"_Vector<4, double>(_Vector<4, double>, _Vector<4, double>)"> {
  let Spellings = ["__builtin_lvx_fsignndq"];
}
def FSignMWQ : LVXBuiltin<"_Vector<4, float>(_Vector<4, float>, _Vector<4, float>)"> {
  let Spellings = ["__builtin_lvx_fsignmwq"];
}
def FSignMHO : LVXBuiltin<"_Vector<8, _Float16>(_Vector<8, _Float16>, _Vector<8, _Float16>)"> {
  let Spellings = ["__builtin_lvx_fsignmho"];
}
def FSignMDP : LVXBuiltin<"_Vector<2, double>(_Vector<2, double>, _Vector<2, double>)"> {
  let Spellings = ["__builtin_lvx_fsignmdp"];
}
def FSignMWO : LVXBuiltin<"_Vector<8, float>(_Vector<8, float>, _Vector<8, float>)"> {
  let Spellings = ["__builtin_lvx_fsignmwo"];
}

//===----------------------------------------------------------------------===//
// Widening multiply
//
//   mulx<s><d>   widen each lane and multiply:  d = a * b
//   maddx<s><d>  and accumulate:                d = c + a * b
//   msbfx<s><d>  and subtract:                  d = c - a * b
//
// HWO is 8x16 -> 8x32 and WDQ is 4x32 -> 4x64, so the result is 256 bits and
// the compiler issues two 128-bit instructions. The trailing string is the
// EXTENDMUL flavour, exactly as lvx-gcc spells it: "" signed, ".u" unsigned,
// ".su" signed times unsigned. It must be a string literal -- but NOT declared
// `_Constant`, which marks an integer constant expression and asserts in
// ASTContext on any other type ("Integer constant 'I' type must be an
// integer"); codegen checks for the literal itself.
//===----------------------------------------------------------------------===//

def MulXHWO : LVXBuiltin<"_Vector<8, int>(_Vector<8, short>, _Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_mulxhwo"];
}
def MulXWDQ : LVXBuiltin<"_Vector<4, long int>(_Vector<4, int>, _Vector<4, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_mulxwdq"];
}
def MAddXHWO : LVXBuiltin<"_Vector<8, int>(_Vector<8, short>, _Vector<8, short>, _Vector<8, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_maddxhwo"];
}
def MAddXWDQ : LVXBuiltin<"_Vector<4, long int>(_Vector<4, int>, _Vector<4, int>, _Vector<4, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_maddxwdq"];
}
def MSbfXHWO : LVXBuiltin<"_Vector<8, int>(_Vector<8, short>, _Vector<8, short>, _Vector<8, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_msbfxhwo"];
}
def MSbfXWDQ : LVXBuiltin<"_Vector<4, long int>(_Vector<4, int>, _Vector<4, int>, _Vector<4, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_msbfxwdq"];
}

//===----------------------------------------------------------------------===//
// Lane-wise integer arithmetic, minimum/maximum, and the lane compare
//
// These sixteen are SIMDe's entire LVX surface (lvx-simde/lvx/compute/), which
// is what lvx-perf's lvx-ssw benchmark reaches LVX through -- so until they
// existed, "clang has no __builtin_lvx_*" was true of the only ones a real
// program asked for, even though forty-one others were here.
//
// BX is 16x8 and HO is 8x16; WQ is 4x32 and DP is 2x64, all of them 128 bits.
//
// add/sbf take the SATURATE flavour as a string, as lvx-gcc spells it: ""
// wrapping, ".s" signed-saturating, ".us" unsigned-saturating. Like the
// widening multiplies above it must be a string literal and must NOT be
// declared `_Constant'.
//
// **SBF is "subtract FROM"**: sbf<shape>(a, b) is b - a, so an ordinary a - b
// is sbf(b, a). lvx-simde/lvx/compute/sbf.h carries the same warning and the
// same definition KVX does. Getting it backwards agrees wherever a == b.
//
// min/max come in signed and unsigned (the `u'), and both take the SIGNED
// vector type, exactly as lvx-gcc's V16QI_FTYPE_V16QI_V16QI does for minubx:
// the signedness is in the operation, not in the type.
//
// comp<shape> returns the lane mask PACKED one bit per lane into a scalar --
// bit i set iff lane i stands in the relation -- and takes the relation as an
// intcomp string (".lt" ".ge" ".ltu" ".geu" ".eq" ".ne" ".any" ".none" ".le"
// ".gt" ".leu" ".gtu"). ".any"/".none" test the bitwise AND of the two lanes
// rather than comparing them. It is on both cores and is the only one of the
// sixteen that needs a target intrinsic; the other fifteen are plain IR.
//===----------------------------------------------------------------------===//

def AddBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_addbx"];
}
def AddHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_addho"];
}
def SbfBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_sbfbx"];
}
def SbfHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_sbfho"];
}

def MinBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>)"> {
  let Spellings = ["__builtin_lvx_minbx"];
}
def MinUBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>)"> {
  let Spellings = ["__builtin_lvx_minubx"];
}
def MaxBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>)"> {
  let Spellings = ["__builtin_lvx_maxbx"];
}
def MaxUBX : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>)"> {
  let Spellings = ["__builtin_lvx_maxubx"];
}
def MinHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>)"> {
  let Spellings = ["__builtin_lvx_minho"];
}
def MinUHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>)"> {
  let Spellings = ["__builtin_lvx_minuho"];
}
def MaxHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>)"> {
  let Spellings = ["__builtin_lvx_maxho"];
}
def MaxUHO : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>)"> {
  let Spellings = ["__builtin_lvx_maxuho"];
}

def CompBX : LVXBuiltin<"unsigned int(_Vector<16, signed char>, _Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_compbx"];
}
def CompHO : LVXBuiltin<"unsigned int(_Vector<8, short>, _Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_compho"];
}
def CompWQ : LVXBuiltin<"unsigned int(_Vector<4, int>, _Vector<4, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_compwq"];
}
def CompDP : LVXBuiltin<"unsigned int(_Vector<2, long int>, _Vector<2, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_compdp"];
}

//===----------------------------------------------------------------------===//
// Splatting load
//
// Load one element and broadcast it across a 256-bit quad. The trailing string
// is the load VARIANT (""/".s"/".u"/".us"), which selects caching behaviour and
// changes no value, so it is accepted and does not affect the IR here.
//===----------------------------------------------------------------------===//

def LoadBSO : LVXBuiltin<"_Vector<32, unsigned char>(void const*, char const*)"> {
  let Spellings = ["__builtin_lvx_loadbso"];
  let Attributes = [NoThrow];   // reads memory: not Const
}
def LoadHSO : LVXBuiltin<"_Vector<16, unsigned short>(void const*, char const*)"> {
  let Spellings = ["__builtin_lvx_loadhso"];
  let Attributes = [NoThrow];
}
def LoadWSO : LVXBuiltin<"_Vector<8, unsigned int>(void const*, char const*)"> {
  let Spellings = ["__builtin_lvx_loadwso"];
  let Attributes = [NoThrow];
}
def LoadDSO : LVXBuiltin<"_Vector<4, unsigned long int>(void const*, char const*)"> {
  let Spellings = ["__builtin_lvx_loaddso"];
  let Attributes = [NoThrow];
}

//===----------------------------------------------------------------------===//
// Lane-wise absolute value, widening, narrowing, select and the 128/256/512
// concatenations: the surface libgcc's vector divide helpers
// (libgcc/config/lvx/divmodvx{qi,hi,si}.c) are written against, which
// validation's divmodvx.c, v_divmod4.c and v_divqi.c compile directly.
//
// Every one of them is generic IR in codegen -- abs, sext/zext, trunc, an icmp
// and a select, shufflevectors -- so none needs a pattern of its own: the
// lvx_2 description selects the lane-wise instruction, and an lvx_1 one
// scalarises. The names and C types are lvx-gcc's (lvx-builtins.def), and so
// are the modifier strings:
//
//   abs<s>(a, m)          m: "" wrapping, ".s" saturating (MIN -> MAX)
//   widen<s><d>(a, m)     m: "" sign-extend, ".z" zero-extend, ".q" Q-format
//                         (the lane moved to the top half: zext << width)
//   trunc<w><n>(a)        drop each lane's high half
//   select<s>(t, f, c, m) per lane, m(c) ? t : f; m is ".nez" ".eqz" ".ltz"
//                         ".gez" ".lez" ".gtz" ".odd" ".even"
//
// The concatenations take lvx-gcc's opaque __lvx_v128/v256/v512, which here
// are vectors of long: clang's default lax conversions let any integer vector
// of the same size through, which is what libgcc relies on. A float vector
// needs a cast, as it would in plain C.
//===----------------------------------------------------------------------===//

def Absbx : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_absbx"];
}
def Absbv : LVXBuiltin<"_Vector<32, signed char>(_Vector<32, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_absbv"];
}
def Absho : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_absho"];
}
def Abshx : LVXBuiltin<"_Vector<16, short>(_Vector<16, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_abshx"];
}
def Abswq : LVXBuiltin<"_Vector<4, int>(_Vector<4, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_abswq"];
}
def Abswo : LVXBuiltin<"_Vector<8, int>(_Vector<8, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_abswo"];
}
def Absdp : LVXBuiltin<"_Vector<2, long int>(_Vector<2, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_absdp"];
}
def Absdq : LVXBuiltin<"_Vector<4, long int>(_Vector<4, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_absdq"];
}
def Widenbhx : LVXBuiltin<"_Vector<16, short>(_Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenbhx"];
}
def Widenbhv : LVXBuiltin<"_Vector<32, short>(_Vector<32, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenbhv"];
}
def Widenhwo : LVXBuiltin<"_Vector<8, int>(_Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenhwo"];
}
def Widenhwx : LVXBuiltin<"_Vector<16, int>(_Vector<16, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenhwx"];
}
def Widenwdq : LVXBuiltin<"_Vector<4, long int>(_Vector<4, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenwdq"];
}
def Widenwdo : LVXBuiltin<"_Vector<8, long int>(_Vector<8, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_widenwdo"];
}
def Trunchbx : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, short>)"> {
  let Spellings = ["__builtin_lvx_trunchbx"];
}
def Truncwho : LVXBuiltin<"_Vector<8, short>(_Vector<8, int>)"> {
  let Spellings = ["__builtin_lvx_truncwho"];
}
def Truncdwq : LVXBuiltin<"_Vector<4, int>(_Vector<4, long int>)"> {
  let Spellings = ["__builtin_lvx_truncdwq"];
}
def Selectbx : LVXBuiltin<"_Vector<16, signed char>(_Vector<16, signed char>, _Vector<16, signed char>, _Vector<16, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectbx"];
}
def Selectbv : LVXBuiltin<"_Vector<32, signed char>(_Vector<32, signed char>, _Vector<32, signed char>, _Vector<32, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectbv"];
}
def Selectbt : LVXBuiltin<"_Vector<64, signed char>(_Vector<64, signed char>, _Vector<64, signed char>, _Vector<64, signed char>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectbt"];
}
def Selectho : LVXBuiltin<"_Vector<8, short>(_Vector<8, short>, _Vector<8, short>, _Vector<8, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectho"];
}
def Selecthx : LVXBuiltin<"_Vector<16, short>(_Vector<16, short>, _Vector<16, short>, _Vector<16, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_selecthx"];
}
def Selecthv : LVXBuiltin<"_Vector<32, short>(_Vector<32, short>, _Vector<32, short>, _Vector<32, short>, char const*)"> {
  let Spellings = ["__builtin_lvx_selecthv"];
}
def Selectwq : LVXBuiltin<"_Vector<4, int>(_Vector<4, int>, _Vector<4, int>, _Vector<4, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectwq"];
}
def Selectwo : LVXBuiltin<"_Vector<8, int>(_Vector<8, int>, _Vector<8, int>, _Vector<8, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectwo"];
}
def Selectwx : LVXBuiltin<"_Vector<16, int>(_Vector<16, int>, _Vector<16, int>, _Vector<16, int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectwx"];
}
def Selectdp : LVXBuiltin<"_Vector<2, long int>(_Vector<2, long int>, _Vector<2, long int>, _Vector<2, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectdp"];
}
def Selectdq : LVXBuiltin<"_Vector<4, long int>(_Vector<4, long int>, _Vector<4, long int>, _Vector<4, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectdq"];
}
def Selectdo : LVXBuiltin<"_Vector<8, long int>(_Vector<8, long int>, _Vector<8, long int>, _Vector<8, long int>, char const*)"> {
  let Spellings = ["__builtin_lvx_selectdo"];
}
def Cat256 : LVXBuiltin<"_Vector<4, long int>(_Vector<2, long int>, _Vector<2, long int>)"> {
  let Spellings = ["__builtin_lvx_cat256"];
}
def Cat512 : LVXBuiltin<"_Vector<8, long int>(_Vector<4, long int>, _Vector<4, long int>)"> {
  let Spellings = ["__builtin_lvx_cat512"];
}
def Low128 : LVXBuiltin<"_Vector<2, long int>(_Vector<4, long int>)"> {
  let Spellings = ["__builtin_lvx_low128"];
}
def High128 : LVXBuiltin<"_Vector<2, long int>(_Vector<4, long int>)"> {
  let Spellings = ["__builtin_lvx_high128"];
}
def Low256 : LVXBuiltin<"_Vector<4, long int>(_Vector<8, long int>)"> {
  let Spellings = ["__builtin_lvx_low256"];
}
def High256 : LVXBuiltin<"_Vector<4, long int>(_Vector<8, long int>)"> {
  let Spellings = ["__builtin_lvx_high256"];
}

//===----------------------------------------------------------------------===//
// STSU at the lane shapes: one restoring-division step per lane, the vector
// form of __builtin_lvx_stsud above and with its operand order. HO/WQ/DP are
// one instruction each; HX/WO/DQ are 256 bits, two of them on the halves, as
// lvx-gcc emits them.
//===----------------------------------------------------------------------===//

def Stsuho : LVXBuiltin<"_Vector<8, unsigned short>(_Vector<8, unsigned short>, _Vector<8, unsigned short>)"> {
  let Spellings = ["__builtin_lvx_stsuho"];
}
def Stsuhx : LVXBuiltin<"_Vector<16, unsigned short>(_Vector<16, unsigned short>, _Vector<16, unsigned short>)"> {
  let Spellings = ["__builtin_lvx_stsuhx"];
}
def Stsuwq : LVXBuiltin<"_Vector<4, unsigned int>(_Vector<4, unsigned int>, _Vector<4, unsigned int>)"> {
  let Spellings = ["__builtin_lvx_stsuwq"];
}
def Stsuwo : LVXBuiltin<"_Vector<8, unsigned int>(_Vector<8, unsigned int>, _Vector<8, unsigned int>)"> {
  let Spellings = ["__builtin_lvx_stsuwo"];
}
def Stsudp : LVXBuiltin<"_Vector<2, unsigned long int>(_Vector<2, unsigned long int>, _Vector<2, unsigned long int>)"> {
  let Spellings = ["__builtin_lvx_stsudp"];
}
def Stsudq : LVXBuiltin<"_Vector<4, unsigned long int>(_Vector<4, unsigned long int>, _Vector<4, unsigned long int>)"> {
  let Spellings = ["__builtin_lvx_stsudq"];
}

//===----------------------------------------------------------------------===//
// The atomics, as lvx-gcc's lvx-builtins.def spells them: al<w> and as<w>
// load and store, alclr<w> loads and clears, and the read-modify-writes in
// their returning (al<op>, aswap) and non-returning (as<op>) forms. The
// trailing `...' is GCC's optional coherency modifier; only "" -- the Local
// domain, which is what C11 atomics use too -- is accepted here, the others
// being diagnosed rather than silently made Local.
//
// Not const: they read and write memory. Codegen emits plain atomicrmw /
// atomic load/store, monotonic, and the back end selects the instruction, so
// the as<op> form comes from the old value being dead rather than from the
// builtin's name. The compare-and-swaps (acswap*) are not here yet.
//===----------------------------------------------------------------------===//

class LVXAtomicBuiltin<string prototype> : TargetBuiltin {
  let Prototype = prototype;
  let Attributes = [NoThrow];
}

foreach W = [["b", "unsigned char", "signed char"],
             ["h", "unsigned short", "short"],
             ["w", "unsigned int", "int"],
             ["d", "unsigned long int", "long int"]] in {
  def Al # W[0] : LVXAtomicBuiltin<W[1] # "(void const volatile*, ...)"> {
    let Spellings = ["__builtin_lvx_al" # W[0]];
  }
  def As # W[0] : LVXAtomicBuiltin<"void(" # W[1] # ", void volatile*, ...)"> {
    let Spellings = ["__builtin_lvx_as" # W[0]];
  }
  def Alclr # W[0] : LVXAtomicBuiltin<W[1] # "(void volatile*, ...)"> {
    let Spellings = ["__builtin_lvx_alclr" # W[0]];
  }
  foreach Op = ["add", "swap", "minu", "maxu", "dus"] in
    def Al # Op # W[0]
        : LVXAtomicBuiltin<W[1] # "(void volatile*, " # W[1] # ", ...)"> {
      let Spellings = [!if(!eq(Op, "swap"), "__builtin_lvx_aswap" # W[0],
                           "__builtin_lvx_al" # Op # W[0])];
    }
  foreach Op = ["min", "max"] in
    def Al # Op # W[0]
        : LVXAtomicBuiltin<W[2] # "(void volatile*, " # W[2] # ", ...)"> {
      let Spellings = ["__builtin_lvx_al" # Op # W[0]];
    }
  foreach Op = ["add", "and", "ior", "eor", "minu", "maxu", "dus"] in
    def As # Op # W[0]
        : LVXAtomicBuiltin<"void(" # W[1] # ", void volatile*, ...)"> {
      let Spellings = ["__builtin_lvx_as" # Op # W[0]];
    }
  foreach Op = ["min", "max"] in
    def As # Op # W[0]
        : LVXAtomicBuiltin<"void(" # W[2] # ", void volatile*, ...)"> {
      let Spellings = ["__builtin_lvx_as" # Op # W[0]];
    }
}
