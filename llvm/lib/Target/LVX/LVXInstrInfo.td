//===-- LVXInstrInfo.td - LVX Instruction Selection -------*- tablegen -*-===//
//
// The hand-written half of the LVX target description: the SelectionDAG
// nodes, the call-frame pseudos, the processor model, and the instruction
// selection patterns.
//
// Everything that the machine description already states -- every
// instruction format, every opcode, every operand type, every bit of every
// encoding -- is GENERATED from lvx-mds by MDS/BE/LLVM and included below as
// LVXInstrFormats.td (operand types) and LVXInstrEncodings.td (format classes
// and instruction defs).  Do not add instruction defs here: add them to the
// ISA description in lvx-mds/lvx-family and regenerate.
//
// Generated instruction names are <INSTRUCTION>_<format>, with the execution
// unit stripped from the format -- ADDD_DWRR0 is "addd $rW = $rZ, $rY"
// (ALU_DWRR0), ADDD_DWRI is the 10-bit-immediate form, ADDD_DWRR0_S the
// 32-bit one and ADDD_DWRI_Y the 64-bit one.  The same mnemonic has several
// encodings, so the format is part of the name.
//
// Immediate extensions.  A widened instruction prefixes one or two extension
// syllables to the base one and spends them on immediate bits:
//
//   addd $rW = $rZ, imm10     ADDD_DWRI      32 bits, simm10
//   addd $rW = $rZ, imm32     ADDD_DWRR0_S   64 bits, simm32 in place of $rY
//   addd $rW = $rZ, imm64     ADDD_DWRI_Y    96 bits, wimm64 (+extend27)
//
// (The 37-bit .X forms were retired in lvx-mds 3b344c6: a value between 33
// and 43 bits now takes the three-syllable .Y.)
//
// The assembler spells all of them "addd" and picks by immediate magnitude,
// so the widened forms need no new mnemonic -- only a wider operand class.
//
//===----------------------------------------------------------------------===//

include "LVXRegisterInfo.td"
include "LVXInstrFormats.td"

//===----------------------------------------------------------------------===//
// LVX-specific SelectionDAG nodes
//
// Every target needs at least these custom nodes to implement call/return
// lowering: a CALL node (the actual call instruction, gluing the callee
// address and argument registers together) and a glued return node (so
// LowerReturn can tie the return values to the RET instruction).
// CALLSEQ_START/CALLSEQ_END are generic ISD nodes already declared in
// TargetSelectionDAG.td and need no LVX-specific wrapper. Modeled directly
// on Lanai's Call/RetGlue (confirmed current via LanaiInstrInfo.td in this
// checkout).
//===----------------------------------------------------------------------===//

def SDT_LVXCall : SDTypeProfile<0, -1, [SDTCisVT<0, i64>]>;
def LVXcall : SDNode<"LVXISD::CALL", SDT_LVXCall,
                     [SDNPHasChain, SDNPOptInGlue, SDNPOutGlue,
                      SDNPVariadic]>;

// RET_GLUE: return with glue. SDTNone with SDNPHasChain|SDNPOptInGlue|
// SDNPVariadic is the correct pattern (per RISC-V's riscv_ret_glue,
// MSP430's retflag, etc.) -- SDTNone means no additional type constraints
// on the variadic operands (the outgoing return-value register copies),
// not that the node takes zero operands. Our earlier attempt to use
// SDTypeProfile<0,-1,[]> instead was wrong: it generates an out-of-bounds
// type constraint table index in LVXGenSDNodeInfo.inc, causing a segfault
// in verifyTargetNode. The original SDTNone was always the right choice.
def LVXretglue : SDNode<"LVXISD::RET_GLUE", SDTNone,
                        [SDNPHasChain, SDNPOptInGlue, SDNPVariadic]>;

// f32 <-> raw GPR bits. LVX keeps f32 in the low 32 bits of a 64-bit GPR, so
// moving between an f32 value and the i64 argument/return slot that carries
// it is a pure reinterpretation -- the same register, no instruction.
//
// ISD::BITCAST cannot express it: bitcasting f32 to i64 is a size mismatch,
// and going via i32 does not work either because i32 is not a legal type here
// (only i64 is), so the legalizer lowers the i32 bitcast through MEMORY. That
// is not merely slow -- it silently dropped the conversion entirely, turning
// "fpext float to double" into a store/reload of the raw f32 bits with no
// FWIDENWD at all. These two nodes keep the reinterpretation in registers.
def SDT_LVXF32ToBits : SDTypeProfile<1, 1, [SDTCisVT<0, i64>, SDTCisVT<1, f32>]>;
def SDT_LVXBitsToF32 : SDTypeProfile<1, 1, [SDTCisVT<0, f32>, SDTCisVT<1, i64>]>;
def LVXf32tobits : SDNode<"LVXISD::F32_TO_BITS", SDT_LVXF32ToBits>;
def LVXbitstof32 : SDNode<"LVXISD::BITS_TO_F32", SDT_LVXBitsToF32>;

// The same pair for f16, needed for the same reason one step further down:
// i16 is no more a legal type here than i32 is, so a bitcast through it goes
// via memory.
def SDT_LVXF16ToBits : SDTypeProfile<1, 1, [SDTCisVT<0, i64>, SDTCisVT<1, f16>]>;
def SDT_LVXBitsToF16 : SDTypeProfile<1, 1, [SDTCisVT<0, f16>, SDTCisVT<1, i64>]>;
def LVXf16tobits : SDNode<"LVXISD::F16_TO_BITS", SDT_LVXF16ToBits>;
def LVXbitstof16 : SDNode<"LVXISD::BITS_TO_F16", SDT_LVXBitsToF16>;

// The 32-bit shifts, as nodes rather than patterns.
//
// Each means "the 32-bit shift, count taken modulo 32, result sign-extended to
// 64 bits" -- which is SLLW/SRLW/SRAW exactly, and which the promoted generic
// DAG cannot say: the promoted shift takes its count modulo 64, so a pattern
// over `(srl (and X, 0xffffffff), c)' answers differently for every count in
// [32, 63] and matches a genuine 64-bit shift of a masked value as well as the
// narrow one it was aimed at. LVXTargetLowering::ReplaceNodeResults builds
// these while the width is still known; RV64 does the same thing with
// RISCVISD::SLLW/SRLW/SRAW, for the same reason.
def SDT_LVXShiftW : SDTypeProfile<1, 2, [SDTCisVT<0, i64>, SDTCisVT<1, i64>,
                                         SDTCisVT<2, i64>]>;

// The 32-bit divide, likewise a node and for a sharper reason than the shifts:
// DIVMODW does not merely take its operands narrow, it ANSWERS DIFFERENTLY from
// the 64-bit divide on an input the 64-bit one handles fine. Instruction.yml
// spells it out -- for 0x80000000 / 0xFFFFFFFF the quotient is 0x80000000,
// the 32-bit wrap, where `sdiv i64 -2147483648, -1' is +2147483648. That is
// undefined in C but perfectly defined in IR, so a pattern over the promoted
// form -- (sdiv (sext_inreg X, i32), (sext_inreg Y, i32)) -> divmodw -- would
// miscompile valid input. Built during type legalization instead, where the
// operation is known to BE a 32-bit divide.
//
// TWO results, quotient and remainder, because the instruction computes both:
// the DAG CSEs two identical nodes into one, so an adjacent `a / b' and `a % b'
// still cost a single instruction, which is the sharing the i64 path gets from
// ISD::SDIVREM and would otherwise be lost here.
def SDT_LVXDivModW : SDTypeProfile<2, 2, [SDTCisVT<0, i64>, SDTCisVT<1, i64>,
                                          SDTCisVT<2, i64>, SDTCisVT<3, i64>]>;
def LVXdivmodw  : SDNode<"LVXISD::DIVMODW",  SDT_LVXDivModW>;
def LVXdivmoduw : SDNode<"LVXISD::DIVMODUW", SDT_LVXDivModW>;
def LVXsllw : SDNode<"LVXISD::SLLW", SDT_LVXShiftW>;
def LVXsrlw : SDNode<"LVXISD::SRLW", SDT_LVXShiftW>;
def LVXsraw : SDNode<"LVXISD::SRAW", SDT_LVXShiftW>;


//===----------------------------------------------------------------------===//
// Call-frame pseudo instructions
//
// Select targets for the generic ISD::CALLSEQ_START/CALLSEQ_END nodes
// LowerCall emits around every call. Unlike targets that adjust SP per
// call site, LVX's Outgoing Arguments region is sized once for the whole
// function (MFI.getMaxCallFrameSize(), baked into the frame by
// LVXFrameLowering's prologue/epilogue) — so these pseudos carry no real
// codegen effect; LVXFrameLowering::eliminateCallFramePseudoInstr just
// erases them post-selection. They still need to exist as real,
// selectable instructions, though: without them SelectionDAGISel has
// nothing to select CALLSEQ_START/END to at all and aborts.
//===----------------------------------------------------------------------===//

class LVXPseudo<dag outs, dag ins, string asmstr, list<dag> pattern>
    : Instruction {
  let Namespace = "LVX";
  let OutOperandList = outs;
  let InOperandList = ins;
  let AsmString = asmstr;
  let Pattern = pattern;
  let isPseudo = 1;
  let isCodeGenOnly = 1;
}

// ISD::CALLSEQ_START/END are target-independent nodes, but (per every
// target in this tree, e.g. ARC/Lanai's own callseq_start/callseq_end)
// have no globally predefined TableGen fragment name -- each target
// declares its own local SDNode wrapper with its pointer-sized type.
def SDT_LVXCallSeqStart : SDCallSeqStart<[SDTCisVT<0, i64>, SDTCisVT<1, i64>]>;
def SDT_LVXCallSeqEnd   : SDCallSeqEnd<[SDTCisVT<0, i64>, SDTCisVT<1, i64>]>;
def callseq_start : SDNode<"ISD::CALLSEQ_START", SDT_LVXCallSeqStart,
                           [SDNPHasChain, SDNPOutGlue]>;
