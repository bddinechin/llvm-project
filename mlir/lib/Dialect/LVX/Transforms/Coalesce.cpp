//===- Coalesce.cpp - 128-bit accesses into 256-bit ones ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `-lvx-coalesce`, and the merge `-lvx-unroll` applies to its copies. See
// Coalesce.h for what it buys and when. Two rungs: 64-bit pairs (`ld`/`sd`
// into `lq`/`sq`, halves at lanes 0 and 1) first, then 128-bit pairs (`lq`/
// `sq` into `lo`/`so`, halves at lanes 0 and 2), so four adjacent `ld` end as
// one `lo` whose 64-bit values are lanes of lanes.
//
// Two things make a merge legal beyond the addresses.
//
// Memory order. A merged load issues where the earlier of the two did, so no
// write between them may touch the later one's bytes; a merged store issues
// where the later did, so no access between them may touch the earlier one's.
// "May" is the object tags (`accessesDisjoint`) and, with address analysis,
// the affine forms within one execution of the block.
//
// Masks. Two masked accesses merge only as copies of one loop under its own
// tail mask (`kTailMaskAttr`, -lvx-unroll's rounded-up copies), whose masks
// are that tail's at consecutive offsets: `taild.vL` from x and from x + L.
// Their union is one `taild.v2L` from x -- lane i set iff x + i < ub, of
// which lanes L..2L-1 are the second copy's -- widened to bytes as the
// halves were. Any other mask stays unmerged: two masks from data compose by
// a shift and an OR, which costs what the merge saves.
//
// Placement. The allocator places a tuple and its lanes by unification, not
// by testing interference (RegisterAllocation.cpp, `buildAllocItems`), and a
// value placed at two offsets is a hard error. A merged load's halves become
// `lvx.lane` views at offsets 0 and 2 of the `lo`, which is consistent unless
// a half already has a placement of its own -- a `concat` part, a value
// carried by a terminator, or tied into one. A merged store's `concat` places
// its two parts; that is consistent when neither has a placement yet, or when
// both are tied (an accumulator's result) to lanes 0 and 2 of one quad, which
// is the shape a merged load followed by `ffmawq` gives.
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Transforms/Coalesce.h"
#include "mlir/Dialect/LVX/Transforms/Passes.h"

#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"
#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"
#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/LVXTiedOperands.h"
#include "mlir/Dialect/LVX/IR/RegisterUnits.h"
#include "mlir/Dialect/LVX/Transforms/ModuloScheduling.h"
#include "mlir/Dialect/LVXFunc/IR/LVXFunc.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "lvx-coalesce"

namespace mlir {
namespace lvx {
#define GEN_PASS_DEF_LVXCOALESCEPASS
#include "mlir/Dialect/LVX/Transforms/Passes.h.inc"
} // namespace lvx
} // namespace mlir

using namespace mlir;
using namespace mlir::lvx;

static std::optional<int64_t> offsetOf(Operation *op) {
  if (auto attr = dyn_cast_or_null<IntegerAttr>(op->getAttr("offset")))
    return attr.getInt();
  return std::nullopt;
}

/// Whether `x`, between the two accesses of a merge, may touch what `access`
/// touches. `writesOnly`: only a write matters (a load moving earlier).
static bool mayInterfere(Operation *x, Operation *access, bool writesOnly,
                         bool addressAnalysis) {
  if (isMemoryEffectFree(x))
    return false;
  if (writesOnly && x->getNumRegions() == 0)
    if (auto iface = dyn_cast<MemoryEffectOpInterface>(x))
      if (!iface.hasEffect<MemoryEffects::Write>() &&
          !iface.hasEffect<MemoryEffects::Free>())
        return false;
  if (accessesDisjoint(x, access))
    return false;
  if (addressAnalysis) {
    AddressContext once = AddressContext::flat();
    std::optional<AffineAddress> a = accessAddressOf(x, once);
    std::optional<AffineAddress> b = accessAddressOf(access, once);
    if (a && b && comparable(*a, *b) && !collisionDistance(*a, *b, 0))
      return false;
  }
  return true;
}

static bool mayInterfereBetween(Operation *first, Operation *second,
                                Operation *access, bool writesOnly,
                                bool addressAnalysis) {
  for (Operation *x = first->getNextNode(); x != second; x = x->getNextNode())
    if (mayInterfere(x, access, writesOnly, addressAnalysis))
      return true;
  return false;
}

/// The results tied to operand `operand` of `op` (read through them).
static SmallVector<Value, 1> tiedResults(Operation *op, unsigned operand) {
  SmallVector<Value, 1> out;
  for (TiedOperand t : tiedOperandsOf(op->getName().stripDialect()))
    if (t.operand == operand && t.result < op->getNumResults())
      out.push_back(op->getResult(t.result));
  return out;
}

