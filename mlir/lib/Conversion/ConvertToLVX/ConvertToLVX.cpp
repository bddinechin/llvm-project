//===- ConvertToLVX.cpp - Lower to LVX dialect ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Conversion/ConvertToLVX/ConvertToLVX.h"
#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/Index/IR/IndexDialect.h"
#include "mlir/Dialect/Index/IR/IndexOps.h"
#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/RegisterUnits.h"
#include "mlir/Dialect/LVX/IR/LVXConvention.h"
#include "mlir/Dialect/LVXCF/IR/LVXCF.h"
#include "mlir/Dialect/LVXFunc/IR/LVXFunc.h"
#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"
#include "mlir/Dialect/Math/IR/Math.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/Vector/IR/VectorOps.h"
#include "mlir/Dialect/UB/IR/UBOps.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/TypeUtilities.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Transforms/DialectConversion.h"

#include <optional>

namespace mlir {
#define GEN_PASS_DEF_CONVERTTOLVXPASS
#include "mlir/Conversion/Passes.h.inc"
} // namespace mlir

using namespace mlir;
using mlir::lvx::BcuCond;
using mlir::lvx::FloatComp;
using mlir::lvx::FloatMode;
using mlir::lvx::FloatModeAttr;
using mlir::lvx::IntComp;
using mlir::lvx::RegisterType;
using mlir::lvx::Register;

// Per lvx-mds/lvx-refs' Convention.table, `Convention-lvx_1-regular`, read
// from the generated LVXConvention.inc rather than transcribed.
static constexpr unsigned kMaxAbiArgRegs = lvx::kNumAbiArgRegs;
static constexpr unsigned kMaxAbiResultRegs = lvx::kNumAbiResultRegs;

/// True when `op` or an enclosing op carries `lvx.ignore_fp_flags`.
static bool ignoresFPFlags(Operation *op) {
  for (Operation *p = op; p; p = p->getParentOp())
    if (p->hasAttr(lvx::kIgnoreFPFlagsAttr))
      return true;
  return false;
}

/// May `op` raise an IEEE flag? Upstream calls `arith.addf` and its kin
/// `Pure`, which is right for MLIR and wrong for the sticky flags: the LVX
/// instructions they become are `Pure;RaisesFPFlags` (lvx-mds 471f13b) and the
/// dialect speculates them only under `lvx.ignore_fp_flags`. At this level the
/// test is the type: anything computing on a float may raise, except the few
/// ops that only move or re-sign bits.
static bool mayRaiseFPFlags(Operation *op) {
  if (isa<arith::ConstantOp, arith::SelectOp, arith::BitcastOp, arith::NegFOp,
          math::AbsFOp, math::CopySignOp, vector::BroadcastOp>(op))
    return false;
  auto isFloaty = [](Type t) { return isa<FloatType>(getElementTypeOrSelf(t)); };
  return llvm::any_of(op->getOperandTypes(), isFloaty) ||
         llvm::any_of(op->getResultTypes(), isFloaty);
}

/// The first operation in the arms of `ifOp` that cannot run unconditionally
/// before it, or null when every one can: no regions, no memory effects,
/// speculatable (so no division that can trap), and no FP arithmetic unless
/// the flags are ignored. Operands may come from outside the `scf.if` or from
/// an earlier op of the same arm.
static Operation *firstUnhoistableArmOp(scf::IfOp ifOp) {
  bool ignoreFP = ignoresFPFlags(ifOp);
  for (Region *arm : {&ifOp.getThenRegion(), &ifOp.getElseRegion()}) {
    if (arm->empty())
      continue;
    for (Operation &op : arm->front().without_terminator())
      if (op.getNumRegions() != 0 || !isMemoryEffectFree(&op) ||
          !isSpeculatable(&op) || (!ignoreFP && mayRaiseFPFlags(&op)))
        return &op;
  }
  return nullptr;
}

/// A result-carrying `scf.if` whose arms can all be speculated becomes the
/// arms' ops followed by one `arith.select` per result, which lowers to
/// `cmoved`, `cmoveq`/`cmoveo` or `blend*`. Upstream's `-canonicalize` does
/// the select only when the yielded values are defined *outside* the arms;
/// hoisting first makes every such `scf.if` that shape. Innermost first, so an
/// inner `scf.if` turned into selects can be hoisted out of an outer one.
static void selectsFromSpeculatableIfs(Operation *root) {
  SmallVector<scf::IfOp> ifs;
  root->walk([&](scf::IfOp ifOp) {
    if (ifOp.getNumResults() != 0 && !ifOp.getElseRegion().empty())
      ifs.push_back(ifOp);
  });
  for (scf::IfOp ifOp : ifs) {
    if (firstUnhoistableArmOp(ifOp))
      continue;
    for (Region *arm : {&ifOp.getThenRegion(), &ifOp.getElseRegion()})
      for (Operation &op :
           llvm::make_early_inc_range(arm->front().without_terminator()))
        op.moveBefore(ifOp);
    OpBuilder b(ifOp);
    SmallVector<Value> results;
    for (auto [t, f] : llvm::zip(ifOp.thenYield().getOperands(),
                                 ifOp.elseYield().getOperands()))
      results.push_back(t == f ? t
                               : b.create<arith::SelectOp>(
                                     ifOp.getLoc(), ifOp.getCondition(), t, f));
    ifOp.replaceAllUsesWith(results);
    ifOp.erase();
  }
}

/// A scalar pattern must not fire on a vector-typed op: it would pick a
/// mnemonic by "element width" and, on the way, ask a VectorType for its bit
/// width -- an assertion, not a diagnostic. A vector op either has its own
/// pattern below or has no lowering at all, and then the conversion must
/// *fail*, which is what docs/VectorCoverage.md measures as class D.
static LogicalResult rejectVectors(Operation *op,
                                   ConversionPatternRewriter &rewriter) {
  auto isVector = [](Type t) { return isa<VectorType>(t); };
  if (llvm::any_of(op->getOperandTypes(), isVector) ||
      llvm::any_of(op->getResultTypes(), isVector))
    return rewriter.notifyMatchFailure(op, "no lowering for this op on vectors");
  return success();
}

/// How many ABI registers each of `converted` occupies, and the pinned single
/// register of every slot they cover.
///
/// The slot register comes from `kAbiArgRegs`/`kAbiResultRegs`, the generated
/// tables, never from `static_cast<Register>(slot)` -- which would be correct
/// only because `Convention-lvx_1-regular` happens to start both sets at
/// `$r0` and run them contiguously. Nothing in the ABI promises that, and a
/// description that reordered or renumbered either set would leave this file
/// compiling while silently using the wrong registers.
///
/// **Every ABI slot is one single register**, on all four sides of a call --
/// a function's arguments and results, and a call's operands and results --
/// and a value wider than one register is split across consecutive slots with
/// no alignment padding. That is lvx-gcc's ABI, not a preference here (see the
/// comment in `FuncFuncToLVX`), and a tuple cannot *name* a misaligned base
/// anyway: `PairRegister` has only even bases. Splitting is what gcc's
/// `copyd $r0=$r1; copyd $r1=$r2` is doing when a `v4sf` arrives at `$r1,$r2`.
///
/// This replaced four separate, disagreeing computations. `FuncFuncToLVX`
/// pinned argument slots correctly but pinned a *result* as one wide tuple;
/// `ReturnToLVX` and both halves of `CallToLVX` pinned by operand *index*,
/// one single register each regardless of width. So any function returning a
/// vector, and any call passing or receiving one, produced
/// `lvx.move (!lvx.pair) -> !lvx.reg<rN>` and failed the move's own verifier
/// ("source and result must be the same width"). Only a function's own entry
/// block was right. One helper, so they cannot drift again.
static FailureOr<SmallVector<Type>>
abiSlotTypes(MLIRContext *ctx, TypeRange converted, ArrayRef<Register> regs,
             SmallVectorImpl<unsigned> *widths = nullptr) {
  SmallVector<Type> slots;
  for (Type ty : converted) {
    unsigned width = std::max(1u, lvx::widthOf(ty));
    if (slots.size() + width > regs.size())
      return failure(); // beyond the convention's registers for this role
    for (unsigned k = 0; k != width; ++k)
      slots.push_back(RegisterType::get(ctx, regs[slots.size()]));
    if (widths)
      widths->push_back(width);
  }
  return slots;
}

/// `mv` each register of `v` into its pinned ABI slot, appending them to
/// `into`. A tuple is read out a register at a time with `lvx.lane`, which
/// emits no instruction -- the allocator coalesces a lane into its source --
/// so the only cost is the copies, and those are the ABI's.
static void pinValueIntoSlots(ConversionPatternRewriter &rewriter, Location loc,
                              Value v, ArrayRef<Type> slots,
                              SmallVectorImpl<Value> &into) {
  if (slots.size() == 1) {
    into.push_back(rewriter.create<lvx::MoveOp>(loc, slots.front(), v));
    return;
  }
  // Every lane first, then every move. A lane view is coalesced into its
  // source, so the source and all its lanes are **one** allocation item as
  // wide as the tuple, living until the last of them dies; reading the source
  // out completely before the first pinned write keeps that item from
  // spanning the writes, which is what the allocator's interference sees.
  Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
  SmallVector<Value> parts;
  for (unsigned k = 0, e = slots.size(); k != e; ++k)
    parts.push_back(rewriter.create<lvx::LaneOp>(loc, regTy, v, k));
  for (auto [slot, part] : llvm::zip_equal(slots, parts))
    into.push_back(rewriter.create<lvx::MoveOp>(loc, slot, part));
}

/// The inverse: copy `slots` out of their pinned registers and rebuild one
/// value `width` registers wide. The copies are what make the `lvx.concat`
/// legal -- it places its parts in the result's block, and a part still
/// pinned to an ABI register cannot also be placed there.
static Value unpinValueFromSlots(ConversionPatternRewriter &rewriter,
                                 Location loc, ValueRange slots) {
  MLIRContext *ctx = rewriter.getContext();
  Type regTy = RegisterType::get(ctx, std::nullopt);
  SmallVector<Value> parts;
  for (Value slot : slots)
    parts.push_back(rewriter.create<lvx::MoveOp>(loc, regTy, slot));
  if (parts.size() == 1)
    return parts.front();
  Type tupleTy = parts.size() == 2
                     ? Type(lvx::PairType::get(ctx, std::nullopt))
                     : Type(lvx::QuadType::get(ctx, std::nullopt));
  return rewriter.create<lvx::ConcatOp>(loc, tupleTy, parts);
}

namespace {

//===----------------------------------------------------------------------===//
// Type converter: builtin scalars and memrefs become `!lvx.reg`.
//===----------------------------------------------------------------------===//

class LVXTypeConverter : public TypeConverter {
public:
  LVXTypeConverter(MLIRContext *ctx) {
    addConversion([](Type type) { return type; });
    addConversion([ctx](IntegerType) -> Type {
      return RegisterType::get(ctx, std::nullopt);
    });
    addConversion([ctx](IndexType) -> Type {
      return RegisterType::get(ctx, std::nullopt);
    });
    addConversion([ctx](FloatType) -> Type {
      return RegisterType::get(ctx, std::nullopt);
    });
    addConversion([ctx](MemRefType) -> Type {
      return RegisterType::get(ctx, std::nullopt);
    });
    // A vector is the register tuple that holds it: 128 bits a pair, 256 a
    // quad (lvx-mds/docs/MLIR-backend-design.md §8.7). What the lanes are is
    // not in the type -- it is in which op consumes the tuple, as with
    // `!lvx.reg` and i32/i64/f64. Any other shape has no register to live
    // in and is left unconverted, which fails the conversion loudly.
    addConversion([ctx](VectorType type) -> std::optional<Type> {
      if (type.isScalable() || type.getRank() != 1)
        return std::nullopt;
      // A mask is not data: `vector<Nxi1>` is one bit per lane in an
      // ordinary register, which is what `comp*q`/`fcomp*q` write and what
      // `blend*` and the `masks` prefix read (docs/VectorCoverage.md §1,
      // "Mask granularity"). The lane count is the *masked* vector's, so
      // every tuple shape's lane count is legal; the type says nothing
      // about how wide the masked lanes are, and nothing needs it to.
      if (type.getElementTypeBitWidth() == 1) {
        unsigned lanes = type.getNumElements();
        if (lanes >= 2 && lanes <= 32 && llvm::isPowerOf2_32(lanes))
          return RegisterType::get(ctx, std::nullopt);
        return std::nullopt;
      }
      switch (type.getElementTypeBitWidth() * type.getNumElements()) {
      case 128:
        return lvx::PairType::get(ctx, std::nullopt);
      case 256:
        return lvx::QuadType::get(ctx, std::nullopt);
      }
      return std::nullopt;
    });
  }
};

//===----------------------------------------------------------------------===//
// Small helpers shared by several patterns.
//===----------------------------------------------------------------------===//

/// Bit width of a scalar type for the purposes of picking a `d` (64-bit) or
/// `w` (32-bit) LVX mnemonic. `index` is treated as the native 64-bit
/// register width.
static unsigned getScalarBitWidth(Type type) {
  if (isa<IndexType>(type))
    return 64;
  return type.getIntOrFloatBitWidth();
}

template <typename DOp, typename WOp>
static Value createIntBinary(ConversionPatternRewriter &rewriter, Location loc,
                             unsigned width, Type regTy, Value lhs, Value rhs) {
  if (width <= 32)
    return rewriter.create<WOp>(loc, regTy, lhs, rhs);
  return rewriter.create<DOp>(loc, regTy, lhs, rhs);
}

template <typename DOp, typename WOp>
static Value createFloatBinary(ConversionPatternRewriter &rewriter,
                               Location loc, unsigned width, Type regTy,
                               Value lhs, Value rhs) {
  if (width <= 32)
    return rewriter.create<WOp>(loc, regTy, lhs, rhs);
  return rewriter.create<DOp>(loc, regTy, lhs, rhs);
}

//===----------------------------------------------------------------------===//
// Integer arithmetic
//===----------------------------------------------------------------------===//

/// `Reversed`: the instruction takes `SourceOp`'s operands in the other
/// order. `sbf*` subtracts its FIRST source from its SECOND -- the machine
/// description's order, which is this dialect's too (LVXLaneOps.inc) -- so
/// `arith.subi %a, %b` is `lvx.sbfd %b, %a`.
template <typename SourceOp, typename DOp, typename WOp, bool Reversed = false>
struct IntBinaryToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getType());
    Value lhs = adaptor.getLhs(), rhs = adaptor.getRhs();
    if (Reversed)
      std::swap(lhs, rhs);
    Value result = createIntBinary<DOp, WOp>(rewriter, op.getLoc(), width,
                                             regTy, lhs, rhs);
    rewriter.replaceOp(op, result);
    return success();
  }
};

using AddIToLVX = IntBinaryToLVX<arith::AddIOp, lvx::AdddOp, lvx::AddwOp>;

// Scalar integer min/max, which had no lowering until the `vector.reduction`
// accumulator fold needed it: a `minsi` reduction folds its accumulator with
// `arith.minsi`, and that failing to legalize is how the gap surfaced. (The
// float four already existed, below, with the NaN-split note that matters
// for them.) Lane-wise min/max was always there -- `VMinSIToLVX` and company
// -- so this was a scalar-only hole.
using MinSIToLVX = IntBinaryToLVX<arith::MinSIOp, lvx::MindOp, lvx::MinwOp>;
using MaxSIToLVX = IntBinaryToLVX<arith::MaxSIOp, lvx::MaxdOp, lvx::MaxwOp>;
using MinUIToLVX = IntBinaryToLVX<arith::MinUIOp, lvx::MinudOp, lvx::MinuwOp>;
using MaxUIToLVX = IntBinaryToLVX<arith::MaxUIOp, lvx::MaxudOp, lvx::MaxuwOp>;
using SubIToLVX =
    IntBinaryToLVX<arith::SubIOp, lvx::SbfdOp, lvx::SbfwOp, /*Reversed=*/true>;
using MulIToLVX = IntBinaryToLVX<arith::MulIOp, lvx::MuldOp, lvx::MulwOp>;
using AndIToLVX = IntBinaryToLVX<arith::AndIOp, lvx::AnddOp, lvx::AndwOp>;
using OrIToLVX  = IntBinaryToLVX<arith::OrIOp,  lvx::IordOp, lvx::IorwOp>;
using XOrIToLVX = IntBinaryToLVX<arith::XOrIOp, lvx::EordOp, lvx::EorwOp>;
using ShLIToLVX  = IntBinaryToLVX<arith::ShLIOp,  lvx::SlldOp, lvx::SllwOp>;
using ShRSIToLVX = IntBinaryToLVX<arith::ShRSIOp, lvx::SradOp, lvx::SrawOp>;
using ShRUIToLVX = IntBinaryToLVX<arith::ShRUIOp, lvx::SrldOp, lvx::SrlwOp>;

// Signed/unsigned divide and remainder: LVX only offers a fused divide-modulo
// instruction, so each of {div,rem}{s,u}i independently emits its own
// `divmod{d,w}{,u}` and reads the quotient or remainder out of its result.
// That result is one `!lvx.pair` -- the hardware writes an aligned register
// pair, quotient in the even register -- and the lane it wants is an
// `lvx.lane` view, which costs no instruction once the pair is allocated
// (lvx-mlir/docs/RegisterAllocation.md, "Lane views"). This duplicates the
// divmod computation when a kernel needs both quotient and remainder from
// the same operands; a future CSE pass can merge them.
template <typename SourceOp, typename DOp, typename WOp, unsigned Lane>
struct DivModToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    Type pairTy = lvx::PairType::get(rewriter.getContext());
    unsigned width = getScalarBitWidth(op.getType());
    Value divmod;
    if (width <= 32)
      divmod = rewriter.create<WOp>(op.getLoc(), pairTy, adaptor.getLhs(),
                                    adaptor.getRhs());
    else
      divmod = rewriter.create<DOp>(op.getLoc(), pairTy, adaptor.getLhs(),
                                    adaptor.getRhs());
    rewriter.replaceOpWithNewOp<lvx::LaneOp>(op, regTy, divmod, Lane);
    return success();
  }
};

using DivSIToLVX = DivModToLVX<arith::DivSIOp, lvx::DivmoddOp, lvx::DivmodwOp, 0>;
using DivUIToLVX = DivModToLVX<arith::DivUIOp, lvx::DivmodudOp, lvx::DivmoduwOp, 0>;
using RemSIToLVX = DivModToLVX<arith::RemSIOp, lvx::DivmoddOp, lvx::DivmodwOp, 1>;
using RemUIToLVX = DivModToLVX<arith::RemUIOp, lvx::DivmodudOp, lvx::DivmoduwOp, 1>;

//===----------------------------------------------------------------------===//
// Float arithmetic
//===----------------------------------------------------------------------===//

/// `Reversed` as for IntBinaryToLVX: `fsbf*` subtracts its first source from
/// its second.
template <typename SourceOp, typename DOp, typename WOp, bool Reversed = false>
struct FloatBinaryToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getType());
    Value lhs = adaptor.getLhs(), rhs = adaptor.getRhs();
    if (Reversed)
      std::swap(lhs, rhs);
    Value result = createFloatBinary<DOp, WOp>(rewriter, op.getLoc(), width,
                                               regTy, lhs, rhs);
    rewriter.replaceOp(op, result);
    return success();
  }
};

using AddFToLVX = FloatBinaryToLVX<arith::AddFOp, lvx::FadddOp, lvx::FaddwOp>;
using SubFToLVX = FloatBinaryToLVX<arith::SubFOp, lvx::FsbfdOp, lvx::FsbfwOp,
                                   /*Reversed=*/true>;
using MulFToLVX = FloatBinaryToLVX<arith::MulFOp, lvx::FmuldOp, lvx::FmulwOp>;
using DivFToLVX = FloatBinaryToLVX<arith::DivFOp, lvx::FdivdOp, lvx::FdivwOp>;


// `math.fma a, b, c` is `a*b + c` -- the same operand order as real
// `FFMAD`/`FFMAW`, whose `c` is the accumulator. Note the real instruction
// has only *two* explicit source registers (`ffmaw $rW = $rZ, $rY`): the
// destination doubles as `c`. That tie is not expressed here; the register
// allocator coalesces the `c` operand with the result into one physical
// register (lvx-mlir/docs/RegisterAllocation.md, "`ffma`/`ffms` accumulator
// coalescing"), and -lvx-emit-asm prints the two-source form.
//
// Only `math.fma` maps here, never a `mulf`+`addf` pair: fusing rounds once
// where the pair rounds twice, so silently contracting them would change
// results behind the author's back. Requiring the source to say `math.fma`
// keeps that an explicit choice.
static FailureOr<Value> lowerVectorFma(ConversionPatternRewriter &rewriter,
                                       const TypeConverter &typeConverter,
                                       Operation *op, Value lhs, Value rhs,
                                       Value acc, Value originalLhs,
                                       Value originalRhs);

// `math.fma` on a vector type -- what the affine super-vectorizer emits for
// a vectorized `math.fma`, where `vector.fma` is what a hand-written vector
// kernel says -- is the same instruction as `vector.fma` (below).
struct FmaToLVX : public OpConversionPattern<math::FmaOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(math::FmaOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (isa<VectorType>(op.getType())) {
      FailureOr<Value> result = lowerVectorFma(
          rewriter, *getTypeConverter(), op, adaptor.getA(), adaptor.getB(),
          adaptor.getC(), op.getA(), op.getB());
      if (failed(result))
        return failure();
      rewriter.replaceOp(op, *result);
      return success();
    }
    Type regTy = getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getType());
    Value result;
    if (width <= 32)
      result = rewriter.create<lvx::FfmawOp>(op.getLoc(), regTy,
                                             adaptor.getA(), adaptor.getB(),
                                             adaptor.getC());
    else
      result = rewriter.create<lvx::FfmadOp>(op.getLoc(), regTy,
                                             adaptor.getA(), adaptor.getB(),
                                             adaptor.getC());
    rewriter.replaceOp(op, result);
    return success();
  }
};

// arith.negf has no direct LVX opcode; lower to `0.0 - operand`.
// Float min/max have the same shape as an integer binary op: two operands,
// no rounding-mode modifier, because a selection has nothing to round.
template <typename SourceOp, typename DOp, typename WOp>
using FloatMinMaxToLVX = IntBinaryToLVX<SourceOp, DOp, WOp>;

// The pairing here is the whole point, and it is exact because MLIR draws
// the same distinction the ISA does:
//
//   arith.minimumf  IEEE 754-2019 minimum -- propagates NaN  -> fmind
//   arith.minnumf   IEEE 754-2008 minNum  -- returns non-NaN -> fminnd
//
// Swapping them is invisible on every non-NaN input, which is exactly how
// the same mistake survived in lvx-gcc until 2026-08-04.
using MinimumFToLVX = FloatMinMaxToLVX<arith::MinimumFOp, lvx::FmindOp, lvx::FminwOp>;
using MaximumFToLVX = FloatMinMaxToLVX<arith::MaximumFOp, lvx::FmaxdOp, lvx::FmaxwOp>;
using MinNumFToLVX  = FloatMinMaxToLVX<arith::MinNumFOp, lvx::FminndOp, lvx::FminnwOp>;
using MaxNumFToLVX  = FloatMinMaxToLVX<arith::MaxNumFOp, lvx::FmaxndOp, lvx::FmaxnwOp>;

