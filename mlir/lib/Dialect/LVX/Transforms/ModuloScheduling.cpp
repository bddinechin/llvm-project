//===- ModuloScheduling.cpp - The modulo scheduling framework -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The framework half of LVX GCC's late modulo scheduling, in this IR: the
// dependence graph, RecMII and ResMII, the II ladder and acceptance, and the
// `-lvx-modulo-schedule` pass that drives an engine through them. See
// ModuloScheduling.h, and lvx-gcc config/lvx/lvx-lms.{h,cc} for the original.
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Transforms/ModuloScheduling.h"
#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"
#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"

#include "mlir/Dialect/LVX/Analysis/ParametricLabelCorrecting.h"
#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/LVXLatency.h"
#include "mlir/Dialect/LVX/IR/LVXTiedOperands.h"
#include "mlir/Dialect/LVX/IR/RegisterUnits.h"
#include "mlir/Dialect/LVX/Transforms/Coalesce.h"
#include "mlir/Dialect/LVX/Transforms/Passes.h"
#include "mlir/Dialect/LVX/Transforms/Pipeline.h"
#include "mlir/Dialect/LVXFunc/IR/LVXFunc.h"
#include "mlir/IR/Builders.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Format.h"

#define DEBUG_TYPE "lvx-modulo-schedule"

namespace mlir {
namespace lvx {
#define GEN_PASS_DEF_LVXMODULOSCHEDULEPASS
#include "mlir/Dialect/LVX/Transforms/Passes.h.inc"
} // namespace lvx
} // namespace mlir

using namespace mlir;
using namespace mlir::lvx;

/// The modulo schedule `-lvx-pipeline` consumes: an issue date per body
/// operation and the initiation interval on the loop. Everything else --
/// stages, the unrolling, the prologue and the drains -- is derived from
/// these two by the construction (lvx-csw/docs/mlir-pipeliner-design.md §1).
static constexpr llvm::StringLiteral kDateAttr = "lvx.date";
static constexpr llvm::StringLiteral kIIAttr = "lvx.ii";

static bool readsMemory(Operation *op) {
  auto iface = dyn_cast<MemoryEffectOpInterface>(op);
  return iface && iface.hasEffect<MemoryEffects::Read>();
}
static bool writesMemory(Operation *op) {
  auto iface = dyn_cast<MemoryEffectOpInterface>(op);
  return iface && iface.hasEffect<MemoryEffects::Write>();
}

bool mlir::lvx::isInnermostLoop(lvx_scf::ForOp loop) {
  WalkResult r = loop.getBody()->walk([&](lvx_scf::ForOp inner) {
    return inner == loop ? WalkResult::advance() : WalkResult::interrupt();
  });
  return !r.wasInterrupted();
}

//===----------------------------------------------------------------------===//
// The problem: the dependence graph and the two bounds.
//===----------------------------------------------------------------------===//

/// What `op` reserves at issue, charged as `-lvx-schedule` charges it: the
/// generated reservation of the instruction it prints, in the format the
/// bundler will choose, and one BCU syllable for a prefix.
static ResourceVector demandOf(Operation *op, bool prefix = true) {
  ResourceVector d{};
  if (std::optional<StringRef> m = lvxPrintedMnemonic(op))
    if (const Reservation *r = reservationOf(*m, formatOf(op)))
      for (unsigned u = 0; u != r->numUses; ++u)
        d[static_cast<unsigned>(r->uses[u].resource)] +=
            r->uses[u].count * lvxPrintedCount(op);
  if (prefix && needsBcuPrefix(op))
    d[static_cast<unsigned>(Resource::bcu)] += 1;
  return d;
}