def callseq_end   : SDNode<"ISD::CALLSEQ_END", SDT_LVXCallSeqEnd,
                           [SDNPHasChain, SDNPOptInGlue, SDNPOutGlue]>;

// Defs/Uses of the stack pointer are load-bearing even though these pseudos
// emit nothing. Without them the instructions define no register, so
// DeadMachineInstructionElim removes them between isel and PEI -- and PEI
// derives MFI.getMaxCallFrameSize() by walking for exactly these opcodes, so
// the outgoing-argument area silently ends up sized 0 and is never reserved
// in the frame. That stayed hidden while nothing else claimed the space (the
// outgoing stores just wrote below the locals into stack no one was using),
// and turned into corruption the moment the Frame Marker became a real
// frame object: the marker and the outgoing arguments were handed the same
// bytes, so storing argument 14 overwrote the saved caller FP.
let Defs = [R12], Uses = [R12] in {
def ADJCALLSTACKDOWN : LVXPseudo<(outs), (ins i64imm:$amt1, i64imm:$amt2),
                                 "# ADJCALLSTACKDOWN $amt1, $amt2",
                                 [(callseq_start timm:$amt1, timm:$amt2)]>;
def ADJCALLSTACKUP : LVXPseudo<(outs), (ins i64imm:$amt1, i64imm:$amt2),
                               "# ADJCALLSTACKUP $amt1, $amt2",
                               [(callseq_end timm:$amt1, timm:$amt2)]>;
}


//===----------------------------------------------------------------------===//
// The generated instruction description
//===----------------------------------------------------------------------===//

include "LVXInstrEncodings.td"

//===----------------------------------------------------------------------===//
// Bundling resources and the processor model
//
// LVXSchedule.td says what a bundle can hold and what each instruction
// occupies, keyed by the itinerary classes LVXInstrEncodings.td declares just
// above -- which is why it is included here and not with the rest of the
// hand-written description: a reference to ALU_TINY only resolves once the
// generated file has defined it.  It also carries the ProcessorModel defs,
// since the model is what makes the itinerary reachable from the subtarget.
//===----------------------------------------------------------------------===//

include "LVXSchedule.td"
include "LVXScheduleSMS.td"

//===----------------------------------------------------------------------===//
// COPYD: synthetic register-to-register copy, per lvx_Synthetic.yml
//
// "COPYD %0 %1 = %2" specializes IORD_DWRI (rW = imm | rZ) with imm fixed
// to 0, i.e. COPYD $rW, $rZ  ==>  iord $rW = 0, $rZ  ==>  rW = 0 | rZ = rZ.
// It shares IORD_DWRI's exact encoding but exposes only $rW/$rZ as
// operands -- the immediate is hardcoded rather than user-supplied, and the
// assembly string omits it entirely, matching the synthetic instruction's
// own two-operand syntax.
//
// It stays hand-written because it is a Synthetic, not an Opcode: MDS keeps
// it in Synthetic.yml, which BE/LLVM does not emit from.
//
// This is the instruction LVXISelLowering (LowerFormalArguments/LowerCall)
// emits to realign mis-aligned i128/v4i64 argument pieces into a true
// GPR128/GPR256 register tuple: per the ABI doc, "some multi-register
// arguments may end up in mis-aligned register tuples. It is the callee's
// responsibility to move such arguments into well-aligned register tuples
// before using them as operands of wide load-store and SIMD instructions"
// (and the caller's responsibility on the outgoing side) -- moving one
// 64-bit register at a time via COPYD is exactly that mechanism.
//===----------------------------------------------------------------------===//

def COPYD : LVXInst32<(outs GPR:$rW), (ins GPR:$rZ),
                      "copyd $rW = $rZ", [], ALU_TINY> {
  bits<6> rW;
  bits<6> rZ;
  let Inst{30-29} = 0b11;
  let Inst{28}    = 0b0;
  let Inst{27-24} = 0b1010; // IORD_DWRI's opcode
  let Inst{23-18} = rW;
  let Inst{17-16} = 0b00;
  let Inst{15-6}  = 0;      // imm, hardcoded to 0
  let Inst{5-0}   = rZ;
}

//===----------------------------------------------------------------------===//
// Instruction selection patterns
//
// The generated defs carry no patterns -- MDS describes what an instruction
// encodes and computes, not which DAG shape should select it -- so every
// pattern lives here.
//===----------------------------------------------------------------------===//

// ---- Materializing a constant ---------------------------------------------
//
// "maked $rW = imm" in the width that holds it: 16 bits in one syllable, 32
// in two, 64 in three. Same narrowest-first ordering as the binary-operation
// immediates below, for the same reason.

def : Pat<(simm16imm:$imm), (MAKED_DWI   simm16imm:$imm)>;
def : Pat<(simm32imm:$imm), (MAKED_DWR_S simm32imm:$imm)>;
def : Pat<(wimm64imm:$imm), (MAKED_DWI_Y wimm64imm:$imm)>;

// ---- Materializing a constant splat ---------------------------------------
//
// "makedp $rM = imm32" writes the 32-bit immediate, sign-extended to 64 bits,
// into BOTH halves of a pair -- the duplication is in the instruction, not in
// the immediate expansion. That is a v2i64 splat of any int32 in one ALU_LITE
// instruction (one extension syllable), on both cores, where the generic
// splat_vector pattern would take two: a maked into a GPR, then a splatdq.
//
// Only lvx-2 reaches these: splat_vector is Legal only where LVXLaneSIMD.inc
// says so, which is what makes DAGCombiner turn a constant splat BUILD_VECTOR
// into one. On lvx-1 -- and for v2f64 everywhere, splat_vector never being
// Legal for it -- the splat stays a BUILD_VECTOR, and LVXISelDAGToDAG's
// Select() catches the same constants there.
//
// The packed lane shapes reach makedp only at all-zeros and all-ones: a lane
// pattern replicated through 64 bits is a sign-extended 32-bit value only
// when every bit is the same. Those two are the zeroed accumulator and the
// all-true mask, which is why they are worth the patterns. splat_vector's
// operand is an i64 whose bits above the lane are not defined, so the
// all-ones test reads the lane's own bits only.
//
// AddedComplexity because these must beat the generated register patterns
// in LVXInstrPatterns.td, which would otherwise take the splat and leave the
// constant to a maked of its own.
def splatLaneOnes8  : ImmLeaf<i64, [{ return uint8_t(Imm)  == 0xFFu; }]>;
def splatLaneOnes16 : ImmLeaf<i64, [{ return uint16_t(Imm) == 0xFFFFu; }]>;
def splatLaneOnes32 : ImmLeaf<i64, [{ return uint32_t(Imm) == 0xFFFFFFFFu; }]>;

let AddedComplexity = 10 in {
def : Pat<(v2i64 (splat_vector simm32imm:$imm)),
          (COPY_TO_REGCLASS (MAKEDP_DPWR_S simm32imm:$imm), GPR128V)>;
foreach VT = [v4i32, v8i16, v16i8] in
def : Pat<(VT (splat_vector (i64 0))),
          (COPY_TO_REGCLASS (MAKEDP_DPWR_S 0), GPR128V)>;
def : Pat<(v4i32 (splat_vector splatLaneOnes32)),
          (COPY_TO_REGCLASS (MAKEDP_DPWR_S -1), GPR128V)>;
def : Pat<(v8i16 (splat_vector splatLaneOnes16)),
          (COPY_TO_REGCLASS (MAKEDP_DPWR_S -1), GPR128V)>;
def : Pat<(v16i8 (splat_vector splatLaneOnes8)),
          (COPY_TO_REGCLASS (MAKEDP_DPWR_S -1), GPR128V)>;
}

// ---- Integer arithmetic and logic, register-register ----------------------

// The bitwise operations on a 128-bit VECTOR. They are lane-blind, so the
// quadword andq/iorq/eorq are the instruction at every lane shape -- but the
// generated patterns state them on i128, and a vector AND reaches isel as a
// vector only when its operands are not both bitcasts of an i128 (the DAG
// combiner hoists the bitcast when they are, which is why a plain `and <4 x
// i32>` of two arguments always worked). A promoted v4i16 reduction is what
// first produced one that is not: a v4i32 `and' with a splat of 0xFFFF, the
// zero-extension of each promoted lane, from validation's vwiden.c.
class LVXQuadLogic<SDPatternOperator op, Instruction inst> {
  SDPatternOperator Op = op; Instruction Inst = inst;
}
foreach L = [LVXQuadLogic<and, ANDQ_QWRR0>, LVXQuadLogic<or, IORQ_QWRR0>,
             LVXQuadLogic<xor, EORQ_QWRR0>] in
  foreach VT = [v2i64, v4i32, v8i16, v16i8] in
    def : Pat<(VT (L.Op GPR128V:$rP, GPR128V:$rO)),
              (COPY_TO_REGCLASS
                 (L.Inst (COPY_TO_REGCLASS GPR128V:$rP, GPR128),
                         (COPY_TO_REGCLASS GPR128V:$rO, GPR128)), GPR128V)>;

// add/sub and the bitwise register-register forms are GENERATED from the
// machine description now -- see LVXInstrPatterns.td.  They were the ones
// whose operand placement is invisible in the assembly syntax, and the
// hand-written "sub" here had it backwards (100 - 7 evaluated to -93).
// The register-register integer min/max are GENERATED now, at i64 and i128
// both: MIN/MAX state their signedness on the operands -- (SX.w x) for signed,
// (ZX.w x) for unsigned -- which the generator reads exactly as it reads the
// lane-wise forms, once it stopped insisting the operation be lane-wise
// (lvx-mds, 2026-10-14). What is NOT generated is the immediate forms below:
// the .M and ALU_DWRI encodings take a 32- or 37-bit immediate, and the
// generator declines an immediate paired with a register wider than 64 bits,
// so the i128 ones cannot come from there at all.

