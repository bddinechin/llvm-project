//===-- LVXInstrInfo.cpp - LVX Instruction Information -----------*- C++ -*-===//
//
// This file contains the LVX implementation of the TargetInstrInfo class.
//
//===----------------------------------------------------------------------===//

#include "LVXInstrInfo.h"
#include "LVXSubtarget.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/Support/MathExtras.h"

#define GET_INSTRINFO_CTOR_DTOR
#include "LVXGenInstrInfo.inc"

using namespace llvm;

// LVXGenInstrInfo's real constructor (confirmed via build error against
// the generated .inc, not guessed) is:
//   LVXGenInstrInfo(const TargetSubtargetInfo &STI,
//                   const TargetRegisterInfo &TRI,
//                   unsigned CFSetupOpcode, unsigned CFDestroyOpcode,
//                   unsigned CatchRetOpcode, unsigned ReturnOpcode)
// CFSetupOpcode/CFDestroyOpcode are LVX::ADJCALLSTACKDOWN/UP (Phase 5,
// LVXInstrInfo.td) -- SelectionDAGISel needs real, selectable targets for
// the generic ISD::CALLSEQ_START/END nodes LowerCall emits around every
// call, even though LVXFrameLowering::eliminateCallFramePseudoInstr just
// erases them afterward (LVX's Outgoing Arguments region is sized once
// for the whole function, not adjusted per call site). LVX still has no
// catch-return instruction (no exception handling defined yet), so that
// one uses ~0u, the standard LLVM sentinel for "no such opcode". RET is a
// real opcode (LVX::RET_RTS), so that one is passed through properly.
//
// RegisterInfo (our own member, not the subtarget's) is passed as the
// TargetRegisterInfo& argument: going through STI.getRegisterInfo() here
// would be circular, since that accessor returns
// &InstrInfo.getRegisterInfo() -- i.e. it depends on this very
// LVXInstrInfo object being fully constructed already.
//
// Note on initialization order: base classes always construct before
// derived-class members, so RegisterInfo (a member declared below) is
// technically not yet constructed when its address is passed into
// LVXGenInstrInfo's initializer here. This is safe in practice because
// (a) member sub-object storage is reserved as part of the object's
// layout before any constructor runs, so the address itself is valid;
// (b) TargetInstrInfo's constructor (per the upstream change that added
// this TRI-reference-storing behavior) only stores the reference for
// later use, it does not dereference it during construction; and
// (c) RegisterInfo is fully constructed immediately afterward, strictly
// before LVXInstrInfo is considered constructed or usable by any caller.
LVXInstrInfo::LVXInstrInfo(const LVXSubtarget &STI)
    : LVXGenInstrInfo(STI, RegisterInfo,
                      /*CFSetupOpcode=*/LVX::ADJCALLSTACKDOWN,
                      /*CFDestroyOpcode=*/LVX::ADJCALLSTACKUP,
                      /*CatchRetOpcode=*/~0u,
                      /*ReturnOpcode=*/LVX::RET_RTS),
      RegisterInfo() {}

// Emits one COPYD ("iord $rW = 0, $rZ", per lvx_Synthetic.yml) for a
// single 64-bit GPR-to-GPR move.
static void emitCopyD(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
                      const DebugLoc &DL, const TargetInstrInfo &TII,
                      MCRegister DestReg, MCRegister SrcReg, bool KillSrc) {
  BuildMI(MBB, MI, DL, TII.get(LVX::COPYD), DestReg)
      .addReg(SrcReg, getKillRegState(KillSrc));
}

// Emits one CATDQ to assemble an aligned 128-bit register pair directly
// from two arbitrary 64-bit source registers in a single instruction.
// Semantics, per the machine description ("result = ZX64(argument2) |
// (argument3 << 64)") and confirmed against opcodes/lvx-opc.c: the
// instruction is "catdq $rM = $rZ, $rY" and $rZ -- the FIRST source operand
// -- is the pair's low 64 bits, $rY the high.  The hand-written description
// this replaced had the two sources in the opposite order while assigning
// them the same encoding fields, so it built every pair with its halves
// swapped; generating the format from the machine description fixed it.
static void emitCatDQ(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
                      const DebugLoc &DL, const TargetInstrInfo &TII,
                      MCRegister DestPair, MCRegister SrcLo, MCRegister SrcHi,
                      bool KillSrc) {
  BuildMI(MBB, MI, DL, TII.get(LVX::CATDQ_QZWRR), DestPair)
      .addReg(SrcLo, getKillRegState(KillSrc))
      .addReg(SrcHi, getKillRegState(KillSrc));
}

