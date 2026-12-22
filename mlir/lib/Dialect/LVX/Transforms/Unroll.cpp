//===- Unroll.cpp - Unroll innermost loops before software pipelining -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `-lvx-unroll`: lvx-csw/docs/lvx-mlir-unrolling.md. On `lvx_scf.for`, not
// upstream's `scf.for`, because what decides the factor -- each operation's
// reservation against the bundle's availability -- exists only once the body
// is LVX instructions, and because the coalescing that follows works on LVX
// accesses too.
//
// The factor is chosen by building, for each candidate, the problem
// `-lvx-modulo-schedule` will be given (ModuloProblem::build on the unrolled
// loop itself, after the displacement folding) and comparing
// max(RecMII, ResMII) / factor. That is lvx-gcc's lvx_loop_unroll_adjust
// question asked of the modulo scheduler's own model, and it is the
// `-debug-only=lvx-unroll-bound` trace made real: the trace assumed the
// copies would cost no induction of their own, and the folding below is
// what makes that true.
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Transforms/Passes.h"

#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"
#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/Transforms/Coalesce.h"
#include "mlir/Dialect/LVX/Transforms/ModuloScheduling.h"
#include "mlir/Dialect/LVXFunc/IR/LVXFunc.h"
#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Transforms/CSE.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"

#define DEBUG_TYPE "lvx-unroll"

namespace mlir {
namespace lvx {
#define GEN_PASS_DEF_LVXUNROLLPASS
#include "mlir/Dialect/LVX/Transforms/Passes.h.inc"
} // namespace lvx
} // namespace mlir

using namespace mlir;
using namespace mlir::lvx;

//===----------------------------------------------------------------------===//
// Displacement folding.
//
// Copy k of the body reads `addd_i(iv, k * step)`. These patterns carry that
// constant outward through the address arithmetic and into the access's
// immediate displacement, so `addx4d(addd_i(iv, k), x)` feeding `lwz 0[...]`
// becomes `lwz 4k[addx4d(iv, x)]`, and CSE then gives every copy copy 0's
// address register. Only where the result fits `addd`'s and the accesses'
// short signed 10-bit forms: a wider one would buy an IMMX syllable, which is
// a cost the factor was not chosen with.
//===----------------------------------------------------------------------===//

static bool fitsSigned10(int64_t v) { return v >= -512 && v < 512; }

static std::optional<int64_t> immOf(AdddImmOp op) {
  if (auto a = dyn_cast<IntegerAttr>(op.getSigned10()))
    return a.getInt();
  return std::nullopt;
}

namespace {

/// `addd_i(addd_i(x, a), b)` -> `addd_i(x, a + b)`.
struct MergeAddImm : public OpRewritePattern<AdddImmOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(AdddImmOp op,
                                PatternRewriter &rewriter) const override {
    auto inner = op.getOperand().getDefiningOp<AdddImmOp>();
    std::optional<int64_t> a = inner ? immOf(inner) : std::nullopt;
    std::optional<int64_t> b = immOf(op);
    if (!a || !b || !fitsSigned10(*a + *b))
      return failure();
    rewriter.replaceOpWithNewOp<AdddImmOp>(
        op, op.getType(), inner.getOperand(),
        rewriter.getI64IntegerAttr(*a + *b));
    return success();
  }
};

/// `addx<N>d(addd_i(i, c), b)` -> `addd_i(addx<N>d(i, b), N * c)`: the
/// shifted operand is `lhs` (`addx<N>d $rW = $rZ, $rY` is rY + rZ * N).
template <typename AddxOp, int64_t N>
struct HoistAddImmOutOfAddx : public OpRewritePattern<AddxOp> {
  using OpRewritePattern<AddxOp>::OpRewritePattern;
  LogicalResult matchAndRewrite(AddxOp op,
                                PatternRewriter &rewriter) const override {
    auto add = op.getLhs().template getDefiningOp<AdddImmOp>();
    std::optional<int64_t> c = add ? immOf(add) : std::nullopt;
    if (!c || !fitsSigned10(*c * N))
      return failure();
    Value x = rewriter.create<AddxOp>(op.getLoc(), op.getType(),
                                      add.getOperand(), op.getRhs());
    rewriter.replaceOpWithNewOp<AdddImmOp>(op, op.getType(), x,
                                           rewriter.getI64IntegerAttr(*c * N));
    return success();
  }
};

