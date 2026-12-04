//===-- LVXISelLowering.cpp - LVX DAG Lowering Implementation -*- C++ -*-===//
//
// This file implements the LVXTargetLowering class.
//
//===----------------------------------------------------------------------===//

#include "LVXISelLowering.h"
#include "LVXMachineFunctionInfo.h"
#include "LVXSubtarget.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/CodeGen/CallingConvLower.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace {
// The 12 argument-slot registers, per lvx_Convention.yml "argument" and
// the ABI doc's "first 12 arguments slots ... allocated into the
// general-purpose registers R0-R11". Shared by every slot allocated
// below, regardless of which original argument type (i64/f64/i128/
// v4i64) the slot belongs to -- this is the single shared counter the
// declarative CC_LVX rules couldn't provide.
static const MCPhysReg LVXArgGPRs[] = {
    LVX::R0, LVX::R1, LVX::R2,  LVX::R3,  LVX::R4,  LVX::R5,
    LVX::R6, LVX::R7, LVX::R8,  LVX::R9,  LVX::R10, LVX::R11,
};
} // end anonymous namespace

// CC_LVX_Custom implements the ABI's argument-slot model precisely
// (lvx_ApplicationBinaryInterface.tex, "Function Arguments and Result"):
// every argument occupies one or more 8-byte slots; the first 12 slots
// are R0-R11; slot 12 onward is the Outgoing Arguments stack region; and
// "if an argument straddles the boundary between slot 11 and slot 12,
// the part that lies within the first twelve slots is passed in general
// registers, and the remainder is passed in the Outgoing Arguments
// region" (quoted from the ABI doc, confirmed verbatim against the
// .tex source).
//
// This single callback handles i64/f64 (1 slot), i128 (2 slots), and
// v4i64 (4 slots) uniformly: it is registered for all three via
// CCIfType<...,  CCCustom<"CC_LVX_Custom">> in LVXCallingConv.td, and
// loops over however many 8-byte slots ValVT requires, attempting
// AllocateReg for each one (falling through to AllocateStack once the
// register list is exhausted -- which is exactly the straddle case).
//
// Each individual slot is recorded as its own CCValAssign with LocVT
// forced to i64 (even for the high slots of an i128/v4i64 argument),
// following the same "split a wide value into same-ValNo, narrower-LocVT
// pieces" pattern used by CC_Sparc_Assign_Split_64 and
// CC_PPC32_SPE_CustomSplitFP64 for their analogous 64-bit splits. The
// caller (LowerFormalArguments/LowerReturn/LowerCall in
// LVXISelLowering.cpp) is responsible for walking same-ValNo runs of
// CCValAssign entries and reassembling the original i128/v4i64 value
// from its i64 pieces (or splitting it into pieces, for outgoing args).
static bool CC_LVX_Custom(unsigned &ValNo, MVT &ValVT, MVT &LocVT,
                          CCValAssign::LocInfo &LocInfo,
                          ISD::ArgFlagsTy &ArgFlags, CCState &State) {
  unsigned NumSlots;
  switch (LocVT.SimpleTy) {
  case MVT::i64:
  case MVT::f64:
    NumSlots = 1;
    break;
  case MVT::i128:
    NumSlots = 2;
    break;
  case MVT::v4i64:
    NumSlots = 4;
    break;
  default:
    // Not a type this callback handles: return false (= "I didn't handle
    // this") so TableGen's generated CC_LVX falls through to the next rule.
    // Note: CCCustomFn uses the OPPOSITE convention from CCAssignFn --
    // return TRUE means success (handled), FALSE means failure (not handled).
    return false;
  }

  for (unsigned Slot = 0; Slot != NumSlots; ++Slot) {
    if (MCRegister Reg = State.AllocateReg(LVXArgGPRs)) {
      State.addLoc(CCValAssign::getCustomReg(ValNo, ValVT, Reg, MVT::i64,
                                             LocInfo));
      continue;
    }
    // No more argument-slot registers free: per the ABI's straddle rule,
    // this slot (and every subsequent slot of this same argument) goes
    // to the Outgoing Arguments stack region.
    int64_t Offset = State.AllocateStack(8, Align(8));
    State.addLoc(
        CCValAssign::getCustomMem(ValNo, ValVT, Offset, MVT::i64, LocInfo));
  }

  return true; // Successfully handled (CCCustomFn convention: true = success).
}

#include "LVXGenCallingConv.inc"