void LVXInstrInfo::copyPhysReg(MachineBasicBlock &MBB,
                               MachineBasicBlock::iterator MI,
                               const DebugLoc &DL, Register DestReg,
                               Register SrcReg, bool KillSrc,
                               bool /*RenamableDest*/,
                               bool /*RenamableSrc*/) const {
  if (LVX::GPRRegClass.contains(DestReg, SrcReg)) {
    emitCopyD(MBB, MI, DL, *this, DestReg, SrcReg, KillSrc);
    return;
  }

  if (LVX::GPR128RegClass.contains(DestReg, SrcReg)) {
    // CATDQ assembles the whole pair from the source's two halves in
    // one instruction -- strictly better than two separate COPYDs, and
    // the same mechanism this move would need anyway if SrcReg's two
    // halves did not start out adjacent (the mis-aligned-argument case
    // the ABI doc describes), so it is used unconditionally here rather
    // than only as a special case.
    //
    // IMPORTANT, confirmed directly rather than inferred from naming:
    // sub_hi (SubRegIndex<64, 0>) is the architectural LOW 64 bits of
    // a pair (e.g. R0 in R0R1), and sub_lo (SubRegIndex<64, 64>) is the
    // architectural HIGH 64 bits (e.g. R1 in R0R1) -- the index names
    // reflect list position in each LVXRegPair's Subregs, not bit
    // significance. Naming local variables by their true architectural
    // role (SrcLowHalf/SrcHighHalf) rather than reusing the
    // sub_hi/sub_lo names avoids re-introducing this inversion here.
    MCRegister SrcLowHalf = RegisterInfo.getSubReg(SrcReg, sub_hi);
    MCRegister SrcHighHalf = RegisterInfo.getSubReg(SrcReg, sub_lo);
    emitCatDQ(MBB, MI, DL, *this, DestReg, SrcLowHalf, SrcHighHalf, KillSrc);
    return;
  }

  if (LVX::GPR256RegClass.contains(DestReg, SrcReg)) {
    // No single instruction catenates two 128-bit pairs into a 256-bit
    // quad (confirmed absent from lvx_Format.yml/lvx_Opcode.txt/
    // lvx_Synthetic.yml), so this decomposes one level further than
    // GPR128's case: walk the two 128-bit halves, and use one CATDQ
    // per half to assemble each one's two GPR quarters.
    //
    // Confirmed mapping (same backwards-from-naming pattern as
    // sub_hi/sub_lo above): sub_pair_hi (SubRegIndex<128, 0>) is the
    // architectural LOW 128 bits (e.g. R0R1 in R0R1R2R3), sub_pair_lo
    // (SubRegIndex<128, 128>) is the architectural HIGH 128 bits (e.g.
    // R2R3). Local variables are named by true architectural role
    // throughout, not by reusing the index names, to avoid
    // re-introducing the same inversion bug fixed above.
    MCRegister SrcLowPair = RegisterInfo.getSubReg(SrcReg, sub_pair_hi);
    MCRegister SrcHighPair = RegisterInfo.getSubReg(SrcReg, sub_pair_lo);
    MCRegister DestLowPair = RegisterInfo.getSubReg(DestReg, sub_pair_hi);
    MCRegister DestHighPair = RegisterInfo.getSubReg(DestReg, sub_pair_lo);

    MCRegister SrcLowPairLow = RegisterInfo.getSubReg(SrcLowPair, sub_hi);
    MCRegister SrcLowPairHigh = RegisterInfo.getSubReg(SrcLowPair, sub_lo);
    emitCatDQ(MBB, MI, DL, *this, DestLowPair, SrcLowPairLow, SrcLowPairHigh,
             KillSrc);

    MCRegister SrcHighPairLow =
        RegisterInfo.getSubReg(SrcHighPair, sub_hi);
    MCRegister SrcHighPairHigh =
        RegisterInfo.getSubReg(SrcHighPair, sub_lo);
    emitCatDQ(MBB, MI, DL, *this, DestHighPair, SrcHighPairLow,
             SrcHighPairHigh, KillSrc);
    return;
  }

  // A copy out of a wider register: "$r1 = COPY $r8r9". The register
  // coalescer forms these when it folds a sub-register copy whose source it
  // has since given a physical super-register, and the subregister index is
  // gone by then -- which is safe, because a bare COPY can only ever have
  // meant the LOW part: anything else needs an index to say which part, so
  // LLVM never drops one. Taking the low subregister is therefore a reading
  // of the COPY, not a guess about it.
  //
  // Low is sub_hi and sub_pair_hi, the indices at bit offset 0, for the
  // reason spelled out above: the index names follow list position in
  // Subregs, not bit significance.
  auto CopyLowPart = [&](unsigned Idx) {
    MCRegister Part = RegisterInfo.getSubReg(SrcReg, Idx);
    copyPhysReg(MBB, MI, DL, DestReg, Part, KillSrc);
  };
  if (LVX::GPRRegClass.contains(DestReg)) {
    if (LVX::GPR128RegClass.contains(SrcReg))
      return CopyLowPart(sub_hi);
    if (LVX::GPR256RegClass.contains(SrcReg))
      return CopyLowPart(sub_pair_hi);
  }
  if (LVX::GPR128RegClass.contains(DestReg) &&
      LVX::GPR256RegClass.contains(SrcReg))
    return CopyLowPart(sub_pair_hi);

  // And into a wider one: "$r0r1 = COPY $r0", the same fold on the other
  // side -- a narrow value written into the low part of a wide register
  // whose remaining bits the COPY leaves alone (the MIR marks the
  // destination undef for exactly that reason).
  auto CopyIntoLowPart = [&](unsigned Idx) {
    MCRegister Part = RegisterInfo.getSubReg(DestReg, Idx);
    copyPhysReg(MBB, MI, DL, Part, SrcReg, KillSrc);
  };
  if (LVX::GPRRegClass.contains(SrcReg)) {
    if (LVX::GPR128RegClass.contains(DestReg))
      return CopyIntoLowPart(sub_hi);
    if (LVX::GPR256RegClass.contains(DestReg))
      return CopyIntoLowPart(sub_pair_hi);
  }
  if (LVX::GPR128RegClass.contains(SrcReg) &&
      LVX::GPR256RegClass.contains(DestReg))
    return CopyIntoLowPart(sub_pair_hi);

  // Naming the registers: which pair it was is the whole content of this
  // failure, and an unreachable prints none of it.
  report_fatal_error("LVX copyPhysReg: no copy for " +
                     Twine(RegisterInfo.getName(DestReg)) + " = " +
                     Twine(RegisterInfo.getName(SrcReg)));
}