// ---- The complemented logic ------------------------------------------------
//
// LVX has all five of the one-sided and negated bitwise operations, at BOTH
// widths, and nothing was reaching any of them -- `a & ~b' was NOTD + ANDD and
// `~(a | b)' was IORD + NOTD. One instruction each now. The semantics are the
// Behaviours' and the complement is on the FIRST printed source:
//
//     andnd $rW = $rZ, $rY      ~rZ & rY
//     iornd $rW = $rZ, $rY      ~rZ | rY
//     nandd $rW = $rZ, $rY      ~(rZ & rY)
//     niord $rW = $rZ, $rY      ~(rZ | rY)
//     neord $rW = $rZ, $rY      ~(rZ ^ rY)
//
// so the ANDN/IORN pair is not symmetric in its operands and the three negated
// ones are. `and' and `or' are commutative nodes, so TableGen matches the
// commuted operand order too and `b & ~a' needs no pattern of its own.
//
// The immediate forms are left alone deliberately: every one of these takes
// ALU_DWRI/.X/.Y and a .M as well, but a constant operand folds into the
// constant at compile time -- `a & ~7' is `a & -8', which the generated ANDD
// immediate patterns already take -- so the register forms are the whole of
// what the DAG can present.
multiclass NotLogicPat<RegisterClass rc, Instruction andn, Instruction iorn,
                       Instruction nand_, Instruction nior, Instruction neor> {
  def : Pat<(and (not rc:$rZ), rc:$rY),  (andn  rc:$rZ, rc:$rY)>;
  def : Pat<(or  (not rc:$rZ), rc:$rY),  (iorn  rc:$rZ, rc:$rY)>;
  def : Pat<(not (and rc:$rZ, rc:$rY)),  (nand_ rc:$rZ, rc:$rY)>;
  def : Pat<(not (or  rc:$rZ, rc:$rY)),  (nior  rc:$rZ, rc:$rY)>;
  def : Pat<(not (xor rc:$rZ, rc:$rY)),  (neor  rc:$rZ, rc:$rY)>;
  // ~(a ^ b) and a ^ ~b are the same function and the optimizer moves between
  // them freely -- a loop-invariant ~b is hoisted and the use arrives as the
  // second form, which is how this one was found. The complement is on a
  // register in both, so neither can capture `xor x, -1' and shadow NOT.
  def : Pat<(xor (not rc:$rZ), rc:$rY),  (neor  rc:$rZ, rc:$rY)>;
}
defm : NotLogicPat<GPR, ANDND_DWRR0, IORND_DWRR0, NANDD_DWRR0, NIORD_DWRR0,
                   NEORD_DWRR0>;
defm : NotLogicPat<GPR128, ANDNQ_QWRR0, IORNQ_QWRR0, NANDQ_QWRR0, NIORQ_QWRR0,
                   NEORQ_QWRR0>;

// NOT itself. notd/notq/notw are Synthetics since lvx-mds f7d7007: NIOR with
// its one operand given twice, ~(x | x) = ~x. The generator used to emit these
// patterns from NOT's own Behavior; a Synthetic has none, so they are written
// here. notw's modifier picks the extension of the 32-bit result: 0 zero, 1 sign.
def : Pat<(not GPR:$rZ),       (NIORD_DWRR0 GPR:$rZ, GPR:$rZ)>;
def : Pat<(not GPR128:$rP),    (NIORQ_QWRR0 GPR128:$rP, GPR128:$rP)>;
def : Pat<(and (not GPR:$rZ), 4294967295),
          (NIORW_WWRR0 GPR:$rZ, GPR:$rZ, 0)>;
def : Pat<(sext_inreg (not GPR:$rZ), i32),
          (NIORW_WWRR0 GPR:$rZ, GPR:$rZ, 1)>;

// ---- The scaled adds -------------------------------------------------------
//
// ADDX<n>D computes rY + (rZ << log2 n), one ALU_TINY syllable, and the family
// runs x2 x4 x8 x16 x32 x64 and -- since the 2026-10-13 ISA change -- x128 and
// x256. Nothing in the back end was using any of them, so every indexed address
// `p[i]' paid a SLLD and an ADDD where it can pay one instruction: a scaled add
// is exactly what the shift-then-add the DAG hands us is.
//
// The shift amount is matched as a LITERAL, one pattern per member, for the
// reason the TAILD patterns below give at length: the scale is part of the
// mnemonic, not an operand, so there is nothing to parameterize.
multiclass AddXPat<int sh, Instruction insn> {
  def : Pat<(add (shl GPR:$rZ, (i64 sh)), GPR:$rY), (insn GPR:$rZ, GPR:$rY)>;
}
defm : AddXPat<1, ADDX2D_DWRR1>;
defm : AddXPat<2, ADDX4D_DWRR1>;
defm : AddXPat<3, ADDX8D_DWRR1>;
defm : AddXPat<4, ADDX16D_DWRR1>;
defm : AddXPat<5, ADDX32D_DWRR1>;
defm : AddXPat<6, ADDX64D_DWRR1>;
defm : AddXPat<7, ADDX128D_DWRR1>;
defm : AddXPat<8, ADDX256D_DWRR1>;

// ---- Multiply -------------------------------------------------------------
//
// One instruction, MULD, covers the low and all three high multiplies; which
// one you get is the `highmult` modifier. Its encoding is NOT the KVX one and
// is the opposite of the obvious guess -- lvx-refs Modifier.table gives
//
//   members = ".H .HU .HSU ."   over   values = "0 1 2 3"
//
// so **3 is the plain low multiply** (printing bare "muld") and 0/1/2 are the
// high forms. Instruction.yml's MULD execution is explicit:
//
//   if (highmult == 3) result1 = product.64[0];   // low half
//   else               result1 = product.64[1];   // high half
//
// with the operand extension chosen alongside it: case 1 is ZX*ZX, case 2 is
// SX*ZX, and the default (0, and 3) is SX*SX.
//
// Getting this backwards is silent wrong code, not a build failure: under the
// KVX convention ISD::MUL would select highmult=0 and every plain "a * b"
// would compile to a signed HIGH multiply.
//
// The low half is bit-identical for signed and unsigned operands, so one
// pattern covers signed and unsigned MUL alike. MULD is commutative, so the
// $rZ/$rY order carries no meaning here (unlike SBFD).
//
// These three patterns are now GENERATED into LVXInstrPatterns.td: BE/LLVM
// substitutes each `highmult` value into the Behavior, folds the switch away,
// and reads the remaining shape -- SX*SX keeping element 1 is `mulhs`, ZX*ZX
// element 1 is `mulhu`, element 0 is `mul`. The generator reproduced all three
// modifier values exactly as hand-derived above, which is the only independent
// check this encoding has had. highmult=2 (".hsu") still gets no pattern; it is
// skipped for the same reason it was omitted here, LLVM having no mulhsu node.

// ---- Integer arithmetic and logic, register-immediate ---------------------
//
// Three widths per operation, tried widest-last: the 10-bit form fits in one
// syllable, the 32-bit .S form costs a second, the 64-bit form a third.  LLVM
// picks the first whose ImmLeaf predicate accepts the constant, and the
// predicates are nested ranges, so listing them narrowest-first selects the
// shortest encoding that can hold the value.  Without the widened forms
// every constant above 10 bits would need a separate MAKE into a scratch
// register first.
multiclass BinOpImm<SDPatternOperator node, Instruction i10, Instruction i32,
                    Instruction i64> {
  def : Pat<(node GPR:$rZ, simm10imm:$imm), (i10 GPR:$rZ, simm10imm:$imm)>;
  def : Pat<(node GPR:$rZ, simm32imm:$imm), (i32 GPR:$rZ, simm32imm:$imm)>;
  def : Pat<(node GPR:$rZ, wimm64imm:$imm), (i64 GPR:$rZ, wimm64imm:$imm)>;
}

// add/and/or/xor are NOT here: BE/LLVM generates all three widths of each into
// LVXInstrPatterns.td, read off the Behavior, and two sources for one mapping
// is the thing generating them was meant to remove. The four below stay because
// the integer min/max have no ISD node the generator maps, so nothing produces
// them yet.
defm : BinOpImm<smin, MIND_DWRI,  MIND_DWRR0_S,  MIND_DWRI_Y>;
defm : BinOpImm<smax, MAXD_DWRI,  MAXD_DWRR0_S,  MAXD_DWRI_Y>;
defm : BinOpImm<umin, MINUD_DWRI, MINUD_DWRR0_S, MINUD_DWRI_Y>;
defm : BinOpImm<umax, MAXUD_DWRI, MAXUD_DWRR0_S, MAXUD_DWRI_Y>;

// ---- Shifts and rotates ---------------------------------------------------

// The three shifts are GENERATED now, register and immediate, at i64 and i128
// (lvx-mds, 2026-10-14). Two things in the Behavior had to be read rather than
// ignored before they could be: the VALUE's extension is what tells SRLD from
// SRAD -- one Behavior operator, two LLVM nodes, exactly as for MIN/MAX -- and
// the COUNT's (ZX.6 n) is the modulo LLVM already takes as licence, an
// out-of-range shift amount being poison. The rotates stay here: ROL/ROR have
// no entry in the generator's operator table yet.
def : Pat<(rotl GPR:$rY, GPR:$rZ), (ROLD_DSWRR GPR:$rY, GPR:$rZ)>;
def : Pat<(rotr GPR:$rY, GPR:$rZ), (RORD_DSWRR GPR:$rY, GPR:$rZ)>;

def : Pat<(rotl GPR:$rZ, uimm6imm:$imm), (ROLD_DSWRI GPR:$rZ, uimm6imm:$imm)>;
def : Pat<(rotr GPR:$rZ, uimm6imm:$imm), (RORD_DSWRI GPR:$rZ, uimm6imm:$imm)>;