LVXTargetLowering::LVXTargetLowering(const TargetMachine &TM,
                                     const LVXSubtarget &STI)
    : TargetLowering(TM, STI), TRI(STI.getRegisterInfo()) {
  // LVX's native scalar integer type is i64 -- every GPR is 64 bits wide
  // per LVXRegisterInfo.td.
  addRegisterClass(MVT::i64, &LVX::GPRRegClass);

  // 128-bit register-pair values.
  addRegisterClass(MVT::i128, &LVX::GPR128RegClass);

  // There is no load that extends INTO a register pair, and no store that
  // truncates out of one: lq and sq move 128 bits as they are. Expand
  // splits each into an access of the width the ISA has plus an explicit
  // extension, which the zext/sext patterns in LVXInstrInfo.td then build
  // the pair for.
  for (MVT VT : {MVT::i8, MVT::i16, MVT::i32, MVT::i64}) {
    setTruncStoreAction(MVT::i128, VT, Expand);
    for (unsigned Ext : {ISD::EXTLOAD, ISD::SEXTLOAD, ISD::ZEXTLOAD})
      setLoadExtAction(Ext, MVT::i128, VT, Expand);
  }

  // 256-bit register-quad values. Without this, the type legalizer would
  // treat v4i64 as illegal and split/scalarize it before
  // LowerFormalArguments/LowerCall/LowerReturn ever see it, which would
  // conflict with the slot-splitting CC_LVX_Custom already performs at
  // the calling-convention level -- v4i64 must reach those functions
  // intact as a single legal type.
  addRegisterClass(MVT::v4i64, &LVX::GPR256RegClass);

  // 128-bit vectors of 64-bit lanes. Worth making legal even though this
  // description has no lane-wise instruction at all, because the alternative
  // is worse: v4i64 being the ONLY legal vector type, every narrower 128-bit
  // vector was widened to 256 bits, and a "<2 x i64> a + b" came out as a
  // 128-byte frame with sq/sq/lo/lo ... so/lq around two adds. Legal, it is
  // the two adds.
  //
  // The lane types stop at 64 bits, and that is the rule rather than an
  // omission: every operation here unrolls to scalars, so a lane read has to
  // be a SUBREGISTER read to be free. v4i32/v8i16/v16i8 would pack four or
  // more lanes into a pair, where reading one is a shift and a mask and
  // unrolling costs that per lane -- worse than leaving the legalizer to
  // widen their elements. The day lane-wise instructions arrive (lvx-2's
  // ADDWQ, ADDHO, ADDBX ... which this description does not have) that
  // reasoning inverts, and so does this list.
  for (MVT VT : {MVT::v2i64, MVT::v2f64, MVT::v4i32, MVT::v8i16, MVT::v16i8})
    addRegisterClass(VT, &LVX::GPR128VRegClass);

  // v4i64 being the only legal vector type, the type legalizer promotes a
  // v4i8/v4i16/v4i32 to it -- and then asks for an extending vector load or
  // a truncating vector store, which the ISA has not got: lo and so move
  // 256 bits as they are, and the narrower ld/lw/lh/lb move one element.
  // Left Legal (the default for a legal type), those select nothing at all.
  // Expand turns each into per-element accesses, which is slow but is what
  // the hardware can do until there is real vector lowering.
  for (MVT Wide : {MVT::v4i64, MVT::v2i64, MVT::v4i32, MVT::v8i16,
                   MVT::v16i8}) {
    for (MVT Narrow : MVT::integer_fixedlen_vector_valuetypes()) {
      if (Narrow.getVectorNumElements() != Wide.getVectorNumElements() ||
          !Narrow.getScalarType().bitsLT(Wide.getScalarType()))
        continue;
      setTruncStoreAction(Wide, Narrow, Expand);
      for (unsigned Ext : {ISD::EXTLOAD, ISD::SEXTLOAD, ISD::ZEXTLOAD})
        setLoadExtAction(Ext, Wide, Narrow, Expand);
    }
  }
  for (MVT Narrow : {MVT::v2f32, MVT::v2f16}) {
    setTruncStoreAction(MVT::v2f64, Narrow, Expand);
    setLoadExtAction(ISD::EXTLOAD, MVT::v2f64, Narrow, Expand);
  }

  // v4i64 is a legal TYPE with no legal OPERATIONS: it exists so that a
  // 256-bit argument reaches LowerFormalArguments in one piece, and nothing
  // in the back end computes with one. Left at the default action for a
  // legal type -- Legal -- each of these selects nothing and isel dies on
  // the first vector program. Expand unrolls them into the scalar
  // operations the ISA does have, through the EXTRACT_VECTOR_ELT and
  // BUILD_VECTOR selected by hand in LVXISelDAGToDAG (which is why those
  // two stay Legal here).
  //
  // This is correct, not fast: a v4i64 add becomes four addd. Real vector
  // lowering is the lvx-2 SIMD work, and it replaces these one at a time --
  // every operation that becomes Legal simply stops being unrolled.
  // Only the operations that actually arise are listed. The set is not
  // closed under "looks like it belongs": the conversions between vector
  // widths (TRUNCATE, *_EXTEND) and the subvector operations expand into
  // forms that legalize back into themselves on a type that is both legal
  // and computationally empty, and isel then spins -- ten minutes on one
  // function, not a crash, which is the sort of thing a timeout finds and a
  // test suite does not. They are left Legal; nothing has asked for them.
  for (MVT VT : {MVT::v4i64, MVT::v2i64, MVT::v2f64, MVT::v4i32, MVT::v8i16,
                 MVT::v16i8}) {
    for (unsigned Op :
         {ISD::ADD, ISD::SUB, ISD::MUL, ISD::SDIV, ISD::UDIV, ISD::SREM,
          ISD::UREM, ISD::AND, ISD::OR, ISD::XOR, ISD::SHL, ISD::SRA,
          ISD::SRL, ISD::MULHS, ISD::MULHU, ISD::ABS, ISD::SMIN, ISD::SMAX,
          ISD::UMIN, ISD::UMAX, ISD::SETCC, ISD::VSELECT,
          ISD::INSERT_VECTOR_ELT, ISD::VECTOR_SHUFFLE, ISD::SCALAR_TO_VECTOR,
          ISD::CONCAT_VECTORS, ISD::EXTRACT_SUBVECTOR, ISD::INSERT_SUBVECTOR,
          ISD::FADD, ISD::FSUB, ISD::FMUL, ISD::FDIV, ISD::FNEG, ISD::FABS,
          ISD::FSQRT, ISD::FMA,
          // The bit-counting and rotate families. The ISA has packed forms of
          // all of them on lvx-2 (CBS*, CLZ*, CLS*, CTZ*, ROL*, ROR*), but the
          // generator emits no pattern for them yet, and an operation left at
          // its default on a LEGAL type is Legal -- so each was a "Cannot
          // select" waiting for the first vector that reached it. `ctpop` on
          // v8i16 was the one a rotate test hit. Expand gives the generic
          // lowering on both cores, and the moment LVXLaneSIMD.inc carries any
          // of them this loop's Expand is overridden for that core, exactly as
          // it already is for ADD and the rest.
          ISD::CTPOP, ISD::CTLZ, ISD::CTTZ, ISD::CTLZ_ZERO_POISON,
          ISD::CTTZ_ZERO_POISON, ISD::ROTL, ISD::ROTR, ISD::BSWAP,
          ISD::BITREVERSE,
          // The conversions between the integer and FP lanes. lvx-2 has the
          // packed floatdp/floatudp/fixeddp/fixedudp, but the generator emits
          // no pattern for them, so Legal-by-default left `uitofp <2 x i32> to
          // <2 x double>' a v2f64 uint_to_fp with nothing to select. It used
          // to be rescued by accident: the zero-extension of the promoted
          // lanes was an Expanded vector AND, which scalarized the conversion
          // along with it, and making AND Legal (below) took that away. The
          // action is keyed on the integer side's type, which is in this loop
          // for both directions.
          ISD::SINT_TO_FP, ISD::UINT_TO_FP, ISD::FP_TO_SINT, ISD::FP_TO_UINT})
      setOperationAction(Op, VT, Expand);

    // A lane read at a constant index is a subregister read, selected in
    // LVXISelDAGToDAG; a computed one has no instruction and goes through
    // memory, which is what a null SDValue from the Custom hook asks for.
    setOperationAction(ISD::EXTRACT_VECTOR_ELT, VT, Custom);

    // Building one is Custom only where the lanes are PACKED: with
    // register-wide lanes the tuple is the vector and LVXISelDAGToDAG selects
    // the BUILD_VECTOR as a REG_SEQUENCE, so it stays Legal there.
    if (VT.getScalarSizeInBits() < 64)
      setOperationAction(ISD::BUILD_VECTOR, VT, Custom);
  }

  // The bitwise operations are lane-blind, so on a 128-bit vector they are the
  // quadword andq/iorq/eorq -- on BOTH cores, these being lvx-1 instructions --
  // whatever the lane shape (the patterns are in LVXInstrInfo.td). Left at the
  // Expand above they unrolled lane by lane: a v16i8 xor was two eord and some
  // forty andd/iord putting the bytes back together. And an AND the legalizer
  // made itself, after that action was consulted -- the zero-extension of a
  // promoted v4i16 reduction's lanes, in validation's vwiden.c -- reached isel
  // as a vector and had nothing to select at all. v4i64 keeps the Expand.
  for (MVT VT : {MVT::v2i64, MVT::v4i32, MVT::v8i16, MVT::v16i8})
    for (unsigned Op : {ISD::AND, ISD::OR, ISD::XOR})
      setOperationAction(Op, VT, Legal);

  // ...and then the ones this core actually HAS become Legal again. The list
  // is generated per core from the instructions whose Behavior is a lane loop
  // (MDS/BE/LLVM), so it is empty of arithmetic on lvx-1 and carries adddp,
  // sbfdp, the min/max family and the splats on lvx-2 -- exactly the
  // operations LVXInstrPatterns.td has patterns for in this build.
  //
  // It has to be a list and not a width: Expand WINS over a pattern, so an
  // operation left Expand here makes its generated pattern dead code, and one
  // set Legal without a pattern fails to select. Both are silent in their own
  // way, and neither is something a "does this core have SIMD" flag could
  // tell apart. f16 arithmetic sat behind Promote for exactly this reason
  // until the day its patterns were generated.
#define LVX_LANE_OP(OP, VT) setOperationAction(ISD::OP, MVT::VT, Legal);
#define LVX_LANE_SPLAT(VT) setOperationAction(ISD::SPLAT_VECTOR, MVT::VT, Legal);
#include "LVXLaneSIMD.inc"

  // Floating point lives in the SAME general-purpose registers as integers --
  // LVX has no separate FP register file, and every FPU instruction in the
  // generated encodings takes GPR operands. f32 values occupy the low 32 bits
  // of their GPR (the ISA's f32 operations zero-extend their result).
  addRegisterClass(MVT::f64, &LVX::GPRRegClass);
  addRegisterClass(MVT::f32, &LVX::GPRRegClass);
  // f16 lives in a GPR too, in the low half word: the ISA has a half-word
  // instruction wherever it has a word one (faddh, fmulh, fminh, fsignh,
  // ffmah ...), and fwidenhw/fnarrowwh convert to and from f32. It was in no
  // register class until now, which made MVT::f16 exist throughout the
  // machine description and be selectable nowhere -- so clang, which types
  // _Float16 natively, produced half values the back end could not place.
  addRegisterClass(MVT::f16, &LVX::GPRRegClass);

  // Compute derived properties from the register classes we just declared
  // (mirrors the standard boilerplate every target's constructor performs
  // right after addRegisterClass calls).
  computeRegisterProperties(STI.getRegisterInfo());

  setStackPointerRegisterToSaveRestore(LVX::R12);

  // Divide and modulus. DIVMODD/DIVMODUD compute BOTH results in one
  // instruction, packed into a 128-bit register pair, which maps exactly onto
  // ISD::SDIVREM/UDIVREM -- so those are the nodes made Legal, and they are
  // selected by hand in LVXISelDAGToDAG (one instruction feeding two
  // independent 64-bit values is a shape TableGen patterns express poorly).
  //
  // SDIV/UDIV/SREM/UREM stay Expand on purpose: the generic expansion turns
  // an Expand-ed one into the corresponding SDIVREM/UDIVREM whenever that is
  // legal-or-custom, so each still becomes a single divmod, and an adjacent
  // "a / b" and "a % b" on the same operands collapse to one instruction
  // rather than two. Making them Legal instead would lose that sharing.
  setOperationAction(ISD::SDIV, MVT::i64, Expand);
  setOperationAction(ISD::UDIV, MVT::i64, Expand);
  setOperationAction(ISD::SREM, MVT::i64, Expand);
  setOperationAction(ISD::UREM, MVT::i64, Expand);
  setOperationAction(ISD::SDIVREM, MVT::i64, Legal);
  setOperationAction(ISD::UDIVREM, MVT::i64, Legal);

  // 128-bit shifts. SLLQ/SRLQ/SRAQ take the amount in a register or in a
  // 6-bit immediate, so a constant amount of 64 or more has no encoding --
  // and does not want one: such a shift only moves one half of the pair
  // into the other, which lowerShift128 spells as subregister reads and a
  // 64-bit shift, so that "(trunc (srl x, 64))", the high half of an
  // __int128, folds down to a register. Everything else returns from the
  // hook untouched and meets the patterns in LVXInstrInfo.td.
  for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA})
    setOperationAction(Op, MVT::i128, Custom);

  // 128-bit multiply. There is no MULQ in the ISA -- the widest multiply is
  // MULXDQ, 64x64 into a pair -- and because i128 is a LEGAL type here the
  // legalizer never splits the multiply into 64-bit pieces the way it does on
  // a target where i128 is illegal. So every `mul i128` reached isel whole and
  // failed to select, which is a crash rather than a diagnostic. lowerMul128
  // hands the widening shapes to the MULXDQ patterns and builds the rest out
  // of one MULXDQ and two MULDs.
  setOperationAction(ISD::MUL, MVT::i128, Custom);

  // Widening a vector -- (sign|zero|any)_extend from a narrower lane to a
  // wider one -- has no instruction in an lvx_1 description and no generic
  // fallback that terminates here: Expand on these turns them into forms that
  // legalize back into themselves on a type that is legal, so isel spins (see
  // the note above the Expand loop). Custom-lowering them to one scalar
  // extension per lane always works and costs what the middle end's own
  // scalarization would; a description with the packed EXTL*/WIDEN* forms can
  // replace it with patterns later. Reached from the widening-multiply
  // builtins, which extend before multiplying.
  for (unsigned Op : {ISD::SIGN_EXTEND, ISD::ZERO_EXTEND, ISD::ANY_EXTEND})
    setOperationAction(Op, MVT::v4i64, Custom);

  // COMPD writes the comparison result zero-extended to a full double word
  // ("The boolean result extended to double word is stored into the %1"), so
  // a boolean really is 0 or 1 here. Saying so lets the generic combines use
  // a comparison result as an arithmetic value without re-masking it.
  setBooleanContents(ZeroOrOneBooleanContent);

  // Per LANE, a vector comparison yields all-ones rather than 1. Nothing in
  // the ISA settles this -- there are no vector compares here yet -- so it
  // is a choice, and it is the one every expansion of a vector select or
  // mask assumes: those rewrite "select(c, a, b)" into "(c & a) | (~c & b)",
  // which needs a full-width mask and is silently wrong with 0/1 lanes.
  // Left at the default, UndefinedBooleanContent, the expansions cannot
  // proceed and the vector legalizer spins on the resulting and/or instead
  // of failing.
  setBooleanVectorContents(ZeroOrNegativeOneBooleanContent);

  // SELECT_CC stays expanded into SETCC + SELECT: CMOVED is a conditional
  // move on a bcucond test of one register, so the two-step form is what it
  // actually matches. BR_CC and BRCOND are left Legal and selected directly
  // in LVXISelDAGToDAG -- LVX branches on the comparison itself (cb/ccb), so
  // routing them through SETCC would cost an extra instruction on every
  // conditional branch.
  setOperationAction(ISD::SELECT_CC, MVT::i64, Expand);

  // Varargs. va_list is one pointer, so VASTART is a single store of the save
  // area's address and everything else is the generic pointer arithmetic:
  // VAARG expanded loads and bumps, VACOPY is a pointer copy, VAEND nothing.
  setOperationAction(ISD::VASTART, MVT::Other, Custom);
  setOperationAction(ISD::VAARG, MVT::Other, Expand);
  setOperationAction(ISD::VACOPY, MVT::Other, Expand);
  setOperationAction(ISD::VAEND, MVT::Other, Expand);
  // i128 likewise: CMOVEQ is a conditional move, not a compare-and-move, so
  // the comparison has to be a separate node. Without this a `select` on an
  // __int128 reached isel as SELECT_CC and failed ("Cannot select: i128 =
  // select_cc"), which validation/tests/micro/cmove128.c found.
  setOperationAction(ISD::SELECT_CC, MVT::i128, Expand);
  // And for every vector result: SELECT_CC's action is read off the RESULT
  // type (LegalizeDAG), and a vector chosen by a scalar compare is no
  // different -- SETCC, then the SELECT. At 256 bits the select becomes two
  // CMOVEQs over the halves. Only v4i64 was listed until 2026-12-04, so a
  // `c ? v2f64 : v2f64' reached isel as SELECT_CC (SIMDe's minnm, set_lane).
  for (MVT VT : MVT::fixedlen_vector_valuetypes())
    setOperationAction(ISD::SELECT_CC, VT, Expand);

  // A 128-bit COMPARISON is COMPQ, one instruction, and the patterns for all
  // twelve relations are in LVXInstrInfo.td -- so Legal, explicitly, because
  // what the default action for a legal type gave was not this.
  //
  // Until 2026-10-12 both this and BR_CC were left at that default, and
  // LVXISelDAGToDAG's hand-written SETCC/BR_CC cases then selected a single
  // COMPD or CCB on the pair's LOW half and dropped the high one. Not a crash:
  // `(__int128)1 < (__int128)1 << 64' simply answered false, and `a > b' with
  // it. i128 being a legal type is why nothing else caught it -- where the type
  // is illegal the legalizer splits the comparison itself.
  setOperationAction(ISD::SETCC, MVT::i128, Legal);
  // BR_CC's action is read off the COMPARED type. There is no 128-bit
  // compare-and-branch, so it stays Expand, which keeps DAGCombine from
  // folding BRCOND(SETCC i128) into one: the branch tests the boolean COMPQ
  // produces. (Expand does not lower a BR_CC on its own -- the generic
  // expansion only rewrites an illegal condition code -- so a BR_CC on i128
  // must never be formed. DAGCombiner::visitBR_CC used to form one, from a
  // branch on two truncated i128 values; it now falls back to BRCOND there.)
  setOperationAction(ISD::BR_CC, MVT::i128, Expand);

  // The bit-counting family has no 128-bit instruction (the quadword ALU is
  // ADDQ/SBFQ/NEGQ, the logic ops, the shifts, CMOVEQ/BSELQ and COMPQ -- there
  // is no CLZQ), and on a LEGAL type the default is Legal, so `llvm.ctlz.i128'
  // aborted isel with "Cannot select" rather than being lowered. Expand gives
  // the generic sequence over operations the pair does have.
  for (unsigned Op : {ISD::CTLZ, ISD::CTTZ, ISD::CTPOP, ISD::CTLZ_ZERO_POISON,
                      ISD::CTTZ_ZERO_POISON, ISD::BSWAP, ISD::BITREVERSE,
                      ISD::ROTL, ISD::ROTR})
    setOperationAction(Op, MVT::i128, Expand);

  // ABS and both min/max pairs, on the other hand, DO have a quadword
  // instruction since the 2026-10-13 ISA change -- ABSQ, MINQ/MAXQ,
  // MINUQ/MAXUQ -- and their patterns are in LVXInstrInfo.td. They were in the
  // Expand list above for one day, which was the honest state of the ISA at the
  // time and is why the line between the two lists is worth keeping: it is the
  // list of what the hardware has, not of what seems to belong.
  for (unsigned Op : {ISD::ABS, ISD::SMIN, ISD::SMAX, ISD::UMIN, ISD::UMAX})
    setOperationAction(Op, MVT::i128, Legal);

  // ---- The 32-bit shifts ---------------------------------------------------
  //
  // i32 is not a legal type here, so a 32-bit shift arrives at the type
  // legalizer to be promoted -- and promotion alone CANNOT express it. LVX's
  // SRLW/SRAW/SLLW take the count modulo 32 (their Behavior masks it with
  // _ZX_5), while the promoted i64 shift takes it modulo 64, so the two
  // disagree for every count in [32, 63]. A selection pattern over the
  // promoted form -- `(srl (and X, 0xffffffff), c)' -> SRLW -- is therefore a
  // miscompile, and the source IR's poison for an out-of-range 32-bit shift
  // does not save it: the same pattern also matches a GENUINE 64-bit shift of
  // a masked value, where the count is in range and the answer defined.
  //
  // So the narrow shift becomes a target node here, while the width is still
  // known, exactly as RV64 does with RISCVISD::SLLW/SRLW/SRAW. Each node means
  // "the 32-bit shift, count taken modulo 32, result sign-extended to 64" --
  // the sign extension being free in the instruction (`signextw') and the
  // convention that makes (long)(int)(a >> b) cost nothing.
  //
  // A CONSTANT count is left to generic promotion on purpose: it is known
  // smaller than 32, so the promoted 64-bit shift of a correctly extended
  // value is exact, and the generated immediate patterns already select
  // SRLD/SRAD/SLLD for it.
  for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA})
    setOperationAction(Op, MVT::i32, Custom);

  // ---- The 32-bit divide ---------------------------------------------------
  //
  // Same hook and a stronger reason. DIVMODW is not the 64-bit divide with
  // narrow operands: on 0x80000000 / 0xFFFFFFFF it gives the 32-bit wrap,
  // 0x80000000, where `sdiv i64 -2147483648, -1' gives +2147483648 -- which is
  // undefined in C and perfectly defined in IR, so only something that knows
  // the operation was a 32-bit divide may use the instruction. Promotion plus a
  // pattern does not know that; this does.
  //
  // Unsigned needs no such care (a 32-bit unsigned quotient always fits, so the
  // promoted form is exact) but goes the same way for one shape of code.
  for (unsigned Op : {ISD::SDIV, ISD::UDIV, ISD::SREM, ISD::UREM,
                      ISD::SDIVREM, ISD::UDIVREM})
    setOperationAction(Op, MVT::i32, Custom);

  // A switch's jump table. LVX has no dedicated table-branch instruction, so
  // BR_JT is expanded into the generic sequence -- scale the index, add the
  // table base, load the entry, and branch indirectly through it -- and only
  // the resulting ISD::BRIND needs a pattern (-> IGOTO_IBC). Leaving BR_JT at
  // its default Legal action means isel fails with "Cannot select: br_jt" on
  // any switch dense enough for a table, which at -O0 is most of them: at
  // higher -O levels the optimizer often rewrites the switch into a compare
  // chain, which bypasses the table path entirely.
  setOperationAction(ISD::BR_JT, MVT::Other, Expand);

  //===--------------------------------------------------------------------===//
  // Floating point
  //
  // Rounding: the arithmetic patterns in LVXInstrInfo.td pass floatmode=7,
  // the "no suffix" member, which per the generated LVXModifiers.h means "Use
  // CS rounding" -- i.e. dynamic, from $cs.RM. That matches RISC-V, whose
  // rm=111 is DYN and is what its assembler defaults to for "fadd.d"; the
  // floatmode table lines up member-for-member with RISC-V's. Conversions to
  // integer instead pin floatmode=1 (.rz), because C truncates toward zero
  // regardless of $cs.
  //===--------------------------------------------------------------------===//
  for (MVT VT : {MVT::f32, MVT::f64}) {
    // No hardware for these; they are libm calls in C anyway.
    for (unsigned Op : {ISD::FREM, ISD::FSIN, ISD::FCOS, ISD::FSINCOS,
                        ISD::FPOW, ISD::FEXP, ISD::FEXP2, ISD::FLOG,
                        ISD::FLOG2, ISD::FLOG10})
      setOperationAction(Op, VT, Expand);

    // There IS hardware for these, and until now nothing said so. LVX has both
    // IEEE min/max families, which is why the description has two helpers per
    // direction and why they must not be conflated:
    //
    //   f*_minNum  (FMINN)  754-2008 minNum  -- returns the non-NaN operand
    //   f*_min     (FMIN)   754-2019 minimum -- propagates the NaN
    //
    // the same split RISC-V spells FMIN/FMAX against Zfa's FMINM/FMAXM. Left
    // to Expand, FMINIMUM turned into a setcc/select chain that then failed to
    // select outright, so llvm.minimum.f64 did not compile at all; FMINNUM
    // asked for a libcall that does not exist. The patterns for all four are
    // generated from those helper names, so declaring them Legal is what
    // connects the two.
    //
    // FRINT rounds by the current mode, which is exactly what FRINTD does with
    // floatmode=7.
    //
    // The other six rounding functions are FROUNDD, which is "FRINTD without
    // the inexact exception" -- IEEE-754's roundToIntegral against FRINT's
    // roundToIntegralExact -- with the direction in the same floatmode
    // modifier, so each is one instruction and the patterns in
    // LVXInstrInfo.td spell out which modifier each ISD node takes. That is
    // precisely why FRINT cannot implement them: floor, ceil, trunc, round,
    // roundeven and nearbyint are exact operations that must not raise
    // inexact, and rint is defined to raise it.
    //
    // These were Expand until 2026-10-12, which was worse than slow: LVX has
    // no libcall table, so "ffloor" did not become a call to floor() but an
    // `error: no libcall available for ffloor' and an `icall $r0' -- a
    // diagnostic the compiler kept going past. lvx-gcc gained the same six on
    // 2026-10-11 (the FROUND* instructions themselves are lvx-mds d7116fb).
    for (unsigned Op : {ISD::FMINNUM, ISD::FMAXNUM, ISD::FMINIMUM,
                        ISD::FMAXIMUM, ISD::FRINT, ISD::FFLOOR, ISD::FCEIL,
                        ISD::FTRUNC, ISD::FROUND, ISD::FROUNDEVEN,
                        ISD::FNEARBYINT})
      setOperationAction(Op, VT, Legal);

    // FMA is Legal: FFMAD/FFMAW accumulate INTO their destination register
    // ("f64_mulAdd(RM, argument3, argument2^fsign, argument1^fsign)", where
    // argument1 is registerW), and the generated encodings already model that
    // -- ALU_FDFMA_Inst carries a $rWsrc input tied to $rW via
    // "let Constraints". So the accumulator simply binds to that tied
    // operand and no pseudo or custom inserter is needed.

    // No FP compare-and-branch and no FP conditional move: go through an
    // explicit FCOMPD/FCOMPW producing a 0/1 GPR, then an integer branch.
    setOperationAction(ISD::BR_CC, VT, Expand);
    setOperationAction(ISD::SELECT_CC, VT, Expand);

    // floatcomp has eight members covering four complementary pairs --
    // ONE/UEQ, OEQ/UNE, OLT/UGE, OGE/ULT. GT/LE forms are reached by swapping
    // the compared operands, which the patterns do. Ordered/unordered as a
    // standalone predicate has no single encoding, so let the legalizer
    // synthesize those two.
    setCondCodeAction(ISD::SETO, VT, Expand);
    setCondCodeAction(ISD::SETUO, VT, Expand);
  }

  //===--------------------------------------------------------------------===//
  // f16
  //
  // The f16 arithmetic is NATIVE, not promoted: faddh, fmulh, fminh and the
  // rest are real instructions, and their patterns are generated from the
  // f16_* helpers each one's Behavior calls (lvx-mds a132720 -- the generator
  // had skipped them while MVT::f16 was in no register class, which it no
  // longer is). Left at Promote they would sit unused behind an fwidenhw /
  // fnarrowwh pair that also rounds twice where the instruction rounds once.
  //
  // The comparison is native too: fcomph, through the same FCmpPat
  // multiclass f32 and f64 use. What is left is what f32 and f64 also leave
  // alone -- there is no FP compare-and-branch and no FP conditional move,
  // so a comparison produces a 0/1 GPR and an integer branch or cmove reads
  // it, and the two "is it ordered" predicates have no single encoding.
  setOperationAction(ISD::BR_CC, MVT::f16, Expand);
  setOperationAction(ISD::SELECT_CC, MVT::f16, Expand);
  setCondCodeAction(ISD::SETO, MVT::f16, Expand);
  setCondCodeAction(ISD::SETUO, MVT::f16, Expand);

  // The same four min/max, FRINT and the six FROUND rounding functions the
  // f32/f64 loop above declares Legal, for the same reason: both IEEE
  // families have a half-word instruction (fminh propagates a NaN, fminnh
  // returns the numeric operand), and so do frinth and frounth. Saying so
  // explicitly is not redundant -- that loop runs over f32 and f64 only, and
  // these do not default to Legal.
  for (unsigned Op : {ISD::FMINNUM, ISD::FMAXNUM, ISD::FMINIMUM,
                      ISD::FMAXIMUM, ISD::FRINT, ISD::FFLOOR, ISD::FCEIL,
                      ISD::FTRUNC, ISD::FROUND, ISD::FROUNDEVEN,
                      ISD::FNEARBYINT})
    setOperationAction(Op, MVT::f16, Legal);

  // NOT promoted, and the exceptions are the interesting part:
  //
  //  - fneg/fabs/fcopysign have half-word instructions of their own and are
  //    selected by pattern in LVXInstrInfo.td. They are pure sign-bit work,
  //    so promoting would cost three instructions for one -- and promoting
  //    FCOPYSIGN sends the legalizer round in a circle, because its two
  //    operands need not share a type. That is a hang, not a diagnostic.
  //
  //  - the integer conversions are keyed on the RESULT type, which for
  //    fp_to_sint is i64 and already Legal, so "Promote for f16" would
  //    silently do nothing and isel would fail. They too are patterns.

  // No hardware, as for f32/f64: these are libm calls in C.
  for (unsigned Op : {ISD::FREM, ISD::FSIN, ISD::FCOS, ISD::FSINCOS,
                      ISD::FPOW, ISD::FEXP, ISD::FEXP2, ISD::FLOG,
                      ISD::FLOG2, ISD::FLOG10})
    setOperationAction(Op, MVT::f16, Promote);

  // A half constant is its bit pattern in a GPR, like every other FP
  // constant here (LVXISelDAGToDAG materializes it with a maked).
  setOperationAction(ISD::ConstantFP, MVT::f16, Legal);

  // f16 <-> f64 is two instructions, and the patterns in LVXInstrInfo.td
  // spell it as such; fpextend/fpround themselves stay Legal.
  setOperationAction(ISD::BITCAST, MVT::f16, Legal);

  // Every load extension is Legal by default (TargetLoweringBase zeroes the
  // table), and i1 is the one memory width with no instruction behind it --
  // the narrow loads start at the byte (lbz/lbs).  Left Legal, a
  // "load zext from i1" reaches isel whole and fails to select; MiBench's
  // rijndael is enough to produce one.  Promote loads it as the byte LLVM
  // already guarantees holds 0 or 1.  i32 is illegal here but DAGCombiner
  // still asks isLoadExtLegal about it, exactly as it does on RV64.
  for (MVT VT : {MVT::i64, MVT::i32})
    setLoadExtAction({ISD::EXTLOAD, ISD::SEXTLOAD, ISD::ZEXTLOAD}, VT,
                     MVT::i1, Promote);

  // There is no extending FP load and no truncating FP store: widening and
  // narrowing are separate instructions (FWIDENWD / FNARROWDW). Without these,
  // DAGCombiner folds "fpextend (load f32)" into a single f32->f64 EXTLOAD and
  // "store (fpround f64)" into an f64->f32 TRUNCSTORE, and the conversion is
  // then silently dropped -- the bits get moved but never converted.
  setLoadExtAction(ISD::EXTLOAD, MVT::f64, MVT::f32, Expand);
  setTruncStoreAction(MVT::f64, MVT::f32, Expand);
  // Same for the half word: a load of an f16 is a 16-bit load and then a
  // fwidenhw, never one instruction, and a store of one narrows first.
  for (MVT VT : {MVT::f32, MVT::f64}) {
    setLoadExtAction(ISD::EXTLOAD, VT, MVT::f16, Expand);
    setTruncStoreAction(VT, MVT::f16, Expand);
  }

  // A ConstantFP has no immediate form -- LVXISelDAGToDAG materializes it as
  // an integer MAKE of the value's bit pattern, like any other constant.
  setOperationAction(ISD::ConstantFP, MVT::f64, Legal);
  setOperationAction(ISD::ConstantFP, MVT::f32, Legal);

  // FP and integer share the GPR file, so a same-width bitcast is at worst a
  // register move.
  setOperationAction(ISD::BITCAST, MVT::f64, Legal);
  setOperationAction(ISD::BITCAST, MVT::f32, Legal);
  setOperationAction(ISD::BITCAST, MVT::i64, Legal);

  // A vector lane read at a VARIABLE index. The constant case is a
  // subregister read, selected in LVXISelDAGToDAG; there is no instruction
  // for a computed one, so it goes through memory -- which is what the
  // generic expansion does, and what returning a null SDValue from a Custom
  // hook asks for. Left Legal, isel simply failed on it at -O0 and -O1,
  // where the index has not been folded to a constant yet.
  // fcopysign whose operands are different types -- see lowerCopySign.
  for (MVT VT : {MVT::f16, MVT::f32, MVT::f64})
    setOperationAction(ISD::FCOPYSIGN, VT, Custom);

  // Atomics. The ISA has the read-modify-writes natively at every width from
  // a byte to a double word -- al<op> returns the old value, ZERO-extended --
  // and a valued compare-and-swap (acswap*.v) up to 128 bits, so nothing
  // narrower than a byte needs the masked word-CAS emulation and a 16-byte
  // compare-exchange is lock-free. Ordering is carried by fences around a
  // monotonic access (shouldInsertFencesForAtomic), exactly as lvx-gcc's
  // lvx_emit_pre_barrier/lvx_emit_post_barrier place them.
  // Thread-local storage: local-exec, $r13 plus the symbol's @tlsle offset,
  // selected in LVXDAGToDAGISel. Custom only so that -femulated-tls can take
  // the generic __emutls_get_address route instead; otherwise the node is
  // left as it is.
  setOperationAction(ISD::GlobalTLSAddress, MVT::i64, Custom);

  setMaxAtomicSizeInBitsSupported(128);
  setMinCmpXchgSizeInBits(8);

  setMinFunctionAlignment(Align(4));
  setPrefFunctionAlignment(Align(4));
}