// Unary float ops with no modifier.
template <typename SourceOp, typename DOp, typename WOp>
struct FloatUnaryToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getType());
    Value result;
    if (width <= 32)
      result = rewriter.create<WOp>(op.getLoc(), regTy, adaptor.getOperand());
    else
      result = rewriter.create<DOp>(op.getLoc(), regTy, adaptor.getOperand());
    rewriter.replaceOp(op, result);
    return success();
  }
};

using AbsFToLVX = FloatUnaryToLVX<math::AbsFOp, lvx::FabsdOp, lvx::FabswOp>;

// Integer bit-counting and absolute value, all ALU_BWRW on the 32-bit side.
// CLS ("count leading sign bits") and the saturating negate/abs have no MLIR
// counterpart, so they are modelled in the dialect but unreachable here.
using CtlzToLVX  = FloatUnaryToLVX<math::CountLeadingZerosOp, lvx::ClzdOp, lvx::ClzwOp>;
using CttzToLVX  = FloatUnaryToLVX<math::CountTrailingZerosOp, lvx::CtzdOp, lvx::CtzwOp>;
using CtpopToLVX = FloatUnaryToLVX<math::CtPopOp, lvx::CbsdOp, lvx::CbswOp>;
using AbsIToLVX  = FloatUnaryToLVX<math::AbsIOp, lvx::AbsdOp, lvx::AbswOp>;

// `arith.negf` used to lower to `0.0 - x` via fsbfd, for want of a negate
// instruction. That is wrong on a signed zero: IEEE gives 0.0 - 0.0 = +0.0
// under round-to-nearest, where negating +0.0 must give -0.0. `fnegd` is a
// sign-bit flip, exact for zeros and NaNs alike.
using NegFToLVX = FloatUnaryToLVX<arith::NegFOp, lvx::FnegdOp, lvx::FnegwOp>;

// Unary float ops that carry a rounding mode. One instruction covers the
// whole round-to-integral family; only the modifier differs.
template <typename SourceOp, typename DOp, typename WOp, FloatMode Mode>
struct FloatUnaryModeToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getType());
    Value result;
    if (width <= 32)
      result = rewriter.create<WOp>(
          op.getLoc(), regTy, adaptor.getOperand(),
          lvx::FloatModeAttr::get(rewriter.getContext(), Mode));
    else
      result = rewriter.create<DOp>(
          op.getLoc(), regTy, adaptor.getOperand(),
          lvx::FloatModeAttr::get(rewriter.getContext(), Mode));
    rewriter.replaceOp(op, result);
    return success();
  }
};

// sqrt takes the CS rounding mode, which is now spelled by *absence* of the
// attribute -- so it uses the no-mode unary template, not the mode-carrying
// one. Only frint's directed variants name a mode.
using SqrtToLVX = FloatUnaryToLVX<math::SqrtOp, lvx::FsqrtdOp, lvx::FsqrtwOp>;
// `fround`'s directed modes give the whole round-to-integral family, and the
// family letter is load-bearing: **FROUND, not FRINT**.
//
// Both round to an integral value in the floating-point format and take the
// direction from the `floatmode` modifier. They differ in one flag: FRINT is
// IEEE-754's roundToIntegralExact and *raises inexact* when the rounding
// changed the value, FROUND is roundToIntegral and does not
// (`Instruction.yml`, FROUNDD: "FRINTD without the inexact exception").
//
// Every rounding op MLIR has is an exact operation that must not raise
// inexact -- `math.floor`/`ceil`/`trunc`/`round`/`roundeven` are C's floor,
// ceil, trunc, round and roundeven, and none of them is rint. So FRINT
// implements none of them, and until FROUND* landed (lvx-mds d7116fb,
// 2026-10-11) these five lowered to `frint*` with a directed mode and raised
// a flag the source does not permit -- invisible on every input whose
// rounding is exact, which is what made it survive.
//
// Nothing here is FRINT's: MLIR has no `rint`/`nearbyint` op (the pair would
// be `frint` with the CS mode and `fround` with it), so `frint*` is modelled
// in the dialect and unreachable from this lowering, like `cls`. lvx-gcc
// draws the same line, pattern for pattern, in `scalar.md`'s `lvx_fround`.
using RoundEvenToLVX = FloatUnaryModeToLVX<math::RoundEvenOp, lvx::FrounddOp,
                                           lvx::FroundwOp, FloatMode::rn>;
// Named for math.trunc (round toward zero) -- distinct from the existing
// TruncFToLVX, which is arith.truncf, a width narrowing.
using MathTruncToLVX = FloatUnaryModeToLVX<math::TruncOp, lvx::FrounddOp,
                                           lvx::FroundwOp, FloatMode::rz>;
using FloorToLVX     = FloatUnaryModeToLVX<math::FloorOp, lvx::FrounddOp,
                                           lvx::FroundwOp, FloatMode::rd>;
using CeilToLVX      = FloatUnaryModeToLVX<math::CeilOp, lvx::FrounddOp,
                                           lvx::FroundwOp, FloatMode::ru>;
// math.round is round-half-away-from-zero, which is `.rm` ("ties to max
// magnitude"), not `.rn`.
using RoundToLVX     = FloatUnaryModeToLVX<math::RoundOp, lvx::FrounddOp,
                                           lvx::FroundwOp, FloatMode::rm>;
//===----------------------------------------------------------------------===//
// Comparisons
//===----------------------------------------------------------------------===//

static IntComp mapCmpIPredicate(arith::CmpIPredicate pred) {
  switch (pred) {
  case arith::CmpIPredicate::eq:  return IntComp::eq;
  case arith::CmpIPredicate::ne:  return IntComp::ne;
  case arith::CmpIPredicate::slt: return IntComp::lt;
  case arith::CmpIPredicate::sle: return IntComp::le;
  case arith::CmpIPredicate::sgt: return IntComp::gt;
  case arith::CmpIPredicate::sge: return IntComp::ge;
  case arith::CmpIPredicate::ult: return IntComp::ltu;
  case arith::CmpIPredicate::ule: return IntComp::leu;
  case arith::CmpIPredicate::ugt: return IntComp::gtu;
  case arith::CmpIPredicate::uge: return IntComp::geu;
  }
  llvm_unreachable("unhandled arith::CmpIPredicate");
}

struct CmpIToLVX : public OpConversionPattern<arith::CmpIOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::CmpIOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getLhs().getType());
    IntComp pred = mapCmpIPredicate(op.getPredicate());
    Value result =
        width <= 32
            ? rewriter.create<lvx::CompwOp>(op.getLoc(), regTy, pred,
                                               adaptor.getLhs(), adaptor.getRhs())
                  .getResult()
            : rewriter.create<lvx::CompdOp>(op.getLoc(), regTy, pred,
                                               adaptor.getLhs(), adaptor.getRhs())
                  .getResult();
    rewriter.replaceOp(op, result);
    return success();
  }
};

namespace {
struct FloatCompMapping {
  FloatComp pred;
  bool swapOperands;
};
} // namespace

// LVX's `floatcomp` modifier only directly encodes 8 relations
// (one/ueq/oeq/une/olt/uge/oge/ult, per Description.yml). The remaining
// arith predicates that have a clean operand-swap equivalent are handled
// that way; `ord`/`uno`/always-true/always-false have no direct hardware
// support here and are left unconverted (arith's own folder eliminates the
// always-true/false cases in practice; `ord`/`uno` are rare in the kernels
// this dialect targets and are a follow-up once needed).
static std::optional<FloatCompMapping>
mapCmpFPredicate(arith::CmpFPredicate pred) {
  switch (pred) {
  case arith::CmpFPredicate::OEQ: return FloatCompMapping{FloatComp::oeq, false};
  case arith::CmpFPredicate::ONE: return FloatCompMapping{FloatComp::one, false};
  case arith::CmpFPredicate::UEQ: return FloatCompMapping{FloatComp::ueq, false};
  case arith::CmpFPredicate::UNE: return FloatCompMapping{FloatComp::une, false};
  case arith::CmpFPredicate::OLT: return FloatCompMapping{FloatComp::olt, false};
  case arith::CmpFPredicate::OGE: return FloatCompMapping{FloatComp::oge, false};
  case arith::CmpFPredicate::ULT: return FloatCompMapping{FloatComp::ult, false};
  case arith::CmpFPredicate::UGE: return FloatCompMapping{FloatComp::uge, false};
  case arith::CmpFPredicate::OGT: return FloatCompMapping{FloatComp::olt, true};
  case arith::CmpFPredicate::OLE: return FloatCompMapping{FloatComp::oge, true};
  case arith::CmpFPredicate::UGT: return FloatCompMapping{FloatComp::ult, true};
  case arith::CmpFPredicate::ULE: return FloatCompMapping{FloatComp::uge, true};
  default:
    return std::nullopt;
  }
}

struct CmpFToLVX : public OpConversionPattern<arith::CmpFOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::CmpFOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    std::optional<FloatCompMapping> mapping = mapCmpFPredicate(op.getPredicate());
    if (!mapping)
      return rewriter.notifyMatchFailure(
          op, "unsupported floating-point comparison predicate");
    Type regTy = getTypeConverter()->convertType(op.getType());
    unsigned width = getScalarBitWidth(op.getLhs().getType());
    Value lhs = mapping->swapOperands ? adaptor.getRhs() : adaptor.getLhs();
    Value rhs = mapping->swapOperands ? adaptor.getLhs() : adaptor.getRhs();
    Value result =
        width <= 32
            ? rewriter.create<lvx::FcompwOp>(op.getLoc(), regTy,
                                                mapping->pred, lhs, rhs)
                  .getResult()
            : rewriter.create<lvx::FcompdOp>(op.getLoc(), regTy,
                                                mapping->pred, lhs, rhs)
                  .getResult();
    rewriter.replaceOp(op, result);
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Constant / select
//===----------------------------------------------------------------------===//

struct ConstantToLVX : public OpConversionPattern<arith::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::ConstantOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::LiOp>(op, regTy,
                                              cast<TypedAttr>(op.getValue()));
    return success();
  }
};

struct IndexConstantToLVX : public OpConversionPattern<index::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(index::ConstantOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::LiOp>(op, regTy,
                                              cast<TypedAttr>(op.getValueAttr()));
    return success();
  }
};

// Backed by CMOVED, testing the (already 0/1-valued) condition register
// against `wnez` (word not equal zero).
struct SelectToLVX : public OpConversionPattern<arith::SelectOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::SelectOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::CmovedOp>(
        op, regTy, BcuCond::wnez, adaptor.getCondition(),
        adaptor.getTrueValue(), adaptor.getFalseValue());
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Casts
//===----------------------------------------------------------------------===//

// Truncation/bitcast are no-ops at the register level: LVX registers are
// always 64 bits wide, and narrower-width instructions simply read fewer of
// those bits, so no actual truncation instruction is needed.
template <typename SourceOp>
struct NoopCastToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::MoveOp>(op, regTy, adaptor.getIn());
    return success();
  }
};

using TruncIToLVX = NoopCastToLVX<arith::TruncIOp>;

struct BitcastToLVX : public OpConversionPattern<arith::BitcastOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::BitcastOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::BitcastOp>(op, regTy, adaptor.getIn());
    return success();
  }
};

// Sign/zero-extend dispatch on the *source* width: LVX's synthetic
// extend-to-double-word instructions always widen into a full 64-bit
// register regardless of the IR's nominal destination width.
template <typename SourceOp, bool IsSigned>
struct ExtIToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned inWidth = getScalarBitWidth(op.getIn().getType());
    Location loc = op.getLoc();
    Value in = adaptor.getIn();
    Value result;
    if (inWidth == 1) {
      // i1 -> wider: our compares/constants already store exactly 0 or 1 in
      // the full register. Zero-extension is therefore a no-op; sign
      // extension of a 1-bit value maps 1 -> all-ones, computed as `0 - x`:
      // `sbfd x, 0`, x subtracted from zero.
      if (IsSigned) {
        Value zero = rewriter.create<lvx::LiOp>(
            loc, regTy, rewriter.getI64IntegerAttr(0));
        result = rewriter.create<lvx::SbfdOp>(loc, regTy, in, zero);
      } else {
        result = rewriter.create<lvx::MoveOp>(loc, regTy, in);
      }
    } else if (inWidth <= 8) {
      result = IsSigned ? rewriter.create<lvx::SxbdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxbdOp>(loc, regTy, in).getResult();
    } else if (inWidth <= 16) {
      result = IsSigned ? rewriter.create<lvx::SxhdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxhdOp>(loc, regTy, in).getResult();
    } else if (inWidth <= 32) {
      result = IsSigned ? rewriter.create<lvx::SxwdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxwdOp>(loc, regTy, in).getResult();
    } else {
      // Already 64 bits: extension is a no-op.
      result = rewriter.create<lvx::MoveOp>(loc, regTy, in);
    }
    rewriter.replaceOp(op, result);
    return success();
  }
};

using ExtSIToLVX = ExtIToLVX<arith::ExtSIOp, /*IsSigned=*/true>;
using ExtUIToLVX = ExtIToLVX<arith::ExtUIOp, /*IsSigned=*/false>;

template <typename SourceOp, typename TargetOp>
struct UnaryCastToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<TargetOp>(op, regTy, adaptor.getIn());
    return success();
  }
};

using SIToFPToLVX = UnaryCastToLVX<arith::SIToFPOp, lvx::SitofpOp>;
using UIToFPToLVX = UnaryCastToLVX<arith::UIToFPOp, lvx::UitofpOp>;
using FPToSIToLVX = UnaryCastToLVX<arith::FPToSIOp, lvx::FptosiOp>;
using FPToUIToLVX = UnaryCastToLVX<arith::FPToUIOp, lvx::FptouiOp>;

struct TruncFToLVX : public OpConversionPattern<arith::TruncFOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::TruncFOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::FdtofwOp>(op, regTy, adaptor.getIn());
    return success();
  }
};

struct ExtFToLVX : public OpConversionPattern<arith::ExtFOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::ExtFOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::FwtofdOp>(op, regTy, adaptor.getIn());
    return success();
  }
};

// index_cast(ui) behaves like sign/zero-extend when widening and like a
// no-op truncation when narrowing/same-width (register width is always 64).
template <typename SourceOp, bool IsSigned>
struct IndexCastToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    if (failed(rejectVectors(op, rewriter)))
      return failure();
    Type regTy = this->getTypeConverter()->convertType(op.getType());
    unsigned inWidth = getScalarBitWidth(op.getIn().getType());
    unsigned outWidth = getScalarBitWidth(op.getOut().getType());
    Location loc = op.getLoc();
    Value in = adaptor.getIn();
    Value result;
    if (inWidth >= outWidth) {
      result = rewriter.create<lvx::MoveOp>(loc, regTy, in);
    } else if (inWidth <= 8) {
      result = IsSigned ? rewriter.create<lvx::SxbdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxbdOp>(loc, regTy, in).getResult();
    } else if (inWidth <= 16) {
      result = IsSigned ? rewriter.create<lvx::SxhdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxhdOp>(loc, regTy, in).getResult();
    } else {
      result = IsSigned ? rewriter.create<lvx::SxwdOp>(loc, regTy, in).getResult()
                        : rewriter.create<lvx::ZxwdOp>(loc, regTy, in).getResult();
    }
    rewriter.replaceOp(op, result);
    return success();
  }
};

using IndexCastToLVXPat   = IndexCastToLVX<arith::IndexCastOp, /*IsSigned=*/true>;
using IndexCastUIToLVXPat = IndexCastToLVX<arith::IndexCastUIOp, /*IsSigned=*/false>;

//===----------------------------------------------------------------------===//
// MemRef load / store: linearize static-shape memref indices into a base
// register + byte offset, then emit a base+offset LVX load/store.
//===----------------------------------------------------------------------===//

static FailureOr<Value> computeAddress(ConversionPatternRewriter &rewriter,
                                       Location loc, MemRefType memrefType,
                                       Value base, ValueRange indices,
                                       Type regTy) {
  if (!memrefType.hasStaticShape())
    return failure();
  int64_t offset;
  SmallVector<int64_t> strides;
  if (failed(memrefType.getStridesAndOffset(strides, offset)))
    return failure();

  unsigned elemBits = getScalarBitWidth(memrefType.getElementType());
  int64_t elemBytes = std::max<int64_t>(1, elemBits / 8);

  Value address = base;
  for (auto [index, stride] : llvm::zip(indices, strides)) {
    int64_t byteStride = stride * elemBytes;
    Value strideConst = rewriter.create<lvx::LiOp>(
        loc, regTy, rewriter.getI64IntegerAttr(byteStride));
    Value term = rewriter.create<lvx::MuldOp>(loc, regTy, index, strideConst);
    address = rewriter.create<lvx::AdddOp>(loc, regTy, address, term);
  }
  if (offset != 0) {
    Value offsetConst = rewriter.create<lvx::LiOp>(
        loc, regTy, rewriter.getI64IntegerAttr(offset * elemBytes));
    address = rewriter.create<lvx::AdddOp>(loc, regTy, address, offsetConst);
  }
  return address;
}

/// `memref.distinct_objects` emits nothing: each result is its operand's
/// register. What it asserts has already been read -- the pass tags every
/// access with the objects it reaches before converting (MemoryObjects.h).
struct DistinctObjectsToLVX
    : public OpConversionPattern<memref::DistinctObjectsOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(memref::DistinctObjectsOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    rewriter.replaceOp(op, adaptor.getOperands());
    return success();
  }
};

struct MemRefLoadToLVX : public OpConversionPattern<memref::LoadOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(memref::LoadOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto memrefType = cast<MemRefType>(op.getMemref().getType());
    Type regTy = getTypeConverter()->convertType(op.getType());
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getMemref(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    auto zeroOffset = rewriter.getI64IntegerAttr(0);
    unsigned bits = getScalarBitWidth(memrefType.getElementType());
    Value result;
    if (bits <= 8)
      result = rewriter.create<lvx::LbzOp>(op.getLoc(), regTy, *address, zeroOffset);
    else if (bits <= 16)
      result = rewriter.create<lvx::LhzOp>(op.getLoc(), regTy, *address, zeroOffset);
    else if (bits <= 32)
      result = rewriter.create<lvx::LwzOp>(op.getLoc(), regTy, *address, zeroOffset);
    else
      result = rewriter.create<lvx::LdOp>(op.getLoc(), regTy, *address, zeroOffset);
    lvx::copyMemoryTags(op, result.getDefiningOp());
    rewriter.replaceOp(op, result);
    return success();
  }
};

struct MemRefStoreToLVX : public OpConversionPattern<memref::StoreOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(memref::StoreOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto memrefType = cast<MemRefType>(op.getMemref().getType());
    Type regTy = getTypeConverter()->convertType(memrefType);
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getMemref(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    auto zeroOffset = rewriter.getI64IntegerAttr(0);
    unsigned bits = getScalarBitWidth(memrefType.getElementType());
    if (bits <= 8)
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::SbOp>(op, adaptor.getValue(), *address, zeroOffset));
    else if (bits <= 16)
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::ShOp>(op, adaptor.getValue(), *address, zeroOffset));
    else if (bits <= 32)
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::SwOp>(op, adaptor.getValue(), *address, zeroOffset));
    else
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::SdOp>(op, adaptor.getValue(), *address, zeroOffset));
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Vectors (lvx-mds/docs/MLIR-backend-design.md §8.7): the four ops the
// vectorised `mymma` needs, over the tuple types. `vector.load`/`store` are
// the memref patterns above at tuple width -- the same address, `lq`/`sq`
// (`lo`/`so` for a quad) instead of a scalar access; `vector.broadcast` is
// the ISA's splat of a scalar by element width; `vector.fma` is `ffmawq`/
// `ffmadp`, the only element shapes the ISA has a pair fma for.
//===----------------------------------------------------------------------===//

/// The tuple width in units of a converted vector type, or 0.
static unsigned tupleWidth(Type converted) {
  return lvx::widthOf(converted) > 1 ? lvx::widthOf(converted) : 0;
}

struct VectorLoadToLVX : public OpConversionPattern<vector::LoadOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::LoadOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto memrefType = cast<MemRefType>(op.getBase().getType());
    Type tupleTy = getTypeConverter()->convertType(op.getType());
    Type regTy = getTypeConverter()->convertType(memrefType);
    if (!tupleTy || !tupleWidth(tupleTy))
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getBase(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    auto zeroOffset = rewriter.getI64IntegerAttr(0);
    if (tupleWidth(tupleTy) == 2)
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::LqOp>(op, tupleTy, *address, zeroOffset));
    else
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::LoOp>(op, tupleTy, *address, zeroOffset));
    return success();
  }
};

struct VectorStoreToLVX : public OpConversionPattern<vector::StoreOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::StoreOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto memrefType = cast<MemRefType>(op.getBase().getType());
    Type regTy = getTypeConverter()->convertType(memrefType);
    unsigned width = tupleWidth(adaptor.getValueToStore().getType());
    if (!width)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getBase(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    auto zeroOffset = rewriter.getI64IntegerAttr(0);
    if (width == 2)
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::SqOp>(
          op, adaptor.getValueToStore(), *address, zeroOffset));
    else
      lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::SoOp>(
          op, adaptor.getValueToStore(), *address, zeroOffset));
    return success();
  }
};

// The `memref.load` a `vector.broadcast` to a quad splats, when the ISA
// loads and splats in one instruction: `l{b,h,w,d}so` (lvx-2) fill a quad
// from one lane in memory, so the splat leaves the dependence chain
// (address -> load -> splat -> fma becomes address -> load -> fma). The load
// must have no other use -- otherwise the scalar is wanted too, and a load
// plus a splat beats two loads. There is no pair form (`lwsq`): a pair
// broadcast stays `lwz` + `splatwq`.
static memref::LoadOp splatLoadOf(vector::BroadcastOp bcast,
                                  const TypeConverter &typeConverter) {
  auto load = bcast.getSource().getDefiningOp<memref::LoadOp>();
  if (!load || !load->hasOneUse())
    return {};
  Type tupleTy = typeConverter.convertType(bcast.getType());
  if (!tupleTy || tupleWidth(tupleTy) != 4)
    return {};
  unsigned bits = getScalarBitWidth(load.getType());
  if (bits != 8 && bits != 16 && bits != 32 && bits != 64)
    return {};
  return load;
}

/// `splat{b,h,w,d}q $d = $s` by element width, filling a pair; null when the
/// ISA has no splat for the width.
static Value createSplat(ConversionPatternRewriter &rewriter, Location loc,
                         Type pairTy, unsigned elemBits, Value scalar) {
  switch (elemBits) {
  case 8:
    return rewriter.create<lvx::SplatbqOp>(loc, pairTy, scalar);
  case 16:
    return rewriter.create<lvx::SplathqOp>(loc, pairTy, scalar);
  case 32:
    return rewriter.create<lvx::SplatwqOp>(loc, pairTy, scalar);
  case 64:
    return rewriter.create<lvx::SplatdqOp>(loc, pairTy, scalar);
  default:
    return {};
  }
}

/// A splat vector constant: the element into a register, then the splat. Two
/// ops, and the `lvx.li` is loop-invariant. Only a splat -- an arbitrary
/// `dense<[...]>` would be a constant pool this back end does not have, and
/// stays class D.
///
/// This is not only for source-written constants: a `vector.maskedload` whose
/// `pass_thru` is the zero vector consumes the constant rather than the
/// value, so the constant is left dead -- and `applyFullConversion` legalizes
/// dead ops too.
// `ub.poison` is "any value will do", so zero is a legal refinement of it and
// the cheapest one to name. Rather than materialize it here, hand the op to
// the zero-constant patterns above -- `arith.constant` is illegal in this
// conversion, so the framework lowers the replacement in turn, and poison
// then costs exactly what a zero constant costs (one `maked`, plus a splat
// for a pair) with no second code path to keep in step.
//
// It matters out of proportion to its size: `-canonicalize` introduces
// `ub.poison` for a dead `vector.transfer_read` padding value, which is why
// examples/build-kernel.sh's bridging step had to leave canonicalization out.
struct PoisonToLVX : public OpConversionPattern<ub::PoisonOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(ub::PoisonOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto zero = rewriter.getZeroAttr(op.getType());
    if (!zero)
      return rewriter.notifyMatchFailure(op, "no zero attribute for this type");
    rewriter.replaceOpWithNewOp<arith::ConstantOp>(op, op.getType(),
                                                   cast<TypedAttr>(zero));
    return success();
  }
};

