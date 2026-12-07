//===- Coalesce.h - 128-bit accesses into 256-bit ones ----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Two `ld` 8 bytes apart on one base are one `lq`, two `lq` 16 bytes apart
// one `lo`, and the same for `sd`/`sq`/`so`: `ld`, `lq` and `lo` all reserve
// LSU_AUXW -- one LSU slot and the auxiliary write port -- and `sd`, `sq`, `so`
// all LSU_MEMW_AUXR, of which a bundle has one MEMW, with the same latencies.
// So each merge halves a loop's LSU demand and its MEMW demand, which is worth something only where one of those binds:
// `coalesceLoop` applies it when it lowers the modulo scheduler's bound and
// leaves the loop alone otherwise, since the merged form constrains the
// register allocator (the halves become one aligned quad).
//
// Written for the copies `-lvx-unroll` makes, whose stride-one accesses share
// one base register at adjacent displacements (lvx-csw/docs/
// lvx-mlir-unrolling.md); the unroller chooses its factor with the merge
// applied.
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_TRANSFORMS_COALESCE_H
#define MLIR_DIALECT_LVX_TRANSFORMS_COALESCE_H

#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"

#include <optional>

namespace mlir {
namespace lvx {

/// Merges every pair of adjacent loads (two `ld` -> `lq`, two `lq` -> `lo`,
/// each read back through two `lvx.lane` views) and stores (`lvx.concat` and
/// the wide store) in `block` that is legal: same base, variant and memory
/// tags, displacements d and d + the access width, no access in between that
/// may touch the bytes the merge moves, and -- for a store -- parts the
/// allocator can place as the halves. 64-bit pairs first; 128-bit pairs too
/// when `widest` is 256. Returns the number of merges.
unsigned coalesceAccesses(Block &block, bool addressAnalysis,
                          unsigned widest = 256);

/// Marks an access `coalesceAccesses` made.
constexpr llvm::StringLiteral kCoalescedAttr = "lvx.coalesced";

/// Undoes `coalesceAccesses` one level: each marked wide load becomes the
/// two narrow ones its lane views name, each marked wide store of a concat
/// the two narrow stores of its parts. For the modulo scheduler, when the
/// merged form's tuples make a pipeline unallocatable. Returns the number
/// split.
unsigned splitCoalesced(Block &block);

/// Whether `block` holds an access `coalesceAccesses` made.
bool hasCoalesced(Block &block);

/// The modulo scheduler's bound for `loop`, max(RecMII, ResMII), or nothing
/// when its problem cannot be built.
std::optional<int64_t> loopBound(lvx_scf::ForOp loop, bool addressAnalysis);

/// Coalesces `loop`'s body when that lowers its bound, which it does only
/// when the LSUs or MEMW bind: the 64-bit merges alone, then with the 128-bit
/// ones, each tried on a throwaway copy, and the narrower kept on a tie.
/// With `force`, coalesces whatever is legal. Returns whether the loop
/// changed.
bool coalesceLoop(lvx_scf::ForOp loop, bool addressAnalysis,
                  bool force = false);

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_TRANSFORMS_COALESCE_H