TargetLowering::AtomicExpansionKind
LVXTargetLowering::shouldExpandAtomicRMWInIR(const AtomicRMWInst *AI) const {
  // Wider than a double word: only acswapq exists at 128 bits.
  if (AI->getType()->getPrimitiveSizeInBits() > 64 ||
      AI->getType()->isFloatingPointTy())
    return AtomicExpansionKind::CmpXChg;
  switch (AI->getOperation()) {
  case AtomicRMWInst::Xchg:     // aswap*
  case AtomicRMWInst::Add:      // aladd*
  case AtomicRMWInst::Sub:      // aladd* of the negation
  case AtomicRMWInst::And:      // aland*
  case AtomicRMWInst::Or:       // alior*
  case AtomicRMWInst::Xor:      // aleor*
  case AtomicRMWInst::Min:      // almin*
  case AtomicRMWInst::Max:      // almax*
  case AtomicRMWInst::UMin:     // alminu*
  case AtomicRMWInst::UMax:     // almaxu*
  case AtomicRMWInst::USubSat:  // aldus*, `old >= v ? old - v : 0'
    return AtomicExpansionKind::None;
  default:                      // nand, the wrapping inc/dec, usub_cond, FP
    return AtomicExpansionKind::CmpXChg;
  }
}

TargetLowering::AtomicExpansionKind
LVXTargetLowering::shouldExpandAtomicLoadInIR(LoadInst *LI) const {
  // No 128-bit atomic load: a compare-and-swap of the value with itself.
  return LI->getType()->getPrimitiveSizeInBits() > 64
             ? AtomicExpansionKind::CmpXChg
             : AtomicExpansionKind::None;
}