/// `addd(addd_i(x, c), y)` -> `addd_i(addd(x, y), c)`, either side.
struct HoistAddImmOutOfAdd : public OpRewritePattern<AdddOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(AdddOp op,
                                PatternRewriter &rewriter) const override {
    for (unsigned i = 0; i != 2; ++i) {
      auto add = op->getOperand(i).getDefiningOp<AdddImmOp>();
      std::optional<int64_t> c = add ? immOf(add) : std::nullopt;
      if (!c)
        continue;
      Value x = rewriter.create<AdddOp>(op.getLoc(), op.getType(),
                                        add.getOperand(),
                                        op->getOperand(1 - i));
      rewriter.replaceOpWithNewOp<AdddImmOp>(op, op.getType(), x,
                                             rewriter.getI64IntegerAttr(*c));
      return success();
    }
    return failure();
  }
};

/// An access whose base is `addd_i(b, c)` takes `b` and adds `c` to its
/// displacement.
struct FoldAddImmIntoDisplacement : public RewritePattern {
  FoldAddImmIntoDisplacement(MLIRContext *ctx)
      : RewritePattern(MatchAnyOpTypeTag(), /*benefit=*/1, ctx) {}
  LogicalResult matchAndRewrite(Operation *op,
                                PatternRewriter &rewriter) const override {
    std::optional<Displacement> d = displacementOf(op);
    if (!d)
      return failure();
    auto add = d->base->get().getDefiningOp<AdddImmOp>();
    std::optional<int64_t> c = add ? immOf(add) : std::nullopt;
    auto old = cast<IntegerAttr>(op->getAttr(d->attr));
    if (!c || !fitsSigned10(old.getInt() + *c))
      return failure();
    rewriter.modifyOpInPlace(op, [&] {
      d->base->set(add.getOperand());
      op->setAttr(d->attr, IntegerAttr::get(old.getType(), old.getInt() + *c));
    });
    return success();
  }
};

} // namespace

/// Folds, then shares what the copies now compute alike.
static void foldAndShare(Operation *loop) {
  MLIRContext *ctx = loop->getContext();
  RewritePatternSet patterns(ctx);
  patterns.add<MergeAddImm, HoistAddImmOutOfAdd, FoldAddImmIntoDisplacement,
               HoistAddImmOutOfAddx<Addx2dOp, 2>,
               HoistAddImmOutOfAddx<Addx4dOp, 4>,
               HoistAddImmOutOfAddx<Addx8dOp, 8>,
               HoistAddImmOutOfAddx<Addx16dOp, 16>>(ctx);
  // The loop is not isolated from above, so its ops are the worklist rather
  // than its region; new ops are folded too, nothing outside is touched.
  SmallVector<Operation *> ops;
  loop->walk([&](Operation *op) {
    if (op != loop)
      ops.push_back(op);
  });
  GreedyRewriteConfig config;
  config.setStrictness(GreedyRewriteStrictness::ExistingAndNewOps);
  (void)applyOpPatternsGreedily(ops, std::move(patterns), config);
  IRRewriter rewriter(ctx);
  DominanceInfo dom(loop);
  eliminateCommonSubExpressions(rewriter, dom, loop);
}

//===----------------------------------------------------------------------===//
// The transformation.
//===----------------------------------------------------------------------===//

static std::optional<int64_t> constantOf(Value v) {
  if (auto li = v.getDefiningOp<LiOp>())
    if (auto a = dyn_cast<IntegerAttr>(li.getValue()))
      return a.getInt();
  return std::nullopt;
}

/// `addd`'s immediate form takes a signed 10-bit value; past it, materialise.
static Value addConstant(OpBuilder &b, Location loc, Value base, int64_t imm) {
  if (imm == 0)
    return base;
  if (fitsSigned10(imm))
    return b.create<AdddImmOp>(loc, base.getType(), base,
                               b.getI64IntegerAttr(imm));
  Value k = b.create<LiOp>(loc, base.getType(), b.getI64IntegerAttr(imm));
  return b.create<AdddOp>(loc, base.getType(), base, k);
}

/// One copy of `loop`'s body at `b`, the induction `iv` and the carried values
/// `carried`; returns what it yields.
static SmallVector<Value> cloneBody(OpBuilder &b, lvx_scf::ForOp loop, Value iv,
                                    ValueRange carried) {
  IRMapping map;
  map.map(loop.getInductionVar(), iv);
  map.map(loop.getRegionIterArgs(), carried);
  for (Operation &op : loop.getBody()->without_terminator())
    b.clone(op, map);
  auto yield = cast<lvx_scf::YieldOp>(loop.getBody()->getTerminator());
  return llvm::map_to_vector(yield.getResults(), [&](Value v) {
    return map.lookupOrDefault(v);
  });
}