// ---- The 32-bit shifts -----------------------------------------------------
//
// Selected from the target nodes LVXTargetLowering::ReplaceNodeResults builds
// out of an i32 shift; the SDNode defs at the top of this file say why they are
// nodes and not patterns over the promoted form (the promoted shift takes its
// count modulo 64, the instruction modulo 32, and they disagree on every count
// in [32, 63]).
//
// signextw = 1: the node's result is the sign-extended one, which is free in
// the instruction and is the form a later (long)(int)x asks for. A consumer
// that wants it zero-extended masks, and pays the andd it would have paid
// anyway.
def : Pat<(LVXsllw GPR:$rZ, GPR:$rY), (SLLW_WSWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(LVXsrlw GPR:$rZ, GPR:$rY), (SRLW_WSWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(LVXsraw GPR:$rZ, GPR:$rY), (SRAW_WSWRR GPR:$rZ, GPR:$rY, 1)>;

// The count arrives masked to 32 bits -- it is an i32 promoted back, and
// nothing has told the legalizer that only five bits of it will be read. The
// instruction masks to five itself, so a mask to 32 in front of it is a no-op
// and the ANDD that would compute it is dead. Matching it here is what removes
// it; without these three the narrow shift costs an ANDD it does not need, and
// stays the same length as the 64-bit sequence it replaced.
def : Pat<(LVXsllw GPR:$rZ, (and GPR:$rY, 4294967295)),
          (SLLW_WSWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(LVXsrlw GPR:$rZ, (and GPR:$rY, 4294967295)),
          (SRLW_WSWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(LVXsraw GPR:$rZ, (and GPR:$rY, 4294967295)),
          (SRAW_WSWRR GPR:$rZ, GPR:$rY, 1)>;

// ---- 128-bit values ---------------------------------------------------------
//
// An i128 lives in an aligned GPR pair, and the generated patterns already
// give it add/sub/and/or/xor (ADDQ, SBFQ, ANDQ, IORQ, EORQ). What the
// description has nothing to read for is the traffic between the widths.
//
// The subregister indices are named for the register NUMBER: sub_hi is the
// lower-numbered GPR of the pair, SubRegIndex<64, 0>, and so holds the LOW
// 64 bits of the value -- catdq $rM = $rZ, $rY puts $rZ there. sub_lo is the
// high 64 bits. (LVXISelDAGToDAG's DIVMODD comment trips on the same thing.)

// The low half is a register, not an instruction.
def : Pat<(i64 (trunc GPR128:$rP)), (EXTRACT_SUBREG GPR128:$rP, sub_hi)>;

// Negation and complement are single instructions at this width too, and both
// have to be written out: the DAG spells them as arithmetic on a constant --
// `sub 0, x` and `xor x, -1` -- and the generated SBFQ/EORQ patterns match
// that happily, so without these the i128 forms cost a MAKED, a COPYD to
// build the constant pair, and the operation. Three instructions for one.

// And since the 2026-10-13 ISA change the quadword ALU has the absolute value
// and both min/max pairs, so these are one instruction too -- where `abs' was
// four (SRAD of the sign, a COPYD to spread it over the pair, EORQ, SBFQ) and a
// min was three (COMPQ, CMOVEQ, and a CATDQ to rebuild the pair). All four
// min/max are commutative nodes, so the operand order is free; ABSQ sign-
// extends from bit 127 as NEGQ does.

// ---- The 128-bit comparison, COMPQ ------------------------------------------
//
// `compq<intcomp> $rM = $rP, $rO' compares two pairs and writes the boolean to
// a THIRD pair -- the whole 128-bit destination is 0 or 1, so the answer is its
// low half and reading it is a subregister read, not an instruction. intcomp is
// the same four-bit modifier COMPD takes, with all twelve relations, so no
// operand swapping and no inverting: the codes here are getIntcompCode's.
//
// This is one ALU_LITE syllable. It replaces a five-instruction lexicographic
// expansion (compare the high halves, compare them for equality, compare the
// low halves unsigned, and an AND and an OR to combine) that was written on
// 2026-10-12 in the belief that COMPD was the widest compare in the ISA -- it
// is not, and the lesson is to grep the opcode table rather than to infer the
// surface from what the generated patterns happen to cover. COMPQ is on BOTH
// cores.
//
// The operand order is the printed one: compq.lt $rM = $rP, $rO is rP < rO,
// confirmed against Behavior_intcomp_128's argument order in the ISS shim.
// (`cmp', not `code': `code' is a TableGen type keyword and a parameter so
// named is rejected with "Expected identifier in declaration".)
multiclass CompQPat<CondCode cc, int cmp> {
  def : Pat<(i64 (setcc GPR128:$rP, GPR128:$rO, cc)),
            (EXTRACT_SUBREG (COMPQ_QCWRR GPR128:$rP, GPR128:$rO, cmp),
                            sub_hi)>;
}
defm : CompQPat<SETLT,  0>;   // .lt
defm : CompQPat<SETGE,  1>;   // .ge
defm : CompQPat<SETULT, 2>;   // .ltu
defm : CompQPat<SETUGE, 3>;   // .geu
defm : CompQPat<SETEQ,  4>;   // .eq
defm : CompQPat<SETNE,  5>;   // .ne
defm : CompQPat<SETLE,  8>;   // .le
defm : CompQPat<SETGT,  9>;   // .gt
defm : CompQPat<SETULE, 10>;  // .leu
defm : CompQPat<SETUGT, 11>;  // .gtu

// Widening: the pair's low half is the word, its high half is zero, the
// sign spread over a word, or don't-care. REG_SEQUENCE rather than catdq
// so the allocator can build the pair in place -- a word already in $r0 that
// is returned as an __int128 then costs only the maked of its high half.
def : Pat<(i128 (zext GPR:$rZ)),
          (REG_SEQUENCE GPR128, GPR:$rZ, sub_hi, (MAKED_DWI 0), sub_lo)>;
def : Pat<(i128 (sext GPR:$rZ)),
          (REG_SEQUENCE GPR128, GPR:$rZ, sub_hi,
                                (SRAD_DSWRI GPR:$rZ, 63), sub_lo)>;
def : Pat<(i128 (anyext GPR:$rZ)),
          (INSERT_SUBREG (i128 (IMPLICIT_DEF)), GPR:$rZ, sub_hi)>;

// Bitwise select: BSELD and BSELQ, new in the ISA on 2026-09-29 and present on
// BOTH cores. The destination is read as well as written --
//
//     bseld $rW = $rZ, $rY      rW = (rZ & rY) | (rW & ~rY)
//
// so it is the bit-granular counterpart of BLENDDP's lane-granular select, and
// the run-time-mask counterpart of INSFD, whose field is a pair of immediates.
// One instruction where the same thing otherwise costs ANDD + ANDND + IORD,
// and on lvx-1 it is the only single-instruction select there is: BLEND* is
// lvx-2 only.
//
// The generated defs carry the tie ($rWsrc = $rW), so the pattern names the
// old value of the destination as its third input.
//
// And the shape is the one the middle end HANDS isel, not the one the source
// has. `(a & m) | (b & ~m)` survives InstCombine intact, but DAGCombiner folds
// it to `b ^ ((a ^ b) & m)` -- the same value, two XORs and an AND -- so a
// pattern written over `or`/`not` never matches and the three-instruction
// sequence keeps coming out. (Third instance of that class this month: see
// docs/lvx-codegen.md section 2.)
def : Pat<(xor (and (xor GPR:$rZ, GPR:$rWsrc), GPR:$rY), GPR:$rWsrc),
          (BSELD_DBSWRR GPR:$rWsrc, GPR:$rZ, GPR:$rY)>;
def : Pat<(xor (and (xor GPR128:$rP, GPR128:$rMsrc), GPR128:$rO),
               GPR128:$rMsrc),
          (BSELQ_QBSWRR GPR128:$rMsrc, GPR128:$rP, GPR128:$rO)>;

// Widening multiply, 64x64 -> 128: MULXDQ, whose `widemult` modifier carries
// the signedness -- 0 signed, 1 unsigned, 2 signed-by-unsigned (LVXModifiers.h
// `WidemultSuffixes`).  Without these, `(__int128)a * (__int128)b` reached isel
// as `mul i128 (sext i64), (sext i64)` and failed outright: i128 is a legal
// type here, so the legalizer does not split the multiply into 64-bit pieces
// the way it would on a target where i128 is illegal, and there was nothing to
// select.  `mul` is commutative, so the .su form covers both operand orders;
// the SIGNED source is the one printed first, which is why it is $rZ.
def : Pat<(mul (i128 (sext GPR:$rZ)), (i128 (sext GPR:$rY))),
          (MULXDQ_QMEWRR GPR:$rZ, GPR:$rY, 0)>;
def : Pat<(mul (i128 (zext GPR:$rZ)), (i128 (zext GPR:$rY))),
          (MULXDQ_QMEWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(mul (i128 (sext GPR:$rZ)), (i128 (zext GPR:$rY))),
          (MULXDQ_QMEWRR GPR:$rZ, GPR:$rY, 2)>;

// Shifts: by a register, or by an immediate below 64 (the field is 6 bits).
// A constant amount of 64 or more never reaches here -- lowerShift128 in
// LVXISelLowering.cpp turns it into subregister reads and a 64-bit shift.
// The register forms are generated; only the IMMEDIATE ones are left here,
// because the generator declines an immediate operand on a register wider than
// 64 bits -- uimm6imm is an ImmLeaf<i64> and TableGen rejects a pattern whose
// operands no single type satisfies.
def : Pat<(shl GPR128:$rP, uimm6imm:$imm), (SLLQ_QSWRI GPR128:$rP, uimm6imm:$imm)>;
def : Pat<(sra GPR128:$rP, uimm6imm:$imm), (SRAQ_QSWRI GPR128:$rP, uimm6imm:$imm)>;
def : Pat<(srl GPR128:$rP, uimm6imm:$imm), (SRLQ_QSWRI GPR128:$rP, uimm6imm:$imm)>;

// ---- Sign extension from a narrower width ---------------------------------
//
// This is what a signext parameter or return value needs, and what the type
// legalizer asks for as sext_inreg. At 8, 16 and 32 bits it is sxbd, sxhd and
// sxwd, one syllable each.
//
// i1 is a BOOLEAN being spread to all-ones or zero, which is what a compare
// result becomes when used as a mask. One bit, sign-extended, is a 1-wide field
// extract at bit 0 -- and it is reachable only where a packed FP compare
// produces one, so an lvx_2 build was the first to need it. Since lvx-mds
// 17634fd the field is ONE operand, (width << 8) | start, and there is no
// in-word immediate form: a literal spec is the .W twin, 0x100 here.
def : Pat<(sext_inreg GPR:$rZ, i1),  (EXTFSD_DXFWRR_W GPR:$rZ, 0x100)>;
def : Pat<(sext_inreg GPR:$rZ, i8),  (SXBD_DSXWR GPR:$rZ)>;
def : Pat<(sext_inreg GPR:$rZ, i16), (SXHD_DSXWR GPR:$rZ)>;
def : Pat<(sext_inreg GPR:$rZ, i32), (SXWD_DSXWR GPR:$rZ)>;

// ---- Unary integer --------------------------------------------------------

// `ineg' and `abs' are GENERATED now, at i64, i128 and -- on lvx-2 -- all four
// lane widths (lvx-mds, 2026-10-14). The generator reads NEG and ABS as the
// unary operations they are, and reads the SX/ZX on their operand at the LANE
// width rather than the register's, which is what let the packed forms in.
def : Pat<(ctlz  GPR:$rZ), (CLZD_DBWR GPR:$rZ)>;
def : Pat<(cttz  GPR:$rZ), (CTZD_DBWR GPR:$rZ)>;
def : Pat<(ctpop GPR:$rZ), (CBSD_DBWR GPR:$rZ)>;

// ---- Conditional move -----------------------------------------------------
//
// "cmoved.dnez $rZ? $rW = $rY" overwrites $rW with $rY when $rZ is non-zero
// and leaves it alone otherwise, so a select is: start with the false value
// in $rW, then conditionally take the true one. $rWsrc is the tied input
// carrying that starting value.
//
// The write being conditional is exactly why $rW is tied -- see the
// CMOVED entry in LVXInstrEncodings.td, whose Constraints the machine
// description's "(IF ... (COMMIT %1) (SKIP))" is what produces.
// Types pinned rather than left as bare GPR: GPR carries f64/f32/f16 as well,
// and ISD::SELECT is type-agnostic, so TableGen cannot infer which was meant
// -- hence one instantiation per type rather than one pattern.
//
// There has to be an instantiation per FP type: the comment here used to say
// an FP select "reaches the same instruction after a bitcast", and it did
// not. "a < b ? x : y" on float or double failed to select outright, and had
// since FP arrived; nothing in the suite performed one. The condition stays
// i64 -- it is the 0/1 a comparison produces -- while the selected values
// carry the select's own type.
multiclass SelectPat<ValueType vt> {
  def : Pat<(select i64:$rZ, vt:$rY, vt:$rW),
            (CMOVED_DCMWRR vt:$rW, i64:$rZ, vt:$rY, 5 /* .dnez */)>;
}
defm : SelectPat<i64>;
defm : SelectPat<f64>;
defm : SelectPat<f32>;
defm : SelectPat<f16>;

// The 128-bit select is one CMOVEQ, not two CMOVEDs over the halves. Same
// shape as above -- the destination is the tied "else" value, the condition is
// the 0/1 a comparison produces -- with the pair register class throughout.
//
// The VALUE arm is left a register deliberately. ALU_QCMWRR.M can take a
// 32-bit immediate instead, but that word has two readings one encoding bit
// apart: I32 SIGN-EXTENDS it across the 128-bit operand while SXW REPLICATES
// it. They agree on 0 and -1 and on nothing else, so choosing between them
// needs a predicate on the constant's shape, and choosing wrongly is silent.
// A materialized constant is correct for every value; the immediate form is an
// optimization to add with its own test (see validation/tests/micro/cmove128.c,
// which separates the two readings on purpose).
def : Pat<(select i64:$rZ, i128:$rO, i128:$rMsrc),
          (CMOVEQ_QCMWRR i128:$rMsrc, i64:$rZ, i128:$rO, 5 /* .dnez */)>;

// The 128-bit VECTOR select on a scalar condition is the same CMOVEQ: GPR128V
// is GPR128's registers under the vector types, so only the class changes.
// Missing until 2026-12-04 -- `c ? v2f64 : v2f64' could not be selected
// (SIMDe's minnm and set_lane), the lane-wise blend being for a lane MASK.
foreach vt = [v2i64, v2f64, v4i32, v8i16, v16i8] in
def : Pat<(vt (select i64:$rZ, vt:$then, vt:$else)),
          (COPY_TO_REGCLASS
             (CMOVEQ_QCMWRR (COPY_TO_REGCLASS vt:$else, GPR128), i64:$rZ,
                            (COPY_TO_REGCLASS vt:$then, GPR128), 5 /* .dnez */),
             GPR128V)>;

// At 256 bits, two CMOVEQs over the halves on the same condition -- there is no
// 256-bit conditional move. sub_pair_hi is the architectural LOW 128 bits and
// sub_pair_lo the HIGH ones: the names say which register pair of the quad,
// not which end of the value, exactly as sub_hi/sub_lo do one level down.
def : Pat<(select i64:$rZ, v4i64:$then, v4i64:$else),
          (REG_SEQUENCE GPR256,
             (CMOVEQ_QCMWRR (EXTRACT_SUBREG v4i64:$else, sub_pair_hi), i64:$rZ,
                            (EXTRACT_SUBREG v4i64:$then, sub_pair_hi),
                            5 /* .dnez */), sub_pair_hi,
             (CMOVEQ_QCMWRR (EXTRACT_SUBREG v4i64:$else, sub_pair_lo), i64:$rZ,
                            (EXTRACT_SUBREG v4i64:$then, sub_pair_lo),
                            5 /* .dnez */), sub_pair_lo)>;

// ---- Control flow ---------------------------------------------------------
//
// CALL has no declarative pattern: binding the LVXcall pseudo-node's callee
// operand to the PC-relative brtarget27s2 (direct call to a global symbol)
// versus ICALL_IBC's register operand (indirect call) depends on the
// callee's DAG node kind, which is selection logic and lives in
// LVXISelDAGToDAG::Select.
def : Pat<(br bb:$target), (GOTO_UB brtarget27s2:$target)>;
def : Pat<(LVXretglue), (RET_RTS)>;

// Indirect branch, which is what an expanded jump table lands on: the target
// address has already been loaded out of the table into a register. This is
// the only pattern BR_JT's expansion needs -- see the ISD::BR_JT Expand in
// LVXTargetLowering and the ISD::JumpTable case in LVXISelDAGToDAG::Select.
def : Pat<(brind i64:$addr), (IGOTO_IBC i64:$addr)>;

// ---- Stores ---------------------------------------------------------------
//
// The generated store formats order their operands offset-then-base-then-
// data, matching the assembly syntax "sd off[$rZ] = $rT".
// Pinned to i64 for the same type-inference reason as the select above.
// (These two are identical apart from the opcode, so only the first can ever
// match; they are dead in practice because LVXISelDAGToDAG::Select handles
// every store -- including the FP and narrower ones -- before the generated
// matcher runs.)
def : Pat<(store i64:$rT, (add i64:$rZ, simm10imm:$off)),
          (SW_SSBO simm10imm:$off, i64:$rZ, i64:$rT)>;
def : Pat<(store i64:$rT, (add i64:$rZ, simm10imm:$off)),
          (SD_SSBO simm10imm:$off, i64:$rZ, i64:$rT)>;

// ---- Floating point -------------------------------------------------------
//
// The generated FP formats take their operands in ISA order,
// "(ins GPR:$rZ, GPR:$rY, <modifiers>)" printed as "$rW = $rZ, $rY", so a
// pattern's first register operand is $rZ. floatmode=7 is the "no suffix"
// member: dynamic rounding from $cs.RM, matching RISC-V's DYN default.
// Conversions to integer pin floatmode=1 (.rz) because C truncates toward
// zero. fnegate=0 on the multiply/divide formats leaves the operand unnegated.
//
// FADDD/FMULD are commutative so operand order is free. The other two are
// not: FSBFD is "subtract FROM" -- f64_sub(RM, argument3, argument2) = rY - rZ
// -- so "a - b" needs rY=a and rZ=b, i.e. the operands swapped relative to
// the source. FDIVD is f64_div(RM, argument2, argument3) = rZ / rY, so "a / b"
// keeps them in source order. Getting either backwards is invisible in the
// assembly and only shows up as a wrong value.
// fadd/fsub/fmul/fdiv/fsqrt are GENERATED into LVXInstrPatterns.td now: their
// bodies hand the work to a SoftFloat helper and BIND its result, so the ISD
// node is a matter of reading the helper's name, and the generator derives the
// operand order described above rather than being told it. It reproduced the
// FSBFD swap exactly. What stays here is the pair that has no helper at all --
// FNEGD and FABSD manipulate the sign bit directly, so there is no BIND to
// read and nothing to derive.
def : Pat<(fneg f64:$a),         (FNEGD_FDMO1 f64:$a)>;
def : Pat<(fabs f64:$a),         (FABSD_FDMO1 f64:$a)>;
def : Pat<(fneg f32:$a),         (FNEGW_FWMO1 f32:$a)>;
def : Pat<(fabs f32:$a),         (FABSW_FWMO1 f32:$a)>;
// The half word has its own, and it must be used rather than promoted: a
// sign operation is pure bit manipulation, so widening to f32 and narrowing
// back would be three instructions for one -- and promoting FCOPYSIGN in
// particular sends the legalizer round in a circle (its two operands need
// not share a type), which is a hang, not a diagnostic.
def : Pat<(fneg f16:$a),         (FNEGH_FHMO1 f16:$a)>;
def : Pat<(fabs f16:$a),         (FABSH_FHMO1 f16:$a)>;

// ---- Rounding to an integral value ---------------------------------------
//
// FRINT is rint() and only rint(): IEEE-754's roundToIntegralExact, which
// raises inexact when the rounding changed the value. Its pattern is
// generated (floatmode=7, "use $cs.RM"), which is exactly what rint is.
//
// The other six rounding functions are FROUND, "FRINTD without the inexact
// exception" (Instruction.yml) -- roundToIntegral -- with the direction in the
// floatmode modifier. They are the ones C requires to be exact, and raising
// inexact is what disqualifies FRINT from implementing any of them.
//
// The modifier numbering is the generated one in LVXModifiers.h:
//
//   0 .rn  to nearest, ties to even        <- roundeven
//   1 .rz  toward zero                     <- trunc
//   2 .rd  downward                         <- floor
//   3 .ru  upward                           <- ceil
//   4 .rm  to nearest, ties to max magnitude <- round (C's ties away from zero)
//   7 ""   the current mode from $cs.RM     <- nearbyint
//
// ISD::FROUND is ties AWAY FROM ZERO, so it takes .rm and not .rn -- the one
// pairing here that is easy to get backwards and that no non-tie input can
// distinguish. These cannot be written as one multiclass over the modifier:
// `floatmode' is an Operand<i32>, LVX has no legal i32, and a named operand of
// that type leaves TableGen with no type to infer (the same reason the TAILD
// patterns below are written out one per lanecount).
def : Pat<(froundeven f64:$a), (FROUNDD_FDMO0 f64:$a, 0)>;
def : Pat<(ftrunc     f64:$a), (FROUNDD_FDMO0 f64:$a, 1)>;
def : Pat<(ffloor     f64:$a), (FROUNDD_FDMO0 f64:$a, 2)>;
def : Pat<(fceil      f64:$a), (FROUNDD_FDMO0 f64:$a, 3)>;
def : Pat<(fround     f64:$a), (FROUNDD_FDMO0 f64:$a, 4)>;
def : Pat<(fnearbyint f64:$a), (FROUNDD_FDMO0 f64:$a, 7)>;

def : Pat<(froundeven f32:$a), (FROUNDW_FWMO0 f32:$a, 0)>;
def : Pat<(ftrunc     f32:$a), (FROUNDW_FWMO0 f32:$a, 1)>;
def : Pat<(ffloor     f32:$a), (FROUNDW_FWMO0 f32:$a, 2)>;
def : Pat<(fceil      f32:$a), (FROUNDW_FWMO0 f32:$a, 3)>;
def : Pat<(fround     f32:$a), (FROUNDW_FWMO0 f32:$a, 4)>;
def : Pat<(fnearbyint f32:$a), (FROUNDW_FWMO0 f32:$a, 7)>;

// The half word has its own instruction, so it is native here too rather than
// promoted -- widening and narrowing around a rounding that is already exact
// would be three instructions for one, and the narrowing rounds again.
def : Pat<(froundeven f16:$a), (FROUNDH_FHMO0 f16:$a, 0)>;
def : Pat<(ftrunc     f16:$a), (FROUNDH_FHMO0 f16:$a, 1)>;
def : Pat<(ffloor     f16:$a), (FROUNDH_FHMO0 f16:$a, 2)>;
def : Pat<(fceil      f16:$a), (FROUNDH_FHMO0 f16:$a, 3)>;
def : Pat<(fround     f16:$a), (FROUNDH_FHMO0 f16:$a, 4)>;
def : Pat<(fnearbyint f16:$a), (FROUNDH_FHMO0 f16:$a, 7)>;

// Fused multiply-add. FFMAD computes
//   result1 = f64_mulAdd(RM, argument3, argument2^fsign, argument1^fsign)
// i.e. rY * rZ + rW, accumulating into its own destination -- which the
// generated ALU_FDFMA_Inst models with a $rWsrc input tied to $rW. So
// ISD::FMA's third operand (the addend) binds to $rWsrc and the two
// multiplicands to $rZ/$rY; the product is commutative so their order is
// free. fnegate=0 leaves both negatable operands alone.
// Both FMA pairs are generated now. The generator reaches the same place from
// the helper names -- f*_mulAdd is fma, f*_mulnAdd negates the product -- and
// it works out the tied accumulator from the format's directions rather than
// from this comment.

// FFMSD subtracts the product from the accumulator ("the product is
// subtracted from the %1"), which is c - a*b -- exactly fma(-a, b, c). Worth
// a pattern of its own: without it that shape costs a separate negate.


//===----------------------------------------------------------------------===//
// TAILD -- a lane mask from a loop's own bounds.
//
// Bit i of the result is set iff i < lanes and $rZ + i <u $rY, which is a
// masked loop's last iteration in one ALU_TINY syllable: both operands are
// already live, where (1 << n) - 1 costs four instructions and reads a count of
// 64 as empty and a negative one as full.
//
// The lanecount is an instruction MODIFIER, not an operand, so it is constant by
// construction -- an ImmArg on the intrinsic. clang's __builtin_lvx_taild takes
// it as the string lvx-gcc takes (".v16") and maps it to this 0..7 encoding.
//
// One pattern per encoding, with the lanecount as a LITERAL, which is how every
// other modifier in this file is written (NIORW_WWRR0 ..., 1, above). A single
// pattern with a named `timm:$lanecount' does not work: the generated
// `lanecount' operand is an Operand<i32>, LVX has no legal i32, so a named
// operand of that type has no type set and TableGen refuses the pattern. Eight
// lines is the price of a modifier being a modifier.
//===----------------------------------------------------------------------===//

// The lanecount needs its type spelled out: `lanecount' is an Operand<i32>, and
// a bare timm leaves TableGen with nothing to infer from ("Type set is empty
// for each HW mode").
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 0),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 0)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 1),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 1)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 2),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 2)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 3),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 3)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 4),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 4)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 5),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 5)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 6),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 6)>;
def : Pat<(int_lvx_taild GPR:$rZ, GPR:$rY, 7),
          (TAILD_DTWRR GPR:$rZ, GPR:$rY, 7)>;