TargetLowering::AtomicExpansionKind
LVXTargetLowering::shouldExpandAtomicStoreInIR(StoreInst *SI) const {
  return SI->getValueOperand()->getType()->getPrimitiveSizeInBits() > 64
             ? AtomicExpansionKind::Expand
             : AtomicExpansionKind::None;
}

// The type a SETCC produces. The base class has no answer for a vector --
// it asserts -- and v4i64 reaches here whenever a vector comparison is
// unrolled, so say the obvious thing: one lane of result per lane of input,
// as wide as the lane compared.
EVT LVXTargetLowering::getSetCCResultType(const DataLayout &DL,
                                          LLVMContext &Ctx, EVT VT) const {
  if (VT.isVector())
    return VT.changeVectorElementTypeToInteger();
  return TargetLowering::getSetCCResultType(DL, Ctx, VT);
}

bool LVXTargetLowering::isFMAFasterThanFMulAndFAdd(const MachineFunction &MF,
                                                   EVT VT) const {
  if (!VT.isSimple())
    return false;
  // One instruction instead of two, and more accurate: the ISA fuses with a
  // single rounding ("f64_mulAdd").
  switch (VT.getSimpleVT().SimpleTy) {
  case MVT::f32:
  case MVT::f64:
    return true;
  default:
    return false;
  }
}

// A 32-bit shift, turned into the target node that says so.
//
// This is the type legalizer's hook rather than LowerOperation's business: the
// node's RESULT type is i32, which is illegal, so it is reached while being
// promoted and not after. Both operands are ANY_EXTENDed -- the value's upper
// half is discarded by the instruction and the count's is masked away by it --
// and the i32 result is handed back as a TRUNCATE of the i64 node, which is
// what the rest of promotion expects to find.
void LVXTargetLowering::ReplaceNodeResults(SDNode *N,
                                           SmallVectorImpl<SDValue> &Results,
                                           SelectionDAG &DAG) const {
  SDLoc DL(N);
  switch (N->getOpcode()) {
  default:
    return;   // nothing to say: let the legalizer do what it would have done
  case ISD::SDIV:
  case ISD::UDIV:
  case ISD::SREM:
  case ISD::UREM:
  case ISD::SDIVREM:
  case ISD::UDIVREM: {
    if (N->getValueType(0) != MVT::i32)
      return;
    unsigned Opc = N->getOpcode();
    bool IsSigned = Opc == ISD::SDIV || Opc == ISD::SREM || Opc == ISD::SDIVREM;
    bool IsRem    = Opc == ISD::SREM || Opc == ISD::UREM;
    // The instruction reads the low word of each operand and extends the two
    // results itself, so how the operands got into their registers does not
    // matter: ANY_EXTEND, and let whatever produced them stand.
    SDValue A = DAG.getNode(ISD::ANY_EXTEND, DL, MVT::i64, N->getOperand(0));
    SDValue B = DAG.getNode(ISD::ANY_EXTEND, DL, MVT::i64, N->getOperand(1));
    SDVTList VTs = DAG.getVTList(MVT::i64, MVT::i64);
    SDValue Both = SDValue(
        DAG.getNode(IsSigned ? LVXISD::DIVMODW : LVXISD::DIVMODUW, DL, VTs,
                    {A, B}).getNode(), 0);
    SDNode *Node = Both.getNode();
    if (Opc == ISD::SDIVREM || Opc == ISD::UDIVREM) {
      Results.push_back(DAG.getNode(ISD::TRUNCATE, DL, MVT::i32,
                                    SDValue(Node, 0)));
      Results.push_back(DAG.getNode(ISD::TRUNCATE, DL, MVT::i32,
                                    SDValue(Node, 1)));
      return;
    }
    Results.push_back(DAG.getNode(ISD::TRUNCATE, DL, MVT::i32,
                                  SDValue(Node, IsRem ? 1 : 0)));
    return;
  }
  case ISD::SHL:
  case ISD::SRL:
  case ISD::SRA: {
    if (N->getValueType(0) != MVT::i32)
      return;
    // A constant count needs none of this; see the note on the actions.
    if (isa<ConstantSDNode>(N->getOperand(1)))
      return;
    unsigned Opc = N->getOpcode() == ISD::SHL   ? LVXISD::SLLW
                 : N->getOpcode() == ISD::SRL   ? LVXISD::SRLW
                                                : LVXISD::SRAW;
    SDValue Value = DAG.getNode(ISD::ANY_EXTEND, DL, MVT::i64, N->getOperand(0));
    SDValue Count = DAG.getNode(ISD::ANY_EXTEND, DL, MVT::i64, N->getOperand(1));
    SDValue Wide = DAG.getNode(Opc, DL, MVT::i64, Value, Count);
    Results.push_back(DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, Wide));
    return;
  }
  }
}