/// Whether `op` reads memory and writes none -- a load, which alone has a
/// `variant` (UncachedLoads.cpp).
static bool isLoad(Operation *op) {
  auto iface = dyn_cast<MemoryEffectOpInterface>(op);
  return iface && iface.hasEffect<MemoryEffects::Read>() &&
         !iface.hasEffect<MemoryEffects::Write>();
}

/// Whether the op's ODS declares a `variant`, asked of the registered op as
/// UncachedLoads.cpp does: the loads are generated.
static bool acceptsVariant(Operation *op) {
  if (auto info = op->getName().getRegisteredInfo())
    return llvm::is_contained(info->getAttributeNames(), "variant");
  return false;
}

/// Why `loop`'s tail copies cannot be guarded (`remainder=guard`), or nothing.
/// A guard holds an instruction with no result, so what a dead copy may do
/// is limited to what a false guard or a dismissible load leaves unseen: pure
/// ops, loads with a speculative form, and stores. A carried value is out --
/// the dead copy would update it. So is a pure op that is not speculatable:
/// an FP op raising IEEE flags, unless `lvx.ignore_fp_flags` says the flags
/// do not matter (LVX.h) -- the dead copy computes on the zeros its `.s`
/// loads return, and inf * 0 raises invalid.
static std::optional<StringRef> unguardable(lvx_scf::ForOp loop) {
  if (!loop.getInitArgs().empty())
    return StringRef("a loop-carried value");
  for (Operation &op : loop.getBody()->without_terminator()) {
    if (op.getNumRegions())
      return StringRef("an operation with a region");
    if (isMemoryEffectFree(&op)) {
      if (!isSpeculatable(&op))
        return StringRef("an operation that may raise FP flags");
      continue;
    }
    if (isLoad(&op)) {
      if (!acceptsVariant(&op))
        return StringRef("a load with no speculative form");
      continue;
    }
    if (op.getNumResults() != 0)
      return StringRef("a side effect with a result");
  }
  return std::nullopt;
}

/// A tail copy of `loop`'s body: as `cloneBody`, but the copy may be the dead
/// one of the last trip. Each store runs under `guard.dgtz cond`, `cond`
/// being ub - (iv + j * step), positive exactly when the copy's iteration
/// exists; each load is made dismissible (`.s`, or `.us` for an uncached
/// one), so reading past the end cannot fault. `unguardable` has admitted
/// the body.
static void cloneGuardedBody(OpBuilder &b, lvx_scf::ForOp loop, Value iv,
                             Value cond) {
  IRMapping map;
  map.map(loop.getInductionVar(), iv);
  for (Operation &op : loop.getBody()->without_terminator()) {
    if (isMemoryEffectFree(&op)) {
      b.clone(op, map);
      continue;
    }
    if (isLoad(&op)) {
      Operation *c = b.clone(op, map);
      auto v = op.getAttrOfType<VariantAttr>("variant");
      bool uncached =
          v && (v.getValue() == Variant::u || v.getValue() == Variant::us);
      c->setAttr("variant", VariantAttr::get(b.getContext(), uncached
                                                               ? Variant::us
                                                               : Variant::s));
      continue;
    }
    auto guarded = b.create<GuardedOp>(op.getLoc(), BcuCond::dgtz, cond);
    guarded->setAttr(kTailGuardAttr, b.getUnitAttr());
    Block *body = new Block();
    guarded.getBody().push_back(body);
    OpBuilder::atBlockEnd(body).clone(op, map);
  }
}

/// The loop's discardable attributes, `lvx.safelen` divided by `factor`.
static void copyLoopAttrs(lvx_scf::ForOp from, lvx_scf::ForOp to,
                          unsigned factor) {
  for (NamedAttribute a : from->getDiscardableAttrs())
    to->setAttr(a.getName(), a.getValue());
  auto s = from->getAttrOfType<IntegerAttr>(kSafelenAttr);
  if (!s || factor == 1 || s.getInt() == kIvdepSafelen)
    return;
  int64_t divided = s.getInt() / factor;
  if (divided < 2)
    to->removeAttr(kSafelenAttr);
  else
    to->setAttr(kSafelenAttr, IntegerAttr::get(s.getType(), divided));
}