/// Whether `v`, or a result tied to it, already has a placement the
/// allocator would unify with a lane of a merged load: a `concat` part, a
/// value a terminator carries (a loop-carried channel, a branch argument).
static bool hasOwnPlacement(Value v, unsigned depth = 0) {
  if (depth > 8)
    return true;
  for (OpOperand &use : v.getUses()) {
    Operation *user = use.getOwner();
    if (isa<ConcatOp>(user) || user->hasTrait<OpTrait::IsTerminator>())
      return true;
    for (Value tied : tiedResults(user, use.getOperandNumber()))
      if (hasOwnPlacement(tied, depth + 1))
        return true;
  }
  return false;
}

namespace {
/// Where a store's part already sits: nowhere yet (`root` the value whose
/// register it shares), at a lane of a tuple, or somewhere this cannot
/// reason about.
struct Placement {
  enum Kind { Free, Lane, Unknown } kind = Unknown;
  Value root;       // Free: the end of its tie chain
  Value tuple;      // Lane: the tuple
  int64_t offset = 0;
};
} // namespace

static Placement placementOf(Value v, unsigned depth = 0) {
  if (depth > 8 || isa<BlockArgument>(v))
    return {};
  for (Operation *user : v.getUsers())
    if (isa<LaneOp, ConcatOp>(user) || user->hasTrait<OpTrait::IsTerminator>())
      return {};
  Operation *def = v.getDefiningOp();
  if (auto lane = dyn_cast<LaneOp>(def))
    return {Placement::Lane, Value(), lane.getSource(),
            static_cast<int64_t>(lane.getIndex())};
  // A concat this pass made (two 64-bit stores into one 128-bit value) is a
  // fresh tuple whose own placement is still free: it can be a part in turn.
  unsigned result = cast<OpResult>(v).getResultNumber();
  for (TiedOperand t : tiedOperandsOf(def->getName().stripDialect()))
    if (t.result == result)
      return placementOf(def->getOperand(t.operand), depth + 1);
  return {Placement::Free, v, Value(), 0};
}

/// Whether `low` and `high`, each `units` registers wide, can be the halves
/// of one `concat`.
static bool placeableAsHalves(Value low, Value high, unsigned units) {
  if (low == high)
    return false;
  Placement l = placementOf(low), h = placementOf(high);
  if (l.kind == Placement::Free && h.kind == Placement::Free)
    return l.root != h.root;
  return l.kind == Placement::Lane && h.kind == Placement::Lane &&
         l.tuple == h.tuple && widthOf(l.tuple.getType()) == 2 * units &&
         l.offset == 0 && h.offset == units;
}

namespace {
/// One rung of the merge: two accesses of `half` bytes into one of twice
/// that. `units` is the narrow value's width in registers, which is also the
/// lane index of the high half in the wide one.
struct Rung {
  StringRef narrowLoad, wideLoad, narrowStore, wideStore;
  int64_t half;
  unsigned units;
  Type narrowType, wideType;
};

Rung rung64(MLIRContext *ctx) {
  return {LdOp::getOperationName(), LqOp::getOperationName(),
          SdOp::getOperationName(), SqOp::getOperationName(), 8, 1,
          RegisterType::get(ctx, std::nullopt), PairType::get(ctx, std::nullopt)};
}
Rung rung128(MLIRContext *ctx) {
  return {LqOp::getOperationName(), LoOp::getOperationName(),
          SqOp::getOperationName(), SoOp::getOperationName(), 16, 2,
          PairType::get(ctx, std::nullopt), QuadType::get(ctx, std::nullopt)};
}
} // namespace

/// The discardable attributes but the merge marker: the memory tags two
/// accesses must share to merge.
static DictionaryAttr memoryTags(Operation *op) {
  NamedAttrList attrs(op->getDiscardableAttrDictionary());
  attrs.erase(kCoalescedAttr);
  return attrs.getDictionary(op->getContext());
}

/// The partner of `a` among `ops`: same name, base, variant and memory tags,
/// displacement `half` above (preferred) or below.
static Operation *partnerOf(Operation *a, ArrayRef<Operation *> ops,
                            int64_t half) {
  std::optional<int64_t> da = offsetOf(a);
  if (!da)
    return nullptr;
  Value base = baseOf(a);
  auto matches = [&](Operation *b, int64_t want) {
    return b != a && baseOf(b) == base && offsetOf(b) == want &&
           b->getAttr("variant") == a->getAttr("variant") &&
           memoryTags(b) == memoryTags(a);
  };
  for (int64_t want : {*da + half, *da - half})
    for (Operation *b : ops)
      if (matches(b, want))
        return b;
  return nullptr;
}

