//===-- LVXInstrInfo.h - LVX Instruction Information -----------*- C++ -*-===//
//
// This file contains the LVX implementation of the TargetInstrInfo class.
// Modeled on LanaiInstrInfo.h (confirmed current in this checkout), trimmed
// to the constructor + getRegisterInfo for Phase 3; the optional overrides
// Lanai provides (analyzeBranch, optimizeCompareInstr, optimizeSelect,
// copyPhysReg, store/loadRegToStackSlot, expandPostRAPseudo, etc.) are not
// pure virtuals in TargetInstrInfo and are deferred to Phase 5 (frame
// lowering / register allocation support) since they aren't needed to get
// LVXISelLowering building and selecting basic patterns.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_LVX_LVXINSTRINFO_H
#define LLVM_LIB_TARGET_LVX_LVXINSTRINFO_H

#include "LVXRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"

// GET_INSTRINFO_ENUM (the LVX::RET_RTS / LVX::ADDD_DWRR0 / ... opcode enum) must be
// defined alongside GET_INSTRINFO_HEADER -- confirmed via the same
// independent-guarded-sections pattern found in LVXGenRegisterInfo.inc
// (see the comment in LVXRegisterInfo.h). LVXInstrInfo.cpp references
// LVX::RET_RTS directly, so this is needed for that translation unit too,
// since it includes this header first.
#define GET_INSTRINFO_ENUM
#define GET_INSTRINFO_HEADER
#include "LVXGenInstrInfo.inc"

namespace llvm {

class LVXSubtarget;

class LVXInstrInfo : public LVXGenInstrInfo {
  const LVXRegisterInfo RegisterInfo;

public:
  explicit LVXInstrInfo(const LVXSubtarget &STI);

  // TargetInstrInfo is a superset of MRegisterInfo; a client with an
  // instance of instruction info should always be able to get register
  // info too (through this method), per the same rationale as Lanai.
  const LVXRegisterInfo &getRegisterInfo() const { return RegisterInfo; }

  // Emits a single GPR-to-GPR move using COPYD (the synthetic
  // "iord $rW = 0, $rZ" instruction from lvx_Synthetic.yml). This is
  // invoked by standard LLVM machinery any time a physical-register
  // move needs lowering to a real instruction -- notably, by the
  // generic TargetOpcode::COPY produced when LowerFormalArguments'
  // RegInfo.addLiveIn() materializes an incoming argument register
  // into a virtual register, and by spilling/coalescing in general.
  // It is also the mechanism by which a GPR128/GPR256 argument value
  // assembled from a mis-aligned set of GPR pieces (per the ABI doc's
  // "some multi-register arguments may end up in mis-aligned register
  // tuples" rule) gets moved into a true aligned register tuple.
  void copyPhysReg(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
                   const DebugLoc &DL, Register DestReg, Register SrcReg,
                   bool KillSrc, bool RenamableDest = false,
                   bool RenamableSrc = false) const override;

  // Spill/reload GPR/GPR128/GPR256 values via SD/LD, SQ/LQ, SO/LO
  // respectively (Phase 5). The register class determines which of the
  // three instruction pairs is used, mirroring copyPhysReg's dispatch.
  void storeRegToStackSlot(MachineBasicBlock &MBB,
                           MachineBasicBlock::iterator MI, Register SrcReg,
                           bool isKill, int FrameIndex,
                           const TargetRegisterClass *RC, Register VReg,
                           MachineInstr::MIFlag Flags =
                               MachineInstr::NoFlags) const override;

  void loadRegFromStackSlot(MachineBasicBlock &MBB,
                            MachineBasicBlock::iterator MI, Register DestReg,
                            int FrameIndex, const TargetRegisterClass *RC,
                            Register VReg, unsigned SubReg = 0,
                            MachineInstr::MIFlag Flags =
                                MachineInstr::NoFlags) const override;

  // Emits the narrowest of maked/maked.x/maked.y that can materialize Imm
  // into DestReg. Every int64_t value fits the 64-bit form, so this never
  // fails.
  void loadImmediate(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
                     const DebugLoc &DL, Register DestReg,
                     int64_t Imm) const;

  //===--------------------------------------------------------------------===//
  // Branch analysis
  //
  // Without these, every conditional branch is followed by an unconditional
  // one to the fall-through block, because BranchFolding cannot see what the
  // terminators do and so cannot delete the redundant jump. They are also
  // what lets a branch be inverted, and what the relaxation pass below reads.
  //
  // The condition is represented as:
  //   Cond[0] = the branch opcode (CB_CB or CCB_CCB, and their widened forms)
  //   Cond[1] = the bcucond/ccbcomp modifier code
  //   Cond[2] = the tested register ($rZ)
  //   Cond[3] = the second compared register ($rY), CCB only
  //===--------------------------------------------------------------------===//