SmallPtrSet<Operation *, 8>
mlir::lvx::relaxableAddressChains(lvx_scf::ForOp loop,
                                  SmallVectorImpl<Operation *> *charged) {
  Block &body = *loop.getBody();
  Value iv = loop.getInductionVar();
  auto outside = [&](Value v) {
    return !loop->isAncestor(v.getParentRegion()->getParentOp());
  };
  // Each candidate's form: `inv + scale * iv + c` -- `inv` null for a value
  // of the induction alone.
  DenseMap<Operation *, std::pair<Value, int64_t>> form;
  auto ivOnly = [&](Value x) -> std::optional<int64_t> {
    if (x == iv)
      return 1;
    if (Operation *d = x.getDefiningOp(); d && form.count(d) && !form[d].first)
      return form[d].second;
    return std::nullopt;
  };
  for (Operation &op : body.without_terminator()) {
    auto shifted = [&](Value x, Value y, int64_t n) {
      if (form.count(&op) || !outside(y))
        return;
      if (std::optional<int64_t> sc = ivOnly(x))
        form[&op] = {y, n * *sc};
    };
    if (auto a = dyn_cast<AdddImmOp>(op)) {
      Value x = a.getOperand();
      if (x == iv)
        form[&op] = {Value(), 1};
      else if (Operation *d = x.getDefiningOp(); d && form.count(d))
        form[&op] = form[d];
    } else if (auto a = dyn_cast<AdddOp>(op)) {
      shifted(a.getLhs(), a.getRhs(), 1);
      shifted(a.getRhs(), a.getLhs(), 1);
    } else if (auto a = dyn_cast<Addx2dOp>(op)) {
      shifted(a.getLhs(), a.getRhs(), 2);
    } else if (auto a = dyn_cast<Addx4dOp>(op)) {
      shifted(a.getLhs(), a.getRhs(), 4);
    } else if (auto a = dyn_cast<Addx8dOp>(op)) {
      shifted(a.getLhs(), a.getRhs(), 8);
    } else if (auto a = dyn_cast<Addx16dOp>(op)) {
      shifted(a.getLhs(), a.getRhs(), 16);
    }
  }
  SmallPtrSet<Operation *, 8> chain;
  for (auto &[op, f] : form)
    if (!f.first || llvm::is_contained({1, 2, 4, 8, 16}, f.second))
      chain.insert(op);
  // A link reads the induction, invariants and links only, and is read only
  // by links and as the base of a base + displacement access of the body --
  // an address of the induction alone is no access's base.
  for (bool changed = true; changed;) {
    changed = false;
    for (Operation *op : llvm::to_vector(chain)) {
      bool ok = llvm::all_of(op->getOperands(), [&](Value v) {
        Operation *def = v.getDefiningOp();
        return v == iv || outside(v) || (def && chain.contains(def));
      });
      for (OpOperand &use : op->getUses()) {
        Operation *user = use.getOwner();
        if (user->getBlock() != &body || isa<lvx_scf::YieldOp>(user)) {
          ok = false;
          continue;
        }
        if (chain.contains(user))
          continue;
        std::optional<Displacement> d = displacementOf(user);
        ok &= d && d->base == &use && form[op].first;
      }
      if (!ok) {
        chain.erase(op);
        changed = true;
      }
    }
  }
  if (charged) {
    SmallVector<std::pair<Value, int64_t>> seen;
    for (Operation &op : body.without_terminator()) {
      if (!chain.contains(&op) || !form[&op].first)
        continue;
      bool base = llvm::any_of(op.getUses(), [&](OpOperand &use) {
        return !chain.contains(use.getOwner());
      });
      if (base && !llvm::is_contained(seen, form[&op])) {
        seen.push_back(form[&op]);
        charged->push_back(&op);
      }
    }
  }
  return chain;
}

/// The mask operand of a tail-tagged access (`kTailMaskAttr`), else null.
static Value tailMaskOperand(Operation *op) {
  if (!op->hasAttr(kTailMaskAttr))
    return Value();
  if (auto ml = dyn_cast<MaskedLoadOp>(op))
    return ml.getMask();
  if (auto ms = dyn_cast<MaskedStoreOp>(op))
    return ms.getMask();
  return Value();
}

/// The tail-tagged accesses' private mask chains: pure operations of `body`
/// read only by one another or as such an access's mask, and reading nothing
/// of the body outside the chain. -lvx-pipeline's kernel issues those
/// accesses unmasked -- a tag is placed only on a run-time count's
/// rounded-up copies, whose kernel never holds the last trip -- so it
/// computes none of these, and a straight-line section that needs one
/// recomputes it for its iteration (Pipeline.cpp's `maskChain`, the same
/// set).
SmallPtrSet<Operation *, 8> mlir::lvx::tailMaskChains(Block &body) {
  SmallPtrSet<Operation *, 8> chain;
  SmallVector<Operation *> work;
  for (Operation &op : body)
    if (Value m = tailMaskOperand(&op))
      if (Operation *def = m.getDefiningOp(); def && def->getBlock() == &body)
        work.push_back(def);
  while (!work.empty()) {
    Operation *op = work.pop_back_val();
    if (!isMemoryEffectFree(op) || op->getNumRegions() ||
        !chain.insert(op).second)
      continue;
    for (Value v : op->getOperands())
      if (Operation *def = v.getDefiningOp(); def && def->getBlock() == &body)
        work.push_back(def);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (Operation *op : llvm::to_vector(chain)) {
      bool ok = llvm::all_of(op->getOperands(), [&](Value v) {
        Operation *def = v.getDefiningOp();
        if (!def)
          return !isa<BlockArgument>(v) ||
                 cast<BlockArgument>(v).getOwner() != &body ||
                 cast<BlockArgument>(v).getArgNumber() == 0;
        return def->getBlock() != &body || chain.contains(def);
      });
      for (OpOperand &use : op->getUses())
        ok &= chain.contains(use.getOwner()) ||
              tailMaskOperand(use.getOwner()) == use.get();
      if (!ok) {
        chain.erase(op);
        changed = true;
      }
    }
  }
  return chain;
}