// Store/load operand shapes (LVXInstrInfo.td):
// Store/load operand shapes, generated from the machine description into
// LVXInstrEncodings.td, in the order the assembly syntax writes them:
//   SD_SSBO: (outs),           (ins simm10:$off, GPR:$rZ, GPR:$rT)
//   SQ_SQBO: (outs),           (ins simm10:$off, GPR:$rZ, GPR128:$rU)
//   SO_SOBO: (outs),           (ins simm10:$off, GPR:$rZ, GPR256:$rV)
//   LD_LSBO: (outs GPR:$rW),   (ins simm10:$off, GPR:$rZ, variant:$variant)
//   LQ_LQBO: (outs GPR128:$rM),(ins simm10:$off, GPR:$rZ, variant:$variant)
//   LO_LOBO: (outs GPR256:$rN),(ins simm10:$off, GPR:$rZ, variant:$variant)
// The offset operand always immediately precedes the base-register operand --
// opposite of Lanai's ADD_I_LO-derived layout -- which matters in
// LVXRegisterInfo::eliminateFrameIndex, where the offset is located relative
// to the frame-index operand it replaces.
void LVXInstrInfo::storeRegToStackSlot(MachineBasicBlock &MBB,
                                       MachineBasicBlock::iterator MI,
                                       Register SrcReg, bool isKill,
                                       int FrameIndex,
                                       const TargetRegisterClass *RC,
                                       Register /*VReg*/,
                                       MachineInstr::MIFlag Flags) const {
  DebugLoc DL;
  if (MI != MBB.end())
    DL = MI->getDebugLoc();

// A spill or reload is chosen by the value's SIZE, not by the identity of its
// register class: GPR128 and GPR128V are the same registers under two names
// (the vector one holds the vector value types), so comparing class pointers
// left every 128-bit VECTOR spill falling through to the unreachable. Nothing
// on lvx-1 could reach it -- there are no packed instructions there, so no
// vector value ever needs spilling -- which is why an lvx_2 build was the
// first thing to hit it.
  unsigned Opc;
  switch (RegisterInfo.getSpillSize(*RC)) {
  case 8:
    Opc = LVX::SD_SSBO;
    break;
  case 16:
    Opc = LVX::SQ_SQBO;
    break;
  case 32:
    Opc = LVX::SO_SOBO;
    break;
  default:
    llvm_unreachable("Unsupported register class size in storeRegToStackSlot");
  }

  BuildMI(MBB, MI, DL, get(Opc))
      .addImm(0) // off
      .addFrameIndex(FrameIndex)
      .addReg(SrcReg, getKillRegState(isKill))
      .setMIFlags(Flags);
}

void LVXInstrInfo::loadRegFromStackSlot(MachineBasicBlock &MBB,
                                        MachineBasicBlock::iterator MI,
                                        Register DestReg, int FrameIndex,
                                        const TargetRegisterClass *RC,
                                        Register /*VReg*/, unsigned /*SubReg*/,
                                        MachineInstr::MIFlag Flags) const {
  DebugLoc DL;
  if (MI != MBB.end())
    DL = MI->getDebugLoc();

  // By size, for the same reason as the store above.
  unsigned Opc;
  switch (RegisterInfo.getSpillSize(*RC)) {
  case 8:
    Opc = LVX::LD_LSBO;
    break;
  case 16:
    Opc = LVX::LQ_LQBO;
    break;
  case 32:
    Opc = LVX::LO_LOBO;
    break;
  default:
    llvm_unreachable("Unsupported register class size in loadRegFromStackSlot");
  }

  BuildMI(MBB, MI, DL, get(Opc), DestReg)
      .addImm(0) // off
      .addFrameIndex(FrameIndex)
      .addImm(0) // variant = 0 (cached, non-speculative)
      .setMIFlags(Flags);
}

//===----------------------------------------------------------------------===//
// Branch analysis
//===----------------------------------------------------------------------===//

// Is this one of the conditional branches, in any width?
static bool isCondBranchOpcode(unsigned Opc) {
  switch (Opc) {
  case LVX::CB_CB:
  case LVX::CBX_CB_X:
  case LVX::CCB_CCB:
  case LVX::CCBX_CCB_X:
    return true;
  default:
    return false;
  }
}

// ... and one of the unconditional ones?
static bool isUncondBranchOpcode(unsigned Opc) {
  return Opc == LVX::GOTO_UB || Opc == LVX::GOTOX_UB_X;
}

// Is this a two-register compare-and-branch (ccb) rather than a test of one
// register against zero (cb)? They differ in operand count, so the condition
// vector's length depends on it.
static bool isCompareBranchOpcode(unsigned Opc) {
  return Opc == LVX::CCB_CCB || Opc == LVX::CCBX_CCB_X;
}

