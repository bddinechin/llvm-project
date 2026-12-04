//===- AddressAnalysis.cpp - Affine addresses and collision distances -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"

#include "mlir/Dialect/LVX/IR/LVX.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/MathExtras.h"

using namespace mlir;
using namespace mlir::lvx;

namespace {
/// Σ c_v · v + constant, advancing by `stride` an iteration.
struct Linear {
  llvm::MapVector<Value, int64_t> symbols;
  int64_t constant = 0;
  int64_t stride = 0;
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
  int64_t c = term.constant, i = term.stride;
  if (!mulInto(c, scale) || !addInto(acc.constant, c) || !mulInto(i, scale) ||
      !addInto(acc.stride, i))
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

static std::optional<Linear> linearize(Value v, const AddressContext &ctx,
                                       unsigned depth) {
  Linear l;
  if (depth > 32)
    return std::nullopt;
  auto step = ctx.steps.find(v);
  if (step != ctx.steps.end()) {
    l.symbols[v] = 1; // its value in iteration 0
    l.stride = step->second;
    return l;
  }
  auto atom = [&]() -> std::optional<Linear> {
    if (ctx.varies && ctx.varies(v))
      return std::nullopt; // changes between iterations, not modelled
    l.symbols[v] = 1;
    return l;
  };
  Operation *def = v.getDefiningOp();
  if (!def)
    return atom();
  auto lin = [&](Value x) { return linearize(x, ctx, depth + 1); };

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

AddressContext AddressContext::forLoop(lvx_scf::ForOp loop) {
  AddressContext ctx;
  Operation *op = loop;
  ctx.varies = [op](Value v) {
    if (Operation *def = v.getDefiningOp())
      return op->isAncestor(def);
    return op->isAncestor(v.getParentRegion()->getParentOp());
  };
  if (std::optional<int64_t> step = constantOf(loop.getStep()))
    ctx.steps[loop.getInductionVar()] = *step;
  return ctx;
}

std::optional<AffineAddress>
mlir::lvx::affineAddressOf(Value base, Value index, int64_t displacement,
                           int64_t width, const AddressContext &ctx) {
  if (width <= 0)
    return std::nullopt;
  std::optional<Linear> l = linearize(base, ctx, 0);
  if (!l)
    return std::nullopt;
  if (index) {
    std::optional<Linear> i = linearize(index, ctx, 0);
    if (!i || !accumulate(*l, *i, 1))
      return std::nullopt;
  }
  AffineAddress a;
  for (auto [v, k] : l->symbols)
    if (k)
      a.symbols[v] = k;
  a.offset = l->constant;
  a.stride = l->stride;
  a.width = width;
  if (!addInto(a.offset, displacement))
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

namespace {
enum class AccessKind { Access, Line, SetWay, Fence };
enum class OffsetKind { None, Register, Immediate };
/// One row of LVXMemoryAccess.inc.
struct AccessRow {
  int64_t bytes;
  AccessKind kind;
  int base;
  OffsetKind offsetKind;
  int offsetOperand;
  StringRef offsetAttr;
};
} // namespace

static const AccessRow *rowOf(TypeID id) {
  static const llvm::DenseMap<TypeID, AccessRow> table = [] {
    llvm::DenseMap<TypeID, AccessRow> m;
#define LVX_MEMORY_ACCESS(Op, Reads, Writes, Bytes, Kind, Base, OffK, OffOp,  \
                          OffAttr, Scale)                                      \
  static_assert(Scale == 1, "a scaled LVX address: not modelled");             \
  m[TypeID::get<Op>()] = AccessRow{Bytes,   AccessKind::Kind, Base,           \
                                   OffsetKind::OffK, OffOp, OffAttr};
#include "mlir/Dialect/LVX/IR/LVXMemoryAccess.inc"
    return m;
  }();
  auto it = table.find(id);
  return it == table.end() ? nullptr : &it->second;
}

/// The footprint of a masked access: the plain access of its width.
static int64_t maskedBytes(Type t) {
  const AccessRow *row = isa<QuadType>(t)   ? rowOf(TypeID::get<LoOp>())
                         : isa<PairType>(t) ? rowOf(TypeID::get<LqOp>())
                                            : nullptr;
  return row ? row->bytes : 0;
}

static std::optional<int64_t> immediateOf(Attribute a) {
  if (auto i = dyn_cast_or_null<IntegerAttr>(a))
    return i.getInt();
  return std::nullopt;
}

std::optional<AffineAddress>
mlir::lvx::accessAddressOf(Operation *op, const AddressContext &loop) {
  if (auto guarded = dyn_cast<GuardedOp>(op))
    op = guarded.guardedOp();
  if (!op)
    return std::nullopt;
  if (auto m = dyn_cast<MaskedLoadOp>(op)) {
    std::optional<int64_t> off = immediateOf(m.getOffsetAttr());
    if (!off)
      return std::nullopt;
    return affineAddressOf(m.getBase(), Value(), *off,
                           maskedBytes(m.getResult().getType()), loop);
  }
  if (auto m = dyn_cast<MaskedStoreOp>(op)) {
    std::optional<int64_t> off = immediateOf(m.getOffsetAttr());
    if (!off)
      return std::nullopt;
    return affineAddressOf(m.getBase(), Value(), *off,
                           maskedBytes(m.getValue().getType()), loop);
  }
  std::optional<RegisteredOperationName> name = op->getRegisteredInfo();
  if (!name)
    return std::nullopt;
  const AccessRow *row = rowOf(name->getTypeID());
  if (!row || row->kind != AccessKind::Access || row->bytes <= 0 ||
      row->base < 0 || row->base >= (int)op->getNumOperands())
    return std::nullopt;
  Value base = op->getOperand(row->base), index;
  int64_t displacement = 0;
  switch (row->offsetKind) {
  case OffsetKind::None:
    break;
  case OffsetKind::Register:
    if (row->offsetOperand < 0 ||
        row->offsetOperand >= (int)op->getNumOperands())
      return std::nullopt;
    index = op->getOperand(row->offsetOperand);
    break;
  case OffsetKind::Immediate: {
    std::optional<int64_t> off = immediateOf(op->getAttr(row->offsetAttr));
    if (!off)
      return std::nullopt;
    displacement = *off;
    break;
  }
  }
  return affineAddressOf(base, index, displacement, row->bytes, loop);
}

std::optional<Displacement> mlir::lvx::displacementOf(Operation *op) {
  if (auto m = dyn_cast<MaskedLoadOp>(op))
    return Displacement{&m.getBaseMutable(), m.getOffsetAttrName().getValue()};
  if (auto m = dyn_cast<MaskedStoreOp>(op))
    return Displacement{&m.getBaseMutable(), m.getOffsetAttrName().getValue()};
  std::optional<RegisteredOperationName> name = op->getRegisteredInfo();
  if (!name)
    return std::nullopt;
  const AccessRow *row = rowOf(name->getTypeID());
  if (!row || row->kind != AccessKind::Access ||
      row->offsetKind != OffsetKind::Immediate || row->base < 0 ||
      row->base >= (int)op->getNumOperands() ||
      !isa_and_nonnull<IntegerAttr>(op->getAttr(row->offsetAttr)))
    return std::nullopt;
  return Displacement{&op->getOpOperand(row->base), row->offsetAttr};
}

Value mlir::lvx::baseOf(Operation *op) {
  if (auto m = dyn_cast<MaskedLoadOp>(op))
    return m.getBase();
  if (auto m = dyn_cast<MaskedStoreOp>(op))
    return m.getBase();
  std::optional<RegisteredOperationName> name = op->getRegisteredInfo();
  if (!name)
    return Value();
  const AccessRow *row = rowOf(name->getTypeID());
  if (!row || row->kind != AccessKind::Access || row->base < 0 ||
      row->base >= (int)op->getNumOperands())
    return Value();
  return op->getOperand(row->base);
}
