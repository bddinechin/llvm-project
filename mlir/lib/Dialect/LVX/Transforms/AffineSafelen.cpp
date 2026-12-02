//===- AffineSafelen.cpp - IVDEP from the affine dependence test ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `-lvx-affine-safelen`: give each `affine.for` the `lvx.safelen` its memory
// dependences allow, while they can still be computed exactly. The modulo
// scheduler sees the loop after `-convert-to-lvx`, where an address is a
// register and every pair of accesses of which one writes has to be assumed
// to conflict; this is where the facts are, so this is where they are taken,
// and the attribute carries them down.
//
// WHAT IS MEASURED IS IVDEP, NOT INDEPENDENCE. A loop vectorizes with VF lanes
// when every lexically BACKWARD loop-carried dependence -- from an access to
// one before it in the body, some iterations later -- is at distance VF or
// more; lexically FORWARD ones are preserved by vector execution at any
// distance, and remain. So safelen here is the smallest backward distance,
// kIvdepSafelen when there is none (Cray's IVDEP), and forward dependences
// are not counted, nor claimed absent: the scheduler keeps them.
//
// Two dependences are not backward although their source does not precede
// their destination: a store's output dependence on itself, which vector
// execution preserves as it preserves any same-statement order, and which the
// scheduler keeps as its own arc; and a read-after-read, which is none.
//
// Different memrefs are independent only when they provably reach disjoint
// storage (MemoryObjects.h) -- not merely for being different values, which
// is the affine test's own premise and would make two overlapping views of
// one buffer independent. `assume-distinct-memrefs` (the default, for now)
// takes every memref argument to be isolated, as the vectorizer does. A loop
// with any other memory effect in it gets no attribute.
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/Affine/Analysis/AffineAnalysis.h"
#include "mlir/Dialect/Affine/Analysis/Utils.h"
#include "mlir/Dialect/Affine/IR/AffineOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"
#include "mlir/Dialect/LVX/Transforms/ModuloScheduling.h"
#include "mlir/Dialect/LVX/Transforms/Passes.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"

#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "lvx-affine-safelen"

namespace mlir {
namespace lvx {
#define GEN_PASS_DEF_LVXAFFINESAFELENPASS
#include "mlir/Dialect/LVX/Transforms/Passes.h.inc"
} // namespace lvx
} // namespace mlir

using namespace mlir;
using namespace mlir::affine;

/// Whether `src` executes before `dst` within one iteration of `loop`. Two
/// accesses inside the same nested region are not ordered here: a dependence
/// between them is counted as backward, which can only lower safelen.
static bool precedesInBody(Operation *src, Operation *dst, AffineForOp loop) {
  Block *body = loop.getBody();
  Operation *s = body->findAncestorOpInBlock(*src);
  Operation *d = body->findAncestorOpInBlock(*dst);
  if (s != d)
    return s->isBeforeInBlock(d);
  if (src->getBlock() == dst->getBlock() && src != dst)
    return src->isBeforeInBlock(dst);
  return false;
}

/// The loop's safelen, or nothing when the accesses cannot all be analyzed.
static std::optional<int64_t> safelenOf(AffineForOp loop,
                                        bool assumeDistinct) {
  SmallVector<Operation *> accesses;
  WalkResult walk = loop.walk([&](Operation *op) {
    if (isa<AffineReadOpInterface, AffineWriteOpInterface>(op)) {
      accesses.push_back(op);
      return WalkResult::advance();
    }
    if (isa<AffineForOp, AffineYieldOp, AffineIfOp>(op) ||
        hasSingleEffect<MemoryEffects::Allocate>(op) || isMemoryEffectFree(op))
      return WalkResult::advance();
    return WalkResult::interrupt();
  });
  if (walk.wasInterrupted())
    return std::nullopt;

  int64_t step = loop.getStepAsInt();
  unsigned depth = getNestingDepth(loop) + 1;
  int64_t safelen = lvx::kIvdepSafelen;
  for (Operation *src : accesses) {
    MemRefAccess srcAccess(src);
    for (Operation *dst : accesses) {
      bool srcWrites = isa<AffineWriteOpInterface>(src);
      bool dstWrites = isa<AffineWriteOpInterface>(dst);
      if (!srcWrites && !dstWrites)
        continue;
      if (src == dst && srcWrites)
        continue; // a store's output dependence on itself, kept as an arc
      // Forward: whatever its distance, vector execution keeps it, and the
      // scheduler's intra-iteration arc orders it.
      if (precedesInBody(src, dst, loop))
        continue;
      // Different memrefs: the affine test would call them independent for
      // being different values. Only disjoint storage makes them so; two
      // views of one buffer, or two arguments nobody vouched for, may meet
      // at any distance, and one is the floor.
      Value srcMem = srcAccess.memref;
      Value dstMem = MemRefAccess(dst).memref;
      if (srcMem != dstMem) {
        if (lvx::provablyDisjoint(lvx::memoryObjectOf(srcMem, assumeDistinct),
                                  lvx::memoryObjectOf(dstMem, assumeDistinct)))
          continue;
        LLVM_DEBUG(llvm::dbgs() << "lvx-affine-safelen: not provably "
                                   "disjoint: "
                                << *src << " -> " << *dst << "\n");
        safelen = 1;
        continue;
      }
      SmallVector<DependenceComponent, 2> components;
      DependenceResult r = checkMemrefAccessDependence(
          srcAccess, MemRefAccess(dst), depth, /*constraints=*/nullptr,
          &components);
      if (r.value == DependenceResult::Failure)
        return std::nullopt;
      if (r.value == DependenceResult::NoDependence)
        continue;
      // Carried at this depth: the component is dst's IV minus src's, at
      // least one step. A distance in iterations, rounded down, is a floor.
      int64_t distance = 1;
      if (components.size() >= depth) {
        std::optional<int64_t> lb = components[depth - 1].lb;
        if (lb && *lb > 0 && *lb != std::numeric_limits<int64_t>::max())
          distance = std::max<int64_t>(1, *lb / step);
      }
      LLVM_DEBUG(llvm::dbgs() << "lvx-affine-safelen: backward dependence at "
                              << distance << ": " << *src << " -> " << *dst
                              << "\n");
      safelen = std::min(safelen, distance);
    }
  }
  return safelen;
}

namespace {
struct LVXAffineSafelenPass
    : public lvx::impl::LVXAffineSafelenPassBase<LVXAffineSafelenPass> {
  using LVXAffineSafelenPassBase::LVXAffineSafelenPassBase;
  void runOnOperation() override {
    Builder b(&getContext());
    getOperation()->walk([&](AffineForOp loop) {
      std::optional<int64_t> computed =
          safelenOf(loop, assumeDistinctMemrefs);
      if (!computed)
        return;
      // A safelen already there (written in the source, the pragma's
      // spelling) is an assertion as sound as the proof: keep the larger.
      int64_t safelen = *computed;
      if (auto given = loop->getAttrOfType<IntegerAttr>(lvx::kSafelenAttr))
        safelen = std::max(safelen, given.getInt());
      if (safelen > 1)
        loop->setAttr(lvx::kSafelenAttr, b.getI64IntegerAttr(safelen));
    });
  }
};
} // namespace