MachineBasicBlock *
LVXInstrInfo::getBranchDestBlock(const MachineInstr &MI) const {
  // The target is always the last operand of an LVX branch: "goto T",
  // "cb.<cond> $rZ ? T", "ccb.<cmp> $rZ, $rY ? T".
  assert(MI.getDesc().isBranch() && "not a branch");
  return MI.getOperand(MI.getNumExplicitOperands() - 1).getMBB();
}

bool LVXInstrInfo::analyzeBranch(MachineBasicBlock &MBB,
                                 MachineBasicBlock *&TBB,
                                 MachineBasicBlock *&FBB,
                                 SmallVectorImpl<MachineOperand> &Cond,
                                 bool AllowModify) const {
  TBB = FBB = nullptr;
  Cond.clear();

  MachineBasicBlock::iterator I = MBB.getLastNonDebugInstr();
  if (I == MBB.end() || !isUnpredicatedTerminator(*I))
    return false;

  // Walk back over the block's terminators, newest first.
  MachineBasicBlock::iterator FirstTerm = I;
  while (FirstTerm != MBB.begin()) {
    auto Prev = std::prev(FirstTerm);
    if (!isUnpredicatedTerminator(*Prev))
      break;
    FirstTerm = Prev;
  }

  SmallVector<MachineInstr *, 4> Terminators;
  for (auto T = FirstTerm; T != MBB.end(); ++T)
    if (!T->isDebugInstr())
      Terminators.push_back(&*T);

  // Anything that is not a plain branch (a return, an indirect branch) means
  // this block's control flow cannot be rewritten.
  for (MachineInstr *T : Terminators)
    if (!isCondBranchOpcode(T->getOpcode()) &&
        !isUncondBranchOpcode(T->getOpcode()))
      return true;

  // Delete anything after the first unconditional branch: it is unreachable,
  // and leaving it would make the terminator sequence unanalyzable.
  if (AllowModify) {
    while (Terminators.size() > 1 &&
           isUncondBranchOpcode(Terminators[Terminators.size() - 2]
                                    ->getOpcode())) {
      Terminators.back()->eraseFromParent();
      Terminators.pop_back();
    }
  }

  if (Terminators.size() > 2)
    return true;

  auto setCondition = [&Cond](MachineInstr *Branch) {
    Cond.push_back(MachineOperand::CreateImm(Branch->getOpcode()));
    Cond.push_back(Branch->getOperand(0));   // the bcucond/ccbcomp code
    Cond.push_back(Branch->getOperand(1));   // $rZ
    if (isCompareBranchOpcode(Branch->getOpcode()))
      Cond.push_back(Branch->getOperand(2)); // $rY
  };

  if (Terminators.size() == 1) {
    MachineInstr *Only = Terminators[0];
    if (isUncondBranchOpcode(Only->getOpcode())) {
      TBB = getBranchDestBlock(*Only);       // fall-through is unreachable
      return false;
    }
    TBB = getBranchDestBlock(*Only);         // conditional, falls through
    setCondition(Only);
    return false;
  }

  // Conditional followed by unconditional.
  MachineInstr *Conditional = Terminators[0];
  MachineInstr *Unconditional = Terminators[1];
  if (!isCondBranchOpcode(Conditional->getOpcode()) ||
      !isUncondBranchOpcode(Unconditional->getOpcode()))
    return true;

  TBB = getBranchDestBlock(*Conditional);
  FBB = getBranchDestBlock(*Unconditional);
  setCondition(Conditional);
  return false;
}

unsigned LVXInstrInfo::removeBranch(MachineBasicBlock &MBB,
                                    int *BytesRemoved) const {
  if (BytesRemoved)
    *BytesRemoved = 0;

  unsigned Removed = 0;
  MachineBasicBlock::iterator I = MBB.end();
  while (I != MBB.begin()) {
    --I;
    if (I->isDebugInstr())
      continue;
    if (!isCondBranchOpcode(I->getOpcode()) &&
        !isUncondBranchOpcode(I->getOpcode()))
      break;
    if (BytesRemoved)
      *BytesRemoved += getInstSizeInBytes(*I);
    I = MBB.erase(I);
    ++Removed;
  }
  return Removed;
}

unsigned LVXInstrInfo::insertBranch(MachineBasicBlock &MBB,
                                    MachineBasicBlock *TBB,
                                    MachineBasicBlock *FBB,
                                    ArrayRef<MachineOperand> Cond,
                                    const DebugLoc &DL, int *BytesAdded) const {
  assert(TBB && "insertBranch needs at least one destination");
  assert((Cond.size() == 0 || Cond.size() == 3 || Cond.size() == 4) &&
         "LVX branch conditions are (opcode, code, rZ[, rY])");
  if (BytesAdded)
    *BytesAdded = 0;

  auto add = [&](MachineInstr *MI) {
    if (BytesAdded)
      *BytesAdded += getInstSizeInBytes(*MI);
  };

  if (Cond.empty()) {
    assert(!FBB && "an unconditional branch cannot have two destinations");
    add(BuildMI(&MBB, DL, get(LVX::GOTO_UB)).addMBB(TBB));
    return 1;
  }

  // Conditional branch; the target is always last, matching the generated
  // formats' operand order.
  MachineInstrBuilder MIB = BuildMI(&MBB, DL, get(Cond[0].getImm()));
  for (unsigned i = 1, e = Cond.size(); i != e; ++i)
    MIB.add(Cond[i]);
  MIB.addMBB(TBB);
  add(MIB);

  if (!FBB)
    return 1;

  add(BuildMI(&MBB, DL, get(LVX::GOTO_UB)).addMBB(FBB));
  return 2;
}