// SLLW/SRLW/SRAW write a 32-bit result sign-extended into the register, so the
// top 33 bits are copies of bit 31. Saying so is not an optimisation detail: the
// IR that produced the node almost always extends its result again --
// (long)(int)(a >> b), or just the next use of an `int' at 64 bits -- and
// without this the extension is emitted a second time as an EXTFS, which costs
// back exactly the instruction the W form was selected to save.
unsigned LVXTargetLowering::ComputeNumSignBitsForTargetNode(
    SDValue Op, const APInt &DemandedElts, const SelectionDAG &DAG,
    unsigned Depth) const {
  switch (Op.getOpcode()) {
  case LVXISD::SLLW:
  case LVXISD::SRLW:
  case LVXISD::SRAW:
    return 33;
  case LVXISD::DIVMODW:
    // Both halves are the 32-bit result sign-extended (signextw = 1), so the
    // quotient and the remainder each carry 33 sign bits -- which is what stops
    // a following (long)(a / b) emitting the extension a second time.
    return 33;
  default:
    return 1;
  }
}

// DIVMODUW writes each 32-bit result ZERO-extended into its half of the pair
// (Instruction.yml: result1.64[i] = _ZX_32(...)), so the top 32 bits are known
// zero. Stating it is what removes the ANDD a zero-extending consumer would
// otherwise emit -- the unsigned mirror of the 33 sign bits reported above, and
// the same instruction saved.
void LVXTargetLowering::computeKnownBitsForTargetNode(
    const SDValue Op, KnownBits &Known, const APInt &DemandedElts,
    const SelectionDAG &DAG, unsigned Depth) const {
  Known.resetAll();
  switch (Op.getOpcode()) {
  case LVXISD::DIVMODUW:
    Known.Zero.setBitsFrom(32);
    return;
  default:
    return;
  }
}

SDValue LVXTargetLowering::LowerOperation(SDValue Op,
                                          SelectionDAG &DAG) const {
  switch (Op.getOpcode()) {
  case ISD::SHL:
  case ISD::SRL:
  case ISD::SRA:
    return lowerShift128(Op, DAG);
  case ISD::VASTART:
    return lowerVASTART(Op, DAG);
  case ISD::MUL:
    return lowerMul128(Op, DAG);
  case ISD::SIGN_EXTEND:
  case ISD::ZERO_EXTEND:
  case ISD::ANY_EXTEND:
    return lowerVectorExtend(Op, DAG);
  case ISD::FCOPYSIGN:
    return lowerCopySign(Op, DAG);
  case ISD::BUILD_VECTOR:
    return lowerBuildVectorPacked(Op, DAG);
  case ISD::EXTRACT_VECTOR_ELT:
    return lowerExtractLane(Op, DAG);
  case ISD::GlobalTLSAddress:
    if (DAG.getTarget().useEmulatedTLS())
      return LowerToTLSEmulatedModel(cast<GlobalAddressSDNode>(Op), DAG);
    return Op;
  default:
    llvm_unreachable(
        "Unimplemented operation in LVXTargetLowering::LowerOperation");
  }
}

// Building a vector whose lanes are NARROWER than a register: the lanes have
// to be packed, two or more to a register, with shifts and ors.
//
// Lanes exactly a register wide need none of this -- there the vector IS the
// register tuple, and LVXISelDAGToDAG selects the BUILD_VECTOR as a
// REG_SEQUENCE that the allocator usually makes disappear. This is only for
// the packed types, and it exists because the alternative the legalizer picks
// is far worse: with v4i32 illegal it scalarized through MEMORY, storing the
// pair and loading each lane back with lwz, 67 instructions for a four-lane
// add. Packing in registers is about twenty and touches none.
SDValue LVXTargetLowering::lowerBuildVectorPacked(SDValue Op,
                                                  SelectionDAG &DAG) const {
  EVT VT = Op.getValueType();
  unsigned LaneBits = VT.getScalarSizeInBits();
  if (LaneBits >= 64)
    return Op; // register-wide lanes: the tuple is the vector, isel takes it

  SDLoc DL(Op);
  unsigned Lanes = VT.getVectorNumElements();
  unsigned PerHalf = 64 / LaneBits;
  uint64_t LaneMask = (LaneBits == 64) ? ~uint64_t(0)
                                       : (uint64_t(1) << LaneBits) - 1;

  // One 64-bit half at a time, low lane first: a lane's bits sit at
  // LaneBits * (index within the half), little-endian throughout.
  SmallVector<SDValue, 4> Halves;
  for (unsigned H = 0; H * PerHalf < Lanes; ++H) {
    SDValue Acc;
    for (unsigned I = 0; I < PerHalf && H * PerHalf + I < Lanes; ++I) {
      SDValue Lane = Op.getOperand(H * PerHalf + I);
      if (Lane.isUndef())
        continue;
      // The incoming lane is a whole register and its bits above the lane
      // width are not ours to keep.
      Lane = DAG.getNode(ISD::AND, DL, MVT::i64,
                         DAG.getNode(ISD::ANY_EXTEND, DL, MVT::i64, Lane),
                         DAG.getConstant(LaneMask, DL, MVT::i64));
      if (unsigned Shift = I * LaneBits)
        Lane = DAG.getNode(ISD::SHL, DL, MVT::i64, Lane,
                           DAG.getConstant(Shift, DL, MVT::i64));
      Acc = Acc ? DAG.getNode(ISD::OR, DL, MVT::i64, Acc, Lane) : Lane;
    }
    Halves.push_back(Acc ? Acc : DAG.getUNDEF(MVT::i64));
  }

  // The halves are the register tuple, which is the same BUILD_VECTOR shape
  // the register-wide types use -- so build it as the i64-lane vector of the
  // same width and reinterpret.
  MVT WideVT = MVT::getVectorVT(MVT::i64, Halves.size());
  SDValue Wide = DAG.getNode(ISD::BUILD_VECTOR, DL, WideVT, Halves);
  return DAG.getNode(ISD::BITCAST, DL, VT, Wide);
}

// Reading one lane.
//
// With register-wide lanes there is nothing to do: the lane IS one of the
// tuple's registers and LVXISelDAGToDAG selects the subregister read. A
// PACKED lane is that same register read plus a shift within it, and the way
// to say so is to reinterpret the vector as the 64-bit-lane vector of the
// same width and extract from THAT -- one path, already working, instead of a
// second one in isel that has to know how each packed class reaches its
// subregisters. (It did not: a v16i8 source reached InstrEmitter as an
// EXTRACT_SUBREG whose register class had no such subregister, and asserted.)
//
// No mask is needed. The element type is narrower than a register and so not
// legal on its own, which means the node's result type is already i64 and the
// bits above the lane are don't-care -- the any-extend the legalizer asked
// for.
SDValue LVXTargetLowering::lowerExtractLane(SDValue Op,
                                            SelectionDAG &DAG) const {
  EVT VecVT = Op.getOperand(0).getValueType();
  auto *Idx = dyn_cast<ConstantSDNode>(Op.getOperand(1));
  // A computed index has no instruction; a null SDValue is how a Custom hook
  // asks for the generic expansion, which goes through memory.
  if (!Idx)
    return SDValue();

  unsigned LaneBits = VecVT.getScalarSizeInBits();
  if (LaneBits >= 64)
    return Op; // the lane is a register: isel reads the subregister

  SDLoc DL(Op);
  unsigned PerHalf = 64 / LaneBits;
  unsigned I = Idx->getZExtValue();
  MVT WideVT = MVT::getVectorVT(MVT::i64, VecVT.getSizeInBits() / 64);
  SDValue Wide = DAG.getNode(ISD::BITCAST, DL, WideVT, Op.getOperand(0));
  SDValue Half =
      DAG.getNode(ISD::EXTRACT_VECTOR_ELT, DL, MVT::i64, Wide,
                  DAG.getConstant(I / PerHalf, DL, MVT::i64));
  if (unsigned Shift = (I % PerHalf) * LaneBits)
    Half = DAG.getNode(ISD::SRL, DL, MVT::i64, Half,
                       DAG.getConstant(Shift, DL, MVT::i64));
  return DAG.getNode(ISD::TRUNCATE, DL, Op.getValueType(), Half);
}

// fcopysign whose two operands are different types. ISD::FCOPYSIGN allows
// that -- only the sign bit of the second is read -- and DAGCombiner makes it
// happen, folding "fcopysign x, (fpextend y)" into "fcopysign x, y". Every
// fsign pattern takes one type, so such a node selected nothing at all:
// copysign(double, (double)float) failed to compile at any -O level, and had
// since copysign arrived.
//
// Two wrong ways to fix it, both tried:
//
//  - Convert the sign operand to the magnitude's type and let the ordinary
//    pattern match. WRONG ON A NaN: fnarrowdw of a negative NaN returns a
//    CANONICAL one, positive -- RISC-V-conformant, and it drops exactly the
//    bit being copied. Verified on the ISS; validation's signs.c catches it
//    and nothing else does.
//  - Convert and rebuild the FCOPYSIGN node from a Custom hook. The combine
//    above undoes it on the next round and the two spin forever -- a hang,
//    not a diagnostic, and the same shape as the i128 constant that had to
//    be materialized at isel.
//
// So move the BIT. The reinterpretations are free (FP and integer share the
// GPR file) and no conversion instruction is involved, so a NaN keeps its
// sign because nothing has looked at what the value means.
SDValue LVXTargetLowering::lowerCopySign(SDValue Op, SelectionDAG &DAG) const {
  EVT VT = Op.getValueType();
  SDValue Mag = Op.getOperand(0), Sgn = Op.getOperand(1);
  EVT SgnVT = Sgn.getValueType();
  if (SgnVT == VT)
    return Op; // one type: fsignd/fsignw/fsignh takes it directly

  SDLoc DL(Op);
  auto ToBits = [&](SDValue V, EVT T) -> SDValue {
    if (T == MVT::f64)
      return DAG.getNode(ISD::BITCAST, DL, MVT::i64, V);
    return DAG.getNode(T == MVT::f32 ? LVXISD::F32_TO_BITS
                                     : LVXISD::F16_TO_BITS,
                       DL, MVT::i64, V);
  };
  auto FromBits = [&](SDValue V) -> SDValue {
    if (VT == MVT::f64)
      return DAG.getNode(ISD::BITCAST, DL, VT, V);
    return DAG.getNode(VT == MVT::f32 ? LVXISD::BITS_TO_F32
                                      : LVXISD::BITS_TO_F16,
                       DL, VT, V);
  };

  unsigned MagBits = VT.getSizeInBits(), SgnBits = SgnVT.getSizeInBits();
  SDValue M = ToBits(Mag, VT), S = ToBits(Sgn, SgnVT);

  // The sign bit alone, moved from its place in the source to its place in
  // the destination.
  SDValue Bit = DAG.getNode(
      ISD::AND, DL, MVT::i64,
      DAG.getNode(ISD::SRL, DL, MVT::i64, S,
                  DAG.getConstant(SgnBits - 1, DL, MVT::i64)),
      DAG.getConstant(1, DL, MVT::i64));
  SDValue Placed = DAG.getNode(ISD::SHL, DL, MVT::i64, Bit,
                               DAG.getConstant(MagBits - 1, DL, MVT::i64));
  SDValue Cleared =
      DAG.getNode(ISD::AND, DL, MVT::i64, M,
                  DAG.getConstant(~(uint64_t(1) << (MagBits - 1)), DL,
                                  MVT::i64));
  return FromBits(DAG.getNode(ISD::OR, DL, MVT::i64, Cleared, Placed));
}