static Operation *createMerged(OpBuilder &b, Location loc, StringRef name,
                               ValueRange operands, Type result,
                               Operation *from, IntegerAttr offset) {
  OperationState state(loc, name);
  state.addOperands(operands);
  if (result)
    state.addTypes(result);
  state.addAttribute("offset", offset);
  if (Attribute variant = from->getAttr("variant"))
    state.addAttribute("variant", variant);
  Operation *op = b.create(state);
  op->setDiscardableAttrs(from->getDiscardableAttrDictionary());
  op->setAttr(kCoalescedAttr, b.getUnitAttr());
  return op;
}

static SmallVector<Operation *> opsNamed(Block &block, StringRef name) {
  SmallVector<Operation *> out;
  for (Operation &op : block)
    if (op.getName().getStringRef() == name)
      out.push_back(&op);
  return out;
}

/// The pair (low address, high address) and (first, second) in the block.
struct Pair {
  Operation *low, *high, *first, *second;
};
static Pair orderPair(Operation *a, Operation *b) {
  Operation *low = *offsetOf(a) < *offsetOf(b) ? a : b;
  Operation *first = a->isBeforeInBlock(b) ? a : b;
  return {low, low == a ? b : a, first, first == a ? b : a};
}

static bool mergeOneLoadPair(Block &block, const Rung &r,
                             bool addressAnalysis) {
  SmallVector<Operation *> loads = opsNamed(block, r.narrowLoad);
  for (Operation *a : loads) {
    Operation *b = partnerOf(a, loads, r.half);
    if (!b)
      continue;
    Pair p = orderPair(a, b);
    if (hasOwnPlacement(p.low->getResult(0)) ||
        hasOwnPlacement(p.high->getResult(0)))
      continue;
    if (mayInterfereBetween(p.first, p.second, p.second, /*writesOnly=*/true,
                            addressAnalysis))
      continue;

    OpBuilder builder(p.first);
    Location loc = p.first->getLoc();
    Operation *wide = createMerged(
        builder, loc, r.wideLoad, {baseOf(p.low)}, r.wideType, p.low,
        builder.getI64IntegerAttr(*offsetOf(p.low)));
    Value halves[2];
    for (unsigned k = 0; k != 2; ++k) {
      OperationState state(loc, LaneOp::getOperationName());
      state.addOperands(wide->getResult(0));
      state.addTypes(r.narrowType);
      state.addAttribute("index", builder.getI64IntegerAttr(k * r.units));
      halves[k] = builder.create(state)->getResult(0);
    }
    LLVM_DEBUG(llvm::dbgs() << "lvx-coalesce: " << r.narrowLoad << " "
                            << *offsetOf(p.low) << ", " << *offsetOf(p.high)
                            << " -> " << r.wideLoad << "\n");
    p.low->getResult(0).replaceAllUsesWith(halves[0]);
    p.high->getResult(0).replaceAllUsesWith(halves[1]);
    p.low->erase();
    p.high->erase();
    return true;
  }
  return false;
}

static bool mergeOneStorePair(Block &block, const Rung &r,
                              bool addressAnalysis) {
  SmallVector<Operation *> stores = opsNamed(block, r.narrowStore);
  for (Operation *a : stores) {
    Operation *b = partnerOf(a, stores, r.half);
    if (!b)
      continue;
    Pair p = orderPair(a, b);
    // Operand 0 of a store is the value (LVXInstrOps.td).
    Value lowValue = p.low->getOperand(0), highValue = p.high->getOperand(0);
    if (!placeableAsHalves(lowValue, highValue, r.units))
      continue;
    if (mayInterfereBetween(p.first, p.second, p.first, /*writesOnly=*/false,
                            addressAnalysis))
      continue;
    // Both values must exist where the merged store goes.
    auto definedBefore = [&](Value v) {
      Operation *def = v.getDefiningOp();
      return !def || def->getBlock() != &block ||
             def->isBeforeInBlock(p.second);
    };
    if (!definedBefore(lowValue) || !definedBefore(highValue))
      continue;

    OpBuilder builder(p.second);
    Location loc = p.second->getLoc();
    OperationState concat(loc, ConcatOp::getOperationName());
    concat.addOperands({lowValue, highValue});
    concat.addTypes(r.wideType);
    Value wide = builder.create(concat)->getResult(0);
    createMerged(builder, loc, r.wideStore, {wide, baseOf(p.low)}, Type(),
                 p.low, builder.getI64IntegerAttr(*offsetOf(p.low)));
    LLVM_DEBUG(llvm::dbgs() << "lvx-coalesce: " << r.narrowStore << " "
                            << *offsetOf(p.low) << ", " << *offsetOf(p.high)
                            << " -> " << r.wideStore << "\n");
    p.low->erase();
    p.high->erase();
    return true;
  }
  return false;
}