FailureOr<ModuloProblem> ModuloProblem::build(lvx_scf::ForOp loop,
                                               bool addressAnalysis) {
  ModuloProblem p;
  p.loop = loop;
  DenseMap<Operation *, unsigned> index;
  for (Operation &op : loop.getBody()->without_terminator()) {
    index[&op] = p.ops.size();
    p.ops.push_back(&op);
  }
  auto yield = cast<lvx_scf::YieldOp>(loop.getBody()->getTerminator());
  auto arc = [&](unsigned src, unsigned dst, int64_t theta, int64_t omega,
                 ModuloArcKind kind, int64_t read = 1) {
    p.arcs.push_back({src, dst, theta, omega, kind, read});
  };
  // The kernel's shape, not the body's: a tail-tagged access is charged as
  // the plain access the kernel issues, and its mask chain not at all.
  // Counted as the body stands, the chains cost a rounded-up loop a whole
  // period on tsaxpy (ResMII 3 for 2), and their latency stretched each
  // access's iteration into more stages and the kernel unroll to 8, which
  // then did not allocate.
  SmallPtrSet<Operation *, 8> chain = tailMaskChains(*loop.getBody());
  // Inductive relaxation (kRelaxAttr): an address of the induction is read
  // through one pointer whatever instance it is, so its chain orders no
  // access and holds no register; only its stream's bump is charged, one
  // TINY an iteration as lvx-gcc charges its induction's, a conservative
  // bound on the kernel's one a trip.
  SmallVector<Operation *> charged;
  if (loop->hasAttr(kRelaxAttr))
    for (Operation *op : relaxableAddressChains(loop, &charged))
      chain.insert(op);

  // Flow dependences. A value arriving through an `iter_arg` is produced by
  // the previous iteration's yield operand, hence an arc of distance one --
  // the recurrence that bounds the period.
  //
  // A guarded instruction reads its operands through the guard's region
  // (`forEachRead`), at its own cycles; the guard reads its condition at RR,
  // where the prefix does (Schedule.cpp's `unitAccessesOf`).
  for (unsigned j = 0; j != p.ops.size(); ++j) {
    forEachRead(p.ops[j], [&](Value operand, Operation *reader, unsigned k) {
      Operation *def = operand.getDefiningOp();
      int64_t omega = 0;
      unsigned resultIdx = 0;
      if (auto arg = dyn_cast<BlockArgument>(operand)) {
        if (arg.getOwner() != loop.getBody() || arg.getArgNumber() == 0)
          return; // the induction variable, or something from outside
        Value yielded = yield.getOperand(arg.getArgNumber() - 1);
        def = yielded.getDefiningOp();
        omega = 1;
        if (def)
          resultIdx = cast<OpResult>(yielded).getResultNumber();
      } else if (def) {
        resultIdx = cast<OpResult>(operand).getResultNumber();
      }
      if (!def || !index.count(def))
        return;
      // A chain link feeds only what the kernel does not compute.
      if (chain.contains(def))
        return;
      bool condition = isa<GuardedOp>(reader);
      int64_t read = condition ? 1 : readCycleOf(reader, k);
      int64_t latency =
          condition ? std::max<int64_t>(
                          1, int64_t(writeCycleOf(def, resultIdx)) - read)
                    : rawLatencyOf(def, resultIdx, reader, k);
      arc(index[def], j, latency, omega, ModuloArcKind::RegRaw, read);
    });
  }

  // Ties. An operand read through the destination shares the result's
  // register, so the op overwrites it, and every other reader of that value
  // has to read first -- an anti-dependence SSA does not show, because the
  // result is a new value. `legalizeTiedOperands` has already moved readers
  // after the op onto a copy, so what is left precedes it in the same
  // iteration (omega 0). The latency is the bundler's WAR rule: the write may
  // share the reader's bundle only if it lands after the read.
  for (unsigned t = 0; t != p.ops.size(); ++t) {
    Operation *tying = p.ops[t];
    const OpTiming *tt = lvxTimingOf(tying);
    for (TiedOperand tie : tiedOperandsOf(tying->getName().stripDialect())) {
      Value c = tying->getOperand(tie.operand);
      int64_t write = writeCycleOf(tying, tt, tie.result);
      for (OpOperand &use : c.getUses()) {
        Operation *reader =
            loop.getBody()->findAncestorOpInBlock(*use.getOwner());
        if (!reader || reader == tying || !index.count(reader))
          continue;
        int64_t read =
            readCycleOf(lvxTimingOf(use.getOwner()), use.getOperandNumber());
        arc(index[reader], t, std::max<int64_t>(0, read - write + 1), 0,
            ModuloArcKind::RegWar);
      }
    }
  }

  // Memory. There is no dependence test here: any two accesses of which at
  // least one writes are assumed to touch the same location. Within an
  // iteration they keep their program order (MemIntra, built from that
  // alone and never relaxed). Across the back edge:
  //
  //  - FORWARD, a before b: a(i) -> b(i+1). Implied by the intra arc in the
  //    modulo graph, since omega >= 1 only weakens it, but stated anyway: a
  //    graph that copies the body (the unroll bound below, an unroller) has
  //    no intra arc between a in one copy and b in the next, and loses the
  //    dependence without it. `lvx.safelen` says nothing about these, and
  //    must not: IVDEP is NOT independent iterations.
  //  - BACKWARD, b after a: b(i) -> a(i+1). This is what `lvx.safelen`
  //    bounds (kSafelenAttr): a backward dependence, if any, is at distance
  //    safelen or more, so the arc is carried at omega = safelen -- GCC's
  //    lvx_lms_build_graph. Beyond kMaxMemoryDistance it cannot be carried
  //    as an arc that binds, so it is dropped and the smallest dropped
  //    safelen recorded; the ladder refuses a schedule with that many
  //    iterations in flight or more.
  //  - a store to its own next iteration, at distance one: a same-statement
  //    output dependence, which vectorization preserves and therefore no
  //    safelen excludes. A one-cycle circuit, which never binds.
  //
  // When both addresses are affine in the iteration with the same symbolic
  // part and stride (AddressAnalysis.h), the distances are exact instead
  // (lvx-csw/docs/lvx-mlir-memory-aliasing.md §6.2): the intra arc exists
  // only if the pair meets at distance 0, the forward arc is carried at the
  // smallest distance >= 1 at which a(i) meets b(i+d) -- no longer implied
  // once the intra arc is gone -- and the backward one at the larger of
  // safelen and the smallest d >= 1 at which b(i) meets a(i+d). A distance
  // the loop's constant trip count never reaches is no dependence at all.
  int64_t safelen = 1;
  if (auto attr = loop->getAttrOfType<IntegerAttr>(kSafelenAttr))
    safelen = std::max<int64_t>(1, attr.getInt());
  std::optional<int64_t> trip = constantTripCount(loop);
  SmallVector<std::optional<AffineAddress>> address(p.ops.size());
  AddressContext iterations = AddressContext::forLoop(loop);
  for (unsigned a = 0; a != p.ops.size(); ++a)
    if (addressAnalysis && (readsMemory(p.ops[a]) || writesMemory(p.ops[a])))
      address[a] = accessAddressOf(p.ops[a], iterations);
  // A loop-carried memory arc at distance `omega`: absent when the loop never
  // runs that many iterations, dropped (and the ladder told) when too far to
  // bind.
  auto memArc = [&](unsigned src, unsigned dst, int64_t omega) {
    if (trip && omega >= *trip)
      return;
    if (omega <= kMaxMemoryDistance)
      arc(src, dst, 1, omega, ModuloArcKind::MemCross);
    else if (!p.droppedSafelen || *p.droppedSafelen > omega)
      p.droppedSafelen = omega;
  };
  for (unsigned a = 0; a != p.ops.size(); ++a) {
    if (!readsMemory(p.ops[a]) && !writesMemory(p.ops[a]))
      continue;
    if (writesMemory(p.ops[a])) { // its own next iteration
      if (!address[a])
        arc(a, a, 1, 1, ModuloArcKind::MemCross);
      else if (auto d = collisionDistance(*address[a], *address[a], 1))
        memArc(a, a, *d);
    }
    for (unsigned b = a + 1; b != p.ops.size(); ++b) {
      bool touches = readsMemory(p.ops[b]) || writesMemory(p.ops[b]);
      if (!touches || (!writesMemory(p.ops[a]) && !writesMemory(p.ops[b])))
        continue;
      // Provably disjoint storage (MemoryObjects.h): no dependence at any
      // distance, within an iteration or across one.
      if (accessesDisjoint(p.ops[a], p.ops[b]))
        continue;
      if (address[a] && address[b] && comparable(*address[a], *address[b])) {
        const AffineAddress &A = *address[a], &B = *address[b];
        if (collisionDistance(A, B, 0) == std::optional<int64_t>(0))
          arc(a, b, 1, 0, ModuloArcKind::MemIntra);
        if (auto d = collisionDistance(A, B, 1))
          memArc(a, b, *d);
        if (auto d = collisionDistance(B, A, 1))
          memArc(b, a, std::max(safelen, *d));
        continue;
      }
      arc(a, b, 1, 0, ModuloArcKind::MemIntra);
      if (safelen > 1)
        arc(a, b, 1, 1, ModuloArcKind::MemCross); // forward, implied
      if (safelen <= kMaxMemoryDistance)
        arc(b, a, 1, safelen, ModuloArcKind::MemCross);
      else if (!p.droppedSafelen || *p.droppedSafelen > safelen)
        p.droppedSafelen = safelen;
    }
  }

  // The induction's increment, when the body reads the induction variable:
  // an `addd` an iteration. The increment of iteration i computes iv(i+1),
  // so iteration i's readers read what iteration i-1's increment wrote --
  // distance one, both to the readers and around its own recurrence.
  unsigned induction = p.ops.size();
  const OpTiming *adddTiming = timingOf("addd");
  int64_t ivWrite =
      adddTiming ? resultWriteOf(*adddTiming, 0, std::nullopt) : 2;
  for (unsigned j = 0; j != p.ops.size(); ++j)
    for (OpOperand &use : loop.getInductionVar().getUses()) {
      Operation *reader = loop.getBody()->findAncestorOpInBlock(*use.getOwner());
      if (reader != p.ops[j])
        continue;
      int64_t read =
          readCycleOf(lvxTimingOf(use.getOwner()), use.getOperandNumber());
      arc(induction, j, std::max<int64_t>(1, ivWrite - read), 1,
          ModuloArcKind::RegRaw, read);
      p.induction = true;
    }
  if (p.induction)
    arc(induction, induction,
        std::max<int64_t>(1, ivWrite - readCycleOf(adddTiming, 0)), 1,
        ModuloArcKind::RegRaw, readCycleOf(adddTiming, 0));

  // What each node reserves, and how wide the value it defines is.
  SmallVector<unsigned> demandTotal(kNumResources, 0);
  for (Operation *op : p.ops)
    p.demand.push_back(chain.contains(op) && !llvm::is_contained(charged, op)
                           ? ResourceVector{}
                           : demandOf(op, /*prefix=*/!tailMaskOperand(op)));
  if (p.induction) {
    ResourceVector d{};
    if (const Reservation *r = reservationOf("addd", std::nullopt))
      for (unsigned u = 0; u != r->numUses; ++u)
        d[static_cast<unsigned>(r->uses[u].resource)] += r->uses[u].count;
    p.demand.push_back(d);
  }
  for (const ResourceVector &d : p.demand)
    for (unsigned r = 0; r != kNumResources; ++r)
      demandTotal[r] += d[r];
  p.width.assign(p.numNodes(), 0);
  for (const ModuloArc &a : p.arcs)
    if (a.kind == ModuloArcKind::RegRaw && !p.width[a.src]) {
      if (a.src == induction) {
        p.width[a.src] = 1;
        continue;
      }
      for (Type t : p.ops[a.src]->getResultTypes())
        p.width[a.src] = std::max(p.width[a.src], std::max(1u, widthOf(t)));
    }

  // Where each value's occupancy starts, which values the code after the
  // loop reads, and what is live through the loop.
  for (Operation *op : p.ops) {
    int64_t w = 2;
    for (unsigned r = 0; r != op->getNumResults(); ++r) {
      int64_t c = writeCycleOf(op, r);
      w = r ? std::max(w, c) : c;
    }
    p.write.push_back(w);
  }
  if (p.induction)
    p.write.push_back(ivWrite);
  p.exitWidth.assign(p.numNodes(), 0);
  for (auto [k, result] : llvm::enumerate(loop.getResults())) {
    if (result.use_empty())
      continue;
    Value y = yield.getOperand(k);
    if (Operation *def = y.getDefiningOp(); def && index.count(def))
      p.exitWidth[index[def]] = std::max(p.exitWidth[index[def]],
                                         std::max(1u, widthOf(y.getType())));
  }
  llvm::SmallPtrSet<Value, 8> through;
  for (Operation *op : p.ops)
    op->walk([&](Operation *inner) {
      for (Value v : inner->getOperands())
        if (!loop->isAncestor(v.getParentRegion()->getParentOp()) &&
            through.insert(v).second)
          p.liveThrough += std::max(1u, widthOf(v.getType()));
    });

  // ResMII: for each resource, the total demand over its availability,
  // rounded up.
  for (unsigned r = 0; r != kNumResources; ++r) {
    unsigned avail = kResourceAvailability[r];
    if (avail && demandTotal[r])
      p.resMII = std::max<int64_t>(p.resMII,
                                   (demandTotal[r] + avail - 1) / avail);
  }

  // RecMII: the period PLC settles on with no floor.
  if (!p.ops.empty()) {
    ParametricLabelCorrecting g;
    p.addTo(g);
    auto result = g.solve(1);
    if (result == ParametricLabelCorrecting::Result::InfeasibleCircuit)
      return loop.emitError("the loop body has a dependence circuit with "
                            "no iteration distance: no period makes it "
                            "feasible");
    if (result != ParametricLabelCorrecting::Result::Solved)
      return loop.emitError("could not compute a resource-free schedule for "
                            "this loop body");
    p.recMII = g.getPeriod();
  }
  return p;
}