/// `loop`'s body `factor` times, from `loop`'s lower bound to `ub` by
/// `factor` steps, at `b`. Not folded.
static lvx_scf::ForOp buildUnrolled(OpBuilder &b, lvx_scf::ForOp loop,
                                    int64_t step, unsigned factor, Value ub) {
  Location loc = loop.getLoc();
  Value newStep = b.create<LiOp>(loc, loop.getStep().getType(),
                                 b.getI64IntegerAttr(step * factor));
  auto unrolled = b.create<lvx_scf::ForOp>(
      loc, loop.getResultTypes(), loop.getLowerBound(), ub, newStep,
      loop.getInitArgs());
  copyLoopAttrs(loop, unrolled, factor);
  Block *body = new Block();
  unrolled.getRegion().push_back(body);
  for (BlockArgument a : loop.getBody()->getArguments())
    body->addArgument(a.getType(), a.getLoc());

  OpBuilder bb = OpBuilder::atBlockEnd(body);
  Value iv = body->getArgument(0);
  SmallVector<Value> carried(body->getArguments().drop_front());
  for (unsigned k = 0; k != factor; ++k)
    carried = cloneBody(bb, loop, addConstant(bb, loc, iv, k * step), carried);
  bb.create<lvx_scf::YieldOp>(loc, carried);
  return unrolled;
}

/// `buildUnrolled` for `remainder=guard`: copy 0 as it is, copy k >= 1 by
/// `cloneGuardedBody` on ub - iv - k * step. `ub` is the unrolled loop's
/// bound, rounded up, so the last trip may hold dead copies; the guards test
/// the original loop's.
static lvx_scf::ForOp buildGuarded(OpBuilder &b, lvx_scf::ForOp loop,
                                   int64_t step, unsigned factor, Value ub) {
  Location loc = loop.getLoc();
  Value newStep = b.create<LiOp>(loc, loop.getStep().getType(),
                                 b.getI64IntegerAttr(step * factor));
  auto unrolled = b.create<lvx_scf::ForOp>(loc, TypeRange{},
                                           loop.getLowerBound(), ub, newStep,
                                           ValueRange{});
  copyLoopAttrs(loop, unrolled, factor);
  Block *body = new Block();
  unrolled.getRegion().push_back(body);
  body->addArgument(loop.getInductionVar().getType(),
                    loop.getInductionVar().getLoc());

  OpBuilder bb = OpBuilder::atBlockEnd(body);
  Value iv = body->getArgument(0);
  cloneBody(bb, loop, iv, ValueRange{});
  // `sbfd(iv, ub)` is ub - iv: sbf subtracts its first source.
  Value left = bb.create<SbfdOp>(loc, iv.getType(), iv, loop.getUpperBound());
  for (unsigned k = 1; k != factor; ++k)
    cloneGuardedBody(bb, loop, addConstant(bb, loc, iv, k * step),
                     addConstant(bb, loc, left, -int64_t(k) * step));
  bb.create<lvx_scf::YieldOp>(loc, ValueRange{});
  return unrolled;
}

namespace {
struct Candidate {
  unsigned factor = 1;
  int64_t bound = 0; // max(RecMII, ResMII) of the unrolled body
};
} // namespace

/// The unrolled loop's bound, from a throwaway copy built in front of `loop`,
/// with its accesses coalesced where that lowers it (`coalesce`).
static std::optional<int64_t> boundOf(lvx_scf::ForOp loop, int64_t step,
                                      unsigned factor, bool addressAnalysis,
                                      bool coalesce) {
  OpBuilder b(loop);
  lvx_scf::ForOp trial =
      buildUnrolled(b, loop, step, factor, loop.getUpperBound());
  Operation *stepOp = trial.getStep().getDefiningOp();
  foldAndShare(trial);
  if (coalesce)
    coalesceLoop(trial, addressAnalysis);
  std::optional<int64_t> bound = loopBound(trial, addressAnalysis);
  trial.erase();
  stepOp->erase();
  return bound;
}

/// The bound of `loop` itself, coalesced where that lowers it: the u = 1
/// candidate, which the unrolled ones must beat.
static std::optional<int64_t> ownBoundOf(lvx_scf::ForOp loop,
                                         bool addressAnalysis, bool coalesce) {
  if (!coalesce)
    return loopBound(loop, addressAnalysis);
  OpBuilder b(loop);
  auto trial = cast<lvx_scf::ForOp>(b.clone(*loop));
  coalesceLoop(trial, addressAnalysis);
  std::optional<int64_t> bound = loopBound(trial, addressAnalysis);
  trial.erase();
  return bound;
}