struct VectorSplatConstantToLVX : public OpConversionPattern<arith::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::ConstantOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    if (!vecTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    auto dense = dyn_cast<DenseElementsAttr>(op.getValue());
    if (!dense || !dense.isSplat())
      return rewriter.notifyMatchFailure(op, "only a splat constant");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleWidth(tupleTy);
    if (units != 2 && units != 4)
      return rewriter.notifyMatchFailure(op, "no register tuple for this shape");
    auto scalarAttr = dyn_cast<TypedAttr>(dense.getSplatValue<Attribute>());
    if (!scalarAttr)
      return rewriter.notifyMatchFailure(op, "no scalar attribute to load");
    Location loc = op.getLoc();
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
    unsigned elemBits = vecTy.getElementTypeBitWidth();

    // 64-bit lanes: `makedp` **is** the splat constant when the value is a
    // sign-extended 32-bit one. It writes that immediate, extended to 64
    // bits, into both double words of a pair, so neither the `li` nor the
    // `splatdq` is needed -- one instruction where this used to take two.
    // Its one immediate form is 32 bits with no `.X`/`.Y` (lvx-mds c389303,
    // 2026-11-10), so a wider value -- an f64 bit pattern, typically -- takes
    // the `li` + splat path below, whose `maked` does carry 64 bits.
    //
    // A quad is two of them, for the reason the splat path below gives: the
    // concat places its parts at offsets and needs them distinct.
    if (elemBits == 64) {
      std::optional<int64_t> bits;
      if (auto i = dyn_cast<IntegerAttr>(scalarAttr))
        bits = i.getValue().getSExtValue();
      else if (auto f = dyn_cast<FloatAttr>(scalarAttr))
        bits = f.getValue().bitcastToAPInt().getSExtValue();
      if (bits && llvm::isInt<32>(*bits)) {
        auto imm = rewriter.getI64IntegerAttr(*bits);
        if (units == 2) {
          rewriter.replaceOpWithNewOp<lvx::MakedpImmOp>(op, tupleTy, imm);
          return success();
        }
        Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
        Value part[2];
        for (unsigned k = 0; k != 2; ++k)
          part[k] = rewriter.create<lvx::MakedpImmOp>(loc, pairTy, imm);
        rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy,
                                                   ValueRange{part[0], part[1]});
        return success();
      }
    }

    Value scalar = rewriter.create<lvx::LiOp>(loc, regTy, scalarAttr);
    if (units == 2) {
      Value result = createSplat(rewriter, loc, tupleTy, elemBits, scalar);
      if (!result)
        return rewriter.notifyMatchFailure(op, "no splat for this element width");
      rewriter.replaceOp(op, result);
      return success();
    }

    // A quad. There is no quad `splat*` and no composite for one, but a
    // *constant* needs neither: every lane is the same value, so both halves
    // are the same pair and it is two `splat*q` over one `li`.
    //
    // Two separate ops rather than one value used twice, because `lvx.concat`
    // places its parts at offsets and so needs them distinct. `-cse` will
    // merge them back into one and the allocator's `splitRepeatedConcatParts`
    // puts the copy back where the tuple needs two registers -- which is the
    // machinery that already exists for this exact shape
    // (RegisterAllocation.md, Step 4).
    Value half[2];
    for (unsigned k = 0; k != 2; ++k) {
      Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
      half[k] = createSplat(rewriter, loc, pairTy, elemBits, scalar);
      if (!half[k])
        return rewriter.notifyMatchFailure(op, "no splat for this element width");
    }
    rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy,
                                               ValueRange{half[0], half[1]});
    return success();
  }
};

// A constant **mask** vector: lane `i` is bit `i` of one register, which is
// exactly the convention `vector.constant_mask` lowers to, so this is one
// `li` of the bit pattern.
//
// Read through `getValues<bool>()`, never `getRawData()`: an `i1` dense attr
// is *bit-packed*, so the byte-wise read the other constant pattern uses
// would be reading the packing rather than the lanes. That is why that
// pattern excludes `i1` and this one exists.
//
// It covers the splat too. `dense<true>` looked as though it already lowered
// and did not -- measured through the full pipeline, the surrounding
// `arith.select` was folded away by canonicalization before the conversion
// ever saw the mask, so the constant never had to be legalized. With the
// select kept alive, splat and non-splat failed alike.
struct VectorMaskConstantToLVX : public OpConversionPattern<arith::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::ConstantOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    if (!vecTy || !vecTy.getElementType().isInteger(1))
      return rewriter.notifyMatchFailure(op, "not an i1 vector constant");
    if (vecTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "only a 1-D mask has a register");
    unsigned lanes = vecTy.getNumElements();
    auto dense = dyn_cast<DenseIntElementsAttr>(op.getValue());
    if (!dense)
      return rewriter.notifyMatchFailure(op, "not a dense constant");
    // See the note in `VectorConstantMaskToLVX`: ask for a register type, not
    // a non-null one, and let that stand in for the lane-count guard.
    auto regTy =
        dyn_cast_or_null<lvx::RegisterType>(getTypeConverter()->convertType(vecTy));
    if (!regTy)
      return rewriter.notifyMatchFailure(op, "no register for this mask");

    uint64_t bits = 0;
    unsigned i = 0;
    for (bool lane : dense.getValues<bool>()) {
      if (lane)
        bits |= uint64_t{1} << i;
      ++i;
    }
    rewriter.replaceOpWithNewOp<lvx::LiOp>(
        op, regTy, rewriter.getI64IntegerAttr(static_cast<int64_t>(bits)));
    return success();
  }
};

// A vector constant that is *not* a splat. There is nothing to compute: a
// constant is its bytes, so each 64-bit register word is one `li` and the
// units are joined by an `lvx.concat`, which emits nothing. Two instructions
// for a 128-bit constant, four for a 256-bit one.
//
// Until this existed, any non-uniform constant vector failed to legalize --
// a shuffle's index vector, a lookup table, a mask that is not all-ones.
// `dense<7>` lowered and `dense<[0,1,2,3]>` did not, which is a surprising
// place for a hole. `vector.step` is this pattern too, via its folder.
//
// Reading `getRawData()` rather than the elements one at a time is what makes
// it element-type-agnostic: the bytes are already in the layout the register
// wants, so f32 and i8 need no separate case. Two exclusions:
//   - a splat, which `VectorSplatConstantToLVX` does in two instructions for
//     any width and one `li` for the value, so it stays cheaper;
//   - `i1`, where the raw data is bit-packed rather than one byte per lane, so
//     a byte-wise read would be reading the packing and not the lanes.
//     `VectorMaskConstantToLVX` above takes those, lane by lane.
struct VectorDenseConstantToLVX : public OpConversionPattern<arith::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::ConstantOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    if (!vecTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    auto dense = dyn_cast<DenseElementsAttr>(op.getValue());
    if (!dense)
      return rewriter.notifyMatchFailure(op, "not a dense constant");
    if (dense.isSplat())
      return rewriter.notifyMatchFailure(op, "the splat pattern is cheaper");
    if (vecTy.getElementType().isInteger(1))
      return rewriter.notifyMatchFailure(
          op, "an i1 constant is bit-packed; VectorMaskConstantToLVX reads it "
              "lane by lane instead");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (!units)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    ArrayRef<char> raw = dense.getRawData();
    if (raw.size() != units * 8)
      return rewriter.notifyMatchFailure(
          op, "raw data is not one byte per byte of the tuple");

    Location loc = op.getLoc();
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
    SmallVector<Value> parts;
    for (unsigned u = 0; u != units; ++u) {
      // Little-endian, which is the architecture's and the raw data's.
      uint64_t word = 0;
      for (unsigned b = 0; b != 8; ++b)
        word |= static_cast<uint64_t>(static_cast<uint8_t>(raw[u * 8 + b]))
                << (8 * b);
      parts.push_back(rewriter.create<lvx::LiOp>(
          loc, regTy, rewriter.getI64IntegerAttr(static_cast<int64_t>(word))));
    }
    if (units == 1)
      rewriter.replaceOp(op, parts.front());
    else
      rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy, parts);
    return success();
  }
};

// `vector.broadcast %s : T to vector<NxT>` of a scalar: `splat{b,h,w,d}q`
// by element width, which fills a pair; of a `memref.load` to a quad,
// `l{b,h,w,d}so` from the load's address (splatLoadOf). (Any other quad
// broadcast, or a vector source, has no single instruction and is not
// lowered.)
struct VectorBroadcastToLVX : public OpConversionPattern<vector::BroadcastOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::BroadcastOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type sourceTy = op.getSource().getType();
    if (isa<VectorType>(sourceTy))
      return rewriter.notifyMatchFailure(op, "only a scalar source splats");
    Type tupleTy = getTypeConverter()->convertType(op.getType());
    if (!tupleTy || !tupleWidth(tupleTy))
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    if (memref::LoadOp load = splatLoadOf(op, *getTypeConverter()))
      if (succeeded(lowerSplatLoad(op, load, tupleTy, rewriter)))
        return success();
    // The ISA splats into a pair only. A quad broadcast becomes the pair
    // splat regardless: its consumers are the composite ops, whose parts
    // read a pair-typed source whole (pairSplatOf below folds it there), and
    // the pair-to-quad cast the framework inserts for any other consumer is
    // left unresolved, which fails the conversion for exactly that consumer.
    tupleTy = lvx::PairType::get(rewriter.getContext());
    Value result = createSplat(rewriter, op.getLoc(), tupleTy,
                               getScalarBitWidth(sourceTy), adaptor.getSource());
    if (!result)
      return rewriter.notifyMatchFailure(op, "no splat for this element width");
    rewriter.replaceOp(op, result);
    return success();
  }

  // The load is converted on its own (to `lwz`) before this op is reached,
  // and that conversion is left to die unused, as pairSplatOf below leaves
  // a pair splat: the address is recomputed here from the load's remapped
  // operands, which the greedy `-lvx-combine` driver and `-cse` then
  // merge with the dead one's before removing it.
  LogicalResult lowerSplatLoad(vector::BroadcastOp op, memref::LoadOp load,
                               Type quadTy,
                               ConversionPatternRewriter &rewriter) const {
    SmallVector<Value> operands;
    if (failed(rewriter.getRemappedValues(load->getOperands(), operands)))
      return failure();
    auto memrefType = cast<MemRefType>(load.getMemref().getType());
    Type regTy = getTypeConverter()->convertType(memrefType);
    FailureOr<Value> address = computeAddress(
        rewriter, op.getLoc(), memrefType, operands.front(),
        ValueRange(operands).drop_front(), regTy);
    if (failed(address))
      return failure();
    auto zeroOffset = rewriter.getI64IntegerAttr(0);
    Value result;
    switch (getScalarBitWidth(load.getType())) {
    case 8:
      result = rewriter.create<lvx::LbsoOp>(op.getLoc(), quadTy, *address, zeroOffset);
      break;
    case 16:
      result = rewriter.create<lvx::LhsoOp>(op.getLoc(), quadTy, *address, zeroOffset);
      break;
    case 32:
      result = rewriter.create<lvx::LwsoOp>(op.getLoc(), quadTy, *address, zeroOffset);
      break;
    default:
      result = rewriter.create<lvx::LdsoOp>(op.getLoc(), quadTy, *address, zeroOffset);
      break;
    }
    lvx::copyMemoryTags(load, result.getDefiningOp());
    rewriter.replaceOp(op, result);
    return success();
  }
};

// `vector.fma` (or a vector-typed `math.fma`) on vector<4xf32> is `ffmawq`, on
// vector<2xf64> `ffmadp`; like
// the scalar `ffmaw`/`ffmad`, the accumulator is tied to the result and the
// allocator coalesces them. On vector<8xf32>/vector<4xf64> it is the
// composite `ffmawo`/`ffmadq` (Builtin@split): the same instruction on each
// pair of the quad, one op, issued in one bundle.
//
// A broadcast operand of the composite stays a pair: the ISA has no quad
// splat, and the composite's parts read a pair-typed source whole
// (LVX_PairOrQuadType), so `vector.broadcast` feeding a wide fma is folded
// here into the pair splat rather than lowered to a quad it cannot become.
// That is a fold of the *original* operand; a wide broadcast with another
// use still has no lowering and fails the conversion, loudly.
//
// A broadcast that became an `l{b,h,w,d}so` is already the quad the
// composite's parts read half by half, and is left alone.
static Value pairSplatOf(ConversionPatternRewriter &rewriter, Location loc,
                         const TypeConverter &typeConverter, Value converted,
                         Value original) {
  auto bcast = original.getDefiningOp<vector::BroadcastOp>();
  if (!bcast || isa<VectorType>(bcast.getSource().getType()))
    return converted;
  if (splatLoadOf(bcast, typeConverter))
    return converted;
  Type pairTy = lvx::PairType::get(rewriter.getContext());
  Value scalar = rewriter.getRemappedValue(bcast.getSource());
  if (!scalar)
    return converted;
  switch (getScalarBitWidth(bcast.getSource().getType())) {
  case 32:
    return rewriter.create<lvx::SplatwqOp>(loc, pairTy, scalar);
  case 64:
    return rewriter.create<lvx::SplatdqOp>(loc, pairTy, scalar);
  }
  return converted;
}

static FailureOr<Value> lowerVectorFma(ConversionPatternRewriter &rewriter,
                                       const TypeConverter &typeConverter,
                                       Operation *op, Value lhs, Value rhs,
                                       Value acc, Value originalLhs,
                                       Value originalRhs) {
  auto vecTy = cast<VectorType>(op->getResult(0).getType());
  Type tupleTy = typeConverter.convertType(vecTy);
  unsigned width = tupleTy ? tupleWidth(tupleTy) : 0;
  if (!width || !isa<FloatType>(vecTy.getElementType()))
    return rewriter.notifyMatchFailure(op, "the ISA has a pair fma for f32 x4 and f64 x2, and their composites, only");
  bool f32 = vecTy.getElementTypeBitWidth() == 32;
  Location loc = op->getLoc();
  if (width == 2) {
    if (f32)
      return rewriter.create<lvx::FfmawqOp>(loc, tupleTy, lhs, rhs, acc)
          .getResult();
    return rewriter.create<lvx::FfmadpOp>(loc, tupleTy, lhs, rhs, acc)
        .getResult();
  }
  lhs = pairSplatOf(rewriter, loc, typeConverter, lhs, originalLhs);
  rhs = pairSplatOf(rewriter, loc, typeConverter, rhs, originalRhs);
  if (f32)
    return rewriter.create<lvx::FfmawoOp>(loc, tupleTy, lhs, rhs, acc)
        .getResult();
  return rewriter.create<lvx::FfmadqOp>(loc, tupleTy, lhs, rhs, acc)
      .getResult();
}

struct VectorFMAToLVX : public OpConversionPattern<vector::FMAOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::FMAOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    FailureOr<Value> result = lowerVectorFma(
        rewriter, *getTypeConverter(), op, adaptor.getLhs(), adaptor.getRhs(),
        adaptor.getAcc(), op.getLhs(), op.getRhs());
    if (failed(result))
      return failure();
    rewriter.replaceOp(op, *result);
    return success();
  }
};

// The lane shuffles, EVEN*Q/ODD*Q/ZIP*DQ (after ARM's UZP1/UZP2/ZIP1/ZIP2),
// are `vector.deinterleave` and `vector.interleave` at the quad:
//
//   deinterleave %q : vector<8xf32>  -> evenwq %q[0], %q[2] ; oddwq %q[0], %q[2]
//   interleave %a, %b : vector<4xf32> -> concat(zipwdq %a[0], %b[0] ; zipwdq %a[1], %b[1])
//
// `evenwq $p = $a, $b` packs the even lanes of pair `a` into the low single
// and of pair `b` into the high one, so the even lanes of a quad are one
// instruction on its two pairs (lane views). `zipwdq $p = $x, $y` is the
// perfect shuffle of two singles into a pair, so interleaving two pairs is
// one on the low singles and one on the high ones, and the quad is the
// two results side by side -- `lvx.concat`, which the allocator places
// (no instruction). Double-word lanes have no ZIPDDQ: zipping two doubles
// is `catdq`. There is no pair form of either -- the halves would be
// 64-bit vectors, which have no register type -- and no octuple form.
template <typename VecOp>
static unsigned laneBitsOf(VecOp op, Type vectorTy) {
  return cast<VectorType>(vectorTy).getElementTypeBitWidth();
}

struct VectorDeinterleaveToLVX
    : public OpConversionPattern<vector::DeinterleaveOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::DeinterleaveOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type quadTy = getTypeConverter()->convertType(op.getSourceVectorType());
    Type pairTy = getTypeConverter()->convertType(op.getResultVectorType());
    if (!quadTy || tupleWidth(quadTy) != 4 || !pairTy || tupleWidth(pairTy) != 2)
      return rewriter.notifyMatchFailure(op, "the ISA deinterleaves a quad into two pairs");
    Location loc = op.getLoc();
    Value lo = rewriter.create<lvx::LaneOp>(loc, pairTy, adaptor.getSource(), 0);
    Value hi = rewriter.create<lvx::LaneOp>(loc, pairTy, adaptor.getSource(), 2);
    Value even, odd;
    switch (laneBitsOf(op, op.getSourceVectorType())) {
    case 8:
      even = rewriter.create<lvx::EvenbqOp>(loc, pairTy, lo, hi);
      odd = rewriter.create<lvx::OddbqOp>(loc, pairTy, lo, hi);
      break;
    case 16:
      even = rewriter.create<lvx::EvenhqOp>(loc, pairTy, lo, hi);
      odd = rewriter.create<lvx::OddhqOp>(loc, pairTy, lo, hi);
      break;
    case 32:
      even = rewriter.create<lvx::EvenwqOp>(loc, pairTy, lo, hi);
      odd = rewriter.create<lvx::OddwqOp>(loc, pairTy, lo, hi);
      break;
    case 64:
      even = rewriter.create<lvx::EvendqOp>(loc, pairTy, lo, hi);
      odd = rewriter.create<lvx::OdddqOp>(loc, pairTy, lo, hi);
      break;
    default:
      return rewriter.notifyMatchFailure(op, "no shuffle for this lane width");
    }
    rewriter.replaceOp(op, {even, odd});
    return success();
  }
};

/// Two pairs into a quad: the perfect shuffle of their low singles and of
/// their high singles, side by side. `vector.interleave` and the equivalent
/// `vector.shuffle` mask both land here.
static LogicalResult lowerInterleave(ConversionPatternRewriter &rewriter,
                                     Operation *op, Type quadTy, unsigned bits,
                                     Value lhs, Value rhs) {
  MLIRContext *ctx = rewriter.getContext();
  Type pairTy = lvx::PairType::get(ctx, std::nullopt);
  Type regTy = RegisterType::get(ctx, std::nullopt);
  Location loc = op->getLoc();
  Value half[2];
  for (unsigned k = 0; k != 2; ++k) {
    Value a = rewriter.create<lvx::LaneOp>(loc, regTy, lhs, k);
    Value b = rewriter.create<lvx::LaneOp>(loc, regTy, rhs, k);
    switch (bits) {
    case 8:
      half[k] = rewriter.create<lvx::ZipbdqOp>(loc, pairTy, a, b);
      break;
    case 16:
      half[k] = rewriter.create<lvx::ZiphdqOp>(loc, pairTy, a, b);
      break;
    case 32:
      half[k] = rewriter.create<lvx::ZipwdqOp>(loc, pairTy, a, b);
      break;
    case 64:
      half[k] = rewriter.create<lvx::CatdqOp>(loc, pairTy, a, b);
      break;
    default:
      return rewriter.notifyMatchFailure(op, "no shuffle for this lane width");
    }
  }
  rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, quadTy,
                                             ValueRange{half[0], half[1]});
  return success();
}

struct VectorInterleaveToLVX : public OpConversionPattern<vector::InterleaveOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::InterleaveOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type pairTy = getTypeConverter()->convertType(op.getSourceVectorType());
    Type quadTy = getTypeConverter()->convertType(op.getResultVectorType());
    if (!pairTy || tupleWidth(pairTy) != 2 || !quadTy || tupleWidth(quadTy) != 4)
      return rewriter.notifyMatchFailure(op, "the ISA interleaves two pairs into a quad");
    return lowerInterleave(rewriter, op, quadTy,
                           laneBitsOf(op, op.getSourceVectorType()),
                           adaptor.getLhs(), adaptor.getRhs());
  }
};

//===----------------------------------------------------------------------===//
// Elementwise arithmetic on vectors (docs/VectorCoverage.md, Phase 1).
//
// A scalar pattern keys on one bit -- `w` below 33 bits, `d` above. A lane
// pattern keys on four element widths and two tuple widths, and which op
// does what at each is BE/MLIR's `LVXLaneOps.inc`: one row per (operation,
// lane width), naming the pair op, the quad composite if any, and where each
// argument goes. A shape with no row fails the conversion and becomes a
// class-D row of the coverage table; a row with no composite is *split* into
// the two pair ops over lane views, which is what `Builtin@split` would have
// produced had the builtin been declared (a missing `split:` is a
// Builtin.yml record, not a missing instruction -- VectorCoverage.md §5).
//
// Until 2026-12-04 these were hand-written type lists, eight op classes a
// source op. The table replaced them with no change to the output; what it
// adds is that a new lane-wise instruction needs no edit here, only a name
// in BehaviorShape.pm's %LANE_OPERATION.
//===----------------------------------------------------------------------===//

/// A (family, element width) shape the ISA does not have, in the narrowing
/// and widening tables below -- the conversions between lane widths, which
/// the lane-op table does not name.
struct NoLaneOp {};

template <typename Op> struct LaneUnary {
  static Value create(ConversionPatternRewriter &rewriter, Location loc,
                      Type resultTy, Value operand) {
    return rewriter.create<Op>(loc, resultTy, operand);
  }
};
template <> struct LaneUnary<NoLaneOp> {
  static Value create(ConversionPatternRewriter &, Location, Type, Value) {
    return {};
  }
};

/// The pair halves of a quad, as lane views (no instruction).
static Value quadHalf(ConversionPatternRewriter &rewriter, Location loc,
                      Value quad, unsigned k) {
  Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
  if (lvx::widthOf(quad.getType()) == 2)
    return quad; // a pair operand (a splat) is read whole by both halves
  return rewriter.create<lvx::LaneOp>(loc, pairTy, quad, 2 * k);
}

/// One lane-wise operation at one lane width: what `LVXLaneOps.inc` says,
/// with the op classes reduced to their names so a row can be held in an
/// array and the op created generically.
struct LaneOpRow {
  StringRef operation; ///< what a lane computes, by its ISD name
  unsigned laneBits;
  StringRef pairOp;    ///< the op's name, e.g. "lvx.sbfwq"
  StringRef quadOp;    ///< its composite's name, or empty where there is none
  int args[3];         ///< argument k is PairOp's SSA operand args[k]
};

