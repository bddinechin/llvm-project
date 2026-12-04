//===- AddressAnalysis.cpp - Affine addresses and collision distances -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"

#include "mlir/Dialect/LVX/IR/LVX.h"
#include "llvm/Support/MathExtras.h"

using namespace mlir;
using namespace mlir::lvx;

namespace {
/// Σ c_v · v + constant + iv · (the induction variable).
struct Linear {
  llvm::MapVector<Value, int64_t> symbols;
  int64_t constant = 0;
  int64_t iv = 0;
};
} // namespace

static bool addInto(int64_t &x, int64_t y) {
  return !__builtin_add_overflow(x, y, &x);
}
static bool mulInto(int64_t &x, int64_t y) {
  return !__builtin_mul_overflow(x, y, &x);
}

/// `acc += scale * term`, false on overflow.
static bool accumulate(Linear &acc, const Linear &term, int64_t scale) {
  int64_t c = term.constant, i = term.iv;
  if (!mulInto(c, scale) || !addInto(acc.constant, c) || !mulInto(i, scale) ||
      !addInto(acc.iv, i))
    return false;
  for (auto [v, k] : term.symbols) {
    int64_t s = k;
    if (!mulInto(s, scale) || !addInto(acc.symbols[v], s))
      return false;
  }
  return true;
}

static std::optional<int64_t> constantOf(Value v) {
  if (auto li = v.getDefiningOp<LiOp>())
    if (auto i = dyn_cast<IntegerAttr>(li.getValueAttr()))
      return i.getInt();
  return std::nullopt;
}

static std::optional<Linear> linearize(Value v, lvx_scf::ForOp loop,
                                       unsigned depth) {
  Linear l;
  if (depth > 32)
    return std::nullopt;
  if (v == loop.getInductionVar()) {
    l.iv = 1;
    return l;
  }
  Operation *def = v.getDefiningOp();
  bool inside = def ? loop->isAncestor(def)
                    : loop->isAncestor(v.getParentRegion()->getParentOp());
  auto atom = [&]() -> std::optional<Linear> {
    if (inside)
      return std::nullopt; // varies with the loop in a way not modelled
    l.symbols[v] = 1;
    return l;
  };
  if (!def)
    return atom();
  auto lin = [&](Value x) { return linearize(x, loop, depth + 1); };

  if (std::optional<int64_t> c = constantOf(v)) {
    l.constant = *c;
    return l;
  }
  if (auto add = dyn_cast<AdddOp>(def)) {
    auto a = lin(add.getLhs()), b = lin(add.getRhs());
    if (a && b && accumulate(l, *a, 1) && accumulate(l, *b, 1))
      return l;
    return atom();
  }
  if (auto add = dyn_cast<AdddImmOp>(def)) {
    auto a = lin(add.getOperand());
    auto imm = dyn_cast<IntegerAttr>(add.getSigned10Attr());
    if (a && imm && accumulate(l, *a, 1) && addInto(l.constant, imm.getInt()))
      return l;
    return atom();
  }
  if (auto mul = dyn_cast<MuldOp>(def)) {
    // Only the plain low multiply: `highmult` changes which half is
    // returned, and its encoding is not the one its name suggests.
    if (!mul.getHighmultAttr()) {
      std::optional<int64_t> ca = constantOf(mul.getLhs());
      std::optional<int64_t> cb = constantOf(mul.getRhs());
      if (cb || ca) {
        auto x = lin(cb ? mul.getLhs() : mul.getRhs());
        if (x && accumulate(l, *x, cb ? *cb : *ca))
          return l;
      }
    }
    return atom();
  }
  // `addx<N>d $lhs, $rhs` is `rhs + (lhs << log2 N)` (Combine.cpp).
  auto addx = [&](Value lhs, Value rhs, int64_t n) -> std::optional<Linear> {
    auto a = lin(lhs), b = lin(rhs);
    if (a && b && accumulate(l, *a, n) && accumulate(l, *b, 1))
      return l;
    return atom();
  };
  if (auto x = dyn_cast<Addx2dOp>(def))
    return addx(x.getLhs(), x.getRhs(), 2);
  if (auto x = dyn_cast<Addx4dOp>(def))
    return addx(x.getLhs(), x.getRhs(), 4);
  if (auto x = dyn_cast<Addx8dOp>(def))
    return addx(x.getLhs(), x.getRhs(), 8);
  if (auto x = dyn_cast<Addx16dOp>(def))
    return addx(x.getLhs(), x.getRhs(), 16);
  return atom();
}