static unsigned coalesceRung(Block &block, const Rung &r,
                             bool addressAnalysis) {
  unsigned merged = 0;
  while (mergeOneLoadPair(block, r, addressAnalysis))
    ++merged;
  // Stores after loads: a merged load is what makes an accumulator's results
  // lanes of one tuple, which is one of the two shapes a store merge accepts.
  while (mergeOneStorePair(block, r, addressAnalysis))
    ++merged;
  return merged;
}

//===----------------------------------------------------------------------===//
// Tail-masked pairs.
//===----------------------------------------------------------------------===//

namespace {
/// A tail-tagged access's mask: its `taild`, and the `extb*d` widening it to
/// bytes (null for byte lanes).
struct TailMask {
  TaildOp tail;
  Operation *ext = nullptr;
  int64_t laneBytes = 1;
};
} // namespace

static Value maskOperand(Operation *op) {
  if (auto ml = dyn_cast<MaskedLoadOp>(op))
    return ml.getMask();
  return cast<MaskedStoreOp>(op).getMask();
}

static std::optional<TailMask> tailMaskOf(Operation *op) {
  if (!op->hasAttr(kTailMaskAttr))
    return std::nullopt;
  Value m = maskOperand(op);
  TailMask t;
  if (Operation *def = m.getDefiningOp()) {
    if (isa<Extb2dOp>(def))
      t.laneBytes = 2;
    else if (isa<Extb4dOp>(def))
      t.laneBytes = 4;
    else if (isa<Extb8dOp>(def))
      t.laneBytes = 8;
    if (t.laneBytes != 1) {
      t.ext = def;
      m = def->getOperand(0);
    }
  }
  t.tail = m.getDefiningOp<TaildOp>();
  if (!t.tail)
    return std::nullopt;
  return t;
}

static std::optional<int64_t> constantValue(Value v) {
  if (auto li = v.getDefiningOp<LiOp>())
    if (auto i = dyn_cast<IntegerAttr>(li.getValue()))
      return i.getInt();
  return std::nullopt;
}

/// `b - a` when both are one value plus constants (`addd_i`), else nothing.
static std::optional<int64_t> distance(Value a, Value b) {
  auto split = [](Value v) -> std::pair<Value, int64_t> {
    if (auto add = v.getDefiningOp<AdddImmOp>())
      if (auto c = dyn_cast<IntegerAttr>(add.getSigned10()))
        return {add.getOperand(), c.getInt()};
    return {v, 0};
  };
  auto [ba, ca] = split(a);
  auto [bb, cb] = split(b);
  if (ba == bb)
    return cb - ca;
  return std::nullopt;
}

static bool sameValue(Value a, Value b) {
  if (a == b)
    return true;
  std::optional<int64_t> x = constantValue(a), y = constantValue(b);
  return x && y && *x == *y;
}

/// Whether `high`'s mask is `low`'s `lanes` lanes on: the tail mask of the
/// next copy. Both shapes `isLoopTailMask` accepts: `taild(x, ub)`, and
/// `taild(0, max(ub - x, 0))`.
static bool consecutive(TaildOp low, TaildOp high, int64_t lanes) {
  if (low.getLanecount() != high.getLanecount())
    return false;
  std::optional<int64_t> zl = constantValue(low.getLhs()),
                         zh = constantValue(high.getLhs());
  if (zl && zh && *zl == 0 && *zh == 0) {
    auto cl = low.getRhs().getDefiningOp<MaxdImmOp>();
    auto ch = high.getRhs().getDefiningOp<MaxdImmOp>();
    if (!cl || !ch)
      return false;
    auto fl = dyn_cast_or_null<IntegerAttr>(cl.getSigned10());
    auto fh = dyn_cast_or_null<IntegerAttr>(ch.getSigned10());
    auto sl = cl.getOperand().getDefiningOp<SbfdOp>();
    auto sh = ch.getOperand().getDefiningOp<SbfdOp>();
    // `sbfd(x, ub)` is ub - x: sbf subtracts its first source.
    return fl && fh && fl.getValue().isZero() && fh.getValue().isZero() &&
           sl && sh && sameValue(sl.getRhs(), sh.getRhs()) &&
           distance(sl.getLhs(), sh.getLhs()) == lanes;
  }
  return sameValue(low.getRhs(), high.getRhs()) &&
         distance(low.getLhs(), high.getLhs()) == lanes;
}