bool LVXInstrInfo::reverseBranchCondition(
    SmallVectorImpl<MachineOperand> &Cond) const {
  assert((Cond.size() == 3 || Cond.size() == 4) && "malformed LVX condition");
  // Both condition encodings pair each relation with its negation in adjacent
  // codes -- bcucond has dltz/dgez, dlez/dgtz, deqz/dnez, odd/even and the
  // same four again for the word-width tests; ccbcomp has dlt/dge, dltu/dgeu,
  // deq/dne, dany/dnone and likewise. So negating a condition is flipping its
  // low bit, for either kind. (Checked against every member of both modifiers
  // in LVXModifiers.h.)
  Cond[1].setImm(Cond[1].getImm() ^ 1);
  return false;
}

unsigned LVXInstrInfo::getInstSizeInBytes(const MachineInstr &MI) const {
  // A bundle is as wide as the syllables in it. Nothing measures code size
  // after LVXBundler runs -- branch relaxation is already done by then -- but
  // a BUNDLE is a pseudo, so without this it would measure as nothing.
  if (MI.isBundle()) {
    const MachineBasicBlock &MBB = *MI.getParent();
    unsigned Size = 0;
    for (auto I = std::next(MI.getIterator());
         I != MBB.instr_end() && I->isInsideBundle(); ++I)
      Size += getInstSizeInBytes(*I);
    return Size;
  }
  if (MI.isPseudo() || MI.isMetaInstruction())
    return 0;
  // Every real LVX instruction carries its width: 4 bytes for a single
  // syllable, 8 and 12 for the widened forms.
  return MI.getDesc().getSize();
}

bool LVXInstrInfo::isBranchOffsetInRange(unsigned BranchOpc,
                                         int64_t BrOffset) const {
  // Every branch displacement is a signed field counting instruction words,
  // so the reach in bytes is two bits wider than the field.
  unsigned Bits;
  switch (BranchOpc) {
  case LVX::CCB_CCB:     Bits = 11; break;  // pcrel11s2
  case LVX::CB_CB:       Bits = 17; break;  // pcrel17s2
  case LVX::GOTO_UB:
  case LVX::CALL_UB:     Bits = 27; break;  // pcrel27s2
  case LVX::CCBX_CCB_X:  Bits = 38; break;  // pcrel38s2
  case LVX::CBX_CB_X:    Bits = 44; break;  // pcrel44s2
  case LVX::GOTOX_UB_X:
  case LVX::CALLX_UB_X:  Bits = 54; break;  // pcrel54s2
  default:
    llvm_unreachable("not a PC-relative LVX branch");
  }
  return isIntN(Bits + 2, BrOffset);
}

// The widened-immediate chains, generated from the machine description: one
// row per encoding of an instruction that has more than one, narrowest first,
// as (narrow opcode, this form's opcode, immediate bits).
namespace {
struct ImmediateForm {
  unsigned Narrow;
  unsigned Form;
  unsigned Bits;
};
} // namespace

static const ImmediateForm ImmediateForms[] = {
#define LVX_IMMEDIATE_FORM(Narrow, Form, Bits) {LVX::Narrow, LVX::Form, Bits},
#include "LVXImmediateExtensions.inc"
#undef LVX_IMMEDIATE_FORM
};

unsigned LVXInstrInfo::getFormForImmediate(unsigned Opc, int64_t Imm) {
  // Accept any form of an instruction, not just the narrow one: a caller that
  // is re-deciding the width of an instruction it did not select itself -- as
  // eliminateFrameIndex does -- should not have to know which form it is
  // looking at. Every row names its chain's narrow opcode, so one pass over
  // the table canonicalizes.
  unsigned NarrowOpc = Opc;
  for (const ImmediateForm &F : ImmediateForms)
    if (F.Form == Opc) {
      NarrowOpc = F.Narrow;
      break;
    }

  // The rows of one chain are contiguous and ordered narrowest-first, so the
  // first match is the shortest encoding that holds Imm.
  bool HasChain = false;
  for (const ImmediateForm &F : ImmediateForms) {
    if (F.Narrow != NarrowOpc)
      continue;
    HasChain = true;
    if (isIntN(F.Bits, Imm))
      return F.Form;
  }
  // Either nothing in the chain was wide enough, or the instruction has no
  // widened forms at all. Both mean the same thing to a caller: this
  // instruction cannot hold Imm, so materialize it some other way. Returning
  // Opc for the second case would be a trap -- it reads as success and would
  // leave an out-of-range immediate in the instruction.
  (void)HasChain;
  return 0;
}

void LVXInstrInfo::loadImmediate(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator MI,
                                 const DebugLoc &DL, Register DestReg,
                                 int64_t Imm) const {
  unsigned Opc = getFormForImmediate(LVX::MAKED_DWI, Imm);
  BuildMI(MBB, MI, DL, get(Opc), DestReg).addImm(Imm);
}

//===----------------------------------------------------------------------===//
// Latencies
//===----------------------------------------------------------------------===//

namespace {
namespace LVXLatency {
#include "LVXLatency.inc"
} // namespace LVXLatency
} // namespace