namespace {
struct LVXUnrollPass : public lvx::impl::LVXUnrollPassBase<LVXUnrollPass> {
  using LVXUnrollPassBase::LVXUnrollPassBase;

  /// Why `loop` cannot be unrolled at all, or nothing.
  std::optional<StringRef> refusal(lvx_scf::ForOp loop,
                                   std::optional<int64_t> step) {
    if (loop->hasAttr(kUnrollRemainderAttr))
      return StringRef("a remainder loop");
    if (loop.getBody()->without_terminator().empty())
      return StringRef("an empty body");
    if (!step || *step <= 0)
      return StringRef("the step is not a positive constant");
    if (!constantTripCount(loop) && !llvm::isPowerOf2_64(*step))
      return StringRef("a run-time trip count needs a power-of-two step");
    return std::nullopt;
  }

  unsigned chooseFactor(lvx_scf::ForOp loop, int64_t step,
                        std::optional<int64_t> trip) {
    unsigned ops = llvm::range_size(loop.getBody()->without_terminator());
    auto fits = [&](unsigned u) {
      return (!trip || u <= *trip) && ops * u <= maxOps;
    };
    if (factor)
      return llvm::isPowerOf2_32(factor) && fits(factor) ? factor : 1;

    Candidate best;
    std::optional<int64_t> own = ownBoundOf(loop, addressAnalysis, coalesce);
    if (!own)
      return 1;
    best.bound = *own;
    LLVM_DEBUG(llvm::dbgs() << "lvx-unroll: " << loop.getLoc() << " u=1 bound "
                            << best.bound);
    for (unsigned u = 2; u <= maxFactor && fits(u); u *= 2) {
      std::optional<int64_t> bound =
          boundOf(loop, step, u, addressAnalysis, coalesce);
      LLVM_DEBUG(llvm::dbgs() << " | u=" << u << " bound "
                              << (bound ? *bound : -1));
      // bound / u < best.bound / best.factor, without the division.
      if (bound && *bound * best.factor < best.bound * u)
        best = {u, *bound};
    }
    LLVM_DEBUG(llvm::dbgs() << " -> " << best.factor << "\n");
    return best.factor;
  }