/// The two copies' masks as one, at `b`: `taild` at twice the lane count on
/// `low`'s operands, widened as `low`'s was. Nothing when the lane count
/// cannot double, or the halves are not consecutive tail masks covering
/// `half` bytes each.
static Value unionMask(OpBuilder &b, Operation *lowAccess,
                       Operation *highAccess, int64_t half) {
  std::optional<TailMask> l = tailMaskOf(lowAccess), h = tailMaskOf(highAccess);
  if (!l || !h || l->laneBytes != h->laneBytes ||
      (l->ext == nullptr) != (h->ext == nullptr) ||
      (l->ext && l->ext->getName() != h->ext->getName()))
    return Value();
  auto count = static_cast<uint64_t>(l->tail.getLanecount());
  int64_t lanes = int64_t(1) << count;
  if (lanes * l->laneBytes != half || !consecutive(l->tail, h->tail, lanes))
    return Value();
  std::optional<Lanecount> twice = symbolizeLanecount(count + 1);
  if (!twice)
    return Value();
  // An earlier merge of the same copies (a load beside its store, or another
  // stream) may have built this mask already: share it, as CSE would.
  Operation *at = &*b.getInsertionPoint();
  auto before = [&](Operation *op) {
    return op->getBlock() == at->getBlock() && op->isBeforeInBlock(at);
  };
  for (Operation *user : l->tail.getLhs().getUsers()) {
    auto t = dyn_cast<TaildOp>(user);
    if (!t || t.getLanecount() != *twice || t.getLhs() != l->tail.getLhs() ||
        t.getRhs() != l->tail.getRhs() || !before(t))
      continue;
    if (!l->ext)
      return t.getResult();
    for (Operation *e : t.getResult().getUsers())
      if (e->getName() == l->ext->getName() && before(e))
        return e->getResult(0);
  }
  Location loc = lowAccess->getLoc();
  Value mask = b.create<TaildOp>(loc, l->tail.getType(), *twice,
                                 l->tail.getLhs(), l->tail.getRhs());
  if (l->ext) {
    OperationState state(loc, l->ext->getName());
    state.addOperands(mask);
    state.addTypes(l->ext->getResultTypes());
    mask = b.create(state)->getResult(0);
  }
  return mask;
}

static void eraseIfDead(Value v, Block &block);

/// Undoes a tail-masked merge: two 128-bit accesses under the halves of the
/// union mask. The low half's is the first copy's own, `taild` at half the
/// lanes; the high half's is the union's byte enables shifted down by the
/// low half's sixteen bytes, which is the second copy's exactly, with no
/// assumption on the bits an access past sixteen bytes ignores.
static bool splitMasked(Operation *wide) {
  std::optional<TailMask> t = tailMaskOf(wide);
  std::optional<int64_t> d = offsetOf(wide);
  if (!t || !d || t->tail.getLanecount() == Lanecount::v1)
    return false;
  MLIRContext *ctx = wide->getContext();
  Type pair = PairType::get(ctx, std::nullopt);
  Location loc = wide->getLoc();
  OpBuilder b(wide);
  auto half = static_cast<uint64_t>(t->tail.getLanecount()) - 1;
  Value low = b.create<TaildOp>(loc, t->tail.getType(),
                                *symbolizeLanecount(half), t->tail.getLhs(),
                                t->tail.getRhs());
  if (t->ext) {
    OperationState state(loc, t->ext->getName());
    state.addOperands(low);
    state.addTypes(t->ext->getResultTypes());
    low = b.create(state)->getResult(0);
  }
  Value wideMask = maskOperand(wide);
  Value high = b.create<SrldImmOp>(loc, wideMask.getType(), wideMask,
                                   b.getI64IntegerAttr(16));
  Value masks[2] = {low, high};
  NamedAttrList attrs(wide->getDiscardableAttrDictionary());
  attrs.erase(kCoalescedAttr);
  DictionaryAttr narrowAttrs = attrs.getDictionary(ctx);
  if (auto ml = dyn_cast<MaskedLoadOp>(wide)) {
    SmallVector<LaneOp> lanes;
    for (Operation *user : ml.getResult().getUsers()) {
      auto lane = dyn_cast<LaneOp>(user);
      if (!lane || (lane.getIndex() != 0 && lane.getIndex() != 2) ||
          widthOf(lane.getType()) != 2)
        return false;
      lanes.push_back(lane);
    }
    Value halves[2];
    for (unsigned k = 0; k != 2; ++k) {
      auto n = b.create<MaskedLoadOp>(
          loc, pair, masks[k], ml.getBase(),
          b.getI64IntegerAttr(*d + 16 * k), ml.getVariantAttr(),
          IntegerAttr());
      n->setDiscardableAttrs(narrowAttrs);
      halves[k] = n.getResult();
    }
    for (LaneOp lane : lanes) {
      lane.getResult().replaceAllUsesWith(halves[lane.getIndex() ? 1 : 0]);
      lane.erase();
    }
  } else {
    auto ms = cast<MaskedStoreOp>(wide);
    auto concat = ms.getValue().getDefiningOp<ConcatOp>();
    if (!concat || concat.getParts().size() != 2)
      return false;
    for (unsigned k = 0; k != 2; ++k) {
      auto n = b.create<MaskedStoreOp>(loc, concat.getParts()[k], masks[k],
                                       ms.getBase(),
                                       b.getI64IntegerAttr(*d + 16 * k),
                                       IntegerAttr());
      n->setDiscardableAttrs(narrowAttrs);
    }
    wide->erase();
    if (concat->use_empty())
      concat.erase();
    eraseIfDead(wideMask, *b.getInsertionBlock());
    return true;
  }
  wide->erase();
  eraseIfDead(wideMask, *b.getInsertionBlock());
  return true;
}