void ModuloProblem::addTo(ParametricLabelCorrecting &g) const {
  for (unsigned i = 0; i != numNodes() + 1; ++i)
    g.addNode();
  for (unsigned i = 0; i != numNodes(); ++i)
    g.addArc(0, i + 1, 0, 0);
  for (const ModuloArc &a : arcs)
    g.addArc(a.src + 1, a.dst + 1, a.theta, a.omega);
}

//===----------------------------------------------------------------------===//
// Acceptance.
//===----------------------------------------------------------------------===//

static int64_t rowOf(int64_t date, int64_t ii) {
  return ((date % ii) + ii) % ii;
}

std::optional<std::string>
mlir::lvx::checkDependences(const ModuloProblem &p, int64_t ii,
                            ArrayRef<int64_t> dates) {
  if (dates.size() != p.numNodes())
    return std::string("not one date per node");
  for (const ModuloArc &a : p.arcs)
    if (dates[a.dst] - dates[a.src] < a.theta - a.omega * ii)
      return ("arc " + Twine(a.src) + " -> " + Twine(a.dst) + " (theta " +
              Twine(a.theta) + ", omega " + Twine(a.omega) + ") violated")
          .str();
  return std::nullopt;
}

std::optional<std::string>
mlir::lvx::checkResources(const ModuloProblem &p, int64_t ii,
                          ArrayRef<int64_t> dates) {
  SmallVector<ResourceVector> rows(ii, ResourceVector{});
  for (unsigned i = 0; i != p.numNodes(); ++i)
    for (unsigned r = 0; r != kNumResources; ++r)
      rows[rowOf(dates[i], ii)][r] += p.demand[i][r];
  for (int64_t row = 0; row != ii; ++row)
    for (unsigned r = 0; r != kNumResources; ++r)
      if (rows[row][r] > kResourceAvailability[r])
        return (kResourceName[r] + " oversubscribed in row " + Twine(row))
            .str();
  return std::nullopt;
}