template <typename Op> static constexpr StringLiteral laneOpName() {
  return Op::getOperationName();
}
template <> constexpr StringLiteral laneOpName<void>() { return ""; }

/// The generated table: every lane-wise op whose Behavior BE/MLIR could name
/// (lvx-mds MDS/BE/LIB/BehaviorShape.pm, %LANE_OPERATION). Its arguments are
/// in the description's order, which is this dialect's: `sub` is (1, 0)
/// because `sbf*` subtracts its first source from its second.
static ArrayRef<LaneOpRow> generatedLaneOps() {
  using namespace mlir::lvx;
  static const LaneOpRow rows[] = {
#define LVX_LANE_OP(Operation, LaneBits, PairOp, QuadOp, A0, A1, A2, Pinned)   \
  {#Operation, LaneBits, laneOpName<PairOp>(), laneOpName<QuadOp>(),           \
   {A0, A1, A2}},
#include "mlir/Dialect/LVX/IR/LVXLaneOps.inc"
#undef LVX_LANE_OP
  };
  return rows;
}

/// The bitwise ops are not lane-wise at all -- `andq`/`iorq`/`eorq` act on
/// the whole quadword, and `ando`/`ioro`/`eoro` on a quad -- so the
/// generated table, which reads a lane width out of each Behavior, has no
/// row for them. These are the rows it would have: one op for every lane
/// width.
static ArrayRef<LaneOpRow> bitwiseLaneOps() {
  using namespace mlir::lvx;
#define BITWISE(Name, Pair, Quad)                                              \
  {Name, 8, laneOpName<Pair>(), laneOpName<Quad>(), {0, 1, -1}},               \
      {Name, 16, laneOpName<Pair>(), laneOpName<Quad>(), {0, 1, -1}},          \
      {Name, 32, laneOpName<Pair>(), laneOpName<Quad>(), {0, 1, -1}},          \
      {Name, 64, laneOpName<Pair>(), laneOpName<Quad>(), {0, 1, -1}}
  static const LaneOpRow rows[] = {BITWISE("and", AndqOp, AndoOp),
                                   BITWISE("or", IorqOp, IoroOp),
                                   BITWISE("xor", EorqOp, EoroOp)};
#undef BITWISE
  return rows;
}

static const LaneOpRow *findLaneOp(StringRef operation, unsigned laneBits) {
  for (ArrayRef<LaneOpRow> table : {generatedLaneOps(), bitwiseLaneOps()})
    for (const LaneOpRow &row : table)
      if (row.operation == operation && row.laneBits == laneBits)
        return &row;
  return nullptr;
}

/// `opName` on `args`, each placed at the operand the row gives it.
static Value createLaneOp(ConversionPatternRewriter &rewriter, Location loc,
                          StringRef opName, const LaneOpRow &row, Type resultTy,
                          ArrayRef<Value> args,
                          ArrayRef<NamedAttribute> attrs) {
  if (opName.empty())
    return {};
  SmallVector<Value, 3> operands(args.size());
  for (auto [k, arg] : llvm::enumerate(args)) {
    assert(row.args[k] >= 0 && unsigned(row.args[k]) < args.size() &&
           "argument past the operation's arity");
    operands[row.args[k]] = arg;
  }
  OperationState state(loc, opName);
  state.addOperands(operands);
  state.addTypes(resultTy);
  state.addAttributes(attrs);
  return rewriter.create(state)->getResult(0);
}

/// `operation` on lanes of `laneBits`, producing `tupleTy`: the pair op at
/// 128 bits; at 256, the composite on `quadArgs` where the ISA has one, and
/// otherwise the pair op on each half, the halves joined by `lvx.concat`.
/// `scalarArgs` is a bit set of the arguments that are not lanes -- a shift
/// amount -- which every half reads whole. Null where the ISA has no
/// instruction for this lane shape.
static Value lowerLaneOp(ConversionPatternRewriter &rewriter, Location loc,
                         StringRef operation, unsigned laneBits, Type tupleTy,
                         ArrayRef<Value> args, ArrayRef<Value> quadArgs,
                         unsigned scalarArgs = 0,
                         ArrayRef<NamedAttribute> attrs = {}) {
  const LaneOpRow *row = findLaneOp(operation, laneBits);
  if (!row)
    return {};
  if (tupleWidth(tupleTy) == 2)
    return createLaneOp(rewriter, loc, row->pairOp, *row, tupleTy, args, attrs);
  if (Value composite = createLaneOp(rewriter, loc, row->quadOp, *row, tupleTy,
                                     quadArgs, attrs))
    return composite;
  Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
  Value half[2];
  for (unsigned k = 0; k != 2; ++k) {
    SmallVector<Value, 3> halfArgs;
    for (auto [i, arg] : llvm::enumerate(args))
      halfArgs.push_back((scalarArgs >> i) & 1 ? arg
                                               : quadHalf(rewriter, loc, arg, k));
    half[k] = createLaneOp(rewriter, loc, row->pairOp, *row, pairTy, halfArgs,
                           attrs);
  }
  return rewriter.create<lvx::ConcatOp>(loc, tupleTy,
                                        ValueRange{half[0], half[1]});
}

/// The tuple a vector op's result converts to, or null (with the reason
/// reported) where the op is not a vector or the shape has no tuple.
template <typename SourceOp>
static Type laneTupleType(SourceOp op, const TypeConverter &converter,
                          ConversionPatternRewriter &rewriter) {
  auto vecTy = dyn_cast<VectorType>(op.getType());
  if (!vecTy) {
    (void)rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    return {};
  }
  Type tupleTy = converter.convertType(vecTy);
  if (!tupleTy || !tupleWidth(tupleTy)) {
    (void)rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    return {};
  }
  return tupleTy;
}

/// The name of the operation a lane computes, as a type: the patterns below
/// are templates over it so they register in one `patterns.add<...>`.
#define LVX_LANE_OPERATION(Tag, Name)                                          \
  struct Tag {                                                                 \
    static constexpr StringLiteral operation = Name;                           \
  }

/// `SourceOp` on a vector, as `Lane::operation` on each lane.
template <typename SourceOp, typename Lane>
struct VectorBinaryToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type tupleTy = laneTupleType(op, *this->getTypeConverter(), rewriter);
    if (!tupleTy)
      return failure();
    Location loc = op.getLoc();
    Value lhs = adaptor.getLhs(), rhs = adaptor.getRhs();
    // A quad whose operand is a splat of a scalar: the ISA splats into a pair
    // only, so `VectorBroadcastToLVX` leaves a quad broadcast as the pair
    // splat and relies on the consumer reading it whole. A composite does --
    // each of its parts takes the pair source entire -- but it has to be
    // handed the pair rather than the unresolved pair-to-quad cast the
    // framework inserts, which is what `pairSplatOf` supplies. (PolyBench's
    // gemm at VEC=8 is what first asked: `alpha * A[i][k]`.)
    SmallVector<Value, 2> quadArgs;
    if (tupleWidth(tupleTy) != 2)
      quadArgs = {pairSplatOf(rewriter, loc, *this->getTypeConverter(), lhs,
                              op.getLhs()),
                  pairSplatOf(rewriter, loc, *this->getTypeConverter(), rhs,
                              op.getRhs())};
    Value result = lowerLaneOp(rewriter, loc, Lane::operation,
                               getElementTypeOrSelf(op.getType())
                                   .getIntOrFloatBitWidth(),
                               tupleTy, {lhs, rhs}, quadArgs);
    if (!result)
      return rewriter.notifyMatchFailure(op, "no instruction for this lane shape");
    rewriter.replaceOp(op, result);
    return success();
  }
};

/// The unary ones; `Mode`, where given, is the rounding the op is read
/// with: the round-to-integral family (`fround*`) carries a `floatmode` the
/// lowering chooses, where `fneg`/`fabs`/`fsqrt` take the absent one.
template <typename SourceOp, typename Lane, int Mode = -1>
struct VectorUnaryToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type tupleTy = laneTupleType(op, *this->getTypeConverter(), rewriter);
    if (!tupleTy)
      return failure();
    SmallVector<NamedAttribute, 1> attrs;
    if constexpr (Mode >= 0)
      attrs.push_back(rewriter.getNamedAttr(
          "floatmode", FloatModeAttr::get(rewriter.getContext(),
                                          static_cast<FloatMode>(Mode))));
    Value operand = adaptor.getOperands().front();
    Value result = lowerLaneOp(rewriter, op.getLoc(), Lane::operation,
                               getElementTypeOrSelf(op.getType())
                                   .getIntOrFloatBitWidth(),
                               tupleTy, {operand}, {operand}, 0, attrs);
    if (!result)
      return rewriter.notifyMatchFailure(op, "no instruction for this lane shape");
    rewriter.replaceOp(op, result);
    return success();
  }
};

/// The shifts are not elementwise in their second operand: `sll{bx,ho,wq,dp}`
/// shift every lane by the *same* amount, held in an ordinary register, where
/// `arith.shli` gives each lane its own. So a shift by a splat lowers, and a
/// genuinely per-lane shift does not (the ISA has no equivalent of AVX2's
/// `vpsllvd`) -- a class-D row of the coverage table.
/// A quad is one composite (`sll{bv,hx,wo,dq}`, lvx-mds 2026-10-12) where the
/// ISA has one: the shift amount is not a quad, so both parts read the same
/// register, which is the `file ne "pairedReg"` case BE/MLIR's composite
/// generator calls "a scalar every part reads".
template <typename SourceOp, typename Lane>
struct VectorShiftToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Type tupleTy = laneTupleType(op, *this->getTypeConverter(), rewriter);
    if (!tupleTy)
      return failure();
    Location loc = op.getLoc();
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);

    // The uniform shift amount, from a broadcast or a splat constant.
    Value amount;
    Value original = op.getRhs();
    if (auto bcast = original.template getDefiningOp<vector::BroadcastOp>()) {
      if (!isa<VectorType>(bcast.getSource().getType()))
        amount = rewriter.getRemappedValue(bcast.getSource());
    } else if (auto cst = original.template getDefiningOp<arith::ConstantOp>()) {
      auto dense = dyn_cast<DenseIntElementsAttr>(cst.getValue());
      if (dense && dense.isSplat())
        amount = rewriter.create<lvx::LiOp>(
            loc, regTy,
            rewriter.getI64IntegerAttr(
                dense.template getSplatValue<APInt>().getZExtValue()));
    }
    if (!amount)
      return rewriter.notifyMatchFailure(
          op, "the ISA shifts every lane by one amount; this shift is per-lane");

    Value value = adaptor.getLhs();
    Value result = lowerLaneOp(rewriter, loc, Lane::operation,
                               getElementTypeOrSelf(op.getType())
                                   .getIntOrFloatBitWidth(),
                               tupleTy, {value, amount}, {value, amount},
                               /*scalarArgs=*/0b10);
    if (!result)
      return rewriter.notifyMatchFailure(op, "no shift for this lane width");
    rewriter.replaceOp(op, result);
    return success();
  }
};

/// `arith.divsi x, 2^k` -- signed division by a constant power of two -- is
/// **one `srs*`**, "shift right symmetric": the ISA biases a negative value by
/// `2^k - 1` before shifting it right, which is exactly division rounding
/// *toward zero*. A plain `sra*` is the wrong answer, rounding toward minus
/// infinity, and that is the whole reason this instruction exists.
///
/// Without this a power-of-two divide went to the general divider -- and not
/// only in vector code: scalar `arith.divsi x, 4` lowered to `lvx.divmodw`,
/// a full division where one `srsw` does it. The vector forms failed to
/// legalize outright, even though `SRS` exists at every width
/// (`srs{w,d}` scalar, `srs{bx,ho,wq,dp}` packed).
///
/// The *general* vector divide stays class D and is not a gap (§5): no
/// yardstick has an integer vector divider either. What this adds is the
/// strength reduction the ISA already provides an instruction for.
///
/// The shift amount goes in a register and `-lvx-combine` folds it into the
/// immediate form, which is what the ordinary shift patterns do -- the same
/// route, so the same folding and the same testing apply.
static std::optional<unsigned> powerOfTwoDivisor(Value rhs) {
  Attribute value;
  if (auto cst = rhs.getDefiningOp<arith::ConstantOp>())
    value = cst.getValue();
  if (!value)
    return std::nullopt;
  APInt k;
  if (auto i = dyn_cast<IntegerAttr>(value))
    k = i.getValue();
  else if (auto d = dyn_cast<DenseIntElementsAttr>(value)) {
    if (!d.isSplat())
      return std::nullopt;
    k = d.getSplatValue<APInt>();
  } else
    return std::nullopt;
  // Positive powers of two only. A divisor of 1 is the identity and folds
  // elsewhere; a *negative* power of two needs a negate as well, which is a
  // second instruction and not what this pattern is for.
  if (k.sle(1) || !k.isPowerOf2())
    return std::nullopt;
  return k.logBase2();
}

struct DivSIByPowerOfTwoToLVX : public OpConversionPattern<arith::DivSIOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::DivSIOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    std::optional<unsigned> shift = powerOfTwoDivisor(op.getRhs());
    if (!shift)
      return rewriter.notifyMatchFailure(
          op, "only a constant positive power of two is a shift");
    Location loc = op.getLoc();
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
    // The shift amount materialises the *divisor constant*, so it carries the
    // constant's location rather than the division's. That is where it
    // belongs -- it is loop-invariant and would be hoisted out of any real
    // loop -- and it is what the ordinary shift patterns end up with, their
    // amount coming from a constant on its own line. Attributing it here
    // instead made `arith.divsi(pow2)` measure two ops where `arith.shli` at
    // the same shape measures one, for identical emitted code (§6 attributes
    // a row's cost by source location).
    Value amount = rewriter.create<lvx::LiOp>(
        op.getRhs().getLoc(), regTy, rewriter.getI64IntegerAttr(*shift));

    auto vecTy = dyn_cast<VectorType>(op.getType());
    if (!vecTy) {
      unsigned width = getScalarBitWidth(op.getType());
      Type resTy = getTypeConverter()->convertType(op.getType());
      Value r = createIntBinary<lvx::SrsdOp, lvx::SrswOp>(
          rewriter, loc, width, resTy, adaptor.getLhs(), amount);
      if (!r)
        return rewriter.notifyMatchFailure(op, "no srs for this width");
      rewriter.replaceOp(op, r);
      return success();
    }

    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (!units)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    // A quad is the two halves, as the shifts are -- `srs*` has no
    // composite.
    Value value = adaptor.getLhs();
    Value r = lowerLaneOp(rewriter, loc, "sdivpow2",
                          vecTy.getElementTypeBitWidth(), tupleTy,
                          {value, amount}, {value, amount},
                          /*scalarArgs=*/0b10);
    if (!r)
      return rewriter.notifyMatchFailure(op, "no srs for this lane width");
    rewriter.replaceOp(op, r);
    return success();
  }
};

// The source ops, by the operation they are on each lane. The op that
// performs it at each lane width, and at each tuple width, is the table's.
LVX_LANE_OPERATION(LaneAdd, "add");
LVX_LANE_OPERATION(LaneSub, "sub");
LVX_LANE_OPERATION(LaneMul, "mul");
LVX_LANE_OPERATION(LaneSMin, "smin");
LVX_LANE_OPERATION(LaneSMax, "smax");
LVX_LANE_OPERATION(LaneUMin, "umin");
LVX_LANE_OPERATION(LaneUMax, "umax");
LVX_LANE_OPERATION(LaneAnd, "and");
LVX_LANE_OPERATION(LaneOr, "or");
LVX_LANE_OPERATION(LaneXor, "xor");
LVX_LANE_OPERATION(LaneShl, "shl");
LVX_LANE_OPERATION(LaneSra, "sra");
LVX_LANE_OPERATION(LaneSrl, "srl");
LVX_LANE_OPERATION(LaneAbs, "abs");
LVX_LANE_OPERATION(LaneCtlz, "ctlz");
LVX_LANE_OPERATION(LaneCttz, "cttz");
LVX_LANE_OPERATION(LaneCtpop, "ctpop");
LVX_LANE_OPERATION(LaneFAdd, "fadd");
LVX_LANE_OPERATION(LaneFSub, "fsub");
LVX_LANE_OPERATION(LaneFMul, "fmul");
LVX_LANE_OPERATION(LaneFMinimum, "fminimum");
LVX_LANE_OPERATION(LaneFMaximum, "fmaximum");
LVX_LANE_OPERATION(LaneFMinNum, "fminnum");
LVX_LANE_OPERATION(LaneFMaxNum, "fmaxnum");
LVX_LANE_OPERATION(LaneFCopySign, "fcopysign");
LVX_LANE_OPERATION(LaneFNeg, "fneg");
LVX_LANE_OPERATION(LaneFAbs, "fabs");
LVX_LANE_OPERATION(LaneFRound, "fround");
LVX_LANE_OPERATION(LaneFSqrt, "fsqrt");

using VAddIToLVX = VectorBinaryToLVX<arith::AddIOp, LaneAdd>;
using VSubIToLVX = VectorBinaryToLVX<arith::SubIOp, LaneSub>;
// No 8-bit multiply before 2026-09-27 (`mulbx`), only the widening
// `mulxbho`, which is another op.
using VMulIToLVX = VectorBinaryToLVX<arith::MulIOp, LaneMul>;
using VMinSIToLVX = VectorBinaryToLVX<arith::MinSIOp, LaneSMin>;
using VMaxSIToLVX = VectorBinaryToLVX<arith::MaxSIOp, LaneSMax>;
using VMinUIToLVX = VectorBinaryToLVX<arith::MinUIOp, LaneUMin>;
using VMaxUIToLVX = VectorBinaryToLVX<arith::MaxUIOp, LaneUMax>;
using VAndIToLVX = VectorBinaryToLVX<arith::AndIOp, LaneAnd>;
using VOrIToLVX = VectorBinaryToLVX<arith::OrIOp, LaneOr>;
using VXOrIToLVX = VectorBinaryToLVX<arith::XOrIOp, LaneXor>;
using VShLIToLVX = VectorShiftToLVX<arith::ShLIOp, LaneShl>;
using VShRSIToLVX = VectorShiftToLVX<arith::ShRSIOp, LaneSra>;
using VShRUIToLVX = VectorShiftToLVX<arith::ShRUIOp, LaneSrl>;
using VAbsIToLVX = VectorUnaryToLVX<math::AbsIOp, LaneAbs>;
// Bit-counting is at every lane width, `bx` included since 2026-10-13, and
// every quad has its composite since 2026-10-14. `cls` (leading *sign*
// bits) has a row and no MLIR op to match, as the scalar one has not.
using VCtlzToLVX = VectorUnaryToLVX<math::CountLeadingZerosOp, LaneCtlz>;
using VCttzToLVX = VectorUnaryToLVX<math::CountTrailingZerosOp, LaneCttz>;
using VCtpopToLVX = VectorUnaryToLVX<math::CtPopOp, LaneCtpop>;

// Float. There is no 8-bit float, and f16 (`ho`/`hx`) is out of scope for
// now (VectorCoverage.md §1), but the table has its rows anyway: the type
// converter decides what reaches them.
using VAddFToLVX = VectorBinaryToLVX<arith::AddFOp, LaneFAdd>;
using VSubFToLVX = VectorBinaryToLVX<arith::SubFOp, LaneFSub>;
using VMulFToLVX = VectorBinaryToLVX<arith::MulFOp, LaneFMul>;
// 754-2019 minimum/maximum (NaN propagating) and 754-2008 minNum/maxNum
// (NaN returning the other operand) are different instructions, and pairing
// them wrongly is invisible on non-NaN input -- see the min/max invariant in
// the top-level CLAUDE.md. The table names them by ISD, so the pairing is
// BehaviorShape.pm's to get right, from the SoftFloat helper each calls.
using VMinimumFToLVX = VectorBinaryToLVX<arith::MinimumFOp, LaneFMinimum>;
using VMaximumFToLVX = VectorBinaryToLVX<arith::MaximumFOp, LaneFMaximum>;
using VMinNumFToLVX = VectorBinaryToLVX<arith::MinNumFOp, LaneFMinNum>;
using VMaxNumFToLVX = VectorBinaryToLVX<arith::MaxNumFOp, LaneFMaxNum>;
// `copysign` is `fsignc*`, sign *transfer*. The family letter is
// load-bearing -- `fsignm*` multiplies the signs (`fmulsign`) and `fsignn*`
// transfers the negated one (`fcopysignneg`) -- and reading it out of the
// Behavior is what retires the hand-picked spelling that once said `fsign*`.
using VCopySignToLVX = VectorBinaryToLVX<math::CopySignOp, LaneFCopySign>;
using VNegFToLVX = VectorUnaryToLVX<arith::NegFOp, LaneFNeg>;
using VAbsFToLVX = VectorUnaryToLVX<math::AbsFOp, LaneFAbs>;
// The packed round-to-integral family (lvx-mds d7116fb, 2026-10-11).
// FROUND and not FRINT for the reason the scalar patterns give above --
// these are exact operations and must not raise inexact -- in the five
// directions. There is no `froundhx` composite, so an f16x16 rounding is two
// halves.
using VRoundEvenToLVX = VectorUnaryToLVX<math::RoundEvenOp, LaneFRound,
                                         int(FloatMode::rn)>;
using VMathTruncToLVX = VectorUnaryToLVX<math::TruncOp, LaneFRound,
                                         int(FloatMode::rz)>;
using VFloorToLVX = VectorUnaryToLVX<math::FloorOp, LaneFRound,
                                     int(FloatMode::rd)>;
using VCeilToLVX = VectorUnaryToLVX<math::CeilOp, LaneFRound,
                                    int(FloatMode::ru)>;
using VRoundToLVX = VectorUnaryToLVX<math::RoundOp, LaneFRound,
                                     int(FloatMode::rm)>;
// `fsqrt{ho,wq,dp}` is a *true* square root, correctly rounded -- not the
// `fsrsr*` seed -- under the CS rounding mode, which is the absent modifier.
// `math.rsqrt` and `arith.divf` stay class D on purpose: LVX has no packed
// divide, and `fsrec*`/`fsrsr*` are *estimates* the source never authorised
// (VectorCoverage.md §7).
//
// No quad composite, and not an omission: `fsqrt*` is `ALU_FULL` and a
// bundle has one full unit, so the two halves cannot issue together -- a
// composite asserts that they do. lvx-mds refuses the `split:` record, and
// the table's row says `void`.
using VSqrtToLVX = VectorUnaryToLVX<math::SqrtOp, LaneFSqrt>;

//===----------------------------------------------------------------------===//
// Masks: the vector compares write one, `blend` reads one.
//
// `vector<Nxi1>` is a register holding N low bits (the type converter above).
// `comp*q`/`fcomp*q` produce exactly that -- and since 2026-09-22 they clear
// the register's upper bits first, so nothing has to mask the result.
//===----------------------------------------------------------------------===//

/// The lane count of a vector operand, if the ISA has a lane-parallel form
/// for it: a pair (128 bits) or, through `Builtin@split`, a quad.
static unsigned laneCountOf(Type converted, VectorType vecTy) {
  unsigned units = converted ? tupleWidth(converted) : 0;
  return units ? vecTy.getNumElements() : 0;
}

/// `comp{bx,ho,wq,dp}` on two pairs, by lane width, or null.
static Value createLaneCompareI(ConversionPatternRewriter &rewriter,
                                Location loc, Type regTy, unsigned bits,
                                IntComp pred, Value lhs, Value rhs) {
  switch (bits) {
  case 8:  return rewriter.create<lvx::CompbxOp>(loc, regTy, pred, lhs, rhs);
  case 16: return rewriter.create<lvx::ComphoOp>(loc, regTy, pred, lhs, rhs);
  case 32: return rewriter.create<lvx::CompwqOp>(loc, regTy, pred, lhs, rhs);
  case 64: return rewriter.create<lvx::CompdpOp>(loc, regTy, pred, lhs, rhs);
  }
  return {};
}

