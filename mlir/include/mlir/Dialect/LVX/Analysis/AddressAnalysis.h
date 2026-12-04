//===- AddressAnalysis.h - Affine addresses and collision distances -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The address of an access as an affine form in an iteration number k, and
// the iteration distance at which two such forms collide
// (lvx-csw/docs/lvx-mlir-memory-aliasing.md §4).
//
//   addr(k) = Σ c_v · v  +  o  +  s · k,    touching w bytes from there,
//
// where each v is a value the walk cannot see through (an argument, a load,
// an op it does not model), o a constant and s the bytes the address
// advances per iteration. The walk models `li`, `addd`, `addd_i`, `muld` by
// a constant and `addx{2,4,8,16}d`, which is what `-convert-to-lvx` and
// `-lvx-combine` build addresses from -- so `base + 64` computed once and
// `base` with an offset of 64 are the same form.
//
// What an iteration is comes from an AddressContext: which values change
// from one iteration to the next in a way the walk does not model (an
// address reaching one is UNTRACED, and an untraced access is assumed to
// collide at every distance), and which values step by a constant each
// iteration (the inductions, kept as atoms that also contribute to s). An
// `lvx_scf.for` gives one; a single execution of any block gives the flat
// one, in which nothing varies and only distance 0 means anything -- which
// is all a block's own dependence DAG asks.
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
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"

#include <functional>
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

/// What an iteration is, for the walk.
struct AddressContext {
  /// Values that change between iterations in a way not modelled; null for
  /// none.
  std::function<bool(Value)> varies;
  /// The inductions: values that advance by a constant each iteration.
  llvm::DenseMap<Value, int64_t> steps;

  /// One execution of a block: nothing varies, so forms compare at
  /// distance 0 only.
  static AddressContext flat() { return {}; }
  /// The iterations of `loop`: its induction steps by the loop's step when
  /// that is a constant, and anything else defined inside it varies.
  static AddressContext forLoop(lvx_scf::ForOp loop);
};

/// The affine form of `base + index + displacement` (`index` may be null),
/// touching `width` bytes, or nothing when the walk cannot trace it.
std::optional<AffineAddress> affineAddressOf(Value base, Value index,
                                             int64_t displacement,
                                             int64_t width,
                                             const AddressContext &context);

/// The affine form of what the memory access `op` touches: its address roles
/// and footprint from the generated LVXMemoryAccess.inc, the masked pseudos
/// through the `lq`/`lo` rows of their width, a `guarded` op through the one
/// instruction it holds. Nothing when `op` is not a plain access (a
/// cache-line operation, a fence, an op with no row) or its address cannot
/// be traced.
std::optional<AffineAddress> accessAddressOf(Operation *op,
                                             const AddressContext &context);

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

/// The base operand of a plain memory access (the masked pseudos included),
/// from LVXMemoryAccess.inc's address roles; null for anything else.
Value baseOf(Operation *op);

/// A base + immediate displacement access: the operand holding the base and
/// the name of the attribute holding the displacement. What an `addd`-
/// immediate on the base can be folded into (`-lvx-unroll`).
struct Displacement {
  OpOperand *base;
  StringRef attr;
};
std::optional<Displacement> displacementOf(Operation *op);

/// The loop's trip count when its bounds and step are constants.
std::optional<int64_t> constantTripCount(lvx_scf::ForOp loop);

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_ANALYSIS_ADDRESSANALYSIS_H