  void unroll(lvx_scf::ForOp loop, int64_t step, unsigned u,
              std::optional<int64_t> trip) {
    Location loc = loop.getLoc();
    OpBuilder b(loop);
    Type t = loop.getStep().getType();
    auto i64 = [&](int64_t v) { return b.getI64IntegerAttr(v); };

    if (trip) {
      int64_t lb = *constantOf(loop.getLowerBound());
      int64_t main = *trip / u, left = *trip % u;
      Value ub = b.create<LiOp>(loc, t, i64(lb + main * u * step));
      lvx_scf::ForOp unrolled = buildUnrolled(b, loop, step, u, ub);
      foldAndShare(unrolled);
      if (coalesce)
        coalesceLoop(unrolled, addressAnalysis);
      b.setInsertionPointAfter(unrolled);
      SmallVector<Value> carried(unrolled.getResults());
      for (int64_t j = 0; j != left; ++j) {
        Value iv = b.create<LiOp>(loc, loop.getInductionVar().getType(),
                                  i64(lb + (main * u + j) * step));
        carried = cloneBody(b, loop, iv, carried);
      }
      loop.replaceAllUsesWith(carried);
      loop.erase();
      return;
    }

    // A run-time count: m = ceil((ub - lb) / step) as SCFToCF computes
    // LOOPDO's, and the unrolled loop runs m / u trips. `ub >= lb` is assumed,
    // as LOOPDO assumes it; `srsd` rounds toward zero, the least wrong if not.
    Value m = b.create<SbfdOp>(loc, t, loop.getLowerBound(),
                               loop.getUpperBound()); // ub - lb
    if (step != 1) {
      m = b.create<AdddImmOp>(loc, t, m, i64(step - 1));
      m = b.create<SrsdImmOp>(loc, t, m, i64(llvm::Log2_64(step)));
    }
    // `guard` rounds the trips up, ceil(m / u), and leaves no remainder: the
    // last trip's copies past the count are dead, their stores guarded.
    bool guard = remainder == "guard";
    if (guard)
      if (std::optional<StringRef> why = unguardable(loop)) {
        // A remark, not a debug line: the output is then byte-identical to
        // remainder=loop, which is confusing unless something says so.
        InFlightDiagnostic remark = loop.emitRemark()
                                    << "remainder=guard declined: the body "
                                       "holds "
                                    << *why << "; the remainder loop instead";
        if (why->contains("FP flags"))
          remark << " (lvx.ignore_fp_flags, -convert-to-lvx=ignore-fp-flags, "
                    "lets it speculate)";
        guard = false;
      }
    if (guard)
      m = addConstant(b, loc, m, int64_t(u) - 1);
    Value q = b.create<SrsdImmOp>(loc, t, m, i64(llvm::Log2_32(u)));
    Value span = b.create<SlldImmOp>(loc, t, q, i64(llvm::Log2_64(step * u)));
    Value mid = b.create<AdddOp>(loc, t, loop.getLowerBound(), span);
    lvx_scf::ForOp unrolled = guard ? buildGuarded(b, loop, step, u, mid)
                                    : buildUnrolled(b, loop, step, u, mid);
    foldAndShare(unrolled);
    if (coalesce)
      coalesceLoop(unrolled, addressAnalysis);
    if (guard) {
      loop.erase(); // no results: `unguardable` refuses iter_args
      return;
    }

    b.setInsertionPointAfter(unrolled);
    if (remainder == "superblock") {
      // The remainder as a superblock: u - 1 copies of the body in one
      // `lvx_scf.loop`, each behind the exit its iteration count implies --
      // copy j runs when ub - (mid + j * step) > 0. One block with forward
      // exits, which the acyclic scheduler sees whole.
      auto sb = b.create<lvx_scf::LoopOp>(loc, loop.getResultTypes());
      Value token = sb.getToken();
      OpBuilder sbb = OpBuilder::atBlockEnd(sb.getBody());
      Value left =
          sbb.create<SbfdOp>(loc, t, mid, loop.getUpperBound()); // ub - mid
      SmallVector<Value> carried(unrolled.getResults());
      for (unsigned j = 0; j + 1 < u; ++j) {
        Value test = addConstant(sbb, loc, left, -int64_t(j) * step);
        auto exit = sbb.create<lvx_scf::IfOp>(loc, BcuCond::dlez, test);
        Operation *fallThrough = exit.getThenBlock()->getTerminator();
        OpBuilder eb(fallThrough);
        eb.create<lvx_scf::BreakOp>(loc, token, carried);
        fallThrough->erase();
        carried = cloneBody(sbb, loop, addConstant(sbb, loc, mid, j * step),
                            carried);
      }
      sbb.create<lvx_scf::BreakOp>(loc, token, carried);
      foldAndShare(sb);
      loop.replaceAllUsesWith(sb.getResults());
      loop.erase();
      return;
    }

    // The remainder loop: the loop itself, from where the unrolled one
    // stopped.
    auto remainderLoop = b.create<lvx_scf::ForOp>(
        loc, loop.getResultTypes(), mid, loop.getUpperBound(), loop.getStep(),
        unrolled.getResults());
    copyLoopAttrs(loop, remainderLoop, 1);
    remainderLoop->setAttr(kUnrollRemainderAttr, b.getUnitAttr());
    remainderLoop.getRegion().takeBody(loop.getRegion());
    loop.replaceAllUsesWith(remainderLoop.getResults());
    loop.erase();
  }

  void runOnOperation() override {
    SmallVector<lvx_scf::ForOp> loops;
    getOperation().walk([&](lvx_scf::ForOp loop) {
      if (isInnermostLoop(loop))
        loops.push_back(loop);
    });
    for (lvx_scf::ForOp loop : loops) {
      std::optional<int64_t> step = constantOf(loop.getStep());
      if (std::optional<StringRef> why = refusal(loop, step)) {
        LLVM_DEBUG(llvm::dbgs() << "lvx-unroll: " << loop.getLoc()
                                << " not unrolled: " << *why << "\n");
        continue;
      }
      std::optional<int64_t> trip = constantTripCount(loop);
      if (remainder != "loop" && remainder != "superblock" &&
          remainder != "guard") {
        getOperation().emitError("lvx-unroll: remainder must be `loop`, "
                                 "`superblock` or `guard`, not `")
            << remainder << "`";
        return signalPassFailure();
      }
      unsigned u = chooseFactor(loop, *step, trip);
      if (u > 1)
        unroll(loop, *step, u, trip);
      else if (coalesce)
        coalesceLoop(loop, addressAnalysis);
    }
  }
};
} // namespace