/// `fcomp{ho,wq,dp}` on two pairs, by lane width, or null.
static Value createLaneCompareF(ConversionPatternRewriter &rewriter,
                                Location loc, Type regTy, unsigned bits,
                                FloatComp pred, Value lhs, Value rhs) {
  switch (bits) {
  case 16: return rewriter.create<lvx::FcomphoOp>(loc, regTy, pred, lhs, rhs);
  case 32: return rewriter.create<lvx::FcompwqOp>(loc, regTy, pred, lhs, rhs);
  case 64: return rewriter.create<lvx::FcompdpOp>(loc, regTy, pred, lhs, rhs);
  }
  return {};
}

/// The bit-field family's field spec: since lvx-mds 17634fd one operand,
/// the start bit in byte 0 and the width in byte 1 -- `(width << 8) | start`,
/// carried as the `.W` twin's 32-bit immediate.
static IntegerAttr bitfieldSpec(OpBuilder &b, unsigned width, unsigned start) {
  return b.getI64IntegerAttr((int64_t(width) << 8) | start);
}

/// A quad's mask, from the two pair compares its halves give.
///
/// `COMP*` writes its lane bits starting at bit 0 and clears the rest (since
/// 2026-09-22), so both halves land in the same bits and have to be brought
/// together. `insfd` does it in one instruction -- it shifts its value left by
/// `startbit` and merges it under a mask of `bitwidth` ones -- where a shift
/// plus an or would take two. The low half is the tied operand, written
/// through, which is why it must be the fresh compare result and nothing else.
///
/// The layout is low half first, which is what `masks.mtd` expects: it hands
/// successive slices of the mask to the units in ascending order, so part 0 of
/// a composite reads the low lanes (lane-masking design §1.2).
///
/// **Why combined and not two separate masks.** A quad `blend*` would rather
/// have the two halves' masks apart, there being no quad blend. But a masked
/// quad *access* cannot: `lo`/`so` are single instructions, not composites, so
/// one mask register serves the whole access, and `MASKM` has no `.mtd` to
/// distribute one -- the 32 byte enables a masked `lo` reads must come from
/// contiguous lane bits through `extb{4,8}d`. Since a masked loop generally
/// loads, computes and stores under one predicate, the combined form is the one
/// that serves every consumer; a quad blend slices it back with one shift.
static Value combineHalfMasks(ConversionPatternRewriter &rewriter, Location loc,
                              Type regTy, unsigned halfLanes, Value lo,
                              Value hi) {
  return rewriter.create<lvx::InsfdImmOp>(
      loc, regTy, hi, lo, bitfieldSpec(rewriter, halfLanes, halfLanes));
}

struct VectorCmpIToLVX : public OpConversionPattern<arith::CmpIOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::CmpIOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getLhs().getType());
    if (!vecTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    Type regTy = getTypeConverter()->convertType(op.getType());
    if (!laneCountOf(tupleTy, vecTy) || !regTy)
      return rewriter.notifyMatchFailure(op, "no register tuple, or no mask");
    unsigned units = tupleWidth(tupleTy);
    IntComp pred = mapCmpIPredicate(op.getPredicate());
    Location loc = op.getLoc();
    unsigned bits = vecTy.getElementTypeBitWidth();
    Value lhs = adaptor.getLhs(), rhs = adaptor.getRhs();
    if (units == 2) {
      Value result =
          createLaneCompareI(rewriter, loc, regTy, bits, pred, lhs, rhs);
      if (!result)
        return rewriter.notifyMatchFailure(op, "no compare for this lane width");
      rewriter.replaceOp(op, result);
      return success();
    }
    // A quad: compare the halves and bring the two bit runs together.
    Value half[2];
    for (unsigned k = 0; k != 2; ++k) {
      half[k] = createLaneCompareI(rewriter, loc, regTy, bits, pred,
                                   quadHalf(rewriter, loc, lhs, k),
                                   quadHalf(rewriter, loc, rhs, k));
      if (!half[k])
        return rewriter.notifyMatchFailure(op, "no compare for this lane width");
    }
    rewriter.replaceOp(op, combineHalfMasks(rewriter, loc, regTy,
                                            vecTy.getNumElements() / 2,
                                            half[0], half[1]));
    return success();
  }
};

struct VectorCmpFToLVX : public OpConversionPattern<arith::CmpFOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::CmpFOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getLhs().getType());
    if (!vecTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    Type regTy = getTypeConverter()->convertType(op.getType());
    if (!laneCountOf(tupleTy, vecTy) || !regTy)
      return rewriter.notifyMatchFailure(op, "no register tuple, or no mask");

    std::optional<FloatCompMapping> mapping = mapCmpFPredicate(op.getPredicate());
    if (!mapping)
      return rewriter.notifyMatchFailure(op, "unsupported predicate");
    Location loc = op.getLoc();
    Value lhs = mapping->swapOperands ? adaptor.getRhs() : adaptor.getLhs();
    Value rhs = mapping->swapOperands ? adaptor.getLhs() : adaptor.getRhs();
    unsigned units = tupleWidth(tupleTy);
    unsigned bits = vecTy.getElementTypeBitWidth();
    if (units == 2) {
      Value result = createLaneCompareF(rewriter, loc, regTy, bits,
                                        mapping->pred, lhs, rhs);
      if (!result)
        return rewriter.notifyMatchFailure(op, "no compare for this lane width");
      rewriter.replaceOp(op, result);
      return success();
    }
    Value half[2];
    for (unsigned k = 0; k != 2; ++k) {
      half[k] = createLaneCompareF(rewriter, loc, regTy, bits, mapping->pred,
                                   quadHalf(rewriter, loc, lhs, k),
                                   quadHalf(rewriter, loc, rhs, k));
      if (!half[k])
        return rewriter.notifyMatchFailure(op, "no compare for this lane width");
    }
    rewriter.replaceOp(op, combineHalfMasks(rewriter, loc, regTy,
                                            vecTy.getNumElements() / 2,
                                            half[0], half[1]));
    return success();
  }
};

/// `arith.select` under a lane mask: `blend*`, which writes *through* its
/// destination -- the lanes the mask clears keep what was there. So the
/// false value is the tied operand, and when it is live past the select the
/// tied-operand preserving-copy pass gives the blend a private copy, exactly
/// as it does for an `ffma` accumulator.
/// `blend{bx,ho,wq,dp} $d = $mask? $yes, $no` at `vecTy`'s lane width, or null
/// when the ISA has no blend for it. The blend writes through its destination,
/// so `no` is its tied operand and the preserving-copy pass covers a `no` that
/// is live past it.
///
/// **A null `no` means "zero the inactive lanes"** and selects `blendz*`
/// (lvx-mds e953588, 2026-10-12) instead: `blendz{bx,ho,wq,dp} $d = $a, $m`
/// is `d[i] = m[i] ? a[i] : 0`, which does *not* read its destination. That
/// is two savings and not one -- the all-zero operand never has to be
/// materialised (a `make.q`/`splat*q` of its own), and with no tied operand
/// there is nothing for the preserving-copy pass to copy. One `ALU_LITE`
/// syllable either way.
/// One `blend*`, which is a 128-bit instruction: the tuple must be a pair.
/// There is no quad `blend*` and no composite for one -- it *reads* a mask,
/// and two independent halves cannot pack lanes 4-7's bits above lanes 0-3's
/// in one register (VectorCoverage.md §6, the families that must not get a
/// plain `split:`). `createWideBlend` is what handles a quad, by halves.
///
/// The pair check is not decoration. Dispatching on the element width alone
/// sent a quad to `blend*q` and asserted inside the generated builder, which
/// casts to `TypedValue<PairType>` -- reached by `vector.maskedload` on a
/// 256-bit vector with a non-zero `pass_thru`.
static Value createBlend(ConversionPatternRewriter &rewriter, Location loc,
                         Type tupleTy, VectorType vecTy, Value yes, Value mask,
                         Value no) {
  if (!isa_and_nonnull<lvx::PairType>(tupleTy))
    return {};
  // A null `no` asks for the zeroing twin: `blendz*` writes zero where the
  // mask is clear, so it has no `no` operand at all -- see the comment above.
  if (!no) {
    switch (vecTy.getElementTypeBitWidth()) {
    case 8:
      return rewriter.create<lvx::BlendzbxOp>(loc, tupleTy, yes, mask);
    case 16:
      return rewriter.create<lvx::BlendzhoOp>(loc, tupleTy, yes, mask);
    case 32:
      return rewriter.create<lvx::BlendzwqOp>(loc, tupleTy, yes, mask);
    case 64:
      return rewriter.create<lvx::BlendzdpOp>(loc, tupleTy, yes, mask);
    default:
      return {};
    }
  }
  switch (vecTy.getElementTypeBitWidth()) {
  case 8:
    return rewriter.create<lvx::BlendbxOp>(loc, tupleTy, yes, mask, no);
  case 16:
    return rewriter.create<lvx::BlendhoOp>(loc, tupleTy, yes, mask, no);
  case 32:
    return rewriter.create<lvx::BlendwqOp>(loc, tupleTy, yes, mask, no);
  case 64:
    return rewriter.create<lvx::BlenddpOp>(loc, tupleTy, yes, mask, no);
  default:
    return {};
  }
}

/// A blend at either tuple width: one `blend*` for a pair, two plus an
/// `lvx.concat` for a quad.
///
/// The mask a quad compare produces is the two halves' bit runs joined
/// low-first (`combineHalfMasks`), so the low blend reads it as it stands and
/// the high blend wants it shifted down by the half lane count -- one
/// `srld_i`, and it is the same register either way, since `blend*` reads only
/// as many bits as it has lanes and ignores what sits above them.
///
/// Slicing here rather than having the compare produce two masks follows from
/// a masked *access* being indivisible: `lo`/`so` take one mask register and
/// `MASKM` cannot distribute, so the combined form is the one a masked loop
/// needs and the blends pay a shift for it.
///
/// Returns null when the lane width has no `blend*` or the tuple is neither a
/// pair nor a quad. A null `no` asks for `blendz*` in each half, as in
/// `createBlend`.
static Value createWideBlend(ConversionPatternRewriter &rewriter, Location loc,
                             Type tupleTy, VectorType vecTy, Value yes,
                             Value mask, Value no) {
  unsigned units = tupleWidth(tupleTy);
  if (units == 2)
    return createBlend(rewriter, loc, tupleTy, vecTy, yes, mask, no);
  if (units != 4)
    return {};
  Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
  Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
  unsigned halfLanes = vecTy.getNumElements() / 2;
  Value half[2];
  for (unsigned k = 0; k != 2; ++k) {
    Value halfMask =
        k == 0 ? mask
               : rewriter.create<lvx::SrldImmOp>(
                     loc, regTy, mask, rewriter.getI64IntegerAttr(halfLanes));
    half[k] = createBlend(rewriter, loc, pairTy, vecTy,
                          quadHalf(rewriter, loc, yes, k), halfMask,
                          no ? quadHalf(rewriter, loc, no, k) : Value());
    if (!half[k])
      return {};
  }
  return rewriter.create<lvx::ConcatOp>(loc, tupleTy,
                                        ValueRange{half[0], half[1]});
}

/// Is `v` a scalar zero constant?
static bool isZeroScalar(Value v) {
  auto constant = v.getDefiningOp<arith::ConstantOp>();
  if (!constant)
    return false;
  if (auto f = dyn_cast<FloatAttr>(constant.getValue()))
    return f.getValue().isZero();
  if (auto i = dyn_cast<IntegerAttr>(constant.getValue()))
    return i.getValue().isZero();
  return false;
}

/// Are `v`'s lanes all zero -- or poison, which zeroes refine? Asked of the
/// *original* operand, so a constant is still an `arith.constant` here.
///
/// Two callers, for the same reason in two shapes. A masked load's
/// `pass_thru` needs no restoring blend when this holds: `maskm` zeroes the
/// lanes it does not read -- it has no merge form, by design -- so the blend
/// exists only to put the pass-thru back. And a lane-wise `arith.select`
/// whose false value is this is one `blendz*` rather than a `blend*` with a
/// zero vector built for it.
///
/// Three spellings make it hold, and a vectorised loop produces the third:
///
///   - an all-zero constant vector, `dense<0.0>`, which is what the masked
///     load already leaves behind. A hand-written kernel says this;
///   - a `vector.broadcast` of a zero scalar, which is the same thing one
///     step earlier -- the padding of a `vector.transfer_read` is a *scalar*,
///     and the transfer lowering broadcasts it to make the `pass_thru`;
///   - `ub.poison`, where the lanes are not merely zero but unconstrained:
///     any value refines poison, so zeroes are a legal result and nothing has
///     to be restored. This is what `affine-super-vectorize` emits for the
///     padding, and after canonicalization folds `broadcast(poison)` into a
///     poison vector it is what actually arrives.
///
/// Missing these cost two ops per masked load -- a `splat*q` and a `blend*`
/// -- to rebuild what the hardware had already produced.
static bool isZeroOrPoisonVector(Value v) {
  if (v.getDefiningOp<ub::PoisonOp>())
    return true;
  if (auto broadcast = v.getDefiningOp<vector::BroadcastOp>())
    return isZeroScalar(broadcast.getSource());
  auto constant = v.getDefiningOp<arith::ConstantOp>();
  if (!constant)
    return false;
  auto dense = dyn_cast<DenseElementsAttr>(constant.getValue());
  if (!dense || !dense.isSplat())
    return false;
  if (isa<FloatType>(dense.getElementType()))
    return dense.getSplatValue<APFloat>().isZero();
  return dense.getSplatValue<APInt>().isZero();
}

/// `arith.select %c, %vecA, %vecB` where `%c` is a **scalar** `i1`: the whole
/// vector is chosen, not lane by lane, which is `CMOVEQ` -- a conditional move
/// of a pair under a `bcucond` test on an ordinary register. One instruction.
///
/// This is a different op from the lane-wise select below even though both are
/// `arith.select`: there the condition is a `vector<Nxi1>` and each lane picks
/// for itself (`blend*`), here one scalar picks for all of them. MLIR spells
/// both the same way and the condition's type is what separates them; until
/// `CMOVEQ` arrived (lvx-mds 409a2c3) the scalar-condition form had no lowering
/// at all -- the vector pattern wanted a vector condition and the scalar
/// pattern rejects vector operands.
///
/// A quad is `cmoveo`, the composite of two `cmoveq` (lvx-mds 2026-10-14, from
/// the audit VectorCoverage.md §7 prescribes -- `CMOVEQ` was nobody's `part`).
/// It is the first composite whose part carries a modifier *and* a scalar
/// operand *and* a tie at once: the condition is a single register both parts
/// read whole, which is what makes one op legal here. The false value is the
/// tied operand, as for `blend*`, so a false value live past the select is
/// copied by the preserving-copy pass.
struct VectorSelectScalarCondToLVX
    : public OpConversionPattern<arith::SelectOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::SelectOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    if (!vecTy || isa<VectorType>(op.getCondition().getType()))
      return rewriter.notifyMatchFailure(
          op, "not a vector select under a scalar condition");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (!units)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    Value cond = adaptor.getCondition();
    Value yes = adaptor.getTrueValue(), no = adaptor.getFalseValue();
    if (units == 2) {
      rewriter.replaceOpWithNewOp<lvx::CmoveqOp>(op, tupleTy, BcuCond::wnez,
                                                 cond, yes, no);
      return success();
    }
    rewriter.replaceOpWithNewOp<lvx::CmoveoOp>(op, tupleTy, BcuCond::wnez,
                                               cond, yes, no);
    return success();
  }
};

struct VectorSelectToLVX : public OpConversionPattern<arith::SelectOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(arith::SelectOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    auto condTy = dyn_cast<VectorType>(op.getCondition().getType());
    if (!vecTy || !condTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    if (!laneCountOf(tupleTy, vecTy) ||
        condTy.getNumElements() != vecTy.getNumElements())
      return rewriter.notifyMatchFailure(op, "no register tuple for this shape");
    Location loc = op.getLoc();
    // A false value of all zeroes -- or poison -- is `blendz*`, the zeroing
    // twin, which needs no zero vector materialised and reads no destination.
    // The masked loop idiom lands here: `-lvx-lower-vector-transfers` turns a
    // masked reduction into `select(mask, v, identity)`, and the identity of
    // `add`/`or`/`xor` is zero. Asked of the *original* false value, where a
    // splat constant is still an `arith.constant` to read.
    bool zeroing = isZeroOrPoisonVector(op.getFalseValue());
    // A pair is one `blend*`; a quad is two on the halves, with the high one
    // reading the mask shifted down. `createWideBlend` carries both, and the
    // reason there is no quad `blend*` to use instead.
    Value result = createWideBlend(
        rewriter, loc, tupleTy, vecTy, adaptor.getTrueValue(),
        adaptor.getCondition(),
        zeroing ? Value() : adaptor.getFalseValue());
    if (!result)
      return rewriter.notifyMatchFailure(op, "no blend for this shape");
    rewriter.replaceOp(op, result);
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Masks: making one, and the memory accesses that consume one.
//
// A `vector<Nxi1>` is a register holding N low bits, one per lane -- what
// `comp*q`/`fcomp*q` write and what `masks` reads (§1). Making one from a
// lane *count* is the loop-tail idiom: lanes `0..n-1` active is `(1 << n) - 1`.
//
// The LSU is the exception to bit-per-lane: `maskm` takes one bit per *byte*,
// the LSU block having no room to encode a lane size, so a masked access puts
// an `extb{2,4,8}d` between the lane mask and the prefix (lvx-mds
// docs/Lane-masking-design.md §4). That widening is a real op with a real
// result, so CSE shares it between a masked load and a masked store of the
// same lane width under the same mask -- which is the whole of a masked loop
// body.
//===----------------------------------------------------------------------===//

/// The byte-enable mask an LSU access needs, from a lane mask: `extb{2,4,8}d`
/// replicates each lane's bit over that lane's bytes. Byte lanes need none.
static Value laneMaskToByteEnables(ConversionPatternRewriter &rewriter,
                                   Location loc, Value mask,
                                   unsigned bytesPerLane) {
  Type regTy = mask.getType();
  switch (bytesPerLane) {
  case 1:
    return mask;
  case 2:
    return rewriter.create<lvx::Extb2dOp>(loc, regTy, mask);
  case 4:
    return rewriter.create<lvx::Extb4dOp>(loc, regTy, mask);
  case 8:
    return rewriter.create<lvx::Extb8dOp>(loc, regTy, mask);
  default:
    return {};
  }
}

/// `vector.constant_mask [n]`: the constant `(1 << n) - 1`, one `lvx.li`.
struct VectorConstantMaskToLVX
    : public OpConversionPattern<vector::ConstantMaskOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::ConstantMaskOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = cast<VectorType>(op.getType());
    ArrayRef<int64_t> dims = op.getMaskDimSizes();
    if (vecTy.getRank() != 1 || dims.size() != 1)
      return rewriter.notifyMatchFailure(op, "only a 1-D mask has a register");
    unsigned lanes = vecTy.getNumElements();
    // A register type, not merely a non-null one -- `convertType`'s identity
    // fallback hands back the vector type for a shape it cannot place, so
    // `!regTy` never fires and the builder below would assert on it. This
    // subsumes a lane-count guard: the converter accepts 2 to 32 lanes and
    // powers of two, so asking it is stricter than asking whether 64 bits
    // would hold the mask.
    auto regTy =
        dyn_cast_or_null<lvx::RegisterType>(getTypeConverter()->convertType(vecTy));
    if (!regTy)
      return rewriter.notifyMatchFailure(op, "no register for this mask");
    uint64_t active = std::min<int64_t>(dims[0], lanes);
    uint64_t bits = active == 64 ? ~uint64_t{0} : (uint64_t{1} << active) - 1;
    rewriter.replaceOpWithNewOp<lvx::LiOp>(
        op, regTy, rewriter.getI64IntegerAttr(static_cast<int64_t>(bits)));
    return success();
  }
};

/// The `lanecount` modifier for a mask of `lanes` lanes. The modifier is log2
/// of the count, and the type converter only gives `vector<Nxi1>` a register
/// for a power of two in [2, 32], so every mask that converts at all is
/// expressible here. A shape that is not stays unconverted and fails the
/// conversion loudly, which is what the converter intends.
static std::optional<lvx::Lanecount> taildLanecountFor(unsigned lanes) {
  switch (lanes) {
  case 2:
    return lvx::Lanecount::v2;
  case 4:
    return lvx::Lanecount::v4;
  case 8:
    return lvx::Lanecount::v8;
  case 16:
    return lvx::Lanecount::v16;
  case 32:
    return lvx::Lanecount::v32;
  default:
    return std::nullopt;
  }
}

/// `vector.create_mask %n`: one `taild`.
///
/// `taild.v<n> $rW = $rZ, $rY` sets lane *i* iff `$rZ + i <u $rY` and clears
/// the bits above the lane count, so lanes 0..n-1 active is `taild` of a zero
/// base against the count -- two ops per iteration (`maxd_i` and `taild`) plus
/// a loop-invariant `li 0`.
///
/// This replaced `(1 << n) - 1`, which was `maxd_i`, `mind_i`, `li 1`, `slld`,
/// `addd_i` -- four per iteration. Two of the three it drops are the point:
///
///  - the upper clamp (`mind_i`) goes away, because clearing the bits above the
///    lane count is exactly `create_mask`'s "a large count masks everything";
///  - the materialised `1` goes away. LVX has immediate shifts at every width,
///    scalar and vector (`slld_i`, `sllwq_i`, ...), but their immediate is the
///    shift *amount* and the value is always a register. Here it was the other
///    way round -- the amount dynamic, the value the constant 1 -- and no
///    instruction takes a constant as the shifted value, so the 1 had to be
///    materialised.
///
/// What does *not* go away is the lower clamp: `taild` compares **unsigned**,
/// so a negative count would read as huge and set every lane where
/// `create_mask` wants none.
///
/// A constant count folds to `vector.constant_mask` upstream and is one `li`,
/// so this is the dynamic loop-tail path only.
struct VectorCreateMaskToLVX : public OpConversionPattern<vector::CreateMaskOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::CreateMaskOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = cast<VectorType>(op.getType());
    if (vecTy.getRank() != 1 || adaptor.getOperands().size() != 1)
      return rewriter.notifyMatchFailure(op, "only a 1-D mask has a register");
    std::optional<lvx::Lanecount> lanecount =
        taildLanecountFor(vecTy.getNumElements());
    if (!lanecount)
      return rewriter.notifyMatchFailure(op, "no lanecount for this mask");
    Type regTy = getTypeConverter()->convertType(vecTy);
    auto regType = dyn_cast_or_null<lvx::RegisterType>(regTy);
    if (!regType)
      return rewriter.notifyMatchFailure(op, "no register for this mask");

    Location loc = op.getLoc();
    Value count = adaptor.getOperands()[0];
    Value low = rewriter.create<lvx::MaxdImmOp>(loc, regTy, count,
                                                rewriter.getI64IntegerAttr(0));
    Value zero =
        rewriter.create<lvx::LiOp>(loc, regTy, rewriter.getI64IntegerAttr(0));
    // `-lvx-combine` folds this to `taild(offset, dim)` when the count came
    // from `dim - offset` with both non-negative, which is the loop-tail
    // shape: three instructions fewer. It cannot be done here -- at
    // conversion time the enclosing loop's body block is detached, so the
    // induction variable cannot be recognised as one (measured: its block's
    // parent operation is null).
    rewriter.replaceOpWithNewOp<lvx::TaildOp>(op, regTy, *lanecount, zero, low);
    return success();
  }
};