// An i128 shift by a constant of 64 or more. The result's halves are the
// source's other half shifted by amount-64, and a zero -- or, for sra, the
// sign spread over a word. Built from the halves rather than sent to the
// shifter, so the combiner can fold the truncate that nearly always follows
// into a subregister read: "(trunc (srl x, 64))" is how the high half of an
// __int128 is spelled, and it should cost nothing.
//
// The subregister indices are named for the register NUMBER, not the value:
// sub_hi is SubRegIndex<64, 0>, the lower-numbered GPR of the pair, which
// holds the LOW 64 bits (catdq $rM = $rZ, $rY puts $rZ there). See the
// DIVMODD comment in LVXISelDAGToDAG.cpp, which trips on the same thing.
// A sub-128-bit vector is passed and returned as the i64 it fits in; see the
// comment on the declaration. Anything else follows the default.
static bool isSmallVector(EVT VT) {
  return VT.isVector() && VT.isSimple() && VT.getSizeInBits() <= 64;
}

MVT LVXTargetLowering::getRegisterTypeForCallingConv(LLVMContext &Context,
                                                     CallingConv::ID CC,
                                                     EVT VT) const {
  if (isSmallVector(VT))
    return MVT::i64;
  return TargetLowering::getRegisterTypeForCallingConv(Context, CC, VT);
}

unsigned LVXTargetLowering::getNumRegistersForCallingConv(LLVMContext &Context,
                                                          CallingConv::ID CC,
                                                          EVT VT) const {
  if (isSmallVector(VT))
    return 1;
  return TargetLowering::getNumRegistersForCallingConv(Context, CC, VT);
}

// va_start: store the address of the save area into the va_list object the
// caller handed us. The area was laid out by LowerFormalArguments above, so
// there is nothing to compute here.
SDValue LVXTargetLowering::lowerVASTART(SDValue Op, SelectionDAG &DAG) const {
  MachineFunction &MF = DAG.getMachineFunction();
  auto *FuncInfo = MF.getInfo<LVXMachineFunctionInfo>();
  SDLoc DL(Op);
  SDValue Addr =
      DAG.getFrameIndex(FuncInfo->getVarArgsFrameIndex(),
                        getPointerTy(DAG.getDataLayout()));
  // Operand 1 is the chain's va_list pointer, operand 2 the SrcValue.
  const Value *SV = cast<SrcValueSDNode>(Op.getOperand(2))->getValue();
  return DAG.getStore(Op.getOperand(0), DL, Addr, Op.getOperand(1),
                      MachinePointerInfo(SV));
}

// Widen a vector one lane at a time: read each source lane into a GPR, extend
// it there, and build the result. The extraction is done at i64 -- the only
// width a GPR has -- so the lane's own width is re-imposed with
// SIGN_EXTEND_INREG or a mask rather than by the extract itself, which leaves
// the upper bits undefined.
SDValue LVXTargetLowering::lowerVectorExtend(SDValue Op,
                                            SelectionDAG &DAG) const {
  EVT VT = Op.getValueType();
  if (!VT.isVector())
    return SDValue(); // a scalar extend: the patterns have it
  SDLoc DL(Op);
  SDValue Src = Op.getOperand(0);
  EVT SrcEltVT = Src.getValueType().getVectorElementType();
  unsigned NumElts = VT.getVectorNumElements();
  unsigned Opc = Op.getOpcode();

  SmallVector<SDValue, 8> Lanes;
  for (unsigned I = 0; I != NumElts; ++I) {
    SDValue Lane = DAG.getNode(ISD::EXTRACT_VECTOR_ELT, DL, MVT::i64, Src,
                               DAG.getVectorIdxConstant(I, DL));
    if (Opc == ISD::SIGN_EXTEND)
      Lane = DAG.getNode(ISD::SIGN_EXTEND_INREG, DL, MVT::i64, Lane,
                         DAG.getValueType(SrcEltVT));
    else if (Opc == ISD::ZERO_EXTEND)
      Lane = DAG.getZeroExtendInReg(Lane, DL, SrcEltVT);
    Lanes.push_back(Lane);
  }
  return DAG.getBuildVector(VT, DL, Lanes);
}

// A 128-bit multiply. The widening shapes -- both operands an extension of a
// 64-bit value -- are what MULXDQ is, so those are returned untouched for the
// patterns in LVXInstrInfo.td to select. Anything else is a genuine 128x128
// product, and only its low 128 bits are wanted:
//
//   (ahi:alo) * (bhi:blo) = alo*blo                 (a full 128-bit product)
//                         + (alo*bhi + ahi*blo) << 64
//
// The cross terms need only their low 64 bits, since everything they carry
// above bit 127 is discarded, so they are plain MULDs. ahi*bhi contributes
// only above bit 127 and is dropped entirely: three multiplies, not four.
static bool isExtFrom64(SDValue V) {
  unsigned Op = V.getOpcode();
  return (Op == ISD::SIGN_EXTEND || Op == ISD::ZERO_EXTEND ||
          Op == ISD::ANY_EXTEND) &&
         V.getOperand(0).getValueType() == MVT::i64;
}

SDValue LVXTargetLowering::lowerMul128(SDValue Op, SelectionDAG &DAG) const {
  SDValue A = Op.getOperand(0), B = Op.getOperand(1);
  if (isExtFrom64(A) && isExtFrom64(B))
    return Op; // MULXDQ, with the widemult its two extensions imply

  SDLoc DL(Op);
  // sub_hi is the LOW half and sub_lo the HIGH one: the names say which
  // register of the pair, not which end of the value (see int128.ll).
  SDValue Alo = DAG.getTargetExtractSubreg(sub_hi, DL, MVT::i64, A);
  SDValue Ahi = DAG.getTargetExtractSubreg(sub_lo, DL, MVT::i64, A);
  SDValue Blo = DAG.getTargetExtractSubreg(sub_hi, DL, MVT::i64, B);
  SDValue Bhi = DAG.getTargetExtractSubreg(sub_lo, DL, MVT::i64, B);

  // alo*blo as a full 128-bit product: an unsigned widening multiply, because
  // both halves are magnitude bits here whatever the operands' signedness --
  // the sign lives in the high halves, which the cross terms carry.
  SDValue Lo128 =
      DAG.getNode(ISD::MUL, DL, MVT::i128,
                  DAG.getNode(ISD::ZERO_EXTEND, DL, MVT::i128, Alo),
                  DAG.getNode(ISD::ZERO_EXTEND, DL, MVT::i128, Blo));

  SDValue Cross =
      DAG.getNode(ISD::ADD, DL, MVT::i64,
                  DAG.getNode(ISD::MUL, DL, MVT::i64, Alo, Bhi),
                  DAG.getNode(ISD::MUL, DL, MVT::i64, Ahi, Blo));

  // Cross << 64 is a pair with a zero low half, which costs no instruction.
  SDValue Shifted = DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i128,
                                DAG.getConstant(0, DL, MVT::i64), Cross);
  return DAG.getNode(ISD::ADD, DL, MVT::i128, Lo128, Shifted);
}

SDValue LVXTargetLowering::lowerShift128(SDValue Op, SelectionDAG &DAG) const {
  auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1));
  if (!C || C->getZExtValue() < 64)
    return Op; // the patterns take it: sllq/srlq/sraq, immediate or register
  uint64_t Amt = C->getZExtValue();
  if (Amt >= 128)
    return DAG.getUNDEF(MVT::i128); // poison in the IR

  SDLoc DL(Op);
  SDValue X = Op.getOperand(0);
  SDValue Lo = DAG.getTargetExtractSubreg(sub_hi, DL, MVT::i64, X);
  SDValue Hi = DAG.getTargetExtractSubreg(sub_lo, DL, MVT::i64, X);
  SDValue Zero = DAG.getConstant(0, DL, MVT::i64);
  SDValue Sh = DAG.getConstant(Amt - 64, DL, MVT::i64);
  SDValue NewLo, NewHi;
  switch (Op.getOpcode()) {
  case ISD::SHL:
    NewLo = Zero;
    NewHi = DAG.getNode(ISD::SHL, DL, MVT::i64, Lo, Sh);
    break;
  case ISD::SRL:
    NewLo = DAG.getNode(ISD::SRL, DL, MVT::i64, Hi, Sh);
    NewHi = Zero;
    break;
  case ISD::SRA:
    NewLo = DAG.getNode(ISD::SRA, DL, MVT::i64, Hi, Sh);
    NewHi = DAG.getNode(ISD::SRA, DL, MVT::i64, Hi,
                        DAG.getConstant(63, DL, MVT::i64));
    break;
  default:
    llvm_unreachable("not a shift");
  }
  // (low, high), the order LVXISelDAGToDAG turns into catdq.
  return DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i128, NewLo, NewHi);
}

bool LVXTargetLowering::CanLowerReturn(
    CallingConv::ID CallConv, MachineFunction &MF, bool IsVarArg,
    const SmallVectorImpl<ISD::OutputArg> &Outs, LLVMContext &Context,
    const Type * /*RetTy*/) const {
  SmallVector<CCValAssign, 16> RVLocs;
  CCState CCInfo(CallConv, IsVarArg, MF, RVLocs, Context);
  return CCInfo.CheckReturn(Outs, CC_LVXRet);
}

Register
LVXTargetLowering::getRegisterByName(const char * /*RegName*/, LLT /*VT*/,
                                     const MachineFunction & /*MF*/) const {
  // TODO(Phase 5): support llvm.read_register / write_register intrinsics
  // by mapping assembly register names (e.g. "r0", "ra") to LVX:: enum
  // values, as Lanai does. Not needed for basic call/return lowering.
  report_fatal_error(
      "Invalid register name for llvm.read/write_register on LVX");
}

std::pair<unsigned, const TargetRegisterClass *>
LVXTargetLowering::getRegForInlineAsmConstraint(const TargetRegisterInfo *TRI_,
                                                StringRef Constraint,
                                                MVT VT) const {
  // "r" is a general register of whatever width the operand has: one GPR
  // for a word (integer or floating point -- they share the file), an
  // aligned pair for an __int128, a quad for a 256-bit vector. Which one
  // the assembler then wants is spelled by the register name itself
  // ($r0, $r0r1, $r0r1r2r3), so the same "%0" works for all three.
  // Decided by WIDTH, not by an enumerated list of types. Listing i128 and
  // v4i64 alone meant every other 128-bit value -- v4i32, v16i8, v8i16,
  // v2i64, v2f64 -- fell through to a single 64-bit GPR, and
  // SelectionDAGBuilder then asserted "lossy conversion of vector to scalar
  // type" while copying 128 bits into it. A `compwq` asm statement with a
  // v4si operand was enough (validation/tests/micro/v_splat32.c).
  if (Constraint.size() == 1 && Constraint[0] == 'r' && VT.isValid()) {
    unsigned Bits = VT.getSizeInBits();
    if (Bits == 128)
      // GPR128 and GPR128V are the same registers under two names; the vector
      // one is what holds a vector value type (see LVXRegisterInfo.td).
      return std::make_pair(0U, VT.isVector() ? &LVX::GPR128VRegClass
                                             : &LVX::GPR128RegClass);
    if (Bits == 256)
      return std::make_pair(0U, &LVX::GPR256RegClass);
    if (Bits <= 64)
      return std::make_pair(0U, &LVX::GPRRegClass);
  }
  return TargetLowering::getRegForInlineAsmConstraint(TRI_, Constraint, VT);
}

TargetLowering::ConstraintWeight
LVXTargetLowering::getSingleConstraintMatchWeight(
    AsmOperandInfo &Info, const char *Constraint) const {
  // TODO(Phase 5): real constraint-weight logic, as Lanai implements.
  return TargetLowering::getSingleConstraintMatchWeight(Info, Constraint);
}

//===----------------------------------------------------------------------===//
// Calling Convention Implementation
//===----------------------------------------------------------------------===//