//===----------------------------------------------------------------------===//
// COMP{BX,HO,WQ,DP} -- the lane compare to a packed mask.
//
// One Pat per relation rather than a `timm', for the reason the TAILD patterns
// above carry: `intcomp' is an Operand<i32> and a bare timm leaves TableGen
// with nothing to infer a type from. Twelve relations, not CompQPat's ten --
// .any and .none have encodings (6 and 7) and test the bitwise AND of the two
// lanes, which no ISD::CondCode spells, so they are reachable from the
// intrinsic and not from a setcc.
//
// The operand order is the printed one: compbx.lt $rW = $rP, $rO is rP < rO.
// The destination is a plain GPR -- the mask is a scalar, which is the whole
// point of this family and why it is on lvx-1 too.
//===----------------------------------------------------------------------===//

multiclass LaneCompPat<SDPatternOperator op, ValueType VT, Instruction inst> {
  foreach cmp = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11] in
    def : Pat<(i64 (op (VT GPR128V:$rP), (VT GPR128V:$rO), cmp)),
              (inst GPR128V:$rP, GPR128V:$rO, cmp)>;
}
defm : LaneCompPat<int_lvx_compbx, v16i8, COMPBX_BXCWRR>;
defm : LaneCompPat<int_lvx_compho, v8i16, COMPHO_HOCWRR>;
defm : LaneCompPat<int_lvx_compwq, v4i32, COMPWQ_WQCWRR>;
defm : LaneCompPat<int_lvx_compdp, v2i64, COMPDP_DPCWRR>;