/// The bytes one lane of `vecTy` occupies, or 0 when the ISA has no mask
/// granularity for it.
static unsigned bytesPerLaneOf(VectorType vecTy) {
  unsigned bits = vecTy.getElementTypeBitWidth();
  return (bits == 8 || bits == 16 || bits == 32 || bits == 64) ? bits / 8 : 0;
}

/// `vector.maskedload`: `extb*` to byte enables, then the `maskm`-prefixed
/// access. Inactive lanes come back zero, so a `pass_thru` that is not a zero
/// constant needs a blend after -- `maskm` has no merge form, by design
/// (lvx-mds docs/Lane-masking-design.md §1).
struct VectorMaskedLoadToLVX
    : public OpConversionPattern<vector::MaskedLoadOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::MaskedLoadOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = op.getVectorType();
    auto memrefType = cast<MemRefType>(op.getBase().getType());
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    Type regTy = getTypeConverter()->convertType(memrefType);
    unsigned bytes = bytesPerLaneOf(vecTy);
    if (!tupleWidth(tupleTy) || !bytes)
      return rewriter.notifyMatchFailure(op, "no register tuple for this shape");
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getBase(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    Location loc = op.getLoc();
    Value enables =
        laneMaskToByteEnables(rewriter, loc, adaptor.getMask(), bytes);
    Value loaded = rewriter.create<lvx::MaskedLoadOp>(
        loc, tupleTy, enables, *address, rewriter.getI64IntegerAttr(0));
    lvx::copyMemoryTags(op, loaded.getDefiningOp());
    if (isZeroOrPoisonVector(op.getPassThru())) {
      rewriter.replaceOp(op, loaded);
      return success();
    }
    // Inactive lanes are zero, so blending them against the pass-thru under
    // the *lane* mask restores them. `createWideBlend` because the access
    // itself is fine at 256 bits -- `maskm.mt lo` is one op on a quad, which
    // is what lvx-gcc emits since 2026-10-08 -- while `blend*` is 128-bit, so
    // a quad pass-thru is two blends over the loaded halves.
    Value blended = createWideBlend(rewriter, loc, tupleTy, vecTy, loaded,
                                    adaptor.getMask(), adaptor.getPassThru());
    if (!blended)
      return rewriter.notifyMatchFailure(
          op, "no blend for this lane width, and pass_thru is not zero");
    rewriter.replaceOp(op, blended);
    return success();
  }
};

/// `vector.maskedstore`: the same widening, then the prefixed store. Disabled
/// bytes are not written at all -- no read-modify-write, so no data race with
/// whatever else owns them.
struct VectorMaskedStoreToLVX
    : public OpConversionPattern<vector::MaskedStoreOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::MaskedStoreOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = op.getVectorType();
    auto memrefType = cast<MemRefType>(op.getBase().getType());
    Type regTy = getTypeConverter()->convertType(memrefType);
    unsigned bytes = bytesPerLaneOf(vecTy);
    if (!tupleWidth(adaptor.getValueToStore().getType()) || !bytes)
      return rewriter.notifyMatchFailure(op, "no register tuple for this shape");
    FailureOr<Value> address =
        computeAddress(rewriter, op.getLoc(), memrefType, adaptor.getBase(),
                       adaptor.getIndices(), regTy);
    if (failed(address))
      return rewriter.notifyMatchFailure(
          op, "unsupported memref layout for address linearization");
    Location loc = op.getLoc();
    Value enables =
        laneMaskToByteEnables(rewriter, loc, adaptor.getMask(), bytes);
    lvx::copyMemoryTags(op, rewriter.replaceOpWithNewOp<lvx::MaskedStoreOp>(
                                op, adaptor.getValueToStore(), enables,
                                *address, rewriter.getI64IntegerAttr(0)));
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Lanes: extract, insert, shuffle, and the casts that are free.
//
// A register tuple is a row of 64-bit units, so an element's home is a unit
// and a bit offset inside it (docs/VectorCoverage.md, Phase 3):
//
//   64-bit elements  one per unit    -- a lane view, no instruction at all
//   narrower ones    several per unit -- a bit field of it, `extfzd`/`insfd`
//
// Building a *new* tuple is `lvx.concat`, which the allocator places (no
// instruction) -- but only values it places may be parts of it, so a part
// taken from another live tuple is copied first. Without the copy the concat
// would put the new value in the old tuple's register while the old tuple is
// still live, which the allocator cannot detect: `lvx.concat`'s members are
// unified, not tested for interference. A tied `lvx.insert_lane` pseudo plus
// the preserving-copy pass would elide the copies when the source dies at
// the insert; see docs/VectorCoverage.md §7.
//===----------------------------------------------------------------------===//
// Conversions (Phase 5).
//
// Three shapes, and which one applies follows from how many bits the lanes
// gain or lose:
//
//   same width   `float*`/`fixed*` read a pair as integers and write it as
//                floats or the other way round -- one instruction.
//
//   narrowing    `trunc*`/`fnarrow*` take a quad and write a pair, so the
//                whole conversion is one instruction.
//
//   widening     `widen*`/`fwiden*` take a pair and write a pair, selecting
//                its least or its most significant half (`mostsig`). A quad
//                result is therefore two of them plus an `lvx.concat`, which
//                the allocator places and which emits nothing.
//
// `extl*` selects the even or the odd lanes instead of the low or the high
// half; nothing here wants that yet, but it is what a deinterleaving widen
// would use.
//===----------------------------------------------------------------------===//

/// The widening instruction on `v`'s low (`high` = false) or high half.
/// `NoLaneOp` stands for a lane width the ISA does not widen, as it does in
/// the elementwise tables, and yields null rather than failing to compile.
template <typename Op> struct LaneWiden {
  static Value create(ConversionPatternRewriter &rewriter, Location loc,
                      Type pairTy, Value v, bool high) {
    return rewriter.create<Op>(loc, pairTy,
                               high ? rewriter.getUnitAttr() : UnitAttr(), v,
                               lvx::FormatAttr(), IntegerAttr());
  }
};
template <> struct LaneWiden<NoLaneOp> {
  static Value create(ConversionPatternRewriter &, Location, Type, Value,
                      bool) {
    return {};
  }
};

/// An integer/float conversion that keeps the lane width: one instruction on
/// a pair. `W` is the 32-bit form and `D` the 64-bit one.
/// `TowardZero` says the op is defined to truncate -- `arith.fptosi` and
/// `fptoui` are, and the bare instruction rounds by whatever `$cs` holds, so
/// the mode has to be spelled. An integer-to-float conversion takes no such
/// obligation and leaves it to `$cs`, as every other FP op here does.
template <typename SourceOp, typename W, typename D, bool TowardZero = false>
struct VectorSameWidthCastToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    auto srcTy = dyn_cast<VectorType>(op.getIn().getType());
    if (!vecTy || !srcTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = this->getTypeConverter()->convertType(vecTy);
    if (tupleWidth(tupleTy) != 2 ||
        srcTy.getElementTypeBitWidth() != vecTy.getElementTypeBitWidth())
      return rewriter.notifyMatchFailure(op, "not a same-width pair conversion");
    auto mode = TowardZero ? lvx::FloatModeAttr::get(rewriter.getContext(),
                                                     lvx::FloatMode::rz)
                           : lvx::FloatModeAttr();
    Value result;
    switch (vecTy.getElementTypeBitWidth()) {
    case 32:
      result = rewriter.create<W>(op.getLoc(), tupleTy, mode, adaptor.getIn(),
                                  lvx::FormatAttr(), IntegerAttr());
      break;
    case 64:
      result = rewriter.create<D>(op.getLoc(), tupleTy, mode, adaptor.getIn(),
                                  lvx::FormatAttr(), IntegerAttr());
      break;
    default:
      return rewriter.notifyMatchFailure(op, "no conversion at this lane width");
    }
    rewriter.replaceOp(op, result);
    return success();
  }
};

/// A narrowing conversion: the instruction reads a quad and writes a pair, so
/// it is the whole lowering. `H`/`W`/`D` are selected by the *source* lane
/// width (16, 32, 64).
template <typename SourceOp, typename H, typename W, typename D>
struct VectorNarrowToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    auto srcTy = dyn_cast<VectorType>(op.getIn().getType());
    if (!vecTy || !srcTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = this->getTypeConverter()->convertType(vecTy);
    Type srcTupleTy = this->getTypeConverter()->convertType(srcTy);
    if (tupleWidth(tupleTy) != 2 || tupleWidth(srcTupleTy) != 4)
      return rewriter.notifyMatchFailure(op, "not a quad narrowed to a pair");
    Value result;
    switch (srcTy.getElementTypeBitWidth()) {
    case 16: result = LaneUnary<H>::create(rewriter, op.getLoc(), tupleTy,
                                           adaptor.getIn()); break;
    case 32: result = LaneUnary<W>::create(rewriter, op.getLoc(), tupleTy,
                                           adaptor.getIn()); break;
    case 64: result = LaneUnary<D>::create(rewriter, op.getLoc(), tupleTy,
                                           adaptor.getIn()); break;
    default:
      return rewriter.notifyMatchFailure(op, "no narrowing at this lane width");
    }
    if (!result)
      return rewriter.notifyMatchFailure(op, "no narrowing at this lane width");
    rewriter.replaceOp(op, result);
    return success();
  }
};

/// A widening conversion: two instructions, one per half of the source pair,
/// concatenated into the quad result. `B`/`H`/`W` are selected by the source
/// lane width (8, 16, 32).
template <typename SourceOp, typename B, typename H, typename W>
struct VectorWidenToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = dyn_cast<VectorType>(op.getType());
    auto srcTy = dyn_cast<VectorType>(op.getIn().getType());
    if (!vecTy || !srcTy)
      return rewriter.notifyMatchFailure(op, "the scalar pattern handles this");
    Type tupleTy = this->getTypeConverter()->convertType(vecTy);
    Type srcTupleTy = this->getTypeConverter()->convertType(srcTy);
    if (tupleWidth(tupleTy) != 4 || tupleWidth(srcTupleTy) != 2)
      return rewriter.notifyMatchFailure(op, "not a pair widened to a quad");
    Location loc = op.getLoc();
    Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
    Value in = adaptor.getIn(), lo, hi;
    switch (srcTy.getElementTypeBitWidth()) {
    case 8:
      lo = LaneWiden<B>::create(rewriter, loc, pairTy, in, false);
      hi = LaneWiden<B>::create(rewriter, loc, pairTy, in, true);
      break;
    case 16:
      lo = LaneWiden<H>::create(rewriter, loc, pairTy, in, false);
      hi = LaneWiden<H>::create(rewriter, loc, pairTy, in, true);
      break;
    case 32:
      lo = LaneWiden<W>::create(rewriter, loc, pairTy, in, false);
      hi = LaneWiden<W>::create(rewriter, loc, pairTy, in, true);
      break;
    default:
      return rewriter.notifyMatchFailure(op, "no widening at this lane width");
    }
    if (!lo || !hi)
      return rewriter.notifyMatchFailure(op, "no widening at this lane width");
    rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy, ValueRange{lo, hi});
    return success();
  }
};

using VSIToFPToLVX  = VectorSameWidthCastToLVX<arith::SIToFPOp,
                          lvx::FloatwqOp, lvx::FloatdpOp>;
using VUIToFPToLVX  = VectorSameWidthCastToLVX<arith::UIToFPOp,
                          lvx::FloatuwqOp, lvx::FloatudpOp>;
using VFPToSIToLVX  = VectorSameWidthCastToLVX<arith::FPToSIOp,
                          lvx::FixedwqOp, lvx::FixeddpOp, /*TowardZero=*/true>;
using VFPToUIToLVX  = VectorSameWidthCastToLVX<arith::FPToUIOp,
                          lvx::FixeduwqOp, lvx::FixedudpOp, /*TowardZero=*/true>;
using VTruncIToLVX  = VectorNarrowToLVX<arith::TruncIOp,
                          lvx::TrunchbxOp, lvx::TruncwhoOp, lvx::TruncdwqOp>;
using VTruncFToLVX  = VectorNarrowToLVX<arith::TruncFOp,
                          NoLaneOp, lvx::FnarrowwhoOp, lvx::FnarrowdwqOp>;
using VExtSIToLVX   = VectorWidenToLVX<arith::ExtSIOp,
                          lvx::WidensbhoOp, lvx::WidenshwqOp, lvx::WidenswdpOp>;
using VExtUIToLVX   = VectorWidenToLVX<arith::ExtUIOp,
                          lvx::WidenzbhoOp, lvx::WidenzhwqOp, lvx::WidenzwdpOp>;
using VExtFToLVX    = VectorWidenToLVX<arith::ExtFOp,
                          NoLaneOp, lvx::FwidenhwqOp, lvx::FwidenwdpOp>;

//===----------------------------------------------------------------------===//
// Reductions (Phase 4).
//
// The ISA has no horizontal instruction, and the 64-bit SIMD family was
// retired, so there is no lane-parallel op below a pair. That fixes the shape
// of a reduction:
//
//   * a quad folds to a pair with one lane-parallel op on its two halves, and
//     the halves are lane views, so that step is one instruction;
//
//   * with 64-bit lanes a pair's two units *are* its two lanes, so one scalar
//     op finishes it -- `vector.reduction <add>` over `vector<2xi64>` is a
//     single `addd`;
//
//   * narrower lanes have several per unit and nothing adds two units
//     lane-wise, so each level brings the lanes alongside each other first:
//     `even<w>q(v, v)` puts the even lanes of the whole pair in each unit and
//     `odd<w>q(v, v)` the odd ones, and the lane-parallel op on those two
//     halves the live lane count. Three instructions a level, log2(lanes)
//     levels, and lane 0 holds the answer at the end.
//
// So i64x2 is 1, i32x4 is 6, i16x8 is 9, i8x16 is 12 -- which is the measure
// §1 asked for before proposing a horizontal instruction, and the i8 and i16
// rows are what would justify one.
//===----------------------------------------------------------------------===//

/// The lane-parallel op of `kind` on two pairs, or null when the ISA has none
/// at that lane width. The table is the elementwise lowering's own.
static Value reduceStep(ConversionPatternRewriter &rewriter, Location loc,
                        vector::CombiningKind kind, unsigned bits, bool isFloat,
                        Type pairTy, Value a, Value b) {
  using K = vector::CombiningKind;
  StringRef operation;
  // `add` and `mul` name both families; the element type is what says which.
  // `minimumf`/`maximumf` propagate a NaN, `minnumf`/`maxnumf` return the
  // numeric operand -- the split the whole toolchain turns on (lvx-csw
  // CLAUDE.md, "The min/max NaN split").
  switch (kind) {
  case K::ADD:      operation = isFloat ? "fadd" : "add"; break;
  case K::MUL:      operation = isFloat ? "fmul" : "mul"; break;
  case K::MINSI:    operation = "smin"; break;
  case K::MAXSI:    operation = "smax"; break;
  case K::MINUI:    operation = "umin"; break;
  case K::MAXUI:    operation = "umax"; break;
  case K::AND:      operation = "and"; break;
  case K::OR:       operation = "or"; break;
  case K::XOR:      operation = "xor"; break;
  case K::MINIMUMF: operation = "fminimum"; break;
  case K::MAXIMUMF: operation = "fmaximum"; break;
  case K::MINNUMF:  operation = "fminnum"; break;
  case K::MAXNUMF:  operation = "fmaxnum"; break;
  }
  return lowerLaneOp(rewriter, loc, operation, bits, pairTy, {a, b}, {a, b});
}

/// `even<w>q(v, v)` / `odd<w>q(v, v)`: the even (resp. odd) lanes of the whole
/// pair, in both of the result's units. Shuffles, which the lane-op table
/// does not name.
static Value evenOdd(ConversionPatternRewriter &rewriter, Location loc,
                     unsigned bits, Type pairTy, Value v, bool odd) {
  switch (bits) {
  case 8:
    return odd ? rewriter.create<lvx::OddbqOp>(loc, pairTy, v, v).getResult()
               : rewriter.create<lvx::EvenbqOp>(loc, pairTy, v, v).getResult();
  case 16:
    return odd ? rewriter.create<lvx::OddhqOp>(loc, pairTy, v, v).getResult()
               : rewriter.create<lvx::EvenhqOp>(loc, pairTy, v, v).getResult();
  case 32:
    return odd ? rewriter.create<lvx::OddwqOp>(loc, pairTy, v, v).getResult()
               : rewriter.create<lvx::EvenwqOp>(loc, pairTy, v, v).getResult();
  case 64:
    return odd ? rewriter.create<lvx::OdddqOp>(loc, pairTy, v, v).getResult()
               : rewriter.create<lvx::EvendqOp>(loc, pairTy, v, v).getResult();
  }
  return {};
}

/// The scalar op of `kind` on two 64-bit registers, for the last step when
/// the lanes are 64 bits wide. Only the kinds a 64-bit lane can carry.
static Value reduceScalar64(ConversionPatternRewriter &rewriter, Location loc,
                            vector::CombiningKind kind, bool isFloat,
                            Type regTy, Value a, Value b) {
  using K = vector::CombiningKind;
  switch (kind) {
  case K::ADD:
    if (isFloat) return rewriter.create<lvx::FadddOp>(loc, regTy, a, b);
    return rewriter.create<lvx::AdddOp>(loc, regTy, a, b);
  case K::MUL:
    if (isFloat) return rewriter.create<lvx::FmuldOp>(loc, regTy, a, b);
    return rewriter.create<lvx::MuldOp>(loc, regTy, a, b);
  case K::MINSI:    return rewriter.create<lvx::MindOp>(loc, regTy, a, b);
  case K::MAXSI:    return rewriter.create<lvx::MaxdOp>(loc, regTy, a, b);
  case K::MINUI:    return rewriter.create<lvx::MinudOp>(loc, regTy, a, b);
  case K::MAXUI:    return rewriter.create<lvx::MaxudOp>(loc, regTy, a, b);
  case K::AND:      return rewriter.create<lvx::AnddOp>(loc, regTy, a, b);
  case K::OR:       return rewriter.create<lvx::IordOp>(loc, regTy, a, b);
  case K::XOR:      return rewriter.create<lvx::EordOp>(loc, regTy, a, b);
  case K::MINIMUMF: return rewriter.create<lvx::FmindOp>(loc, regTy, a, b);
  case K::MAXIMUMF: return rewriter.create<lvx::FmaxdOp>(loc, regTy, a, b);
  case K::MINNUMF:  return rewriter.create<lvx::FminndOp>(loc, regTy, a, b);
  case K::MAXNUMF:  return rewriter.create<lvx::FmaxndOp>(loc, regTy, a, b);
  }
  return {};
}

/// `and`/`or`/`xor` on two 64-bit registers.
static Value bitwiseScalar(ConversionPatternRewriter &rewriter, Location loc,
                           vector::CombiningKind kind, Type regTy, Value a,
                           Value b) {
  using K = vector::CombiningKind;
  if (kind == K::AND)
    return rewriter.create<lvx::AnddOp>(loc, regTy, a, b);
  if (kind == K::OR)
    return rewriter.create<lvx::IordOp>(loc, regTy, a, b);
  return rewriter.create<lvx::EordOp>(loc, regTy, a, b);
}

struct VectorReductionToLVX : public OpConversionPattern<vector::ReductionOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::ReductionOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // An accumulator must already be folded out. This used to be *ignored*,
    // and because nothing refused it the op legalized cleanly and the
    // accumulator simply vanished -- a wrong answer with no diagnostic, which
    // is the one outcome worth refusing loudly. `-lvx-lower-vector-transfers`
    // rewrites it into a scalar op over the tree's result
    // (`ReductionAccumulatorToArith`); folding it here instead would mean
    // choosing the scalar mnemonic in this file, and for `min`/`max` on lanes
    // narrower than a register that is not the 64-bit op -- the reduced
    // register's upper bits hold a copy of the answer, not a sign extension.
    if (adaptor.getAcc())
      return op.emitError(
          "a vector.reduction accumulator is not lowered here: run "
          "-lvx-lower-vector-transfers first, which folds it into a scalar "
          "op over the reduction's result");

    VectorType vecTy = op.getSourceVectorType();
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (!units || vecTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    unsigned bits = vecTy.getElementTypeBitWidth();
    unsigned lanes = vecTy.getNumElements();
    // A float reduction may only be reassociated when the op says so, and a
    // tree reassociates -- that is what makes it a tree. Without `reassoc`
    // the answer would differ from the source's left-to-right order in the
    // last bit, so leave it to upstream to unroll into a lane chain (§1: a
    // float reduction without reassoc is the sequential chain, not refused).
    // The attribute is DefaultValued, so it is the *flag* that has to be
    // tested -- asking whether the attribute is present answers `yes` even
    // for `fastmath<none>`.
    if (isa<FloatType>(vecTy.getElementType()) &&
        !arith::bitEnumContainsAll(op.getFastmath(),
                                   arith::FastMathFlags::reassoc))
      return rewriter.notifyMatchFailure(
          op, "a float reduction without reassoc is the sequential chain");
    vector::CombiningKind kind = op.getKind();
    bool isFloat = isa<FloatType>(vecTy.getElementType());
    Location loc = op.getLoc();
    Type pairTy = lvx::PairType::get(rewriter.getContext(), std::nullopt);
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
    Value v = adaptor.getVector();

    // `and`/`or`/`xor` are bitwise and lane-independent, so their lanes never
    // have to be brought alongside each other: fold the units with the 64-bit
    // scalar op, then halve *within* the unit by shifting it down over itself.
    // The shift brings in zeros, which is the identity for `or` and `xor` and
    // for `and` only clears bits above the answer's own. Half the tree's cost
    // -- i32x4 is 3 ops rather than 6, i8x16 is 7 rather than 12.
    using K = vector::CombiningKind;
    if (kind == K::AND || kind == K::OR || kind == K::XOR) {
      if (units == 4) {
        Value lo = quadHalf(rewriter, loc, v, 0);
        Value hi = quadHalf(rewriter, loc, v, 1);
        v = kind == K::AND
                ? rewriter.create<lvx::AndqOp>(loc, pairTy, lo, hi).getResult()
            : kind == K::OR
                ? rewriter.create<lvx::IorqOp>(loc, pairTy, lo, hi).getResult()
                : rewriter.create<lvx::EorqOp>(loc, pairTy, lo, hi).getResult();
      }
      Value r = bitwiseScalar(rewriter, loc, kind, regTy,
                              rewriter.create<lvx::LaneOp>(loc, regTy, v, 0),
                              rewriter.create<lvx::LaneOp>(loc, regTy, v, 1));
      for (unsigned sh = 32; sh >= bits && sh >= 8; sh /= 2) {
        Value down = rewriter.create<lvx::SrldImmOp>(
            loc, regTy, r, rewriter.getI64IntegerAttr(sh));
        r = bitwiseScalar(rewriter, loc, kind, regTy, r, down);
      }
      rewriter.replaceOp(op, r);
      return success();
    }

    if (units == 4) { // a quad: one op on its two halves, and it is a pair
      v = reduceStep(rewriter, loc, kind, bits, isFloat, pairTy,
                     quadHalf(rewriter, loc, v, 0),
                     quadHalf(rewriter, loc, v, 1));
      if (!v)
        return rewriter.notifyMatchFailure(op, "no instruction for this lane shape");
      lanes /= 2;
    }
    while (lanes > 1) {
      if (bits == 64) { // the pair's units are its lanes
        Value lo = rewriter.create<lvx::LaneOp>(loc, regTy, v, 0);
        Value hi = rewriter.create<lvx::LaneOp>(loc, regTy, v, 1);
        Value r = reduceScalar64(rewriter, loc, kind, isFloat, regTy, lo, hi);
        if (!r)
          return rewriter.notifyMatchFailure(op, "no scalar op for this kind");
        rewriter.replaceOp(op, r);
        return success();
      }
      Value even = evenOdd(rewriter, loc, bits, pairTy, v, /*odd=*/false);
      Value odd = evenOdd(rewriter, loc, bits, pairTy, v, /*odd=*/true);
      if (!even || !odd)
        return rewriter.notifyMatchFailure(op, "no even/odd at this lane width");
      v = reduceStep(rewriter, loc, kind, bits, isFloat, pairTy, even, odd);
      if (!v)
        return rewriter.notifyMatchFailure(op, "no instruction for this lane shape");
      lanes /= 2;
    }
    // Lane 0 of the surviving pair is the answer, and a lane view of unit 0
    // is the register whose low `bits` hold it -- no instruction.
    rewriter.replaceOpWithNewOp<lvx::LaneOp>(op, regTy, v, 0);
    return success();
  }
};