ModuloEngine::~ModuloEngine() = default;

std::optional<ModuloSchedule>
mlir::lvx::scheduleLoop(const ModuloProblem &p, ModuloEngine &engine,
                        unsigned maxRegisters, std::string &why,
                        std::optional<int64_t> lastII) {
  // THE LADDER, AND IT IS ALL THE DRIVER DOES. Whatever search the engine
  // does at one interval is behind `scheduleAtII`; acceptance is the
  // framework's, so an engine's answer -- an external solver's included --
  // cannot reach the construction unverified. A wrong answer is a refusal,
  // never wrong code.
  int64_t first = p.lower();
  LLVM_DEBUG(llvm::dbgs() << "lvx-modulo-schedule: " << engine.name() << ": "
                          << p.ops.size() << " operations"
                          << (p.induction ? " and the induction, " : ", ")
                          << p.arcs.size()
                          << " arcs, RecMII " << p.recMII << ", ResMII "
                          << p.resMII << "\n");
  int64_t last = lastII ? *lastII : first + kMaxPeriodRaise;
  for (int64_t ii = first; ii <= last; ++ii) {
    ModuloSchedule s;
    s.ii = ii;
    std::string refusal;
    auto refuse = [&](const Twine &reason) {
      why = (engine.name() + " at II = " + Twine(ii) + ": " + reason).str();
      LLVM_DEBUG(llvm::dbgs() << "lvx-modulo-schedule: " << why << "\n");
    };
    if (!engine.scheduleAtII(ii, s.dates, refusal)) {
      refuse(refusal);
      continue;
    }
    if (s.dates.size() != p.numNodes()) {
      refuse("not one date per node");
      continue;
    }
    // The operations' dates from zero, which is what the construction reads
    // stages from. The induction has no operation, and its date only says
    // which row its increment was charged to.
    int64_t lo = s.dates.front();
    for (unsigned i = 0; i != p.ops.size(); ++i)
      lo = std::min(lo, s.dates[i]);
    int64_t maxStage = 0;
    for (auto [i, d] : llvm::enumerate(s.dates)) {
      d -= lo;
      if (i < p.ops.size())
        maxStage = std::max(maxStage, d / ii);
    }
    if (auto bad = checkDependences(p, ii, s.dates)) {
      refuse(*bad);
      continue;
    }
    if (engine.honoursResources())
      if (auto bad = checkResources(p, ii, s.dates)) {
        refuse(*bad);
        continue;
      }
    // The drop rule, checked rather than assumed: a backward memory arc left
    // out at distance `droppedSafelen` is absent from this schedule only if
    // no two iterations that far apart overlap. Counted on the span with the
    // last write's latency, as GCC's `nstageslat`: a correctness gate is not
    // loosened by where a makespan is measured to.
    if (p.droppedSafelen) {
      int64_t span = 0;
      for (unsigned i = 0; i != p.ops.size(); ++i)
        span = std::max(span, s.dates[i] + p.write[i]);
      int64_t inFlight = std::max(maxStage + 1, (span + ii - 1) / ii);
      if (*p.droppedSafelen < inFlight) {
        refuse("safelen " + Twine(*p.droppedSafelen) + " below the " +
               Twine(inFlight) + " iterations in flight");
        continue;
      }
    }
    // One stage: nothing crosses the back edge, and nothing to build.
    if (maxStage == 0)
      return s;
    if (!pipelineAllocates(p.loop, ArrayRef(s.dates).take_front(p.ops.size()),
                           ii, maxRegisters)) {
      refuse("the pipeline does not allocate as well as the loop");
      continue;
    }
    LLVM_DEBUG(if (ii != first) llvm::dbgs()
               << "lvx-modulo-schedule: " << engine.name()
               << " period raised from " << first << " to " << ii << "\n");
    s.pipelined = true;
    s.fitsResources = engine.honoursResources();
    return s;
  }
  return std::nullopt;
}