/// Erases `v`'s definition, and what only it read, as far as they are dead in
/// `block`: a merged copy's own mask chain.
static void eraseIfDead(Value v, Block &block) {
  Operation *def = v.getDefiningOp();
  if (!def || def->getBlock() != &block || !isOpTriviallyDead(def))
    return;
  SmallVector<Value> operands(def->getOperands());
  def->erase();
  for (Value o : operands)
    eraseIfDead(o, block);
}

/// Whether every operand of `op` is defined before `at` in `block`.
static bool operandsBefore(Operation *op, Operation *at, Block &block) {
  return llvm::all_of(op->getOperands(), [&](Value v) {
    Operation *def = v.getDefiningOp();
    return !def || def->getBlock() != &block || def->isBeforeInBlock(at);
  });
}

/// Tail-masked 128-bit accesses of one kind (`masked_load` or
/// `masked_store`) in `block`, pairs only.
static SmallVector<Operation *> tailMaskedPairs(Block &block, bool loads) {
  SmallVector<Operation *> out;
  for (Operation &op : block) {
    if (!op.hasAttr(kTailMaskAttr))
      continue;
    if (auto ml = dyn_cast<MaskedLoadOp>(op); ml && loads &&
                                              widthOf(ml.getType()) == 2)
      out.push_back(&op);
    if (auto ms = dyn_cast<MaskedStoreOp>(op); ms && !loads &&
                                               widthOf(ms.getValue().getType()) == 2)
      out.push_back(&op);
  }
  return out;
}

static bool mergeOneMaskedLoadPair(Block &block, bool addressAnalysis) {
  MLIRContext *ctx = block.getParentOp()->getContext();
  SmallVector<Operation *> loads = tailMaskedPairs(block, /*loads=*/true);
  for (Operation *a : loads) {
    Operation *b = partnerOf(a, loads, 16);
    if (!b)
      continue;
    Pair p = orderPair(a, b);
    if (hasOwnPlacement(p.low->getResult(0)) ||
        hasOwnPlacement(p.high->getResult(0)))
      continue;
    if (mayInterfereBetween(p.first, p.second, p.second, /*writesOnly=*/true,
                            addressAnalysis))
      continue;
    std::optional<TailMask> lm = tailMaskOf(p.low);
    if (!lm || !operandsBefore(lm->tail, p.first, block))
      continue;
    OpBuilder builder(p.first);
    Value mask = unionMask(builder, p.low, p.high, 16);
    if (!mask)
      continue;
    Location loc = p.first->getLoc();
    auto low = cast<MaskedLoadOp>(p.low);
    auto wide = builder.create<MaskedLoadOp>(
        loc, QuadType::get(ctx, std::nullopt), mask, low.getBase(),
        low.getOffsetAttr(), low.getVariantAttr(), IntegerAttr());
    wide->setDiscardableAttrs(p.low->getDiscardableAttrDictionary());
    wide->setAttr(kCoalescedAttr, builder.getUnitAttr());
    Value halves[2];
    for (unsigned k = 0; k != 2; ++k)
      halves[k] = builder.create<LaneOp>(loc, PairType::get(ctx, std::nullopt),
                                         wide.getResult(), uint64_t(2 * k));
    LLVM_DEBUG(llvm::dbgs() << "lvx-coalesce: masked_load "
                            << *offsetOf(p.low) << ", " << *offsetOf(p.high)
                            << " -> lo under taild of twice the lanes\n");
    Value masks[2] = {maskOperand(p.low), maskOperand(p.high)};
    p.low->getResult(0).replaceAllUsesWith(halves[0]);
    p.high->getResult(0).replaceAllUsesWith(halves[1]);
    p.low->erase();
    p.high->erase();
    for (Value m : masks)
      eraseIfDead(m, block);
    return true;
  }
  return false;
}