//===----------------------------------------------------------------------===//

/// The unit of `tuple` holding element `pos`, and the element's bit offset in
/// it.
static std::pair<unsigned, unsigned> homeOf(unsigned pos, unsigned elemBits) {
  unsigned bit = pos * elemBits;
  return {bit / 64, bit % 64};
}

static Value laneOf(ConversionPatternRewriter &rewriter, Location loc,
                    Value tuple, unsigned unit, unsigned width) {
  MLIRContext *ctx = rewriter.getContext();
  Type ty = width == 1   ? Type(RegisterType::get(ctx, std::nullopt))
            : width == 2 ? Type(lvx::PairType::get(ctx, std::nullopt))
                         : Type(lvx::QuadType::get(ctx, std::nullopt));
  return rewriter.create<lvx::LaneOp>(loc, ty, tuple, unit);
}

/// A private copy of units `[unit, unit + width)` of `tuple`, safe to place
/// in a tuple being built.
static Value copyOfUnits(ConversionPatternRewriter &rewriter, Location loc,
                         Value tuple, unsigned unit, unsigned width,
                         unsigned tupleWidth) {
  Value part = width == tupleWidth
                   ? tuple
                   : laneOf(rewriter, loc, tuple, unit, width);
  return rewriter.create<lvx::MoveOp>(loc, part.getType(), part);
}

/// `vector.extract` at a static position: the element's unit, and a bit-field
/// extract out of it when the element is narrower than the unit.
struct VectorExtractToLVX : public OpConversionPattern<vector::ExtractOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::ExtractOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    VectorType srcTy = op.getSourceVectorType();
    Type tupleTy = getTypeConverter()->convertType(srcTy);
    if (srcTy.getRank() != 1 || !tupleTy || !tupleWidth(tupleTy))
      return rewriter.notifyMatchFailure(op, "not a 1-D vector in a tuple");
    if (isa<VectorType>(op.getType()))
      return rewriter.notifyMatchFailure(op, "only a scalar element");
    ArrayRef<int64_t> pos = op.getStaticPosition();
    if (pos.size() != 1 || ShapedType::isDynamic(pos[0]))
      return rewriter.notifyMatchFailure(op, "only a static position");

    unsigned bits = srcTy.getElementTypeBitWidth();
    auto [unit, offset] = homeOf(pos[0], bits);
    Value single = laneOf(rewriter, op.getLoc(), adaptor.getSource(), unit, 1);
    if (bits == 64) {
      rewriter.replaceOp(op, single);
      return success();
    }
    Type regTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<lvx::ExtfzdImmOp>(
        op, regTy, single, bitfieldSpec(rewriter, bits, offset));
    return success();
  }
};

/// `vector.insert` of a scalar at a static position: the result is built from
/// private copies of the units the insert leaves alone -- taken in the
/// largest aligned groups, so a quad keeps its untouched pair in one `copyq`
/// -- and the target unit, which is the scalar itself when the element fills
/// a unit and an `insfd` into a copy of it when it does not.
/// `vector.from_elements %a, %b, ... : vector<NxT>`: the scalars laid into
/// their lanes. Upstream's canonicalizer folds a run of `vector.insert` into
/// one of these -- which is how a `vector.contract` arrives here, the Dot
/// lowering building its result row by row.
///
/// A 64-bit lane *is* a unit, so the whole thing is an `lvx.concat` of the
/// scalars and costs nothing. Narrower lanes share a unit, and each is written
/// with `insfd` into a register that starts at zero: starting from the first
/// scalar instead would carry whatever its upper bits hold into the lane above
/// it, since nothing says a value narrower than a register arrives clean.
struct VectorFromElementsToLVX
    : public OpConversionPattern<vector::FromElementsOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::FromElementsOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto vecTy = op.getType();
    Type tupleTy = getTypeConverter()->convertType(vecTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (!units || vecTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "vector shape has no register tuple");
    unsigned bits = vecTy.getElementTypeBitWidth();
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64)
      return rewriter.notifyMatchFailure(op, "no lane width for this element");
    unsigned perUnit = 64 / bits;
    ValueRange elements = adaptor.getElements();
    if (elements.size() != units * perUnit)
      return rewriter.notifyMatchFailure(op, "element count is not the tuple's");

    Location loc = op.getLoc();
    Type regTy = RegisterType::get(rewriter.getContext(), std::nullopt);
    SmallVector<Value> parts;
    for (unsigned u = 0; u != units; ++u) {
      if (perUnit == 1) { // a 64-bit lane is the unit
        parts.push_back(elements[u]);
        continue;
      }
      Value acc = rewriter.create<lvx::LiOp>(loc, regTy,
                                             rewriter.getI64IntegerAttr(0));
      for (unsigned k = 0; k != perUnit; ++k)
        acc = rewriter.create<lvx::InsfdImmOp>(
            loc, regTy, elements[u * perUnit + k], acc,
            bitfieldSpec(rewriter, bits, k * bits));
      parts.push_back(acc);
    }
    if (units == 1)
      rewriter.replaceOp(op, parts.front());
    else
      rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy, parts);
    return success();
  }
};

struct VectorInsertToLVX : public OpConversionPattern<vector::InsertOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::InsertOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    VectorType dstTy = op.getType();
    Type tupleTy = getTypeConverter()->convertType(dstTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    if (dstTy.getRank() != 1 || !units)
      return rewriter.notifyMatchFailure(op, "not a 1-D vector in a tuple");
    if (isa<VectorType>(op.getValueToStore().getType()))
      return rewriter.notifyMatchFailure(op, "only a scalar element");
    ArrayRef<int64_t> pos = op.getStaticPosition();
    if (pos.size() != 1 || ShapedType::isDynamic(pos[0]))
      return rewriter.notifyMatchFailure(op, "only a static position");

    unsigned bits = dstTy.getElementTypeBitWidth();
    auto [target, offset] = homeOf(pos[0], bits);
    Location loc = op.getLoc();
    Value src = adaptor.getDest();

    SmallVector<Value> parts;
    for (unsigned unit = 0; unit != units;) {
      if (unit == target) {
        Value single = adaptor.getValueToStore();
        if (bits != 64) {
          // `insfd` writes through its second operand, so that operand must
          // be a register nothing else needs: a copy of the target unit.
          Value into = copyOfUnits(rewriter, loc, src, unit, 1, units);
          single = rewriter.create<lvx::InsfdImmOp>(
              loc, into.getType(), single, into,
              bitfieldSpec(rewriter, bits, offset));
        }
        parts.push_back(single);
        ++unit;
        continue;
      }
      // The largest aligned run of untouched units starting here.
      unsigned width = 1;
      while (width < units && unit % (2 * width) == 0 &&
             unit + 2 * width <= units && target >= unit + 2 * width)
        width *= 2;
      parts.push_back(copyOfUnits(rewriter, loc, src, unit, width, units));
      unit += width;
    }
    if (parts.size() == 1)
      rewriter.replaceOp(op, parts.front());
    else
      rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy, parts);
    return success();
  }
};

/// `vector.extract_strided_slice` and `vector.insert_strided_slice`, 1-D and
/// unit-stride, where the slice falls on **register boundaries**. Then there
/// is nothing to permute: the slice is a run of whole units, so an extract is
/// an `lvx.lane` (no instruction) and an insert is the destination's units
/// with the source's substituted.
///
/// Upstream converts both to `vector.shuffle`, and that route was tried first
/// and is wrong for the insert: it widens the source with a *padding* shuffle
/// whose upper lanes are lane 0 repeated, and that shape has no instruction
/// here, so an otherwise-free aligned insert came out class D. The vector
/// dialect has no spelling for "these units, then those", which is exactly
/// what `lvx.concat` is, so this belongs on this side of the conversion.
///
/// A slice that is *not* register-aligned stays class D, and rightly: it is a
/// general lane permute, the gap §7 already lists.
static bool sliceIsUnitAligned(unsigned offsetElems, unsigned sizeElems,
                               unsigned elemBits) {
  return (offsetElems * elemBits) % 64 == 0 && (sizeElems * elemBits) % 64 == 0;
}

struct VectorExtractStridedSliceToLVX
    : public OpConversionPattern<vector::ExtractStridedSliceOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::ExtractStridedSliceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    VectorType srcTy = op.getSourceVectorType();
    if (srcTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "only a 1-D slice");
    SmallVector<int64_t> offsets, sizes, strides;
    for (Attribute a : op.getOffsets()) offsets.push_back(cast<IntegerAttr>(a).getInt());
    for (Attribute a : op.getSizes()) sizes.push_back(cast<IntegerAttr>(a).getInt());
    for (Attribute a : op.getStrides()) strides.push_back(cast<IntegerAttr>(a).getInt());
    if (offsets.size() != 1 || strides[0] != 1)
      return rewriter.notifyMatchFailure(op, "only one unit-stride dimension");
    unsigned bits = srcTy.getElementTypeBitWidth();
    if (!sliceIsUnitAligned(offsets[0], sizes[0], bits))
      return rewriter.notifyMatchFailure(
          op, "a slice off register boundaries is a general lane permute");
    unsigned unit = (offsets[0] * bits) / 64;
    unsigned width = (sizes[0] * bits) / 64;
    Type resTy = getTypeConverter()->convertType(op.getType());
    if (!resTy || tupleWidth(resTy) != width)
      return rewriter.notifyMatchFailure(op, "result shape has no register tuple");
    rewriter.replaceOp(op, laneOf(rewriter, op.getLoc(), adaptor.getSource(),
                                  unit, width));
    return success();
  }
};

struct VectorInsertStridedSliceToLVX
    : public OpConversionPattern<vector::InsertStridedSliceOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::InsertStridedSliceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    VectorType dstTy = op.getDestVectorType();
    VectorType srcTy = op.getSourceVectorType();
    if (dstTy.getRank() != 1 || srcTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "only a 1-D slice");
    SmallVector<int64_t> offsets, strides;
    for (Attribute a : op.getOffsets()) offsets.push_back(cast<IntegerAttr>(a).getInt());
    for (Attribute a : op.getStrides()) strides.push_back(cast<IntegerAttr>(a).getInt());
    if (offsets.size() != 1 || strides[0] != 1)
      return rewriter.notifyMatchFailure(op, "only one unit-stride dimension");
    unsigned bits = dstTy.getElementTypeBitWidth();
    unsigned n = srcTy.getNumElements();
    if (!sliceIsUnitAligned(offsets[0], n, bits))
      return rewriter.notifyMatchFailure(
          op, "a slice off register boundaries is a general lane permute");
    Type tupleTy = getTypeConverter()->convertType(dstTy);
    unsigned units = tupleTy ? tupleWidth(tupleTy) : 0;
    unsigned first = (offsets[0] * bits) / 64;
    unsigned width = (n * bits) / 64;
    if (!units || first + width > units)
      return rewriter.notifyMatchFailure(op, "shape has no register tuple");

    Location loc = op.getLoc();
    Value dst = adaptor.getDest();
    SmallVector<Value> parts;
    for (unsigned unit = 0; unit != units;) {
      if (unit == first) {
        // The slice itself -- through a *copy*. `lvx.concat` places its parts
        // in the result's block, so a part that is already placed elsewhere
        // would have to live at two offsets at once: inserting the high pair
        // of a quad into its own low half asks `lvx.lane %q[2]` to sit at
        // offset 0 as well, and the allocator's group then comes out three
        // units wide ("a block is 1, 2 or 4 units wide"). The copy is the
        // same precaution `vector.insert` takes for `insfd`'s
        // destination-read operand, and the allocator coalesces it away
        // whenever the source was not placed.
        parts.push_back(rewriter.create<lvx::MoveOp>(
            loc, adaptor.getValueToStore().getType(),
            adaptor.getValueToStore()));
        unit += width;
        continue;
      }
      // The untouched units, in the largest aligned runs -- the same rule
      // `vector.insert` uses, so a quad's spare pair is one `copyq`.
      unsigned run = 1;
      while (run < units && unit % (2 * run) == 0 && unit + 2 * run <= units &&
             (first >= unit + 2 * run || first + width <= unit))
        run *= 2;
      if (unit + run > first && unit < first + width)
        run = 1;
      parts.push_back(copyOfUnits(rewriter, loc, dst, unit, run, units));
      unit += run;
    }
    if (parts.size() == 1)
      rewriter.replaceOp(op, parts.front());
    else
      rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, tupleTy, parts);
    return success();
  }
};

/// `vector.shuffle` with a constant mask, in the four shapes the ISA has an
/// answer for. `even`/`odd` first, because they are one instruction where
/// the register-level reading of the same mask would be two copies.
struct VectorShuffleToLVX : public OpConversionPattern<vector::ShuffleOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(vector::ShuffleOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    VectorType srcTy = op.getV1VectorType();
    VectorType resTy = op.getResultVectorType();
    Type srcTuple = getTypeConverter()->convertType(srcTy);
    Type resTuple = getTypeConverter()->convertType(resTy);
    unsigned srcUnits = srcTuple ? tupleWidth(srcTuple) : 0;
    unsigned resUnits = resTuple ? tupleWidth(resTuple) : 0;
    if (srcTy.getRank() != 1 || !srcUnits || !resUnits)
      return rewriter.notifyMatchFailure(op, "not 1-D vectors in tuples");

    ArrayRef<int64_t> mask = op.getMask();
    unsigned bits = srcTy.getElementTypeBitWidth();
    unsigned lanes = srcTy.getNumElements();
    unsigned perUnit = 64 / bits;
    Location loc = op.getLoc();
    Value v1 = adaptor.getV1(), v2 = adaptor.getV2();

    // The even and the odd lanes of the two sources, taken together: one
    // `even*q` / `odd*q`.
    if (mask.size() == lanes && srcUnits == resUnits) {
      auto strided = [&](int64_t first) {
        return llvm::all_of(llvm::enumerate(mask), [&](auto it) {
          return it.value() == int64_t(2 * it.index()) + first;
        });
      };
      if (strided(0) || strided(1)) {
        bool even = strided(0);
        Value r;
        switch (bits) {
        case 8:
          r = even ? rewriter.create<lvx::EvenbqOp>(loc, resTuple, v1, v2).getResult()
                   : rewriter.create<lvx::OddbqOp>(loc, resTuple, v1, v2).getResult();
          break;
        case 16:
          r = even ? rewriter.create<lvx::EvenhqOp>(loc, resTuple, v1, v2).getResult()
                   : rewriter.create<lvx::OddhqOp>(loc, resTuple, v1, v2).getResult();
          break;
        case 32:
          r = even ? rewriter.create<lvx::EvenwqOp>(loc, resTuple, v1, v2).getResult()
                   : rewriter.create<lvx::OddwqOp>(loc, resTuple, v1, v2).getResult();
          break;
        case 64:
          r = even ? rewriter.create<lvx::EvendqOp>(loc, resTuple, v1, v2).getResult()
                   : rewriter.create<lvx::OdddqOp>(loc, resTuple, v1, v2).getResult();
          break;
        default:
          return rewriter.notifyMatchFailure(op, "no shuffle for this lane width");
        }
        rewriter.replaceOp(op, r);
        return success();
      }
    }

    // The perfect shuffle: `vector.interleave` spelled as a mask.
    if (mask.size() == 2 * lanes) {
      bool zip = true;
      for (auto [i, m] : llvm::enumerate(mask))
        zip &= m == int64_t(i % 2 ? lanes + i / 2 : i / 2);
      if (zip)
        return lowerInterleave(rewriter, op, resTuple, bits, v1, v2);
    }

    // Otherwise the mask has to be read at register granularity: each unit
    // of the result must be a whole unit of one source. Then the result is
    // those units side by side -- `lvx.concat`, which emits nothing, over
    // *copies* of them, which do: a part placed in the result's block would
    // otherwise share registers with the source tuple it still belongs to.
    // A result that is exactly one unit (or one whole source) needs no
    // concat, and is then free.
    if (mask.size() % perUnit)
      return rewriter.notifyMatchFailure(op, "mask is not register-aligned");
    struct Part { Value source; unsigned unit, width; };
    SmallVector<Part> parts;
    for (unsigned u = 0; u != resUnits; ++u) {
      int64_t base = mask[u * perUnit];
      if (base % perUnit)
        return rewriter.notifyMatchFailure(op, "mask is not register-aligned");
      for (unsigned i = 1; i != perUnit; ++i)
        if (mask[u * perUnit + i] != base + i)
          return rewriter.notifyMatchFailure(op, "mask is not register-aligned");
      parts.push_back({base < int64_t(lanes) ? v1 : v2,
                       unsigned((base % lanes) / perUnit), 1});
    }
    // Neighbouring units of one source become one wider copy where both the
    // source and the destination stay aligned: a quad's untouched half is
    // one `copyq`, not two `copyd`.
    auto mergePass = [&](unsigned w) {
      SmallVector<Part> merged;
      unsigned dst = 0;
      for (unsigned i = 0; i != parts.size();) {
        if (i + 1 != parts.size() && parts[i].width == w &&
            parts[i + 1].width == w && parts[i].source == parts[i + 1].source &&
            parts[i + 1].unit == parts[i].unit + w &&
            parts[i].unit % (2 * w) == 0 && dst % (2 * w) == 0) {
          merged.push_back({parts[i].source, parts[i].unit, 2 * w});
          dst += 2 * w;
          i += 2;
        } else {
          merged.push_back(parts[i]);
          dst += parts[i].width;
          ++i;
        }
      }
      parts = merged;
    };
    mergePass(1);
    mergePass(2);
    if (parts.size() == 1) {
      const Part &p = parts.front();
      Value whole = p.width == tupleWidth(p.source.getType()) && p.unit == 0
                        ? p.source
                        : laneOf(rewriter, loc, p.source, p.unit, p.width);
      rewriter.replaceOp(op, whole);
      return success();
    }
    SmallVector<Value> values;
    for (const Part &p : parts)
      values.push_back(copyOfUnits(rewriter, loc, p.source, p.unit, p.width,
                                   tupleWidth(p.source.getType())));
    rewriter.replaceOpWithNewOp<lvx::ConcatOp>(op, resTuple, values);
    return success();
  }
};

/// `vector.shape_cast` and `vector.bitcast` between 1-D vectors of the same
/// total width: the tuple does not change, and what the lanes are was never
/// in the type (lvx-mds/docs/MLIR-backend-design.md §8.7). Free.
template <typename SourceOp>
struct VectorReinterpretToLVX : public OpConversionPattern<SourceOp> {
  using OpConversionPattern<SourceOp>::OpConversionPattern;
  using OpAdaptor = typename OpConversionPattern<SourceOp>::OpAdaptor;
  LogicalResult
  matchAndRewrite(SourceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto srcTy = dyn_cast<VectorType>(op.getSource().getType());
    auto resTy = dyn_cast<VectorType>(op.getType());
    if (!srcTy || !resTy || srcTy.getRank() != 1 || resTy.getRank() != 1)
      return rewriter.notifyMatchFailure(op, "not between 1-D vectors");
    const TypeConverter *tc = this->getTypeConverter();
    Type from = tc->convertType(srcTy), to = tc->convertType(resTy);
    if (!from || from != to)
      return rewriter.notifyMatchFailure(op, "not the same register tuple");
    rewriter.replaceOp(op, adaptor.getSource());
    return success();
  }
};

using VectorShapeCastToLVX = VectorReinterpretToLVX<vector::ShapeCastOp>;
using VectorBitCastToLVX = VectorReinterpretToLVX<vector::BitCastOp>;

//===----------------------------------------------------------------------===//
// Control flow: cf.br/cf.cond_br -> lvx_cf; scf.for/scf.yield -> lvx_scf.
//===----------------------------------------------------------------------===//

struct BrToLVX : public OpConversionPattern<cf::BranchOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(cf::BranchOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    rewriter.replaceOpWithNewOp<lvx_cf::BranchOp>(op, op.getDest(),
                                                       adaptor.getDestOperands());
    return success();
  }
};

// The condition is a 0/1-valued register (from a compare or any other i1
// producer); fusing the originating compare's predicate directly into the
// branch's `bcucond` (avoiding this extra register test) is a follow-up
// optimization, not implemented in this phase.
struct CondBrToLVX : public OpConversionPattern<cf::CondBranchOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(cf::CondBranchOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    rewriter.replaceOpWithNewOp<lvx_cf::CondBranchOp>(
        op, adaptor.getCondition(), BcuCond::wnez, op.getTrueDest(),
        adaptor.getTrueDestOperands(), op.getFalseDest(),
        adaptor.getFalseDestOperands());
    return success();
  }
};

struct ForToLVX : public OpConversionPattern<scf::ForOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(scf::ForOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // Every loop-carried value keeps its own converted type: a scalar is a
    // single, a vector<4xf32> accumulator a pair. The induction variable is
    // always a single.
    Type regTy = RegisterType::get(getContext(), std::nullopt);
    SmallVector<Type> resultTypes;
    for (Type t : op.getResultTypes()) {
      Type converted = getTypeConverter()->convertType(t);
      if (!converted)
        return rewriter.notifyMatchFailure(op, "loop-carried type has no register");
      resultTypes.push_back(converted);
    }
    auto newFor = rewriter.create<lvx_scf::ForOp>(
        op.getLoc(), resultTypes, adaptor.getLowerBound(),
        adaptor.getUpperBound(), adaptor.getStep(), adaptor.getInitArgs());
    // The same loop, iteration for iteration, so what is said of it as a
    // discardable attribute stays true -- `lvx.safelen`, which the modulo
    // scheduler reads, from `-lvx-affine-safelen` or the source.
    newFor->setDiscardableAttrs(op->getDiscardableAttrDictionary());

    Block *oldBody = op.getBody();
    SmallVector<Type> argTypes{regTy};
    argTypes.append(resultTypes);
    SmallVector<Location> argLocs(oldBody->getNumArguments(), op.getLoc());
    Block *newBody =
        rewriter.createBlock(&newFor.getRegion(), {}, argTypes, argLocs);
    rewriter.mergeBlocks(oldBody, newBody, newBody->getArguments());

    rewriter.replaceOp(op, newFor.getResults());
    return success();
  }
};