//===----------------------------------------------------------------------===//
// STSUD -- one step of a restoring unsigned division.
//
//   $rW = ($rY >=u $rZ) ? (($rY - $rZ) << 1) | 1 : $rY << 1
//
// The operand order is the printed one and the intrinsic keeps it: the SECOND
// source is the running remainder and the first the divisor, so the arithmetic
// reads in the opposite order from the syntax. A swap is invisible on every
// input where $rY >=u $rZ.
//
// No modifier, so one pattern is enough. ALU_TINY, no side effects: it bundles
// like any other arithmetic.
//===----------------------------------------------------------------------===//
def : Pat<(int_lvx_stsud GPR:$rZ, GPR:$rY),
          (STSUD_DWRRS GPR:$rZ, GPR:$rY)>;

// The lane forms are lvx-2 only, and this file is shared by both cores'
// descriptions, so each pattern exists only where its instruction does:
// !exists keeps an lvx_1 build compiling rather than naming an undefined def.
class LVXStsuLane<string name, SDPatternOperator op, ValueType vt> {
  string Name = name;
  SDPatternOperator Op = op;
  ValueType VT = vt;
}
foreach L = [LVXStsuLane<"STSUHO_HOWRRS", int_lvx_stsuho, v8i16>,
             LVXStsuLane<"STSUWQ_WQWRRS", int_lvx_stsuwq, v4i32>,
             LVXStsuLane<"STSUDP_DPWRRS", int_lvx_stsudp, v2i64>] in
  if !exists<Instruction>(L.Name) then
    def : Pat<(L.VT (L.Op (L.VT GPR128V:$rP), (L.VT GPR128V:$rO))),
              (!cast<Instruction>(L.Name) GPR128V:$rP, GPR128V:$rO)>;

// TRUNCDWQ: v4i64 -> v4i32, each lane's low word, a quad into a pair. v4i64 is
// the one legal 256-bit type, so this is the one truncation from a quad the
// legalizer leaves whole (the others split first) -- and TRUNCATE stays Legal
// on the vector types (see LVXISelLowering.cpp), so without a pattern it fails
// to select. libgcc's 32-bit-lane divider reaches it, through
// __builtin_lvx_truncdwq. lvx-2 only, guarded as STSU is above; the
// instruction writes GPR128, the same registers v4i32's GPR128V names.
if !exists<Instruction>("TRUNCDWQ_WQNWRR") then
  def : Pat<(v4i32 (trunc (v4i64 GPR256:$rR))),
            (COPY_TO_REGCLASS (!cast<Instruction>("TRUNCDWQ_WQNWRR")
                                 GPR256:$rR), GPR128V)>;