static bool mergeOneMaskedStorePair(Block &block, bool addressAnalysis) {
  MLIRContext *ctx = block.getParentOp()->getContext();
  SmallVector<Operation *> stores = tailMaskedPairs(block, /*loads=*/false);
  for (Operation *a : stores) {
    Operation *b = partnerOf(a, stores, 16);
    if (!b)
      continue;
    Pair p = orderPair(a, b);
    Value lowValue = p.low->getOperand(0), highValue = p.high->getOperand(0);
    if (!placeableAsHalves(lowValue, highValue, 2))
      continue;
    if (mayInterfereBetween(p.first, p.second, p.first, /*writesOnly=*/false,
                            addressAnalysis))
      continue;
    auto definedBefore = [&](Value v) {
      Operation *def = v.getDefiningOp();
      return !def || def->getBlock() != &block ||
             def->isBeforeInBlock(p.second);
    };
    if (!definedBefore(lowValue) || !definedBefore(highValue))
      continue;
    std::optional<TailMask> lm = tailMaskOf(p.low);
    if (!lm || !operandsBefore(lm->tail, p.second, block))
      continue;
    OpBuilder builder(p.second);
    Value mask = unionMask(builder, p.low, p.high, 16);
    if (!mask)
      continue;
    Location loc = p.second->getLoc();
    Value wide = builder.create<ConcatOp>(loc, QuadType::get(ctx, std::nullopt),
                                          ValueRange{lowValue, highValue});
    auto low = cast<MaskedStoreOp>(p.low);
    auto store = builder.create<MaskedStoreOp>(loc, wide, mask, low.getBase(),
                                               low.getOffsetAttr(),
                                               IntegerAttr());
    store->setDiscardableAttrs(p.low->getDiscardableAttrDictionary());
    store->setAttr(kCoalescedAttr, builder.getUnitAttr());
    LLVM_DEBUG(llvm::dbgs() << "lvx-coalesce: masked_store "
                            << *offsetOf(p.low) << ", " << *offsetOf(p.high)
                            << " -> so under taild of twice the lanes\n");
    Value masks[2] = {maskOperand(p.low), maskOperand(p.high)};
    p.low->erase();
    p.high->erase();
    for (Value m : masks)
      eraseIfDead(m, block);
    return true;
  }
  return false;
}

unsigned mlir::lvx::coalesceAccesses(Block &block, bool addressAnalysis,
                                     unsigned widest) {
  MLIRContext *ctx = block.getParentOp()->getContext();
  // 64-bit first, so that four `ld` become two `lq` and then one `lo`.
  unsigned merged = coalesceRung(block, rung64(ctx), addressAnalysis);
  if (widest >= 256) {
    merged += coalesceRung(block, rung128(ctx), addressAnalysis);
    // Tail-masked copies, loads first for the same reason as above.
    while (mergeOneMaskedLoadPair(block, addressAnalysis))
      ++merged;
    while (mergeOneMaskedStorePair(block, addressAnalysis))
      ++merged;
  }
  return merged;
}

//===----------------------------------------------------------------------===//
// The inverse, for the modulo scheduler.
//===----------------------------------------------------------------------===//

/// The narrow form of a merged access: its name, the bytes of a half, and
/// the high half's lane index.
static std::optional<std::tuple<StringRef, int64_t, unsigned>>
narrowOf(Operation *op) {
  StringRef name = op->getName().getStringRef();
  if (name == LoOp::getOperationName())
    return std::make_tuple(LqOp::getOperationName(), int64_t(16), 2u);
  if (name == LqOp::getOperationName())
    return std::make_tuple(LdOp::getOperationName(), int64_t(8), 1u);
  if (name == SoOp::getOperationName())
    return std::make_tuple(SqOp::getOperationName(), int64_t(16), 2u);
  if (name == SqOp::getOperationName())
    return std::make_tuple(SdOp::getOperationName(), int64_t(8), 1u);
  return std::nullopt;
}

static Operation *createNarrow(OpBuilder &b, Operation *wide, StringRef name,
                               ValueRange operands, Type result,
                               int64_t offset) {
  OperationState state(wide->getLoc(), name);
  state.addOperands(operands);
  if (result)
    state.addTypes(result);
  state.addAttribute("offset", b.getI64IntegerAttr(offset));
  if (Attribute variant = wide->getAttr("variant"))
    state.addAttribute("variant", variant);
  Operation *op = b.create(state);
  op->setDiscardableAttrs(memoryTags(wide));
  return op;
}

static bool splitMasked(Operation *wide);

