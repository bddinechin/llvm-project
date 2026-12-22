//===- LVXOps.cpp - LVX dialect op implementations ------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/RegisterUnits.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinTypes.h"
#include "mlir/IR/OpImplementation.h"

#define GET_OP_CLASSES
#include "mlir/Dialect/LVX/IR/LVXOps.cpp.inc"

using namespace mlir;
using namespace mlir::lvx;

Speculation::Speculatability mlir::lvx::fpFlagsSpeculatability(Operation *op) {
  for (Operation *p = op->getParentOp(); p; p = p->getParentOp())
    if (p->hasAttr(kIgnoreFPFlagsAttr))
      return Speculation::Speculatable;
  return Speculation::NotSpeculatable;
}

//===----------------------------------------------------------------------===//
// LiOp
//===----------------------------------------------------------------------===//

LogicalResult LiOp::verify() {
  if (!isa<IntegerAttr, FloatAttr>(getValue()))
    return emitOpError("value must be an integer or float attribute");
  return success();
}

//===----------------------------------------------------------------------===//
// MoveOp
//===----------------------------------------------------------------------===//

LogicalResult MoveOp::verify() {
  if (widthOf(getSource().getType()) != widthOf(getResult().getType()))
    return emitOpError("source and result must be the same width: a copy "
                       "does not change register file");
  return success();
}

//===----------------------------------------------------------------------===//
// LaneOp
//===----------------------------------------------------------------------===//

LogicalResult LaneOp::verify() {
  unsigned sourceWidth = widthOf(getSource().getType());
  unsigned resultWidth = widthOf(getResult().getType());
  int64_t index = getIndex();
  if (resultWidth >= sourceWidth)
    return emitOpError("result must be narrower than the source");
  if (index < 0 || index % resultWidth != 0 ||
      static_cast<uint64_t>(index) + resultWidth > sourceWidth)
    return emitOpError("index ")
           << index << " is not a lane of the source: it must be a multiple "
           << "of the result's width (" << resultWidth << ") and leave the "
           << "lane within the source's " << sourceWidth << " units";
  // Once both are pinned, the lane is a register and the types must agree.
  std::optional<PhysLoc> src = pinnedLoc(getSource().getType());
  std::optional<PhysLoc> res = pinnedLoc(getResult().getType());
  if (src && res && res->base != src->base + index)
    return emitOpError("result is pinned to ")
           << spellingOf(*res) << " but lane " << index << " of "
           << spellingOf(*src) << " is " << spellingOf({src->base + static_cast<unsigned>(index), resultWidth});
  return success();
}

//===----------------------------------------------------------------------===//
// ConcatOp
//===----------------------------------------------------------------------===//

unsigned ConcatOp::offsetOf(unsigned i) {
  unsigned offset = 0;
  for (Value part : getParts().take_front(i))
    offset += widthOf(part.getType());
  return offset;
}

LogicalResult ConcatOp::verify() {
  unsigned resultWidth = widthOf(getResult().getType());
  // One value appearing as two parts is *not* checked here, deliberately,
  // though it cannot be realised in registers: a part is placed at its offset
  // in the result, so the same value would have to sit at two offsets at
  // once. It is not a verifier invariant because `-cse` legitimately creates
  // it -- the conversion emits two identical `lvx.move` copies, distinct on
  // purpose so each can be placed, and they are a textbook common
  // subexpression. Rejecting it here fails `-cse` itself, before anything can
  // repair it. The invariant is weaker and holds where it has to:
  // `splitRepeatedConcatParts` in `-lvx-allocate-registers` re-splits them
  // before registers are assigned. Without that the allocator unifies the
  // parts instead of testing them for interference, and the symptom is a
  // group as wide as the span -- "a block is 1, 2 or 4 units wide" from an
  // unreachable, with no diagnostic.
  unsigned offset = 0;
  for (auto [i, part] : llvm::enumerate(getParts())) {
    unsigned width = widthOf(part.getType());
    if (offset % width != 0)
      return emitOpError("part ") << i << " would sit at unit " << offset
                                  << ", not a multiple of its width " << width;
    // Once both are pinned, the part is a register and the types must agree.
    std::optional<PhysLoc> src = pinnedLoc(part.getType());
    std::optional<PhysLoc> res = pinnedLoc(getResult().getType());
    if (src && res && src->base != res->base + offset)
      return emitOpError("part ") << i << " is pinned to " << spellingOf(*src)
             << " but lane " << offset << " of " << spellingOf(*res) << " is "
             << spellingOf({res->base + offset, width});
    offset += width;
  }
  if (offset != resultWidth)
    return emitOpError("the parts' widths add up to ")
           << offset << " units, the result has " << resultWidth;
  if (getParts().size() < 2)
    return emitOpError("needs at least two parts");
  return success();
}

//===----------------------------------------------------------------------===//
// RegLiveInOp
//===----------------------------------------------------------------------===//

LogicalResult RegLiveOutOp::verify() {
  // Symmetric to RegLiveInOp below: "some register is live out" is not a
  // statement about anything.
  if (!cast<RegisterType>(getValue().getType()).isAllocated())
    return emitOpError("operand must be a pinned physical register");
  return success();
}

LogicalResult RegLiveInOp::verify() {
  // An unpinned result would denote "some register", which is meaningless
  // for an op whose only purpose is to name one specific physical register
  // that is already live on entry.
  if (!cast<RegisterType>(getResult().getType()).isAllocated())
    return emitOpError("result must be a pinned physical register");
  return success();
}

//===----------------------------------------------------------------------===//
// GuardedOp
//===----------------------------------------------------------------------===//

LogicalResult GuardedOp::verify() {
  Block &body = getBody().front();
  // Exactly one op, so the guard names one instruction and the scheduler can
  // treat it as one node with one prefix. A whole arm in one region would
  // have to share a bundle; see the op's description.
  if (body.getOperations().size() != 1)
    return emitOpError("body must hold exactly one operation, not ")
           << body.getOperations().size();
  Operation *guarded = &body.front();
  // A result would have to cross the region boundary, which needs a yield
  // and an allocator tie. Anything worth guarding *and* producing a value is
  // better speculated -- that costs no syllable at all.
  if (guarded->getNumResults() != 0)
    return guarded->emitOpError("cannot be guarded: it has a result, and "
                                "lvx.guarded yields nothing");
  if (guarded->getNumRegions() != 0)
    return guarded->emitOpError("cannot be guarded: a guard prefixes one "
                                "instruction, not a region");
  return success();
}