// The cycle MI writes its out operand Idx in, under MI's own `variant`
// modifier where it has one (an uncached load writes at SR, a cached one at
// CR). None for an implicit def or an opcode with no row.
static std::optional<unsigned> writeCycleOf(const MachineInstr &MI,
                                            unsigned Idx) {
  const LVXLatency::Timing *T = LVXLatency::timingOf(MI.getOpcode());
  if (!T || Idx >= T->NumOuts)
    return std::nullopt;
  unsigned Variant = 0;
  if (T->VariantOp >= 0) {
    const MachineOperand &V = MI.getOperand(T->VariantOp);
    if (V.isImm())
      Variant = V.getImm();
  }
  unsigned C = LVXLatency::writeCycle(*T, Idx, Variant);
  if (C == LVXLatency::kNone)
    return std::nullopt;
  return C;
}

// The cycle MI reads its in operand Idx in. None for an implicit use, a
// non-register operand or an opcode with no row.
static std::optional<unsigned> readCycleOf(const MachineInstr &MI,
                                           unsigned Idx) {
  const LVXLatency::Timing *T = LVXLatency::timingOf(MI.getOpcode());
  if (!T || Idx < T->NumOuts || Idx >= T->NumOperands)
    return std::nullopt;
  unsigned C = T->Cycle[Idx];
  if (C == LVXLatency::kNone)
    return std::nullopt;
  return C;
}

std::optional<unsigned> LVXInstrInfo::getOperandLatency(
    const InstrItineraryData *ItinData, const MachineInstr &DefMI,
    unsigned DefIdx, const MachineInstr &UseMI, unsigned UseIdx) const {
  std::optional<unsigned> W = writeCycleOf(DefMI, DefIdx);
  if (!W)
    return TargetInstrInfo::getOperandLatency(ItinData, DefMI, DefIdx, UseMI,
                                              UseIdx);
  // A use the table does not time (a pseudo, an implicit use, a hand-written
  // def) is taken to read in RR, which is where every timed GPR read is
  // except a tied accumulator's.
  unsigned R = readCycleOf(UseMI, UseIdx).value_or(LVXLatency::StageRR);
  // A bundle's reads all see the values from before it, so a true dependence
  // is never less than one bundle, whatever the stages say.
  return std::max<int>(1, int(*W) - int(R));
}

unsigned LVXInstrInfo::getInstrLatency(const InstrItineraryData *ItinData,
                                       const MachineInstr &MI,
                                       unsigned *PredCost) const {
  const LVXLatency::Timing *T = LVXLatency::timingOf(MI.getOpcode());
  if (!T)
    return TargetInstrInfo::getInstrLatency(ItinData, MI, PredCost);
  // The latest result, against the RR read of a consumer: what the scheduler
  // uses when it has no particular use to ask about.
  unsigned Lat = 1;
  for (unsigned I = 0; I < T->NumOuts; ++I)
    if (std::optional<unsigned> W = writeCycleOf(MI, I))
      Lat = std::max<unsigned>(Lat, *W > LVXLatency::StageRR
                                        ? *W - LVXLatency::StageRR
                                        : 1);
  return Lat;
}

//===----------------------------------------------------------------------===//
// Software pipelining
//===----------------------------------------------------------------------===//

namespace {
// The loop is closed by one compare-and-branch: cb.<cond> $rZ or
// ccb.<cmp> $rZ, $rY. Its condition, as analyzeBranch gives it, is
// {opcode, condition code, $rZ[, $rY]}, normalized here to "exit the loop".
//
// For the modulo-variable-expansion expander (-pipeliner-mve-cg), which
// unrolls the kernel instead of rotating registers through copies -- a copy is
// a read, and reading a load still in flight stalls an in-order LVX -- the
// tested register must also be a counter: C = ADDD P, imm with
// P = PHI(Init, C), the branch testing C (and, for ccb, something defined
// outside the loop). That is what lets the remaining trip count be tested
// ahead of time, by cloning the update.
class LVXPipelinerLoopInfo : public TargetInstrInfo::PipelinerLoopInfo {
  MachineFunction *MF;
  const TargetInstrInfo *TII;
  MachineRegisterInfo &MRI;
  const MachineInstr *LHS;
  const MachineInstr *RHS;
  SmallVector<MachineOperand, 4> Cond; // exit condition
  // MVE: the counter update, the index of the tested operand in Cond (2 or
  // 3), and the counter's initial value. Update is null when the loop does
  // not have the counter shape.
  MachineInstr *Update = nullptr;
  unsigned CounterIdx = 0;
  Register Init;

public:
  LVXPipelinerLoopInfo(MachineFunction *MF, const MachineInstr *LHS,
                       const MachineInstr *RHS,
                       const SmallVectorImpl<MachineOperand> &Cond,
                       MachineInstr *Update, unsigned CounterIdx, Register Init)
      : MF(MF), TII(MF->getSubtarget().getInstrInfo()), MRI(MF->getRegInfo()),
        LHS(LHS), RHS(RHS), Cond(Cond.begin(), Cond.end()), Update(Update),
        CounterIdx(CounterIdx), Init(Init) {}

  bool shouldIgnoreForPipelining(const MachineInstr *MI) const override {
    return (LHS && MI == LHS) || (RHS && MI == RHS);
  }

  std::optional<bool> createTripCountGreaterCondition(
      int TC, MachineBasicBlock &MBB,
      SmallVectorImpl<MachineOperand> &CondParam) override {
    CondParam = Cond;
    return {};
  }