void mlir::lvx::annotateSchedule(const ModuloProblem &p,
                                 const ModuloSchedule &s) {
  OpBuilder b(p.loop);
  for (unsigned i = 0; i != p.ops.size(); ++i)
    p.ops[i]->setAttr(kDateAttr, b.getI64IntegerAttr(s.dates[i]));
  p.loop->setAttr(kIIAttr, b.getI64IntegerAttr(s.ii));
  if (s.fitsResources)
    p.loop->setAttr(kKeepDatesAttr, b.getUnitAttr());
}

//===----------------------------------------------------------------------===//
// The pass.
//===----------------------------------------------------------------------===//

/// What unrolling the body u times would give, as a lower bound per original
/// iteration: max(RecMII_u, ResMII_u) / u. The u-unrolled graph is built, not
/// estimated: copies 0..u-1 of each operation, an arc (s, d, theta, omega)
/// from copy k going to copy (k + omega) mod u at distance (k + omega) div u,
/// and ONE induction for the unrolled body -- its increment and its demand
/// are paid once per u iterations, every copy reading it at distance one.
/// Measurement only (-debug-only=lvx-unroll-bound): nothing unrolls yet.
static void traceUnrollBounds(const ModuloProblem &p,
                              std::optional<int64_t> chosen) {
  unsigned n = p.ops.size();
  unsigned iv = n; // the induction's node, when there is one
  auto line = [&](unsigned u, int64_t &rec, int64_t &res) {
    ParametricLabelCorrecting g;
    unsigned nodes = n * u + (p.induction ? 1 : 0);
    for (unsigned i = 0; i != nodes + 1; ++i)
      g.addNode();
    for (unsigned i = 0; i != nodes; ++i)
      g.addArc(0, i + 1, 0, 0);
    auto node = [&](unsigned op, unsigned k) {
      return op == iv ? n * u : k * n + op;
    };
    for (const ModuloArc &a : p.arcs) {
      if (a.src == iv && a.dst == iv) {
        g.addArc(node(iv, 0) + 1, node(iv, 0) + 1, a.theta, 1);
        continue;
      }
      for (unsigned k = 0; k != u; ++k) {
        if (a.src == iv) {
          g.addArc(node(iv, 0) + 1, node(a.dst, k) + 1, a.theta, 1);
          continue;
        }
        int64_t to = k + a.omega;
        if (a.dst == iv) {
          g.addArc(node(a.src, k) + 1, node(iv, 0) + 1, a.theta,
                   to >= int64_t(u) ? 1 : 0);
          continue;
        }
        g.addArc(node(a.src, k) + 1, node(a.dst, to % u) + 1, a.theta,
                 to / u);
      }
    }
    rec = g.solve(1) == ParametricLabelCorrecting::Result::Solved
              ? g.getPeriod()
              : -1;
    res = 0;
    for (unsigned r = 0; r != kNumResources; ++r) {
      int64_t d = 0;
      for (unsigned i = 0; i != p.numNodes(); ++i)
        d += int64_t(p.demand[i][r]) * (i == iv ? 1 : u);
      if (kResourceAvailability[r] && d)
        res = std::max<int64_t>(res, (d + kResourceAvailability[r] - 1) /
                                         kResourceAvailability[r]);
    }
  };
  llvm::dbgs() << "lvx-unroll-bound: " << lvx_scf::ForOp(p.loop).getLoc() << " ops " << n
               << (p.induction ? "+iv" : "") << " demand";
  for (unsigned r = 0; r != kNumResources; ++r) {
    unsigned d = 0;
    for (const ResourceVector &v : p.demand)
      d += v[r];
    if (d)
      llvm::dbgs() << " " << kResourceName[r] << "=" << d << "/"
                   << kResourceAvailability[r];
  }
  llvm::dbgs() << " chosenII " << (chosen ? Twine(*chosen) : Twine("none"));
  for (unsigned u : {1u, 2u, 4u}) {
    int64_t rec, res;
    line(u, rec, res);
    llvm::dbgs() << llvm::format(" | u=%u rec %lld res %lld -> %.2f", u, rec, res,
                           double(std::max(rec, res)) / u);
  }
  llvm::dbgs() << "\n";
}