  bool analyzeBranch(MachineBasicBlock &MBB, MachineBasicBlock *&TBB,
                     MachineBasicBlock *&FBB,
                     SmallVectorImpl<MachineOperand> &Cond,
                     bool AllowModify) const override;

  unsigned removeBranch(MachineBasicBlock &MBB,
                        int *BytesRemoved = nullptr) const override;

  unsigned insertBranch(MachineBasicBlock &MBB, MachineBasicBlock *TBB,
                        MachineBasicBlock *FBB,
                        ArrayRef<MachineOperand> Cond, const DebugLoc &DL,
                        int *BytesAdded = nullptr) const override;

  bool
  reverseBranchCondition(SmallVectorImpl<MachineOperand> &Cond) const override;

  // The encoded size of an instruction. The widened forms are 8 and 12 bytes
  // where the base form is 4, so this cannot be a constant -- and the branch
  // relaxation pass depends on it being right.
  unsigned getInstSizeInBytes(const MachineInstr &MI) const override;

  // True when a branch of this opcode can reach BrOffset bytes away.
  bool isBranchOffsetInRange(unsigned BranchOpc,
                             int64_t BrOffset) const override;

  // The branch's target block, for any LVX branch that has one.
  MachineBasicBlock *getBranchDestBlock(const MachineInstr &MI) const override;

  // Latencies, from the generated LVXLatency.inc (Opcode@timing). The
  // itinerary in LVXSchedule.td carries the resources only: its classes are
  // one per Scheduling and do not partition by latency, so the cycles are a
  // per-opcode table and these read it. A true dependence costs w - r
  // bundles, at least one; an opcode the table has no row for (a pseudo, a
  // hand-written def) keeps the generic answer.
  // Memory disambiguation. An LVX access in the base+offset forms ("off[$rZ]",
  // every load and store but the indexed "$rY[$rZ]" ones) has its offset
  // immediate first among the inputs and the base right after it. Knowing
  // that is what lets the schedulers and the pipeliner prove two accesses to
  // the same base apart -- y[i] and y[i+1] -- instead of ordering every store
  // against every load.
  bool getMemOperandsWithOffsetWidth(
      const MachineInstr &MI, SmallVectorImpl<const MachineOperand *> &BaseOps,
      int64_t &Offset, bool &OffsetIsScalable, LocationSize &Width,
      const TargetRegisterInfo *TRI) const override;
  bool areMemAccessesTriviallyDisjoint(const MachineInstr &MIa,
                                       const MachineInstr &MIb) const override;
  // An add of an immediate, as the pipeliner looks for along a base
  // register's recurrence.
  bool getIncrementValue(const MachineInstr &MI, int &Value) const override;

  // Software pipelining (MachinePipeliner, -lvx-pipeliner): a single-block
  // loop closed by a compare-and-branch whose operands are not PHIs.
  std::unique_ptr<PipelinerLoopInfo>
  analyzeLoopForPipelining(MachineBasicBlock *LoopBB) const override;

  std::optional<unsigned> getOperandLatency(const InstrItineraryData *ItinData,
                                            const MachineInstr &DefMI,
                                            unsigned DefIdx,
                                            const MachineInstr &UseMI,
                                            unsigned UseIdx) const override;
  unsigned getInstrLatency(const InstrItineraryData *ItinData,
                           const MachineInstr &MI,
                           unsigned *PredCost = nullptr) const override;

  // The narrowest encoding of Opc's instruction that can hold Imm in its
  // immediate operand. Opc may be any form of that instruction, not just the
  // narrow one, so a caller re-deciding the width of an instruction it did
  // not select itself does not have to know which form it has.
  //
  // An LVX instruction with an immediate usually has widened forms that
  // spend an extra syllable or two on immediate bits and are otherwise the
  // same instruction with the same operands: "addd $rW = $rZ, imm" holds 10
  // bits in 4 bytes, 37 in 8, 64 in 12. Selecting one of those is a plain
  // opcode substitution, which is what lets a large stack offset stay a
  // single instruction instead of becoming maked + addd through a scratch
  // register. The chains come from LVXImmediateExtensions.inc, generated
  // from the machine description.
  //
  // Returns 0 when no encoding of NarrowOpc can hold Imm -- including when it
  // has no widened forms at all, so a caller can use the result as "this
  // instruction can take Imm directly" without a separate range check.
  static unsigned getFormForImmediate(unsigned Opc, int64_t Imm);
};

} // end namespace llvm

#endif // LLVM_LIB_TARGET_LVX_LVXINSTRINFO_H
