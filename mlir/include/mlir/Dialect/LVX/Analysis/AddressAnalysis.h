//===- AddressAnalysis.h - Affine addresses and collision distances -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The address of an access in an `lvx_scf.for`, as an affine form in the
// iteration number k, and the iteration distance at which two such forms
// collide (lvx-csw/docs/lvx-mlir-memory-aliasing.md §4).
//
//   addr(k) = Σ c_v · v  +  o  +  s · k,    touching w bytes from there,
//
// where each v is a loop-invariant value the walk cannot see through (an
// argument, a load, an op it does not model), o a constant and s the bytes
// the address advances per iteration. The walk models `li`, `addd`,
// `addd_i`, `muld` by a constant and `addx{2,4,8,16}d`, which is what
// `-convert-to-lvx` and `-lvx-combine` build addresses from, inside the loop
// and out of it -- so `base + 64` computed before the loop and `base` with an
// offset of 64 are the same form. Anything else inside the loop leaves the
// address UNTRACED, and an untraced access is assumed to collide at every
// distance.
//
// Two forms are comparable only when their symbolic parts are identical and
// their strides equal: different strides meet periodically, which is a
// Diophantine question this does not answer (GCC's lvx_lms_mem_independent_p
// declines it for the same reason).
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_ANALYSIS_ADDRESSANALYSIS_H
#define MLIR_DIALECT_LVX_ANALYSIS_ADDRESSANALYSIS_H

#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"
#include "llvm/ADT/MapVector.h"

#include <optional>

namespace mlir {
namespace lvx {

/// An address affine in the iteration number of one loop.
struct AffineAddress {
  /// The loop-invariant atoms and their coefficients, in a stable order.
  llvm::MapVector<Value, int64_t> symbols;
  int64_t offset = 0;
  /// Bytes per iteration: the induction's coefficient times the step.
  int64_t stride = 0;
  /// Bytes touched from the address.
  int64_t width = 0;
};

/// The affine form of `base + index + displacement` in `loop` (`index` may
/// be null), touching `width` bytes, or nothing when the walk cannot trace it
/// or the loop's step is not a constant.
std::optional<AffineAddress> affineAddressOf(Value base, Value index,
                                             int64_t displacement,
                                             int64_t width,
                                             lvx_scf::ForOp loop);

/// The affine form of what the memory access `op` touches in `loop`: its
/// address roles and footprint from the generated LVXMemoryAccess.inc, the
/// masked pseudos through the `lq`/`lo`/`sq`/`so` rows of their width, a
/// `guarded` op through the one instruction it holds. Nothing when `op` is
/// not a plain access (a cache-line operation, a fence, an op with no row)
/// or its address cannot be traced.
std::optional<AffineAddress> accessAddressOf(Operation *op,
                                             lvx_scf::ForOp loop);

/// Whether `a` and `b` can be compared at all: the same symbols, the same
/// stride.
bool comparable(const AffineAddress &a, const AffineAddress &b);

/// For comparable forms: the smallest d >= `from` such that `a` in iteration
/// k and `b` in iteration k + d touch a common byte, or nothing if no such d
/// exists. A loop-invariant pair (stride 0) collides at every distance or at
/// none.
std::optional<int64_t> collisionDistance(const AffineAddress &a,
                                         const AffineAddress &b,
                                         int64_t from);

/// The loop's trip count when its bounds and step are constants.
std::optional<int64_t> constantTripCount(lvx_scf::ForOp loop);

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_ANALYSIS_ADDRESSANALYSIS_H