LogicalResult mlir::lvx::moduloScheduleFunction(lvx_func::FuncOp func,
                                                const ModuloDriverOptions &o) {
  // The copies a tie needs are instructions the stages must place, so they
  // are made now rather than at allocation.
  legalizeTiedOperands(func);
  SmallVector<lvx_scf::ForOp> loops;
  func.walk([&](lvx_scf::ForOp loop) {
    if (isInnermostLoop(loop))
      loops.push_back(loop);
  });

  // One loop's schedule, from the engine asked for, and DSP if that fails.
  auto attempt = [&](lvx_scf::ForOp loop, FailureOr<ModuloProblem> &p,
                     std::optional<ModuloSchedule> &s, std::string &why,
                     std::optional<int64_t> lastII =
                         std::nullopt) -> LogicalResult {
    p = ModuloProblem::build(loop, o.addressAnalysis);
    if (failed(p))
      return failure();
    std::unique_ptr<ModuloEngine> engine =
        o.engine == "rcms" ? createRCMSEngine(*p, o.rcms) : createDSPEngine(*p);
    s = scheduleLoop(*p, *engine, o.maxRegisters, why, lastII);

    // DSP is what runs when the solver fails: it needs nothing outside the
    // compiler, so it is the incumbent an RCMS answer has to replace.
    if (!s && o.engine == "rcms" && o.fallback) {
      std::unique_ptr<ModuloEngine> dsp = createDSPEngine(*p);
      std::string dspWhy;
      s = scheduleLoop(*p, *dsp, o.maxRegisters, dspWhy, lastII);
      loop.emitRemark("rcms found no schedule (")
          << why << "); " << (s ? "dsp's is taken" : "nor did dsp");
      if (!s)
        why = dspWhy;
    }
    return success();
  };

  for (lvx_scf::ForOp loop : loops) {
    if (loop.getBody()->without_terminator().empty() ||
        loop->hasAttr(kUnrollRemainderAttr))
      continue;
    FailureOr<ModuloProblem> p = failure();
    std::optional<ModuloSchedule> s;
    std::string why;
    if (failed(attempt(loop, p, s, why)))
      return failure();

    // -lvx-coalesce merged accesses because they lowered the bound, but the
    // merged halves are tuples the allocator must place whole, and a
    // pipeline's in-flight iterations can make them unallocatable (spilling
    // a coalesced group is not implemented). Short of the bound, try the
    // loop with its merges split back, and keep the lower period -- the
    // merged form on a tie.
    if (hasCoalesced(*loop.getBody()) && (!s || s->ii > p->lower())) {
      OpBuilder b(loop);
      auto split = cast<lvx_scf::ForOp>(b.clone(*loop));
      FailureOr<ModuloProblem> sp = failure();
      std::optional<ModuloSchedule> ss;
      std::string splitWhy;
      if (splitCoalesced(*split.getBody()) &&
          succeeded(attempt(split, sp, ss, splitWhy)) && ss &&
          (!s || ss->ii < s->ii)) {
        loop.emitRemark("coalesced accesses split: period ")
            << ss->ii << " against "
            << (s ? Twine(s->ii).str() : std::string("none"))
            << " merged";
        loop.replaceAllUsesWith(split.getResults());
        loop.erase();
        loop = split;
        p = std::move(sp);
        s = ss;
        why = splitWhy;
      } else {
        split.erase();
      }
    }
    // INDUCTIVE RELAXATION, never at a cost. Its contribution is register
    // pressure; the schedule it allows is kept only if it is no slower --
    // no more period, so no longer trip, and no more stages times period,
    // so no longer fill and drain -- than the plain one, which it is tried
    // against at that period at most. A loop with no plain schedule is the case it exists
    // for, and gets the whole ladder.
    if (o.inductiveRelaxation && (!s || s->pipelined) &&
        !relaxableAddressChains(loop).empty()) {
      auto stages = [&](const ModuloProblem &q, const ModuloSchedule &t) {
        int64_t last = 0;
        for (unsigned i = 0; i != q.ops.size(); ++i)
          last = std::max(last, t.dates[i]);
        return last / t.ii + 1;
      };
      loop->setAttr(kRelaxAttr, UnitAttr::get(loop.getContext()));
      FailureOr<ModuloProblem> rp = failure();
      std::optional<ModuloSchedule> rs;
      std::string relaxWhy;
      bool better =
          succeeded(attempt(loop, rp, rs, relaxWhy,
                            s ? std::optional<int64_t>(s->ii) : std::nullopt)) &&
          rs && rs->pipelined &&
          (!s || (rs->ii <= s->ii &&
                  stages(*rp, *rs) * rs->ii <= stages(*p, *s) * s->ii));
      LLVM_DEBUG(llvm::dbgs()
                 << "lvx-modulo-schedule: relaxed "
                 << (rs ? Twine(rs->ii).str() : std::string("none"))
                 << " against plain "
                 << (s ? Twine(s->ii).str() : std::string("none")) << ": "
                 << (better ? "relaxed" : "plain") << "\n");
      if (better) {
        p = std::move(rp);
        s = rs;
      } else {
        loop->removeAttr(kRelaxAttr);
      }
    }
    DEBUG_WITH_TYPE("lvx-unroll-bound",
                    traceUnrollBounds(*p, s ? std::optional<int64_t>(s->ii)
                                            : std::nullopt));

    if (!s) {
      loop.emitRemark("not software-pipelined: no period from ")
          << p->lower() << " to " << p->lower() + kMaxPeriodRaise
          << " is accepted; the last refusal: " << why;
      continue;
    }
    if (!s->pipelined)
      continue;
    s->fitsResources &= o.keepDates;
    annotateSchedule(*p, *s);
    if (o.annotatePeriod)
      loop->setAttr("lvx.period", OpBuilder(loop).getI64IntegerAttr(s->ii));
  }
  return success();
}