struct YieldToLVX : public OpConversionPattern<scf::YieldOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(scf::YieldOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // An `scf.if`'s yield is not a yield in the result: `IfToLVX` turns it
    // into the branch to the continuation block and erases it. Leaving this
    // pattern to fire first would replace it with an `lvx_scf.yield` that
    // `IfToLVX` would then have to recognize as well, for no gain.
    if (isa<scf::IfOp>(op->getParentOp()))
      return rewriter.notifyMatchFailure(op, "an scf.if's yield is a branch");
    rewriter.replaceOpWithNewOp<lvx_scf::YieldOp>(op, adaptor.getResults());
    return success();
  }
};

// `scf.if` becomes an `lvx_cf` branch diamond, the standard lowering (upstream
// `IfLowering`, rewritten onto `lvx_cf` and the type converter). It lives here
// rather than being left to `-convert-scf-to-cf` because that pass lowers
// `scf.for` too, which would cost every loop kernel the `LOOPDO` path that
// `-lvx-scf-to-cf` gives it.
//
// This is the *lowering*; turning the diamond back into predicated
// straight-line code is `-lvx-if-convert`, which runs after this pass. The
// split is deliberate: a lowering is mandatory and takes no decision, while
// if-conversion is a cost model that has to be able to decline -- and a
// pattern that declines inside `applyFullConversion` fails the conversion.
struct IfToLVX : public OpConversionPattern<scf::IfOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(scf::IfOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Location loc = op.getLoc();

    // A diamond cannot live inside a loop body: `lvx_scf.for` is a
    // single-block region by construction, because that is what lets the
    // allocator coalesce the loop-carried values, and it survives until
    // `-lvx-scf-to-cf` lowers it after allocation. Splitting its body into
    // blocks here fails its verifier ("expects region #0 to have 0 or 1
    // blocks"), so say so instead of producing that.
    //
    // The fix is an `lvx_scf.if` -- a structured conditional that survives
    // alongside `lvx_scf.for`, which `-lvx-if-convert` rewrites into
    // `lvx.guarded` ops (with the speculation it already does, the address
    // arithmetic existing by then) and `-lvx-scf-to-cf` lowers to branches
    // after allocation for whatever is left. See
    // lvx-mlir/docs/IfConversion.md, "Reachability".
    // A result is a phi at the join, which on LVX is a *select* and not a
    // branch at all: `arith.select` is one `cmoved` or `blend*`. The pass
    // turns every result-carrying `scf.if` whose arms can be speculated into
    // selects before the conversion (`selectsFromSpeculatableIfs`); what
    // reaches here has an arm op that cannot run unconditionally, and
    // `-lvx-if-convert` declines these too.
    if (op.getNumResults() != 0) {
      InFlightDiagnostic diag = op.emitError(
          "an scf.if with results is lowered only as arith.select, after "
          "hoisting its arms, and this arm op cannot run unconditionally "
          "(it has memory effects or regions, may trap, or may raise FP "
          "flags without ignore-fp-flags)");
      if (Operation *blocker = firstUnhoistableArmOp(op))
        diag.attachNote(blocker->getLoc())
            << "this '" << blocker->getName() << "'";
      return diag;
    }
    if (op->getParentOfType<scf::ForOp>() ||
        op->getParentOfType<lvx_scf::ForOp>())
      return op.emitError(
          "an scf.if inside a loop is not lowered yet: a branch diamond "
          "cannot live in lvx_scf.for's single-block body, and the "
          "structured lvx_scf.if that would carry it does not exist (see "
          "lvx-mlir/docs/IfConversion.md, \"Reachability\")");

    // The block holding the `scf.if` splits in two: the condition stays, and
    // what followed becomes the continuation.
    Block *condBlock = rewriter.getInsertionBlock();
    Block *remainingOps =
        rewriter.splitBlock(condBlock, rewriter.getInsertionPoint());

    Block *continueBlock = remainingOps;

    // Each arm's yield becomes the branch to the continuation. It carries no
    // operands, which is what the result-less restriction above buys: the
    // yield's operands here would be the *unconverted* values -- a conversion
    // pattern cannot get the converted ones for ops in a region it is
    // inlining, and passing the originals leaves an unresolved
    // `!lvx.reg`-to-`i32` materialization alive past the conversion.
    auto inlineArm = [&](Region &region) -> Block * {
      Block *entry = &region.front();
      Operation *term = region.back().getTerminator();
      rewriter.setInsertionPointToEnd(&region.back());
      rewriter.create<lvx_cf::BranchOp>(loc, continueBlock, ValueRange{});
      rewriter.eraseOp(term);
      rewriter.inlineRegionBefore(region, continueBlock);
      return entry;
    };
    Block *thenBlock = inlineArm(op.getThenRegion());
    Block *elseBlock = op.getElseRegion().empty() ? continueBlock
                                                  : inlineArm(op.getElseRegion());

    // `wnez`: the condition is a 0/1-valued register, as `CondBrToLVX` says.
    rewriter.setInsertionPointToEnd(condBlock);
    rewriter.create<lvx_cf::CondBranchOp>(loc, adaptor.getCondition(),
                                          BcuCond::wnez, thenBlock,
                                          ValueRange{}, elseBlock,
                                          ValueRange{});
    rewriter.replaceOp(op, continueBlock->getArguments());
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Functions: ABI-pin entry-block args/results per Convention.table, and
// copy pinned argument registers into fresh virtual registers on entry
// (mirrors the paper's `rv.mv` ABI copy-in pattern).
//===----------------------------------------------------------------------===//

struct FuncFuncToLVX : public OpConversionPattern<func::FuncOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(func::FuncOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    MLIRContext *ctx = getContext();
    if (op.getNumArguments() > kMaxAbiArgRegs ||
        op.getNumResults() > kMaxAbiResultRegs)
      return rewriter.notifyMatchFailure(
          op, "function signature exceeds the regular calling convention's "
              "register capacity");

    // A vector argument occupies **consecutive** argument registers, with no
    // alignment padding -- which is what lvx-gcc does, and the ABI is what gcc
    // implements rather than anything this file may prefer:
    //
    //   v4sf f(v4sf a, v4sf b)          $r0r1 and $r2r3
    //   double a, v4sf b                a in $r0, b in **$r1,$r2** -- and gcc
    //                                   emits `copyd $r0=$r1; copyd $r1=$r2`
    //                                   to move it into an aligned pair
    //   double a, double b, v4sf c      c at $r2r3, already aligned, no moves
    //
    // So a tuple argument can arrive *misaligned*, which no tuple type can
    // name: `PairRegister` has only even bases, and `typeFor` asserts on
    // anything else. Each ABI slot is therefore pinned as a single register
    // and the parts are combined in the entry block -- which is exactly what
    // gcc's pair of `copyd`s is.
    //
    // Rounding the slot up to the tuple's width instead would skip a register
    // and read the argument from the wrong place, silently: the failure the
    // comment above `abiArgReg` exists to warn about.
    SmallVector<Type> convertedArgs;
    for (Type ty : op.getFunctionType().getInputs()) {
      Type converted = getTypeConverter()->convertType(ty);
      if (!converted)
        return rewriter.notifyMatchFailure(op, "argument has no register type");
      convertedArgs.push_back(converted);
    }
    SmallVector<unsigned> argSlots; // ABI registers each argument occupies
    FailureOr<SmallVector<Type>> pinnedArgs =
        abiSlotTypes(ctx, convertedArgs, lvx::kAbiArgRegs, &argSlots);
    if (failed(pinnedArgs))
      return rewriter.notifyMatchFailure(
          op, "function signature exceeds the regular calling convention's "
              "argument registers");
    SmallVector<Type> pinnedArgTypes = std::move(*pinnedArgs);

    // Results: the same rule and the same helper, so the registers declared
    // here and the ones `ReturnToLVX` moves into cannot disagree.
    SmallVector<Type> convertedResults;
    for (Type ty : op.getFunctionType().getResults()) {
      Type converted = getTypeConverter()->convertType(ty);
      if (!converted)
        return rewriter.notifyMatchFailure(op, "result has no register type");
      convertedResults.push_back(converted);
    }
    FailureOr<SmallVector<Type>> pinnedResults =
        abiSlotTypes(ctx, convertedResults, lvx::kAbiResultRegs);
    if (failed(pinnedResults))
      return rewriter.notifyMatchFailure(
          op, "function signature exceeds the regular calling convention's "
              "result registers");
    SmallVector<Type> pinnedResultTypes = std::move(*pinnedResults);

    auto newFuncType =
        rewriter.getFunctionType(pinnedArgTypes, pinnedResultTypes);

    auto lvxFunc = rewriter.create<lvx_func::FuncOp>(
        op.getLoc(), op.getName(), newFuncType);
    if (auto vis = op.getSymVisibilityAttr())
      lvxFunc.setSymVisibilityAttr(vis);

    if (!op.isExternal()) {
      // First, generically convert every block's argument types in the
      // original region -- entry block included, but also any block only
      // reachable via cf.br/cf.cond_br -- via the installed type converter
      // (e.g. i64/index/memref -> plain virtual `!lvx.reg`).
      if (failed(rewriter.convertRegionTypes(&op.getBody(), *getTypeConverter())))
        return failure();

      // Prepend a fresh ABI entry block with pinned argument registers,
      // each immediately copied into a virtual register via `lvx.move`, then
      // move the (now uniformly-converted) original region right after it
      // and branch into its entry block. Because that entry block's
      // arguments were just converted to plain `!lvx.reg` above, they
      // match the `lvx.move` results' type exactly, so no further remapping
      // is needed.
      SmallVector<Location> argLocs(pinnedArgTypes.size(), op.getLoc());
      Block *abiEntry =
          rewriter.createBlock(&lvxFunc.getBody(), {}, pinnedArgTypes, argLocs);
      rewriter.setInsertionPointToStart(abiEntry);
      // Each ABI slot is copied out of its pinned register, and the slots of
      // one argument are then concatenated into the tuple the body expects.
      // The copies are what make the concatenation legal: `lvx.concat` places
      // its parts in the result's block, and a part already pinned to an ABI
      // register cannot also be placed there. They are also exactly gcc's
      // `copyd $r0=$r1; copyd $r1=$r2` -- the move of a misaligned incoming
      // pair into an aligned one -- and where the argument arrives aligned
      // already the allocator is free to coalesce them away.
      Type regTy = RegisterType::get(ctx, std::nullopt);
      SmallVector<Value> mvArgs;
      unsigned slot = 0;
      for (unsigned width : argSlots) {
        SmallVector<Value> parts;
        for (unsigned k = 0; k != width; ++k)
          parts.push_back(rewriter.create<lvx::MoveOp>(
              op.getLoc(), regTy, abiEntry->getArgument(slot + k)));
        if (width == 1) {
          mvArgs.push_back(parts.front());
        } else {
          Type tupleTy = width == 2
                             ? Type(lvx::PairType::get(ctx, std::nullopt))
                             : Type(lvx::QuadType::get(ctx, std::nullopt));
          mvArgs.push_back(
              rewriter.create<lvx::ConcatOp>(op.getLoc(), tupleTy, parts));
        }
        slot += width;
      }

      rewriter.inlineRegionBefore(op.getBody(), lvxFunc.getBody(),
                                  lvxFunc.getBody().end());
      Block &convertedEntry = *std::next(lvxFunc.getBody().begin());

      rewriter.setInsertionPointToEnd(abiEntry);
      rewriter.create<lvx_cf::BranchOp>(op.getLoc(), &convertedEntry, mvArgs);
    }
    rewriter.eraseOp(op);
    return success();
  }
};

// Mirrors `ReturnToLVX`'s copy-in and `FuncFuncToLVX`'s copy-out patterns: the
// callee's ABI (like a function's own entry/exit) is expressed as pinned
// physical registers, so a call's operands must be `mv`'d into the ABI
// argument registers ($r0-$r11) immediately before the call, and its pinned
// results `mv`'d back out into fresh virtual registers immediately after --
// otherwise Step 1-3's general register-allocation scan is free to assign a
// call's operands/results to arbitrary registers that don't match what the
// callee actually expects/produces.
struct CallToLVX : public OpConversionPattern<func::CallOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(func::CallOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    MLIRContext *ctx = getContext();
    Location loc = op.getLoc();
    if (adaptor.getOperands().size() > kMaxAbiArgRegs ||
        op.getNumResults() > kMaxAbiResultRegs)
      return rewriter.notifyMatchFailure(
          op, "call exceeds the regular calling convention's register "
              "capacity");

    // Both sides by the same slot rule as the callee's own signature, so what
    // the caller writes is what the callee reads. Pinning by operand index
    // was the bug: a `vector<4xi32>` operand is two slots, and moving it into
    // one failed `lvx.move`'s width check.
    SmallVector<unsigned> argWidths;
    FailureOr<SmallVector<Type>> argSlotTypes = abiSlotTypes(
        ctx, adaptor.getOperands().getTypes(), lvx::kAbiArgRegs, &argWidths);
    if (failed(argSlotTypes))
      return rewriter.notifyMatchFailure(
          op, "call exceeds the convention's argument registers");
    SmallVector<Value> pinnedOperands;
    {
      unsigned slot = 0;
      for (auto [width, operand] :
           llvm::zip_equal(argWidths, adaptor.getOperands())) {
        pinValueIntoSlots(rewriter, loc, operand,
                          ArrayRef<Type>(*argSlotTypes).slice(slot, width),
                          pinnedOperands);
        slot += width;
      }
    }

    SmallVector<Type> convertedResults;
    for (Type ty : op.getResultTypes()) {
      Type converted = getTypeConverter()->convertType(ty);
      if (!converted)
        return rewriter.notifyMatchFailure(op, "result has no register type");
      convertedResults.push_back(converted);
    }
    SmallVector<unsigned> resultWidths;
    FailureOr<SmallVector<Type>> pinnedResultTypes = abiSlotTypes(
        ctx, convertedResults, lvx::kAbiResultRegs, &resultWidths);
    if (failed(pinnedResultTypes))
      return rewriter.notifyMatchFailure(
          op, "call exceeds the convention's result registers");

    auto call = rewriter.create<lvx_func::CallOp>(
        loc, op.getCallee(), *pinnedResultTypes, pinnedOperands);

    // One value per *original* result, rebuilt from its slots.
    SmallVector<Value> mvResults;
    unsigned slot = 0;
    for (unsigned width : resultWidths) {
      mvResults.push_back(unpinValueFromSlots(
          rewriter, loc, call.getResults().slice(slot, width)));
      slot += width;
    }
    rewriter.replaceOp(op, mvResults);
    return success();
  }
};

// lvx_func.func's declared result types are pinned ABI registers (see
// FuncFuncToLVX); return operands must be explicitly `mv`'d into those same
// pinned registers to match.
struct ReturnToLVX : public OpConversionPattern<func::ReturnOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult
  matchAndRewrite(func::ReturnOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    MLIRContext *ctx = getContext();
    // The operands are already converted, so their types are exactly what the
    // function's pinned results were computed from -- the same helper, hence
    // the same registers. A value wider than one register is split across its
    // slots; pinning by result *index* instead was the bug.
    SmallVector<unsigned> widths;
    FailureOr<SmallVector<Type>> slots = abiSlotTypes(
        ctx, adaptor.getOperands().getTypes(), lvx::kAbiResultRegs, &widths);
    if (failed(slots))
      return rewriter.notifyMatchFailure(
          op, "returned values do not fit the convention's result registers");
    SmallVector<Value> pinnedOperands;
    unsigned slot = 0;
    for (auto [width, operand] :
         llvm::zip_equal(widths, adaptor.getOperands())) {
      pinValueIntoSlots(rewriter, op.getLoc(), operand,
                        ArrayRef<Type>(*slots).slice(slot, width),
                        pinnedOperands);
      slot += width;
    }
    rewriter.replaceOpWithNewOp<lvx_func::ReturnOp>(op, pinnedOperands);
    return success();
  }
};

//===----------------------------------------------------------------------===//
// Pass
//===----------------------------------------------------------------------===//

struct ConvertToLVXPass
    : public impl::ConvertToLVXPassBase<ConvertToLVXPass> {
  using impl::ConvertToLVXPassBase<ConvertToLVXPass>::ConvertToLVXPassBase;
  void runOnOperation() override {
    MLIRContext *ctx = &getContext();
    if (ignoreFPFlags)
      getOperation()->setAttr(lvx::kIgnoreFPFlagsAttr, UnitAttr::get(ctx));
    selectsFromSpeculatableIfs(getOperation());
    LVXTypeConverter typeConverter(ctx);
    RewritePatternSet patterns(ctx);
    populateConvertToLVXPatterns(typeConverter, patterns);

    ConversionTarget target(*ctx);
    target.addLegalDialect<lvx::LVXDialect, lvx_cf::LVXCFDialect,
                           lvx_scf::LVXSCFDialect, lvx_func::LVXFuncDialect>();
    target.addIllegalDialect<arith::ArithDialect, cf::ControlFlowDialect,
                             scf::SCFDialect, func::FuncDialect,
                             memref::MemRefDialect, index::IndexDialect,
                             vector::VectorDialect>();
    // `ub.poison` is the one `ub` op that appears here (canonicalization
    // leaves it where a padding value died), so mark it rather than the
    // dialect.
    target.addIllegalOp<ub::PoisonOp>();
    // Only math.fma is lowered; the rest of `math` (transcendentals etc.)
    // has no LVX opcode, so leave the dialect legal and mark just this op.
    target.addIllegalOp<math::CountLeadingZerosOp,
                        math::CountTrailingZerosOp, math::CtPopOp,
                        math::AbsIOp,
                        math::FmaOp, math::AbsFOp, math::SqrtOp,
                        math::RoundEvenOp, math::TruncOp, math::FloorOp,
                        math::CeilOp, math::RoundOp>();
    target.addLegalOp<ModuleOp>();

    // The memory objects, while there are memrefs to trace them on: each
    // access is tagged with the object it reaches (lvx.object) and the
    // distinct_objects it passed through (lvx.distinct), which the patterns
    // copy onto the LVX access and the schedulers read (MemoryObjects.h).
    //
    // No information, no tag: unless some object is isolated or some
    // distinct_objects separates two accesses, no pair can be disjoint, and
    // the function's IR is left as it was.
    getOperation()->walk([&](func::FuncOp func) {
      SmallVector<std::pair<Operation *, lvx::MemoryObject>> accesses;
      bool informative = false;
      func.walk([&](Operation *access) {
        Value memref;
        if (auto l = dyn_cast<memref::LoadOp>(access))
          memref = l.getMemref();
        else if (auto st = dyn_cast<memref::StoreOp>(access))
          memref = st.getMemref();
        else if (auto l = dyn_cast<vector::LoadOp>(access))
          memref = l.getBase();
        else if (auto st = dyn_cast<vector::StoreOp>(access))
          memref = st.getBase();
        else if (auto l = dyn_cast<vector::MaskedLoadOp>(access))
          memref = l.getBase();
        else if (auto st = dyn_cast<vector::MaskedStoreOp>(access))
          memref = st.getBase();
        if (!memref)
          return;
        lvx::MemoryObject o =
            lvx::memoryObjectOf(memref, assumeDistinctMemrefs);
        informative |= (o.root && o.isolated) || !o.distinct.empty();
        accesses.push_back({access, std::move(o)});
      });
      if (!informative)
        return;
      llvm::DenseMap<void *, int64_t> ids;
      for (auto &[access, o] : accesses)
        lvx::tagAccess(access, o, ids);
    });

    if (failed(applyFullConversion(getOperation(), target,
                                   std::move(patterns))))
      signalPassFailure();
  }
};

} // namespace

void mlir::populateConvertToLVXPatterns(TypeConverter &typeConverter,
                                        RewritePatternSet &patterns) {
  MLIRContext *ctx = patterns.getContext();
  // clang-format off
  patterns.add<DistinctObjectsToLVX>(typeConverter, patterns.getContext());
  patterns.add<
    // Integer arithmetic
    AddIToLVX, SubIToLVX, MulIToLVX,
    DivSIToLVX, DivUIToLVX, RemSIToLVX, RemUIToLVX,
    // Bitwise / shift
    AndIToLVX, OrIToLVX, XOrIToLVX,
    ShLIToLVX, ShRSIToLVX, ShRUIToLVX,
    // Float arithmetic
    AddFToLVX, SubFToLVX, MulFToLVX, DivFToLVX, NegFToLVX,
    // Casts
    TruncIToLVX, ExtSIToLVX, ExtUIToLVX,
    SIToFPToLVX, UIToFPToLVX, FPToSIToLVX, FPToUIToLVX,
    TruncFToLVX, ExtFToLVX, BitcastToLVX,
    IndexCastToLVXPat, IndexCastUIToLVXPat,
    // Compare
    CmpIToLVX, CmpFToLVX,
    // Constant / select
    ConstantToLVX, IndexConstantToLVX, SelectToLVX, PoisonToLVX,
    MinSIToLVX, MaxSIToLVX, MinUIToLVX, MaxUIToLVX,
    DivSIByPowerOfTwoToLVX,
    // Memory
    MemRefLoadToLVX, MemRefStoreToLVX, FmaToLVX,
    // Vectors
    VectorLoadToLVX, VectorStoreToLVX, VectorBroadcastToLVX, VectorFMAToLVX,
    VectorDeinterleaveToLVX, VectorInterleaveToLVX,
    VectorExtractToLVX, VectorInsertToLVX, VectorShuffleToLVX,
    VectorFromElementsToLVX,
    VectorCmpIToLVX, VectorCmpFToLVX, VectorSelectToLVX,
    VectorSelectScalarCondToLVX,
    VectorSplatConstantToLVX, VectorDenseConstantToLVX,
    VectorMaskConstantToLVX,
    VectorExtractStridedSliceToLVX, VectorInsertStridedSliceToLVX,
    VectorConstantMaskToLVX, VectorCreateMaskToLVX, VectorReductionToLVX,
    VSIToFPToLVX, VUIToFPToLVX, VFPToSIToLVX, VFPToUIToLVX,
    VTruncIToLVX, VTruncFToLVX, VExtSIToLVX, VExtUIToLVX, VExtFToLVX,
    VectorMaskedLoadToLVX, VectorMaskedStoreToLVX,
    // Elementwise arithmetic (Phase 1)
    VAddIToLVX, VSubIToLVX, VMulIToLVX,
    VMinSIToLVX, VMaxSIToLVX, VMinUIToLVX, VMaxUIToLVX,
    VAndIToLVX, VOrIToLVX, VXOrIToLVX,
    VShLIToLVX, VShRSIToLVX, VShRUIToLVX,
    VAbsIToLVX, VCtlzToLVX, VCttzToLVX, VCtpopToLVX,
    VAddFToLVX, VSubFToLVX, VMulFToLVX,
    VMinimumFToLVX, VMaximumFToLVX, VMinNumFToLVX, VMaxNumFToLVX,
    VCopySignToLVX, VNegFToLVX, VAbsFToLVX,
    VSqrtToLVX, VRoundEvenToLVX, VMathTruncToLVX, VFloorToLVX,
    VCeilToLVX, VRoundToLVX,
    VectorShapeCastToLVX, VectorBitCastToLVX,
    MinimumFToLVX, MaximumFToLVX, MinNumFToLVX, MaxNumFToLVX,
    AbsFToLVX, CtlzToLVX, CttzToLVX, CtpopToLVX, AbsIToLVX,
    SqrtToLVX, RoundEvenToLVX, MathTruncToLVX, FloorToLVX,
    CeilToLVX, RoundToLVX,
    // Control flow
    BrToLVX, CondBrToLVX, ForToLVX, IfToLVX, YieldToLVX,
    // Functions
    FuncFuncToLVX, CallToLVX, ReturnToLVX
  >(typeConverter, ctx);
  // clang-format on
}