std::optional<AffineAddress>
mlir::lvx::affineAddressOf(Value address, int64_t displacement, int64_t width,
                           lvx_scf::ForOp loop) {
  if (width <= 0)
    return std::nullopt;
  std::optional<int64_t> step = constantOf(loop.getStep());
  if (!step || *step == 0)
    return std::nullopt;
  std::optional<Linear> l = linearize(address, loop, 0);
  if (!l)
    return std::nullopt;
  // iv = lb + step * k: the lower bound joins the invariant part.
  if (l->iv) {
    std::optional<Linear> lb = linearize(loop.getLowerBound(), loop, 0);
    if (!lb || !accumulate(*l, *lb, l->iv))
      return std::nullopt;
  }
  AffineAddress a;
  for (auto [v, k] : l->symbols)
    if (k)
      a.symbols[v] = k;
  a.offset = l->constant;
  a.stride = l->iv;
  a.width = width;
  if (!addInto(a.offset, displacement) || !mulInto(a.stride, *step))
    return std::nullopt;
  return a;
}

bool mlir::lvx::comparable(const AffineAddress &a, const AffineAddress &b) {
  if (a.stride != b.stride || a.symbols.size() != b.symbols.size())
    return false;
  for (auto [v, k] : a.symbols) {
    auto it = b.symbols.find(v);
    if (it == b.symbols.end() || it->second != k)
      return false;
  }
  return true;
}

std::optional<int64_t> mlir::lvx::collisionDistance(const AffineAddress &a,
                                                    const AffineAddress &b,
                                                    int64_t from) {
  // `a` at k touches [A, A + wa), `b` at k + d touches [B + s·d, B + s·d +
  // wb): they meet iff -wb < (B - A) + s·d < wa.
  // An offset difference that overflows cannot be reasoned about: collide.
  int64_t delta, s = a.stride, wa = a.width, wb = b.width;
  int64_t lo, hi;
  if (__builtin_sub_overflow(b.offset, a.offset, &delta) ||
      __builtin_sub_overflow(-wb, delta, &lo) ||
      __builtin_sub_overflow(wa, delta, &hi))
    return from;
  if (s == 0)
    return (lo < 0 && 0 < hi) ? std::optional<int64_t>(from) : std::nullopt;
  // s·d in the open interval (lo, hi).
  int64_t dlo, dhi;
  if (s > 0) {
    dlo = llvm::divideFloorSigned(lo, s) + 1;
    dhi = llvm::divideCeilSigned(hi, s) - 1;
  } else {
    dlo = llvm::divideFloorSigned(hi, s) + 1;
    dhi = llvm::divideCeilSigned(lo, s) - 1;
  }
  int64_t d = std::max(from, dlo);
  if (d > dhi)
    return std::nullopt;
  return d;
}

std::optional<int64_t> mlir::lvx::constantTripCount(lvx_scf::ForOp loop) {
  std::optional<int64_t> lb = constantOf(loop.getLowerBound());
  std::optional<int64_t> ub = constantOf(loop.getUpperBound());
  std::optional<int64_t> st = constantOf(loop.getStep());
  if (!lb || !ub || !st || *st <= 0)
    return std::nullopt;
  if (*ub <= *lb)
    return 0;
  return llvm::divideCeilSigned(*ub - *lb, *st);
}