  void setPreheader(MachineBasicBlock *NewPreheader) override {}
  void adjustTripCount(int TripCountAdjust) override {}

  bool isMVEExpanderSupported() override { return Update != nullptr; }

  void createRemainingIterationsGreaterCondition(
      int TC, MachineBasicBlock &MBB, SmallVectorImpl<MachineOperand> &CondOut,
      DenseMap<MachineInstr *, MachineInstr *> &LastStage0Insts) override;

private:
  // Materialize the exit test on Counter as a 0/1 register.
  Register emitExitTest(MachineBasicBlock &MBB, Register Counter) const;
  // Counter after one more update.
  Register emitUpdate(MachineBasicBlock &MBB, Register Counter) const;
};
} // namespace

Register LVXPipelinerLoopInfo::emitUpdate(MachineBasicBlock &MBB,
                                          Register Counter) const {
  MachineInstr *NewMI = MF->CloneMachineInstr(Update);
  Register Def = MRI.createVirtualRegister(&LVX::GPRRegClass);
  NewMI->getOperand(0).setReg(Def);
  NewMI->getOperand(1).setReg(Counter);
  MBB.insert(MBB.end(), NewMI);
  return Def;
}

Register LVXPipelinerLoopInfo::emitExitTest(MachineBasicBlock &MBB,
                                            Register Counter) const {
  DebugLoc DL = Update->getDebugLoc();
  Register Def = MRI.createVirtualRegister(&LVX::GPRRegClass);
  unsigned Opc = Cond[0].getImm();
  unsigned Code = Cond[1].getImm();
  bool Word = Code & 8;
  if (Opc == LVX::CCB_CCB || Opc == LVX::CCBX_CCB_X) {
    // ccbcomp's low three bits are intcomp's 0..7; bit 3 is the word form.
    Register Z = CounterIdx == 2 ? Counter : Cond[2].getReg();
    Register Y = CounterIdx == 3 ? Counter : Cond[3].getReg();
    BuildMI(MBB, MBB.end(), DL,
            TII->get(Word ? LVX::COMPW_WCWRR : LVX::COMPD_DCWRR), Def)
        .addReg(Z).addReg(Y).addImm(Code & 7);
    return Def;
  }
  // bcucond against zero: ltz gez lez gtz eqz nez odd even.
  static const int64_t IntComp[8] = {0 /*lt*/, 1 /*ge*/, 8 /*le*/, 9 /*gt*/,
                                     4 /*eq*/, 5 /*ne*/, 6 /*any*/, 7 /*none*/};
  int64_t Imm = (Code & 7) >= 6 ? 1 : 0;
  // odd/even are 64-bit tests of the low bit, whatever "Word" would say.
  bool UseWord = Word && (Code & 7) < 6;
  BuildMI(MBB, MBB.end(), DL,
          TII->get(UseWord ? LVX::COMPW_WCWRR_W : LVX::COMPD_DCWRR_W), Def)
      .addReg(Counter).addImm(Imm).addImm(IntComp[Code & 7]);
  return Def;
}

// Branch to "greater" iff none of the next TC+1 exit tests holds: the test
// of the counter value the last stage-0 iteration compared (or, ahead of the
// prologue, the first value the loop will compare), then of TC more updates.
void LVXPipelinerLoopInfo::createRemainingIterationsGreaterCondition(
    int TC, MachineBasicBlock &MBB, SmallVectorImpl<MachineOperand> &CondOut,
    DenseMap<MachineInstr *, MachineInstr *> &LastStage0Insts) {
  Register Counter;
  if (LastStage0Insts.empty())
    Counter = emitUpdate(MBB, Init);
  else
    Counter = LastStage0Insts[Update]->getOperand(0).getReg();

  Register Acc;
  for (int I = 0; I <= TC; ++I) {
    Register T = emitExitTest(MBB, Counter);
    if (Acc) {
      Register NewAcc = MRI.createVirtualRegister(&LVX::GPRRegClass);
      BuildMI(MBB, MBB.end(), Update->getDebugLoc(),
              TII->get(LVX::IORD_DWRR0), NewAcc)
          .addReg(Acc).addReg(T);
      Acc = NewAcc;
    } else {
      Acc = T;
    }
    if (I != TC)
      Counter = emitUpdate(MBB, Counter);
  }

  // "cb.deqz Acc": no exit among them.
  CondOut.clear();
  CondOut.push_back(MachineOperand::CreateImm(LVX::CB_CB));
  CondOut.push_back(MachineOperand::CreateImm(4 /*deqz*/));
  CondOut.push_back(MachineOperand::CreateReg(Acc, false));
}