// The calling convention promotes every integer narrower than a slot to i64
// (CCPromoteToType in LVXCallingConv.td), so a value's type on the wire is
// not always the type the IR gave it. These two put a value into, and take it
// back out of, its 64-bit slot.
//
// Which way an integer was widened matters to the callee only when it reads
// the high bits, which the sext/zext argument flags are exactly there to
// promise; without a flag, any-extend is what the convention allows.
static SDValue extendToSlot(SelectionDAG &DAG, const SDLoc &DL, SDValue Val,
                            MVT LocVT, ISD::ArgFlagsTy Flags) {
  EVT VT = Val.getValueType();
  if (VT == LocVT)
    return Val;

  // A narrower floating-point value cannot be extended directly. f32 gets a
  // dedicated node rather than a bitcast-to-i32-then-extend: i32 is not a
  // legal type here (only i64 is), so that route makes the legalizer lower
  // the bitcast through MEMORY, which does not merely cost a spill -- it
  // silently drops the value, turning "fpext float to double" into a
  // store/reload of the raw f32 bits with no FWIDENWD at all. See the
  // LVXISD::F32_TO_BITS comment in LVXInstrInfo.td.
  if (VT == MVT::f32 && LocVT == MVT::i64)
    return DAG.getNode(LVXISD::F32_TO_BITS, DL, MVT::i64, Val);
  // And the same for f16, for the same reason one step further down: i16 is
  // no more a legal type than i32 is.
  if (VT == MVT::f16 && LocVT == MVT::i64)
    return DAG.getNode(LVXISD::F16_TO_BITS, DL, MVT::i64, Val);

  if (VT.isFloatingPoint() && VT.getSizeInBits() < LocVT.getSizeInBits()) {
    Val = DAG.getNode(ISD::BITCAST, DL,
                      MVT::getIntegerVT(VT.getSizeInBits()), Val);
    VT = Val.getValueType();
  }

  if (VT.isInteger() && LocVT.isInteger() && VT.bitsLT(LocVT)) {
    unsigned Opc = Flags.isSExt()   ? ISD::SIGN_EXTEND
                   : Flags.isZExt() ? ISD::ZERO_EXTEND
                                    : ISD::ANY_EXTEND;
    return DAG.getNode(Opc, DL, LocVT, Val);
  }

  // Same width, different type (f64 in an i64 slot): a reinterpretation.
  return DAG.getNode(ISD::BITCAST, DL, LocVT, Val);
}

static SDValue truncateFromSlot(SelectionDAG &DAG, const SDLoc &DL,
                                SDValue Val, EVT VT) {
  if (VT == MVT::i64)
    return Val;
  // Mirror of extendToSlot's f32 case: reinterpret the low 32 bits of the
  // slot in place. ISD::TRUNCATE below is integer-only and would be invalid
  // for f32 anyway.
  if (VT == MVT::f32)
    return DAG.getNode(LVXISD::BITS_TO_F32, DL, MVT::f32, Val);
  if (VT == MVT::f16)
    return DAG.getNode(LVXISD::BITS_TO_F16, DL, MVT::f16, Val);
  if (VT.bitsLT(MVT::i64))
    return DAG.getNode(ISD::TRUNCATE, DL, VT, Val);
  return DAG.getNode(ISD::BITCAST, DL, VT, Val);
}

SDValue LVXTargetLowering::LowerFormalArguments(
    SDValue Chain, CallingConv::ID CallConv, bool IsVarArg,
    const SmallVectorImpl<ISD::InputArg> &Ins, const SDLoc &DL,
    SelectionDAG &DAG, SmallVectorImpl<SDValue> &InVals) const {

  MachineFunction &MF = DAG.getMachineFunction();
  MachineRegisterInfo &RegInfo = MF.getRegInfo();

  SmallVector<CCValAssign, 16> ArgLocs;
  CCState CCInfo(CallConv, IsVarArg, MF, ArgLocs, *DAG.getContext());
  CCInfo.AnalyzeFormalArguments(Ins, CC_LVX);

  // CC_LVX_Custom (LVXCallingConv.td / the callback above) assigns every
  // argument as one or more i64-typed slots sharing the same ValNo: 1
  // slot for i64/f64, 2 for i128, 4 for v4i64. Walk ArgLocs grouping
  // consecutive entries by ValNo, materialize each slot individually
  // (CopyFromReg for a register slot, a load for a stack slot), then
  // reassemble multi-slot arguments into their true type.
  unsigned Idx = 0;
  while (Idx < ArgLocs.size()) {
    unsigned ValNo = ArgLocs[Idx].getValNo();
    SmallVector<SDValue, 4> Pieces;

    while (Idx < ArgLocs.size() && ArgLocs[Idx].getValNo() == ValNo) {
      const CCValAssign &VA = ArgLocs[Idx];
      SDValue Piece;
      if (VA.isRegLoc()) {
        // A slot passed in one of R0-R11: create a vreg, copy the
        // incoming physical register into it. Every slot's LocVT is
        // forced to i64 by CC_LVX_Custom, regardless of the original
        // argument's true type.
        Register VReg = RegInfo.createVirtualRegister(&LVX::GPRRegClass);
        RegInfo.addLiveIn(VA.getLocReg(), VReg);
        Piece = DAG.getCopyFromReg(Chain, DL, VReg, MVT::i64);
      } else {
        // A slot in the Outgoing Arguments stack region (the straddle
        // case, or an argument entirely past the first 12 slots): load
        // it from the incoming argument area of the caller's frame.
        assert(VA.isMemLoc() &&
               "CCValAssign must be either RegLoc or MemLoc");
        int FI = MF.getFrameInfo().CreateFixedObject(
            8, VA.getLocMemOffset(), /*IsImmutable=*/true);
        SDValue FIN = DAG.getFrameIndex(FI, getPointerTy(DAG.getDataLayout()));
        Piece = DAG.getLoad(MVT::i64, DL, Chain, FIN,
                            MachinePointerInfo::getFixedStack(MF, FI));
      }
      Pieces.push_back(Piece);
      ++Idx;
    }

    // Reassemble the pieces into the argument's true value type. The
    // true type comes from Ins[ValNo].ArgVT (the pre-CC_LVX_Custom type:
    // i64/f64 for a single piece, i128 for two, v4i64 for four).
    EVT ArgVT = Ins[ValNo].ArgVT;
    SDValue ArgValue;
    if (Pieces.size() == 1) {
      // Back to the type the CONVENTION assigned -- Ins[ValNo].VT -- and not to
      // the IR's own ArgVT, which for a narrow integer is not the same thing.
      // i1/i8/i16/i32 are illegal here, so the convention promotes them to i64
      // and SelectionDAGBuilder is the one that puts the value back to its IR
      // type; LowerFormalArguments must hand it the i64. Truncating here as
      // well produced a value of the wrong type for the contract -- caught by
      // the LLVM_DEBUG verification in SelectionDAGBuilder::LowerArguments,
      // "LowerFormalArguments emitted a value with the wrong type!", which runs
      // only under -debug-only=isel and so had gone unnoticed; the builder then
      // truncated the already-truncated value, which happened to come out
      // right.
      //
      // For every type where the two agree the call is unchanged: f32 and f16
      // are legal and still reinterpreted out of their slot in place, f64 is
      // still a bitcast, and i64 is still itself.
      ArgValue = truncateFromSlot(DAG, DL, Pieces[0], Ins[ValNo].VT);
    } else if (Pieces.size() == 2) {
      // i128: a genuine wide integer split across two i64 halves.
      // BUILD_PAIR is the standard node for this (low half first, per
      // the ABI's increasing-address slot ordering -- slot N holds the
      // low 64 bits, slot N+1 the high 64 bits).
      ArgValue =
          DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i128, Pieces[0], Pieces[1]);
      if (ArgVT != MVT::i128)
        ArgValue = DAG.getNode(ISD::BITCAST, DL, ArgVT, ArgValue);
    } else {
      // v4i64: a VECTOR of four i64 elements, not a wide integer --
      // BUILD_VECTOR is the correct node here (BUILD_PAIR is only for
      // forming wider integers from narrower integer halves, e.g.
      // i64+i64->i128, and has no defined meaning for assembling a
      // vector). No BITCAST is needed since the element type already
      // matches ArgVT's element type.
      assert(Pieces.size() == 4 && ArgVT == MVT::v4i64 &&
             "Unexpected piece count for a non-i128 multi-slot argument");
      ArgValue = DAG.getBuildVector(MVT::v4i64, DL, Pieces);
    }

    InVals.push_back(ArgValue);
  }

  // ---- The vararg save area ----
  //
  // The ABI passes twelve 8-byte slots in R0-R11 before going to the stack, so
  // a variadic callee has to spill whichever of those registers its named
  // parameters did not consume: va_arg cannot read a register. The area is
  // placed at NEGATIVE offsets from the incoming-argument boundary, which puts
  // it directly below the incoming stack arguments, so the spilled registers
  // and any stack-passed anonymous arguments form ONE upward-growing block and
  // va_list is a single pointer. lvx-gcc builds the same layout from the other
  // direction (lvx_expand_builtin_saveregs writes the registers at the arg
  // pointer); measured against its output for `f(long,long,...)`, which spills
  // R2-R11 and points va_list at the first of them.
  if (IsVarArg) {
    static const MCPhysReg ArgRegs[] = {LVX::R0, LVX::R1, LVX::R2,  LVX::R3,
                                        LVX::R4, LVX::R5, LVX::R6,  LVX::R7,
                                        LVX::R8, LVX::R9, LVX::R10, LVX::R11};
    constexpr unsigned SlotSize = 8;
    MachineFrameInfo &MFI = MF.getFrameInfo();
    MachineRegisterInfo &RegInfo = MF.getRegInfo();
    auto *FuncInfo = MF.getInfo<LVXMachineFunctionInfo>();

    // The first register no named parameter took. CC_LVX_Custom allocates from
    // a single slot counter shared by i64/f64/i128/v4i64, and marks each
    // register it hands out as allocated, so asking CCState is correct for
    // every argument shape -- including an i128 that consumed two of them.
    unsigned FirstUnused = 0;
    while (FirstUnused < std::size(ArgRegs) &&
           CCInfo.isAllocated(ArgRegs[FirstUnused]))
      ++FirstUnused;

    int VaArgOffset;
    unsigned SaveSize;
    if (FirstUnused == std::size(ArgRegs)) {
      // Every argument register went to a named parameter, so the first
      // anonymous argument is already on the caller's stack and there is
      // nothing to spill: va_list starts at the incoming-argument boundary.
      SaveSize = 0;
      VaArgOffset = CCInfo.getStackSize();
    } else {
      SaveSize = (std::size(ArgRegs) - FirstUnused) * SlotSize;
      VaArgOffset = -(int)SaveSize;
    }

    int FI = MFI.CreateFixedObject(SlotSize, VaArgOffset, true);
    FuncInfo->setVarArgsFrameIndex(FI);
    FuncInfo->setVarArgsSaveSize(SaveSize);

    SmallVector<SDValue, 12> Stores;
    for (unsigned I = FirstUnused; I != std::size(ArgRegs);
         ++I, VaArgOffset += SlotSize) {
      Register VReg = RegInfo.createVirtualRegister(&LVX::GPRRegClass);
      RegInfo.addLiveIn(ArgRegs[I], VReg);
      SDValue Value = DAG.getCopyFromReg(Chain, DL, VReg, MVT::i64);
      int SlotFI = MFI.CreateFixedObject(SlotSize, VaArgOffset, true);
      SDValue Addr = DAG.getFrameIndex(SlotFI, getPointerTy(DAG.getDataLayout()));
      Stores.push_back(DAG.getStore(Chain, DL, Value, Addr,
                                    MachinePointerInfo::getFixedStack(MF, SlotFI)));
    }
    if (!Stores.empty())
      Chain = DAG.getNode(ISD::TokenFactor, DL, MVT::Other, Stores);
  }

  return Chain;
}