static bool splitOne(Operation *wide) {
  if (isa<MaskedLoadOp, MaskedStoreOp>(wide))
    return splitMasked(wide);
  auto narrow = narrowOf(wide);
  std::optional<int64_t> d = offsetOf(wide);
  if (!narrow || !d)
    return false;
  auto [name, half, units] = *narrow;
  OpBuilder b(wide);
  if (wide->getNumResults() == 1) { // a load, read through lane views
    SmallVector<LaneOp> lanes;
    for (Operation *user : wide->getResult(0).getUsers()) {
      auto lane = dyn_cast<LaneOp>(user);
      if (!lane || (lane.getIndex() != 0 && lane.getIndex() != units) ||
          widthOf(lane.getType()) != units)
        return false;
      lanes.push_back(lane);
    }
    if (lanes.empty())
      return false; // dead: nothing says what the halves' type is
    Value halves[2];
    for (unsigned k = 0; k != 2; ++k)
      halves[k] = createNarrow(b, wide, name, {baseOf(wide)},
                               lanes[0].getType(),
                               *d + k * half)
                      ->getResult(0);
    for (LaneOp lane : lanes) {
      lane.getResult().replaceAllUsesWith(halves[lane.getIndex() ? 1 : 0]);
      lane.erase();
    }
    wide->erase();
    return true;
  }
  // A store of a concat of its two halves.
  auto concat = wide->getOperand(0).getDefiningOp<ConcatOp>();
  if (!concat || concat.getParts().size() != 2)
    return false;
  for (unsigned k = 0; k != 2; ++k)
    createNarrow(b, wide, name, {concat.getParts()[k], baseOf(wide)}, Type(),
                 *d + k * half);
  wide->erase();
  if (concat->use_empty())
    concat.erase();
  return true;
}

unsigned mlir::lvx::splitCoalesced(Block &block) {
  SmallVector<Operation *> merged;
  for (Operation &op : block)
    if (op.hasAttr(kCoalescedAttr))
      merged.push_back(&op);
  unsigned split = 0;
  // Widest first: a `lo` splits into `lq`s, which a load with no marker
  // keeps, so this is one level -- enough to give the allocator its pairs.
  for (Operation *op : merged)
    if (op->getBlock() && splitOne(op))
      ++split;
  return split;
}

bool mlir::lvx::hasCoalesced(Block &block) {
  return llvm::any_of(block, [](Operation &op) {
    return op.hasAttr(kCoalescedAttr);
  });
}

std::optional<int64_t> mlir::lvx::loopBound(lvx_scf::ForOp loop,
                                            bool addressAnalysis) {
  // A problem that cannot be built fails for the loop as it is too, and
  // -lvx-modulo-schedule reports it there.
  ScopedDiagnosticHandler quiet(loop.getContext(),
                                [](Diagnostic &) { return success(); });
  FailureOr<ModuloProblem> p = ModuloProblem::build(loop, addressAnalysis);
  if (failed(p))
    return std::nullopt;
  return p->lower();
}

bool mlir::lvx::coalesceLoop(lvx_scf::ForOp loop, bool addressAnalysis,
                             bool force) {
  if (force)
    return coalesceAccesses(*loop.getBody(), addressAnalysis, 256) != 0;
  std::optional<int64_t> before = loopBound(loop, addressAnalysis);
  if (!before)
    return false;
  // The narrowest merge that reaches the lowest bound: 64-bit only, then
  // 64-bit and 128-bit. Only where the LSUs or MEMW bind does either lower
  // the bound, and otherwise the merge buys no cycle and costs the allocator
  // the freedom to place the halves apart.
  unsigned chosen = 0;
  int64_t best = *before;
  for (unsigned widest : {128u, 256u}) {
    OpBuilder b(loop);
    auto trial = cast<lvx_scf::ForOp>(b.clone(*loop));
    unsigned merges =
        coalesceAccesses(*trial.getBody(), addressAnalysis, widest);
    std::optional<int64_t> after =
        merges ? loopBound(trial, addressAnalysis) : std::nullopt;
    trial.erase();
    LLVM_DEBUG(llvm::dbgs() << "lvx-coalesce: " << loop.getLoc() << " up to "
                            << widest << " bits: " << merges
                            << " merges, bound " << *before << " -> "
                            << (after ? *after : -1) << "\n");
    if (after && *after < best) {
      best = *after;
      chosen = widest;
    }
  }
  if (!chosen)
    return false;
  return coalesceAccesses(*loop.getBody(), addressAnalysis, chosen) != 0;
}

namespace {
struct LVXCoalescePass
    : public lvx::impl::LVXCoalescePassBase<LVXCoalescePass> {
  using LVXCoalescePassBase::LVXCoalescePassBase;

  void runOnOperation() override {
    SmallVector<lvx_scf::ForOp> loops;
    getOperation().walk([&](lvx_scf::ForOp loop) {
      if (isInnermostLoop(loop))
        loops.push_back(loop);
    });
    for (lvx_scf::ForOp loop : loops)
      coalesceLoop(loop, addressAnalysis, force);
  }
};
} // namespace