std::unique_ptr<TargetInstrInfo::PipelinerLoopInfo>
LVXInstrInfo::analyzeLoopForPipelining(MachineBasicBlock *LoopBB) const {
  MachineBasicBlock *TBB = nullptr, *FBB = nullptr;
  SmallVector<MachineOperand, 4> Cond;
  if (analyzeBranch(*LoopBB, TBB, FBB, Cond, /*AllowModify=*/false))
    return nullptr;
  if (FBB == nullptr || (TBB == LoopBB && FBB == LoopBB))
    return nullptr;
  if (TBB == LoopBB)
    reverseBranchCondition(Cond);

  MachineFunction *MF = LoopBB->getParent();
  const MachineRegisterInfo &MRI = MF->getRegInfo();
  auto FindRegDef = [&MRI](const MachineOperand &Op) -> MachineInstr * {
    if (!Op.isReg() || !Op.getReg().isVirtual())
      return nullptr;
    return MRI.getVRegDef(Op.getReg());
  };
  MachineInstr *LHS = FindRegDef(Cond[2]);
  MachineInstr *RHS = Cond.size() > 3 ? FindRegDef(Cond[3]) : nullptr;
  if ((LHS && LHS->isPHI()) || (RHS && RHS->isPHI()))
    return nullptr;

  // The counter shape, for MVE.
  MachineInstr *Update = nullptr;
  unsigned CounterIdx = 0;
  Register Init;
  auto IsCounter = [&](MachineInstr *Def, MachineInstr *Other) {
    if (!Def || Def->getParent() != LoopBB)
      return false;
    if (Other && Other->getParent() == LoopBB)
      return false;
    unsigned Opc = Def->getOpcode();
    if (Opc != LVX::ADDD_DWRI &&
        Opc != LVX::ADDD_DWRI_Y)
      return false;
    MachineInstr *Phi = FindRegDef(Def->getOperand(1));
    if (!Phi || !Phi->isPHI() || Phi->getParent() != LoopBB ||
        Phi->getNumOperands() != 5)
      return false;
    Register Back = Def->getOperand(0).getReg();
    for (unsigned I = 1; I < 5; I += 2) {
      if (Phi->getOperand(I + 1).getMBB() == LoopBB) {
        if (Phi->getOperand(I).getReg() != Back)
          return false;
      } else {
        Init = Phi->getOperand(I).getReg();
      }
    }
    // The update must be the only in-loop reader of the PHI.
    for (const MachineInstr &U : MRI.use_instructions(Phi->getOperand(0).getReg()))
      if (&U != Def)
        return false;
    return Init.isValid();
  };
  if (IsCounter(LHS, RHS)) {
    Update = LHS;
    CounterIdx = 2;
  } else if (IsCounter(RHS, LHS)) {
    Update = RHS;
    CounterIdx = 3;
  }

  return std::make_unique<LVXPipelinerLoopInfo>(MF, LHS, RHS, Cond, Update,
                                                CounterIdx, Init);
}

//===----------------------------------------------------------------------===//
// Memory disambiguation
//===----------------------------------------------------------------------===//

// The base operand of a base+offset access, or null. Only a plain load or a
// plain store with one memory operand qualifies: atomics both read and write,
// and an access without a memory operand has no width to compare.
static const MachineOperand *getBaseOffsetOperands(const MachineInstr &MI,
                                                   int64_t &Offset) {
  if (MI.mayLoad() == MI.mayStore() || !MI.hasOneMemOperand())
    return nullptr;
  unsigned OffIdx = MI.getDesc().getNumDefs();
  if (MI.getNumOperands() <= OffIdx + 1)
    return nullptr;
  const MachineOperand &Off = MI.getOperand(OffIdx);
  const MachineOperand &Base = MI.getOperand(OffIdx + 1);
  if (!Off.isImm() || !(Base.isReg() || Base.isFI()))
    return nullptr;
  Offset = Off.getImm();
  return &Base;
}

bool LVXInstrInfo::getMemOperandsWithOffsetWidth(
    const MachineInstr &MI, SmallVectorImpl<const MachineOperand *> &BaseOps,
    int64_t &Offset, bool &OffsetIsScalable, LocationSize &Width,
    const TargetRegisterInfo *TRI) const {
  const MachineOperand *Base = getBaseOffsetOperands(MI, Offset);
  if (!Base)
    return false;
  BaseOps.push_back(Base);
  OffsetIsScalable = false;
  Width = (*MI.memoperands_begin())->getSize();
  return true;
}

bool LVXInstrInfo::areMemAccessesTriviallyDisjoint(
    const MachineInstr &MIa, const MachineInstr &MIb) const {
  if (MIa.hasUnmodeledSideEffects() || MIb.hasUnmodeledSideEffects() ||
      MIa.hasOrderedMemoryRef() || MIb.hasOrderedMemoryRef())
    return false;
  int64_t OffA, OffB;
  const MachineOperand *BaseA = getBaseOffsetOperands(MIa, OffA);
  const MachineOperand *BaseB = getBaseOffsetOperands(MIb, OffB);
  if (!BaseA || !BaseB || !BaseA->isIdenticalTo(*BaseB))
    return false;
  LocationSize WA = (*MIa.memoperands_begin())->getSize();
  LocationSize WB = (*MIb.memoperands_begin())->getSize();
  if (!WA.hasValue() || !WB.hasValue() || WA.isScalable() || WB.isScalable())
    return false;
  int64_t Lo = std::min(OffA, OffB), Hi = std::max(OffA, OffB);
  int64_t LoWidth = OffA <= OffB ? (int64_t)WA.getValue() : (int64_t)WB.getValue();
  return Lo + LoWidth <= Hi;
}

bool LVXInstrInfo::getIncrementValue(const MachineInstr &MI, int &Value) const {
  unsigned Opc = MI.getOpcode();
  if (Opc != LVX::ADDD_DWRI && Opc != LVX::ADDD_DWRI_Y)
    return false;
  const MachineOperand &Imm = MI.getOperand(2);
  if (!Imm.isImm() || !isInt<32>(Imm.getImm()))
    return false;
  Value = Imm.getImm();
  return true;
}
