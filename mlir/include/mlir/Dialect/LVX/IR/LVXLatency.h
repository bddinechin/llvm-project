//===- LVXLatency.h - Generated Latency table ---------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Pulls the generated LVXLatency.inc (lvx-mds MDS/BE/MLIR) into scope with what
// it needs. See the .inc's own header comment for what it states.
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_IR_LVXLATENCY_H
#define MLIR_DIALECT_LVX_IR_LVXLATENCY_H

#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/RegisterUnits.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"

#include <cstdint>
#include <optional>

#include "mlir/Dialect/LVX/IR/LVXLatency.inc"

namespace mlir {
namespace lvx {

/// The instruction an `lvx` op prints, which is the key into the generated
/// timing and reservation tables -- `std::nullopt` for an op that prints
/// nothing, and for anything outside the `lvx` dialect.
///
/// It is not the operation name. A pseudo prints a real instruction whose
/// timing is the one that applies: `lvx.li` prints `maked`, `lvx.move` a copy at
/// its width, and `lvx.masked_load`/`masked_store` print the bare access that
/// the `maskm` prefix governs. Looking the op's own name up instead finds
/// nothing in the table and silently falls back to the defaults, which is
/// wrong by a cycle wherever a real instruction disagrees with them -- `sq`
/// reads its data operand in cycle 2 and the default is 1, so a pipeliner that
/// did this computed a recurrence bound one cycle too long on every loop with
/// a masked store, and reported a minimum period its own emitted kernel then
/// beat.
///
/// Here, beside the timings it is the key to, because the bundler and the
/// pipeliner both need it and must agree. The control ops are not handled:
/// `lvx_cf` and `lvx_func` depend on this dialect, so naming them here would
/// invert that. A consumer that cares adds them on top.
inline std::optional<llvm::StringRef> lvxPrintedMnemonic(Operation *op) {
  if (auto guarded = dyn_cast<GuardedOp>(op))
    return lvxPrintedMnemonic(guarded.guardedOp());
  if (isa<LiOp>(op))
    return llvm::StringRef("maked");
  if (auto mv = dyn_cast<MoveOp>(op)) {
    switch (widthOf(mv.getResult().getType())) {
    case 1:
      return llvm::StringRef("copyd");
    default:
      // A quad is two `catdq`, one per half: `lvxPrintedCount`.
      return llvm::StringRef("catdq");
    }
  }
  // A masked access reserves and times as the bare access does; the BCU
  // syllable its `maskm` prefix takes is accounted separately.
  if (auto ml = dyn_cast<MaskedLoadOp>(op))
    return widthOf(ml.getResult().getType()) == 4 ? llvm::StringRef("lo")
                                                  : llvm::StringRef("lq");
  if (auto ms = dyn_cast<MaskedStoreOp>(op))
    return widthOf(ms.getValue().getType()) == 4 ? llvm::StringRef("so")
                                                 : llvm::StringRef("sq");
  if (isa<LaneOp, ConcatOp, SpOp, RegLiveInOp, RegLiveOutOp>(op))
    return std::nullopt;
  if (op->getDialect() && op->getDialect()->getNamespace() == "lvx")
    return op->getName().stripDialect();
  return std::nullopt;
}

/// How many times `op` prints the instruction `lvxPrintedMnemonic` names, all
/// in one bundle: two for a quad `lvx.move`, one for everything else. A
/// consumer charges the reservation that many times over; the timing is the
/// one instruction's, the copies reading and writing in the same cycles.
///
/// The quad copy was `copyo`, an LSU instruction at latency 3, until lvx-mds
/// retired it (332579d). What replaces it is lvx-gcc's (d0211530d06): one
/// `catdq` per half, the destination's half k taking the source's singles 2k
/// and 2k+1. Both are ALU_LITE, so the pair is the `lite2` a 256-bit
/// composite is, at catdq's latency of 1. In one bundle every read precedes
/// every write, so the halves may overlap their source.
inline unsigned lvxPrintedCount(Operation *op) {
  if (auto guarded = dyn_cast<GuardedOp>(op))
    return lvxPrintedCount(guarded.guardedOp());
  if (auto mv = dyn_cast<MoveOp>(op))
    return widthOf(mv.getResult().getType()) == 4 ? 2 : 1;
  return 1;
}

/// The `variant` an op carries, if any: the cached default is absence.
inline std::optional<Variant> variantOf(Operation *op) {
  if (auto variant = op->getAttrOfType<VariantAttr>("variant"))
    return variant.getValue();
  return std::nullopt;
}

/// The cycle `op` reads operand `i` in, and writes result `i` in. RR = 1 and
/// E1 = 2 where the generated table has nothing to say -- a pseudo, or a
/// control op whose operands are registers read at issue.
///
/// The write cycle follows the op's `variant`: an uncached load (`.u`, `.us`)
/// writes its loaded value at SR, "stream return", where its cached self
/// writes at CR. The two are one Opcode in the description -- `variant` is a
/// modifier -- and `Modifier.yml` says so with `LoadedAt=SR`, which MDE folds
/// into `Opcode@timing` and BE/MLIR into the table's `variantWrite`. It is the
/// difference between modelling a load at three cycles and at fifteen.
///
/// Here rather than in a pass because two of them must agree: the bundler
/// schedules against these latencies and the pipeliner assigns stages from
/// them, and a pipeline staged for a three-cycle load does not cover a
/// fifteen-cycle one.
inline unsigned readCycleOf(const OpTiming *t, unsigned i) {
  return t && i < t->numOperands ? t->operandRead[i] : 1;
}
inline unsigned writeCycleOf(Operation *op, const OpTiming *t, unsigned i) {
  return t && i < t->numResults ? resultWriteOf(*t, i, variantOf(op)) : 2;
}

/// `op`'s timing, or null for an op that prints nothing.
inline const OpTiming *lvxTimingOf(Operation *op) {
  if (std::optional<llvm::StringRef> m = lvxPrintedMnemonic(op))
    return timingOf(*m);
  return nullptr;
}

/// The cycles after its own issue that `op` reads operand `i` in and writes
/// result `i` in -- the two ends of a register's occupancy.
inline unsigned readCycleOf(Operation *op, unsigned i) {
  return readCycleOf(lvxTimingOf(op), i);
}
inline unsigned writeCycleOf(Operation *op, unsigned i) {
  return writeCycleOf(op, lvxTimingOf(op), i);
}

/// The RAW latency from result `resultIdx` of `def` to operand `operandIdx`
/// of `use`, with the clamp the ISS's bundle rule imposes: within one bundle
/// every source is read before any result is written, so a reader in the
/// producer's own bundle would see the old value -- RAW is at least 1.
inline int64_t rawLatencyOf(Operation *def, unsigned resultIdx, Operation *use,
                            unsigned operandIdx) {
  int64_t raw = static_cast<int64_t>(writeCycleOf(def, resultIdx)) -
                static_cast<int64_t>(readCycleOf(use, operandIdx));
  return raw < 1 ? 1 : raw;
}

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_IR_LVXLATENCY_H