namespace {

struct LVXModuloSchedulePass
    : public lvx::impl::LVXModuloSchedulePassBase<LVXModuloSchedulePass> {
  using LVXModuloSchedulePassBase::LVXModuloSchedulePassBase;

  void runOnOperation() override {
    ModuloDriverOptions o;
    o.engine = engine;
    if (o.engine != "dsp" && o.engine != "rcms") {
      getOperation().emitError("lvx-modulo-schedule: unknown engine '")
          << o.engine << "'; expected dsp or rcms";
      return signalPassFailure();
    }
    o.maxRegisters = maxRegisters;
    o.annotatePeriod = annotatePeriod;
    o.fallback = fallback;
    o.keepDates = keepDates;
    o.addressAnalysis = addressAnalysis;
    o.inductiveRelaxation = inductiveRelaxation;
    o.rcms.solver = rcmsSolver;
    o.rcms.seconds = rcmsSeconds;
    o.rcms.dir = rcmsDir;
    o.rcms.margin = rcmsMargin;
    o.rcms.objective = rcmsObjective;
    if (rcmsDeps != "aggregated" && rcmsDeps != "disaggregated") {
      getOperation().emitError("lvx-modulo-schedule: unknown rcms-deps '")
          << rcmsDeps << "'; expected aggregated or disaggregated";
      return signalPassFailure();
    }
    o.rcms.aggregated = rcmsDeps == "aggregated";
    if (rcmsObjective > 4) {
      getOperation().emitError("lvx-modulo-schedule: rcms-objective ")
          << rcmsObjective << " is not 0 to 4";
      return signalPassFailure();
    }
    o.rcms.registers = maxRegisters;
    if (rcmsMaxPressure == "pool") {
      o.rcms.pool = true;
    } else if (!rcmsMaxPressure.empty()) {
      unsigned bound;
      if (StringRef(rcmsMaxPressure).getAsInteger(10, bound)) {
        getOperation().emitError("lvx-modulo-schedule: rcms-max-pressure '")
            << rcmsMaxPressure << "' is neither a number nor pool";
        return signalPassFailure();
      }
      o.rcms.maxPressure = bound;
    }
    if (failed(moduloScheduleFunction(getOperation(), o)))
      signalPassFailure();
  }
};

} // namespace