// Sign transfer. FSIGNCD is "(argument2 & 0x7FFF…) | (argument3 & 0x8000…)"
// -- magnitude from $rZ, sign from $rY -- which is exactly ISD::FCOPYSIGN's
// (magnitude, sign) operand order, so this maps directly.
//
// The C is for sign COPY: the ISA renamed FSIGN* to FSIGNC* on 2026-10-02 to
// make room for two siblings this back end does not use yet. FSIGNN* is
// copysign(a, -b), which DAGCombiner hands over as (fcopysign a (fneg b)) and
// as (fneg (fcopysign a b)); FSIGNM* multiplies the signs, lvx-gcc's xorsign.
// lvx-gcc has patterns for both -- see builtin.md's copysign/xorsign block.
//
// Historical note: these masks used to read 0x3FFF…, clearing exponent bit 62
// along with the sign, so copysign of any magnitude >= 2.0 returned +/-0.
// FCOPYSIGN was Expand until the ISA was corrected (verified on the ISS,
// 2026-08-04). If a copysign test ever regresses, check that mask first --
// and test with a magnitude that has bit 62 SET, because 1.0 and 0.5 give the
// right answer even with the broken mask.
def : Pat<(fcopysign f64:$mag, f64:$sgn), (FSIGNCD_FDMMWR f64:$mag, f64:$sgn)>;
def : Pat<(fcopysign f32:$mag, f32:$sgn), (FSIGNCW_FWMMWR f32:$mag, f32:$sgn)>;
def : Pat<(fcopysign f16:$mag, f16:$sgn), (FSIGNCH_FHMMWR f16:$mag, f16:$sgn)>;

// A mismatched fcopysign -- the two operands need NOT share a type, and
// DAGCombiner actively MAKES them differ by folding "fcopysign x, (fpextend
// y)" into "fcopysign x, y" -- is lowered by lowerCopySign in
// LVXISelLowering.cpp, which moves the sign BIT rather than converting the
// value. See the comment there: converting is wrong on a NaN, and rebuilding
// the node instead hangs the legalizer.

// Comparisons. floatcomp members: 0 .one, 1 .ueq, 2 .oeq, 3 .une, 4 .olt,
// 5 .uge, 6 .oge, 7 .ult. There is no GT/LE member, so those come from
// swapping the compared registers -- note the swapped patterns pass ($b, $a).
multiclass FCmpPat<ValueType vt, Instruction cmp> {
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETOEQ)), (cmp vt:$a, vt:$b, 2)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETONE)), (cmp vt:$a, vt:$b, 0)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETOLT)), (cmp vt:$a, vt:$b, 4)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETOGE)), (cmp vt:$a, vt:$b, 6)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETUEQ)), (cmp vt:$a, vt:$b, 1)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETUNE)), (cmp vt:$a, vt:$b, 3)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETUGE)), (cmp vt:$a, vt:$b, 5)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETULT)), (cmp vt:$a, vt:$b, 7)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETOGT)), (cmp vt:$b, vt:$a, 4)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETOLE)), (cmp vt:$b, vt:$a, 6)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETUGT)), (cmp vt:$b, vt:$a, 7)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETULE)), (cmp vt:$b, vt:$a, 5)>;
  // The "don't care" condition codes, which ISDOpcodes.h defines as undefined
  // when an operand is NaN -- either member of each pair answers them. clang
  // emits a bare setne against a ConstantFP at -O0.
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETEQ)), (cmp vt:$a, vt:$b, 2)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETNE)), (cmp vt:$a, vt:$b, 3)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETLT)), (cmp vt:$a, vt:$b, 4)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETGE)), (cmp vt:$a, vt:$b, 6)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETGT)), (cmp vt:$b, vt:$a, 4)>;
  def : Pat<(i64 (setcc vt:$a, vt:$b, SETLE)), (cmp vt:$b, vt:$a, 6)>;
}
defm : FCmpPat<f64, FCOMPD_FDCWRR>;
defm : FCmpPat<f32, FCOMPW_FWCWRR>;
defm : FCmpPat<f16, FCOMPH_FHCWRR>;

// All ten conversions are GENERATED now, from the "<from>_to_<to>" helper each
// one calls. i64 stays the only legal integer type, so the narrower FIXED*/
// FLOAT* forms are still never selected directly -- the generator skips any
// conversion whose either end has no register class here, which is the same
// rule stated as a property of the target rather than of this comment.
//
// The rounding mode is where they differ from the arithmetic, and where the
// generator has to know something the description does not say: every other FP
// instruction takes floatmode's unsuffixed member (7, "use $cs.RM"), but a
// float-to-integer conversion pins .rz, because truncation toward zero is what
// ISD::FP_TO_SINT and C both mean regardless of the current mode. That comes
// out of the ISD node, not the machine description.
//
// FWIDENWD's modifier is not floatmode at all -- widening f32 to f64 is exact,
// so it rounds nothing; its unsuffixed member is 0, and the generator reaches
// that by the same rule it uses everywhere else.