SDValue LVXTargetLowering::LowerReturn(
    SDValue Chain, CallingConv::ID CallConv, bool IsVarArg,
    const SmallVectorImpl<ISD::OutputArg> &Outs,
    const SmallVectorImpl<SDValue> &OutVals, const SDLoc &DL,
    SelectionDAG &DAG) const {
  // Varargs change nothing about the RETURN convention: the result still
  // occupies slots 0-3 whether or not the callee was variadic.

  MachineFunction &MF = DAG.getMachineFunction();

  SmallVector<CCValAssign, 16> RVLocs;
  CCState CCInfo(CallConv, IsVarArg, MF, RVLocs, *DAG.getContext());
  CCInfo.AnalyzeReturn(Outs, CC_LVXRet);

  SDValue Glue;
  SmallVector<SDValue, 4> RetOps(1, Chain);

  for (unsigned i = 0, e = RVLocs.size(); i != e; ++i) {
    CCValAssign &VA = RVLocs[i];
    assert(VA.isRegLoc() &&
           "Return values must be in registers per CC_LVXRet");
    // Same promotion as an outgoing argument: a return value narrower than
    // its assigned location is extended into it. The location is not always a
    // single 64-bit slot -- an i128 return goes in a GPR128 pair, where
    // LocVT is i128 and nothing needs doing -- so this asks the CCValAssign
    // rather than assuming.
    SDValue RetVal =
        extendToSlot(DAG, DL, OutVals[i], VA.getLocVT(), Outs[i].Flags);
    Chain = DAG.getCopyToReg(Chain, DL, VA.getLocReg(), RetVal, Glue);
    Glue = Chain.getValue(1);
    RetOps.push_back(DAG.getRegister(VA.getLocReg(), VA.getLocVT()));
  }

  RetOps[0] = Chain;
  if (Glue.getNode())
    RetOps.push_back(Glue);

  SDValue Ret = DAG.getNode(LVXISD::RET_GLUE, DL, MVT::Other, RetOps);
  return Ret;
}

SDValue
LVXTargetLowering::LowerCall(TargetLowering::CallLoweringInfo &CLI,
                             SmallVectorImpl<SDValue> &InVals) const {
  SelectionDAG &DAG = CLI.DAG;
  SDLoc &DL = CLI.DL;
  SmallVectorImpl<ISD::OutputArg> &Outs = CLI.Outs;
  SmallVectorImpl<SDValue> &OutVals = CLI.OutVals;
  SmallVectorImpl<ISD::InputArg> &Ins = CLI.Ins;
  SDValue Chain = CLI.Chain;
  SDValue Callee = CLI.Callee;
  CallingConv::ID CallConv = CLI.CallConv;
  bool IsVarArg = CLI.IsVarArg;

  // Nothing to do on the CALLER side: the anonymous arguments are placed by
  // exactly the same rule as the named ones -- twelve 8-byte slots in R0-R11,
  // the rest on the stack -- which CC_LVX_Custom already implements. Only the
  // callee has work to do, in LowerFormalArguments below.

  // A tail call is a REQUEST, not an obligation: the middle end marks any call
  // in tail position and the target decides. Declining is always correct --
  // the call is lowered as an ordinary one -- so clearing the flag is what a
  // target without tail-call lowering does. Raising a fatal error instead made
  // clang die on two lines of C ("return callee(b, a);" at -O2), which is how
  // this was found.
  CLI.IsTailCall = false;

  MachineFunction &MF = DAG.getMachineFunction();

  // ---- Analyze outgoing arguments (mirrors LowerFormalArguments' use
  // of CC_LVX, but for the OUTGOING side: each i128/v4i64 OutputArg
  // still produces one or more i64-typed CCValAssign slots sharing a
  // ValNo, which must be SPLIT from the wide OutVals[ValNo] value rather
  // than reassembled). ----
  SmallVector<CCValAssign, 16> ArgLocs;
  CCState CCInfo(CallConv, IsVarArg, MF, ArgLocs, *DAG.getContext());
  CCInfo.AnalyzeCallOperands(Outs, CC_LVX);

  unsigned NumBytes = CCInfo.getAlignedCallFrameSize();
  Chain = DAG.getCALLSEQ_START(Chain, NumBytes, 0, DL);

  SmallVector<std::pair<unsigned, SDValue>, 12> RegsToPass;
  SmallVector<SDValue, 12> MemOpChains;

  unsigned Idx = 0;
  while (Idx < ArgLocs.size()) {
    unsigned ValNo = ArgLocs[Idx].getValNo();
    SDValue Val = OutVals[ValNo];
    // Widen a sub-slot integer before splitting, so the piece loop below only
    // ever deals in whole 64-bit slots.
    if (Val.getValueType() != MVT::i64 && !Val.getValueType().isVector() &&
        Val.getValueType().getSizeInBits() < 64)
      Val = extendToSlot(DAG, DL, Val, MVT::i64, Outs[ValNo].Flags);
    EVT ValVT = Val.getValueType();

    // Split the (possibly wide) outgoing value into the same number of
    // i64 pieces CC_LVX_Custom assigned it -- the inverse of the
    // BUILD_PAIR/BUILD_VECTOR reassembly LowerFormalArguments performs
    // on the incoming side.
    // A 128-bit vector travels as the i128 it shares its registers with, and a
    // 256-bit one as v4i64 -- the same reinterpretation CC_LVX already performs
    // with CCBitConvertToType, applied here to the VALUE so the split below
    // sees the shape the convention assigned it. Without this every packed
    // vector argument reached the unreachable below; only an lvx_2 build can
    // get here, because on lvx-1 nothing produces a whole vector value to pass.
    if (ValVT.isVector() && ValVT != MVT::v4i64) {
      if (ValVT.getSizeInBits() == 128) {
        Val = DAG.getNode(ISD::BITCAST, DL, MVT::i128, Val);
        ValVT = MVT::i128;
      } else if (ValVT.getSizeInBits() == 256) {
        Val = DAG.getNode(ISD::BITCAST, DL, MVT::v4i64, Val);
        ValVT = MVT::v4i64;
      }
    }

    SmallVector<SDValue, 4> Pieces;
    if (ValVT == MVT::i64 || ValVT == MVT::f64) {
      Pieces.push_back(ValVT == MVT::i64
                            ? Val
                            : DAG.getNode(ISD::BITCAST, DL, MVT::i64, Val));
    } else if (ValVT == MVT::i128) {
      Pieces.push_back(DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i64, Val,
                                   DAG.getIntPtrConstant(0, DL)));
      Pieces.push_back(DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i64, Val,
                                   DAG.getIntPtrConstant(1, DL)));
    } else if (ValVT == MVT::v4i64) {
      for (unsigned El = 0; El != 4; ++El)
        Pieces.push_back(DAG.getNode(ISD::EXTRACT_VECTOR_ELT, DL, MVT::i64,
                                     Val, DAG.getVectorIdxConstant(El, DL)));
    } else {
      llvm_unreachable("Unexpected outgoing argument type for LVX CC_LVX");
    }

    for (SDValue Piece : Pieces) {
      const CCValAssign &VA = ArgLocs[Idx++];
      if (VA.isRegLoc()) {
        RegsToPass.push_back(std::make_pair(VA.getLocReg(), Piece));
      } else {
        assert(VA.isMemLoc() &&
               "CCValAssign must be either RegLoc or MemLoc");
        SDValue StackPtr =
            DAG.getCopyFromReg(Chain, DL, LVX::R12, getPointerTy(DAG.getDataLayout()));
        SDValue PtrOff = DAG.getNode(
            ISD::ADD, DL, getPointerTy(DAG.getDataLayout()), StackPtr,
            DAG.getIntPtrConstant(VA.getLocMemOffset(), DL));
        MemOpChains.push_back(
            DAG.getStore(Chain, DL, Piece, PtrOff, MachinePointerInfo()));
      }
    }
  }

  if (!MemOpChains.empty())
    Chain = DAG.getNode(ISD::TokenFactor, DL, MVT::Other, MemOpChains);

  // ---- Build the glued chain of CopyToReg nodes for every register
  // argument, then assemble the LVXcall node's operand list. ----
  SDValue Glue;
  for (auto &Reg : RegsToPass) {
    Chain = DAG.getCopyToReg(Chain, DL, Reg.first, Reg.second, Glue);
    Glue = Chain.getValue(1);
  }

  SmallVector<SDValue, 8> Ops;
  Ops.push_back(Chain);
  Ops.push_back(Callee);
  for (auto &Reg : RegsToPass)
    Ops.push_back(DAG.getRegister(Reg.first, MVT::i64));

  // The clobber mask. Without it the call declares only the generated
  // "Defs = [RA]" -- what the ISA writes -- and the allocator believes every
  // other register survives, so it happily keeps a value live across a call
  // in an argument register the callee then overwrites. That is silent: the
  // code assembles and runs, just with the wrong value.
  const uint32_t *Mask =
      TRI->getCallPreservedMask(DAG.getMachineFunction(), CallConv);
  assert(Mask && "missing call-preserved mask");
  Ops.push_back(DAG.getRegisterMask(Mask));

  if (Glue.getNode())
    Ops.push_back(Glue);

  // TODO(Phase 3 continuation): direct (GlobalAddress callee, -> CALL)
  // vs indirect (register callee, -> ICALL) opcode dispatch happens in
  // LVXISelDAGToDAG::Select when it pattern-matches this LVXISD::CALL
  // node -- see the TODO already there.
  Chain = DAG.getNode(LVXISD::CALL, DL, DAG.getVTList(MVT::Other, MVT::Glue),
                      Ops);
  Glue = Chain.getValue(1);

  Chain = DAG.getCALLSEQ_END(Chain, NumBytes, 0, Glue, DL);
  Glue = Chain.getValue(1);

  // ---- Analyze and reassemble the return value(s), mirroring
  // LowerFormalArguments' reassembly logic exactly (CC_LVXRet has no
  // CCCustom straddle splitting, so this side stays one CCValAssign per
  // Ins[i] -- no grouping/BUILD_PAIR/BUILD_VECTOR needed here, unlike
  // the CC_LVX argument side above). ----
  if (!Ins.empty()) {
    SmallVector<CCValAssign, 8> RVLocs;
    CCState RetCCInfo(CallConv, IsVarArg, MF, RVLocs, *DAG.getContext());
    RetCCInfo.AnalyzeCallResult(Ins, CC_LVXRet);

    for (const CCValAssign &VA : RVLocs) {
      assert(VA.isRegLoc() &&
             "Return values must be in registers per CC_LVXRet");
      SDValue RetVal =
          DAG.getCopyFromReg(Chain, DL, VA.getLocReg(), VA.getLocVT(), Glue);
      Chain = RetVal.getValue(1);
      Glue = RetVal.getValue(2);
      // Out of the slot and back into the value's own type, exactly as the
      // argument side does. CC_LVXRet promotes a narrow return the same way
      // CC_LVX promotes a narrow argument, so handing the caller the raw
      // 64-bit slot is a type mismatch -- "LowerCall emitted a value with
      // the wrong type" on the first _Float16-returning call.
      if (VA.getValVT() != VA.getLocVT())
        RetVal = truncateFromSlot(DAG, DL, RetVal, VA.getValVT());
      InVals.push_back(RetVal);
    }
  }

  return Chain;
}