// Reinterpretations: FP and integer share the GPR file, so all of these are
// register-to-register.
def : Pat<(f64 (bitconvert i64:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;
def : Pat<(i64 (bitconvert f64:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;
def : Pat<(i64 (LVXf32tobits f32:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;
def : Pat<(f32 (LVXbitstof32 i64:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;
def : Pat<(i64 (LVXf16tobits f16:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;

// A 128-bit pair is one i128 or two 64-bit lanes, and which it is is the
// value's type, not the register's -- so every reinterpretation among them is
// a register-to-register move, or nothing at all once the allocator has put
// both in the same pair. GPR128 and GPR128V are the same registers under two
// names; see LVXRegisterInfo.td for why they have to be two.
multiclass PairBitcast<ValueType a, RegisterClass ra, ValueType b,
                       RegisterClass rb> {
  def : Pat<(a (bitconvert b:$x)), (COPY_TO_REGCLASS rb:$x, ra)>;
  def : Pat<(b (bitconvert a:$x)), (COPY_TO_REGCLASS ra:$x, rb)>;
}
defm : PairBitcast<i128,  GPR128,  v2i64, GPR128V>;
defm : PairBitcast<i128,  GPR128,  v2f64, GPR128V>;
defm : PairBitcast<i128,  GPR128,  v4i32, GPR128V>;
defm : PairBitcast<v2i64, GPR128V, v2f64, GPR128V>;
defm : PairBitcast<v2i64, GPR128V, v4i32, GPR128V>;
defm : PairBitcast<v2f64, GPR128V, v4i32, GPR128V>;
defm : PairBitcast<i128,  GPR128,  v8i16, GPR128V>;
defm : PairBitcast<i128,  GPR128,  v16i8, GPR128V>;
defm : PairBitcast<v2i64, GPR128V, v8i16, GPR128V>;
defm : PairBitcast<v2i64, GPR128V, v16i8, GPR128V>;
defm : PairBitcast<v4i32, GPR128V, v8i16, GPR128V>;
defm : PairBitcast<v4i32, GPR128V, v16i8, GPR128V>;
defm : PairBitcast<v8i16, GPR128V, v16i8, GPR128V>;
defm : PairBitcast<v2f64, GPR128V, v8i16, GPR128V>;
defm : PairBitcast<v2f64, GPR128V, v16i8, GPR128V>;
def : Pat<(f16 (LVXbitstof16 i64:$a)), (COPY_TO_REGCLASS GPR:$a, GPR)>;

// ---- f16 conversions -------------------------------------------------------
//
// The f16 <-> f32 pair is GENERATED (LVXInstrPatterns.td) as of lvx-mds
// a132720 -- it was written here first, identically, while the generator
// still skipped every f16 helper. What stays below is what the description
// has nothing to read for: the two-step conversions, which are no single
// instruction, and the sign operations, which call no helper at all.
//
// fwidenhw's `mostsig` says WHICH half word of the source it widens; 0 is the
// least significant one, where a scalar f16 sits. fnarrowwh takes a rounding
// mode, and 7 -- the unsuffixed member -- means "use $cs.RM".

// f16 to and from integer, also two instructions: the fixed/float family
// starts at the word. The modifier values match the generated f32 patterns
// beside them -- 1 is .rz on the way to an integer, because truncation
// toward zero is what fp_to_sint means whatever $cs says, and 7 is the
// unsuffixed "use $cs.RM" on the way back.
//
// These cannot be expressed by setOperationAction: the action for
// FP_TO_SINT is keyed on the RESULT type (i64, which is Legal), so marking
// f16 Promote does nothing at all and isel simply fails to select.
def : Pat<(i64 (fp_to_sint f16:$rZ)),
          (FIXEDWD_FDFIXED (FWIDENHW_FWWIDEN f16:$rZ, 0), 1)>;
def : Pat<(i64 (fp_to_uint f16:$rZ)),
          (FIXEDUWD_FDFIXED (FWIDENHW_FWWIDEN f16:$rZ, 0), 1)>;
def : Pat<(f16 (sint_to_fp i64:$rZ)),
          (FNARROWWH_FHWR (FLOATDW_FWFLOAT i64:$rZ, 7), 7)>;
def : Pat<(f16 (uint_to_fp i64:$rZ)),
          (FNARROWWH_FHWR (FLOATUDW_FWFLOAT i64:$rZ, 7), 7)>;

// f16 <-> f64 is two instructions: there is no half-to-double in the ISA.
// Widening is exact, so the order cannot lose anything; narrowing rounds
// twice, which is what the hardware offers and what lvx-gcc emits too.
def : Pat<(f64 (fpextend f16:$rZ)),
          (FWIDENWD_FDWIDEN (FWIDENHW_FWWIDEN f16:$rZ, 0), 0)>;
def : Pat<(f16 (fpround f64:$rZ)),
          (FNARROWWH_FHWR (FNARROWDW_FWWR f64:$rZ, 7), 7)>;

// Byte swap: SBMM8D, the 8x8 bit-matrix multiply, with the anti-diagonal
// byte matrix -- one ALU_TINY instruction, the one lvx-gcc emits. The i16 and
// i32 swaps are promoted to this and shifted down by the type legalizer.
def : Pat<(i64 (bswap GPR:$x)), (SBMM8D_DBMWRI_Y GPR:$x, 0x0102040810204080)>;

//===----------------------------------------------------------------------===//
// Atomics
//
// Every access here is MONOTONIC: shouldInsertFencesForAtomic puts the
// ordering in fences around it, mapped as lvx-gcc's lvx_emit_pre_barrier and
// lvx_emit_post_barrier map them -- acquire is fence.r, release fence.w, and
// the two-sided orderings the full fence.
//
// The coherency modifier is always 0, the Local domain, for the reason
// lvx-gcc's atomic.md gives: C11 atomicity is over the threads of one
// program, which share the local domain, and .g/.s describe hardware the
// language cannot see.
//
// al<op> returns the old value in its value register (tied, $rTsrc = $rT),
// zero-extended from the access width -- hence getExtendForAtomicOps. The
// min/max operations compare AT THE ACCESS WIDTH, so a byte almin orders
// signed bytes, which is what atomicrmw min on an i8 means.
//===----------------------------------------------------------------------===//

def : Pat<(atomic_fence (i64 4), (timm)), (FENCE_FENCE 2)>; // acquire: .r
def : Pat<(atomic_fence (i64 5), (timm)), (FENCE_FENCE 1)>; // release: .w
def : Pat<(atomic_fence (i64 6), (timm)), (FENCE_FENCE 0)>; // acq_rel
def : Pat<(atomic_fence (i64 7), (timm)), (FENCE_FENCE 0)>; // seq_cst

// atomicrmw usub_sat has an ISD node but no per-width fragments upstream.
// It is exactly aldus, `old >= v ? old - v : 0'.
foreach VT = [i8, i16, i32, i64] in
  def atomic_load_usub_sat_#VT : PatFrag<(ops node:$ptr, node:$val),
                                         (atomic_load_usub_sat node:$ptr, node:$val)> {
    let IsAtomic = true;
    let MemoryVT = VT;
  }

class LVXAtomicWidth<ValueType vt, string s, int nbits, list<string> loads> {
  ValueType VT = vt;         // the memory type
  string S = s;              // the mnemonic's width letter
  int Bits = nbits;
  list<string> Loads = loads; // the atomic_load fragments al<S> implements
}
defvar LVXAtomicWidths = [
  LVXAtomicWidth<i8,  "B", 8,  ["atomic_load_zext_8",  "atomic_load_aext_8"]>,
  LVXAtomicWidth<i16, "H", 16, ["atomic_load_zext_16", "atomic_load_aext_16"]>,
  LVXAtomicWidth<i32, "W", 32, ["atomic_load_zext_32", "atomic_load_aext_32"]>,
  LVXAtomicWidth<i64, "D", 64, ["atomic_load_nonext_64"]>];

// Each instruction in its [rZ] form and its .O twin, off[rZ] with a 27-bit
// signed offset.
foreach W = LVXAtomicWidths in {
  foreach Op = [["atomic_load_add",      "ALADD",  "ALADDSB"],
                ["atomic_load_and",      "ALAND",  "ALANDSB"],
                ["atomic_load_or",       "ALIOR",  "ALIORSB"],
                ["atomic_load_xor",      "ALEOR",  "ALEORSB"],
                ["atomic_load_min",      "ALMIN",  "ALMINSB"],
                ["atomic_load_max",      "ALMAX",  "ALMAXSB"],
                ["atomic_load_umin",     "ALMINU", "ALMINUSB"],
                ["atomic_load_umax",     "ALMAXU", "ALMAXUSB"],
                ["atomic_load_usub_sat", "ALDUS",  "ALDUSSB"],
                // aswap returns the old value, despite the `as' prefix.
                ["atomic_swap",          "ASWAP",  "ASWAPSB"]] in {
    defvar F = !cast<PatFrag>(Op[0] # "_" # W.VT);
    defvar I = !cast<Instruction>(Op[1] # W.S # "_" # Op[2]);
    defvar IO = !cast<Instruction>(Op[1] # W.S # "_" # Op[2] # "_O");
    def : Pat<(i64 (F GPR:$p, GPR:$v)), (I GPR:$p, GPR:$v, 0)>;
    def : Pat<(i64 (F (add GPR:$p, simm27imm:$o), GPR:$v)),
              (IO GPR:$p, GPR:$v, 0, imm:$o)>;
  }

  // There is no atomic subtract: add the negation, as lvx-gcc does.
  defvar SubF = !cast<PatFrag>("atomic_load_sub_" # W.VT);
  defvar AddI = !cast<Instruction>("ALADD" # W.S # "_ALADDSB");
  defvar AddIO = !cast<Instruction>("ALADD" # W.S # "_ALADDSB_O");
  def : Pat<(i64 (SubF GPR:$p, GPR:$v)), (AddI GPR:$p, (NEGD_DBWR GPR:$v), 0)>;
  def : Pat<(i64 (SubF (add GPR:$p, simm27imm:$o), GPR:$v)),
            (AddIO GPR:$p, (NEGD_DBWR GPR:$v), 0, imm:$o)>;

  // Load and store.
  defvar LdI = !cast<Instruction>("AL" # W.S # "_ALSB");
  defvar LdIO = !cast<Instruction>("AL" # W.S # "_ALSB_O");
  foreach L = W.Loads in {
    defvar LdF = !cast<PatFrag>(L);
    def : Pat<(i64 (LdF GPR:$p)), (LdI GPR:$p, 0)>;
    def : Pat<(i64 (LdF (add GPR:$p, simm27imm:$o))), (LdIO GPR:$p, 0, imm:$o)>;
  }
  defvar StF = !cast<PatFrag>("atomic_store_" # W.Bits);
  defvar StI = !cast<Instruction>("AS" # W.S # "_ASSB");
  defvar StIO = !cast<Instruction>("AS" # W.S # "_ASSB_O");
  def : Pat<(StF (i64 GPR:$v), GPR:$p), (StI GPR:$p, GPR:$v, 0)>;
  def : Pat<(StF (i64 GPR:$v), (add GPR:$p, simm27imm:$o)),
            (StIO GPR:$p, GPR:$v, 0, imm:$o)>;

  // Compare-and-swap, the VALUED flavour (boolcas 0, `.v'): the result is the
  // memory's previous contents, so it cannot fail spuriously and weak and
  // strong are one instruction. The pair it reads holds the new value in its
  // LOW register and the expected one in its HIGH register -- MEM_atomic_cas
  // takes `update' before `expected' -- and sub_hi is the low register.
  defvar CasF = !cast<PatFrag>("atomic_cmp_swap_" # W.VT);
  defvar CasI = !cast<Instruction>("ACSWAP" # W.S # "_ACSWAPSB");
  defvar CasIO = !cast<Instruction>("ACSWAP" # W.S # "_ACSWAPSB_O");
  def : Pat<(i64 (CasF GPR:$p, GPR:$cmp, GPR:$new)),
            (CasI GPR:$p, (REG_SEQUENCE GPR128, GPR:$new, sub_hi,
                                                GPR:$cmp, sub_lo), 0, 0)>;
  def : Pat<(i64 (CasF (add GPR:$p, simm27imm:$o), GPR:$cmp, GPR:$new)),
            (CasIO GPR:$p, (REG_SEQUENCE GPR128, GPR:$new, sub_hi,
                                                 GPR:$cmp, sub_lo), 0, 0, imm:$o)>;
}

// 128 bits: acswapq reads a quad, the new value in its low pair.
def atomic_cmp_swap_i128 : PatFrag<(ops node:$ptr, node:$cmp, node:$new),
                                   (atomic_cmp_swap node:$ptr, node:$cmp, node:$new)> {
  let IsAtomic = true;
  let MemoryVT = i128;
}
def : Pat<(i128 (atomic_cmp_swap_i128 GPR:$p, GPR128:$cmp, GPR128:$new)),
          (ACSWAPQ_ACSWAPQB GPR:$p, (REG_SEQUENCE GPR256, GPR128:$new, sub_pair_hi,
                                                          GPR128:$cmp, sub_pair_lo), 0, 0)>;
def : Pat<(i128 (atomic_cmp_swap_i128 (add GPR:$p, simm27imm:$o), GPR128:$cmp, GPR128:$new)),
          (ACSWAPQ_ACSWAPQB_O GPR:$p, (REG_SEQUENCE GPR256, GPR128:$new, sub_pair_hi,
                                                            GPR128:$cmp, sub_pair_lo), 0, 0, imm:$o)>;

// Patterns generated from the machine description (BE/LLVM llvm-patterns.pl).
include "LVXInstrPatterns.td"

//===----------------------------------------------------------------------===//
// Mandatory pointer-register-class override (LLVM requires every target to
// supply this since the PointerLikeRegClass overrides became mandatory;
// see PR #159882 "CodeGen: Make target overrides of PointerLikeRegClass
// mandatory"). This tells the standard pseudo-instructions defined in
// Target.td (LOAD_STACK_GUARD, PREALLOCATED_ARG, PATCHABLE_EVENT_CALL,
// etc.) which concrete register class to use in place of the generic
// ptr_rc placeholder — for LVX, pointers live in GPR.
//===----------------------------------------------------------------------===//

defm : RemapAllTargetPseudoPointerOperands<GPR>;

//===----------------------------------------------------------------------===//
// Instruction info class (required by LLVM)
//===----------------------------------------------------------------------===//

def LVXInstrInfo : InstrInfo;
