//===- Pipeline.cpp - Software pipeline an lvx_scf.for --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Builds the software pipeline a modulo schedule describes. The input is the
// schedule and nothing else -- an issue date per body operation (`lvx.date`)
// and the initiation interval on the loop (`lvx.ii`) -- and everything else is
// derived here: the stages, the unrolling the lifetimes force, and the code.
// See lvx-mlir/docs/SoftwarePipelining.md and
// lvx-csw/docs/mlir-pipeliner-design.md §1 and §1b.
//
// The construction is [PaCT97]'s, as LVX GCC implements it
// (`lvx_cms_build_plan`, `lvx_cms_emit_pipeline`):
//
//  - THE MASTER SCHEDULE. Instance (op, l) issues at date(op) + l * II, and
//    the instances are walked in (date, iteration, body position) order. That
//    order is the whole of what keeps memory right: the schedule satisfied the
//    memory arcs, and the walk issues in schedule order. Nothing else may
//    reorder a section.
//
//  - THE LOOPBACK is a task of its own. `lvx_scf.for` has no branch, so it is
//    a virtual one, after every operation of the body in position and at
//    phase 0 in date: iteration l's test that iteration l+1 runs. A counted
//    loop knows its count, so the test can be that early, and then every
//    instance the walk reaches before an exit belongs to an iteration that
//    really runs -- nothing is speculated and nothing has to be discarded.
//
//  - THE KERNEL is the `kunroll * II` cycles ending at ITER_SLOT, the first
//    loopback instance late enough that every operation has `kunroll`
//    instances in the window. Its `kunroll - 1` other loopback instances are
//    exits, and so are the prologue's.
//
//  - THE DRAINS. Exiting at iteration L runs, of iterations 0..L, every
//    instance the walk has not reached yet. With constant bounds the exit
//    taken is known here, so only that one drain is emitted: the prologue, a
//    kernel loop of whole trips, the leading part of one more trip up to the
//    exit instance, and the drain. A trip count shorter than the pipeline
//    exits from the prologue, which needs no guard.
//
//  - A RUN-TIME TRIP COUNT is GCC's arrangement exactly (ROUNDING DOWN in
//    `lvx_cms_emit_pipeline`, cms-foundations.md §7tricies.62), in one
//    `lvx_scf.loop` whose breaks are the exits. With M the count, K the
//    unrolling and L0 the loopbacks the prologue holds:
//
//      a test that M is zero, then the prologue, each of its loopback
//      instances l an exit when M == l + 1, to that exit's drain;
//      T = (M - 1 - L0) >> log2 K whole trips of the kernel, which has no
//      exit, so it stays one block and LOOPDO repeats it for nothing;
//      the remainder copy, one more trip in straight line, whose loopback
//      instance j < K - 1 exits when J = (M - 1 - L0) & (K - 1) is j;
//      its closing instance dropped, falling into the main drain.
//
//    The remainder runs 1 to K iterations, never 0, and T may be 0, which
//    LOOPDO skips. At K = 1 there is no remainder copy: the kernel runs
//    M - L0 trips and its own closing instance is the main exit -- unless
//    the body has a loop-tail mask, when K = 1 takes the arrangement above
//    (M - 1 - L0 trips, a remainder copy of one iteration) so that the
//    kernel never runs the last iteration and can drop the mask.
//
//    Rounding up instead -- ceil(M / K) trips with the counted exits inside
//    the kernel -- is legal here, since nothing downstream has to recognise
//    the hardware loop (mlir-pipeliner-design.md §6d), and it would save the
//    remainder copy. It is not taken because the exits would cut the kernel
//    into K blocks, and the bundler schedules a block at a time.

// In SSA the renaming GCC's construction has to do over hard registers is the
// allocator's ordinary job: every instance defines a fresh value, and a value
// crossing the kernel's back edge is an `iter_arg` yielded a fresh instance,
// never another `iter_arg`. `kunroll` is what makes that coalescable: the
// fewest copies, rounded up to a power of two, for which every read of a
// value comes before, in walk order, the instance `kunroll` iterations later
// that reuses its register.
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"
#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"
#include "mlir/Dialect/LVX/IR/LVX.h"
#include "mlir/Dialect/LVX/IR/LVXLatency.h"
#include "mlir/Dialect/LVX/IR/LVXTiedOperands.h"
#include "mlir/Dialect/LVX/Transforms/Passes.h"
#include "mlir/Dialect/LVX/Transforms/ModuloScheduling.h"
#include "mlir/Dialect/LVX/Transforms/Pipeline.h"
#include "mlir/Dialect/LVX/Transforms/RegisterAllocation.h"
#include "mlir/Dialect/LVXFunc/IR/LVXFunc.h"
#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"

#include <functional>
#include <limits>
#include <tuple>

#define DEBUG_TYPE "lvx-pipeline"

namespace mlir {
namespace lvx {
#define GEN_PASS_DEF_LVXPIPELINEPASS
#include "mlir/Dialect/LVX/Transforms/Passes.h.inc"
} // namespace lvx
} // namespace mlir

using namespace mlir;
using namespace mlir::lvx;

void mlir::lvx::forEachRead(
    Operation *op, function_ref<void(Value, Operation *, unsigned)> fn) {
  if (auto guarded = dyn_cast<GuardedOp>(op)) {
    fn(guarded.getCondition(), op, 0);
    Operation *insn = guarded.guardedOp();
    for (auto [k, operand] : llvm::enumerate(insn->getOperands()))
      fn(operand, insn, k);
    return;
  }
  for (auto [k, operand] : llvm::enumerate(op->getOperands()))
    fn(operand, op, k);
}

SmallVector<Value> mlir::lvx::readsOf(Operation *op) {
  SmallVector<Value> reads;
  forEachRead(op, [&](Value v, Operation *, unsigned) {
    if (!llvm::is_contained(reads, v))
      reads.push_back(v);
  });
  return reads;
}

namespace {

/// The schedule `-lvx-decomposed-pipeline` writes: a date per operation and
/// the initiation interval on the loop.
constexpr llvm::StringLiteral kDateAttr = "lvx.date";
constexpr llvm::StringLiteral kIIAttr = "lvx.ii";
/// A bare stage per operation, for hand-written tests: read as a date at an
/// initiation interval of one, which keeps the stages and orders a section the
/// way stage-then-body order would.
constexpr llvm::StringLiteral kStageAttr = "lvx.stage";

/// Whether `loop` is innermost. Modulo scheduling is for innermost loops --
/// an outer loop's "operations" include the inner loop, whose cost is a trip
/// count, not a latency.
static bool isInnermost(lvx_scf::ForOp loop) {
  WalkResult r = loop.getBody()->walk([&](lvx_scf::ForOp inner) {
    return inner == loop ? WalkResult::advance() : WalkResult::interrupt();
  });
  return !r.wasInterrupted();
}

/// Constant-bounded loop arithmetic. The pass requires constant bounds, so the
/// trip count, the exit taken and every peeled induction value are known.
struct Bounds {
  int64_t lb = 0, ub = 0, step = 1;
  int64_t tripCount() const {
    if (step <= 0 || ub <= lb)
      return 0;
    return (ub - lb + step - 1) / step;
  }
  int64_t ivAt(int64_t iteration) const { return lb + iteration * step; }
};

static std::optional<int64_t> constantOf(Value v) {
  auto li = v.getDefiningOp<LiOp>();
  if (!li)
    return std::nullopt;
  if (auto i = dyn_cast<IntegerAttr>(li.getValue()))
    return i.getValue().getSExtValue();
  return std::nullopt;
}

/// Whether `a` and `b` are the same bound: one value, or equal constants.
static bool sameBound(Value a, Value b) {
  if (a == b)
    return true;
  std::optional<int64_t> x = constantOf(a), y = constantOf(b);
  return x && y && *x == *y;
}

} // namespace

/// Whether `mask` is the loop tail's, possibly widened to bytes by an
/// `extb*d`, at a lane count no wider than the step. Two shapes are:
///
///   - `taild(iv, ub)`, lane `i` set iff `iv + i < ub` -- what `-lvx-combine`
///     folds the second to when it can prove both operands non-negative;
///   - `taild(0, max(ub - iv, 0))`, lane `i` set iff `i < ub - iv` -- what is
///     left when it cannot, as for a run-time bound that is an argument.
///
/// Either way, on an iteration that is not the last -- `iv + step <= ub` --
/// every lane is set, and the access it masks is the plain one. Anything else
/// stays masked: a mask computed from data, a bound that is not the loop's,
/// or a lane count past the step, whose high lanes reach into the next
/// iteration and may be off on any of them.
bool mlir::lvx::isLoopTailMask(Value mask, lvx_scf::ForOp loop,
                                int64_t step) {
  if (Operation *def = mask.getDefiningOp();
      def && isa<Extb2dOp, Extb4dOp, Extb8dOp>(def))
    mask = def->getOperand(0);
  auto tail = mask.getDefiningOp<TaildOp>();
  if (!tail)
    return false;
  int64_t lanes = int64_t(1) << static_cast<unsigned>(tail.getLanecount());
  if (step <= 0 || lanes > step)
    return false;
  Value iv = loop.getInductionVar(), ub = loop.getUpperBound();
  if (tail.getLhs() == iv)
    return sameBound(tail.getRhs(), ub);
  std::optional<int64_t> base = constantOf(tail.getLhs());
  auto clamp = tail.getRhs().getDefiningOp<MaxdImmOp>();
  if (!base || *base != 0 || !clamp)
    return false;
  auto floor = dyn_cast_or_null<IntegerAttr>(clamp.getSigned10());
  auto sub = clamp.getOperand().getDefiningOp<SbfdOp>();
  // `sbfd(iv, ub)` is ub - iv: sbf subtracts its first source.
  return floor && floor.getValue().isZero() && sub && sub.getLhs() == iv &&
         sameBound(sub.getRhs(), ub);
}

namespace {

/// The mask of a masked access, the condition of a guard, or null.
static Value maskOf(Operation *op) {
  if (auto ml = dyn_cast<MaskedLoadOp>(op))
    return ml.getMask();
  if (auto ms = dyn_cast<MaskedStoreOp>(op))
    return ms.getMask();
  if (auto guarded = dyn_cast<GuardedOp>(op))
    if (guarded.getExecpred() == BcuCond::dgtz)
      return guarded.getCondition();
  return Value();
}

/// Whether `op`'s mask (`maskOf`) is the loop tail's: a `taild` on a masked
/// access, a tail guard on a guarded one.
static bool isTailMasked(Operation *op, lvx_scf::ForOp loop, int64_t step) {
  Value mask = maskOf(op);
  if (!mask)
    return false;
  // A guard says it is the tail's (`kTailGuardAttr`): its condition tests
  // the bound before unrolling, which no pattern here can relate to the
  // loop's own.
  if (isa<GuardedOp>(op))
    return op->hasAttr(kTailGuardAttr);
  // Likewise an unrolled copy's mask (`kTailMaskAttr`), at its own offset.
  return op->hasAttr(kTailMaskAttr) || isLoopTailMask(mask, loop, step);
}

static std::optional<Bounds> boundsOf(lvx_scf::ForOp loop) {
  auto lb = constantOf(loop.getLowerBound());
  auto ub = constantOf(loop.getUpperBound());
  auto st = constantOf(loop.getStep());
  if (!lb || !ub || !st)
    return std::nullopt;
  return Bounds{*lb, *ub, *st};
}

/// One instance of the master schedule. `op` indexes the body, and the body's
/// size is the loopback.
struct Slot {
  unsigned op;
  int64_t iter;
  int64_t date;
  auto key() const { return std::make_tuple(date, iter, op); }
  bool operator<(const Slot &o) const { return key() < o.key(); }
};

/// What an operand of a body operation reads: a body result `iterations`
/// back, the induction value, or something defined outside the loop.
struct Read {
  enum Kind { Body, Induction, External } kind;
  Value value;          // the body result, for `Body`
  unsigned distance;    // iterations back: 1 through an iter_arg
};

class PipelineBuilder {
public:
  PipelineBuilder(lvx_scf::ForOp loop, ArrayRef<int64_t> dates, int64_t ii,
                  std::optional<Bounds> bounds, int64_t step, bool keepDates,
                  bool unmaskTail, bool relax)
      : loop(loop), dates(dates), ii(ii), bounds(bounds), step(step),
        keepDates(keepDates), unmaskTail(unmaskTail),
        yield(cast<lvx_scf::YieldOp>(loop.getBody()->getTerminator())) {
    for (Operation &op : loop.getBody()->without_terminator()) {
      index[&op] = ops.size();
      ops.push_back(&op);
    }
    // The chains the scheduler orders nothing after (ModuloProblem::build):
    // their links may be dated after a reader, so they are recomputed where
    // read rather than carried.
    remat = tailMaskChains(*loop.getBody());
    if (relax)
      for (Operation *op : relaxableAddressChains(loop))
        remat.insert(op);
    for (int64_t d : dates)
      maxDate = std::max(maxDate, d);
    numStages = maxDate / ii + 1;
  }

  unsigned getNumStages() const { return numStages; }
  unsigned getUnroll() const { return unroll; }
  /// The kernel loop `emit` built, if any.
  lvx_scf::ForOp getKernel() const { return kernelLoop; }

  /// Everything that can refuse, before anything is changed.
  LogicalResult plan();
  /// Rewrites the loop. Only after `plan` succeeded.
  LogicalResult emit();

  static constexpr unsigned kMaxUnroll = 16;

private:
  unsigned loopback() const { return ops.size(); }
  int64_t dateOf(unsigned op, int64_t iter) const {
    return (op == loopback() ? 0 : dates[op]) + iter * ii;
  }
  Slot slot(unsigned op, int64_t iter) const {
    return {op, iter, dateOf(op, iter)};
  }

  Read readOf(Value operand);
  LogicalResult computeUnroll();

  // Straight-line code: the value of `operand` as read by an instance of
  // iteration `iter` of the current section.
  Value straight(OpBuilder &b, Value operand, int64_t iter);
  Value producedAt(Value v, int64_t iter);
  void emitStraight(OpBuilder &b, const Slot &s);
  Value inductionAt(OpBuilder &b, int64_t iter);

  /// The kernel loop over the window, from `lb` to `ub` by `st`. Its inits
  /// are read from the current section, which must be the prologue's.
  FailureOr<lvx_scf::ForOp> buildKernel(OpBuilder &b, Value lb, Value ub,
                                        Value st);
  void dateKernel(lvx_scf::ForOp kernel);
  Operation *cloneUnmasked(OpBuilder &b, Operation *op, IRMapping &map);
  Operation *cloneUnmaskedAccess(OpBuilder &b, Operation *op, IRMapping &map);
  /// Starts the section after the kernel: only what the kernel carried out of
  /// its last trip, in that trip's window iterations, is readable.
  void afterKernel(lvx_scf::ForOp kernel);
  /// What is in flight when iteration `exitIter`'s loopback exits: every
  /// instance of an iteration up to it that the walk has not reached yet.
  void emitDrain(OpBuilder &b, int64_t exitIter);
  /// A counted exit: when `test` passes `cond`, the drain of `exitIter` runs
  /// and the pipeline is left, through `token`, with that iteration's yielded
  /// values.
  void emitExit(OpBuilder &b, Value token, BcuCond cond, Value test,
                int64_t exitIter);

  LogicalResult emitConstant();
  LogicalResult emitRuntime();

  lvx_scf::ForOp loop;
  lvx_scf::ForOp kernelLoop;
  ArrayRef<int64_t> dates;
  int64_t ii;
  std::optional<Bounds> bounds; // when constant
  int64_t step;
  /// Whether the kernel copies carry their dates on to `-lvx-schedule`.
  bool keepDates;
  /// Whether the kernel may drop the loop-tail mask (`unmasked`).
  bool unmaskTail;
  lvx_scf::YieldOp yield;

  SmallVector<Operation *> ops;
  DenseMap<Operation *, unsigned> index;
  int64_t maxDate = 0;
  unsigned numStages = 1;
  unsigned unroll = 1;

  // The plan.
  int64_t iterIteration = 0; // ITER_SLOT is the loopback of this iteration
  int64_t kernelFirst = 0;   // first date of the kernel window
  SmallVector<Slot> prologue, window;
  int64_t exitIter = 0;      // the iteration whose loopback exits
  int64_t kernelTrips = 0;   // whole trips of the kernel loop
  bool partial = false;      // a leading part of one more trip follows them
  /// A run-time count at kunroll 1 with a tail mask: one iteration is peeled
  /// into a remainder copy, as at K >= 2, so the kernel never runs the last.
  bool peelOne = false;
  int64_t partialExit = 0;   // its exit, as a window iteration
  /// Window instances whose value outlives the trip: the iter_args.
  SmallVector<std::pair<Value, int64_t>> carried;
  /// The body's masked accesses the kernel issues unmasked: their mask is
  /// the loop tail's (`isLoopTailMask`), and no kernel instance is of the
  /// last iteration, so it is all ones on every trip.
  SmallPtrSet<Operation *, 4> unmasked;
  /// Window instances of a tail mask read after the window only by accesses
  /// in `unmasked`, and so not carried. After the kernel, `fromKernel` holds
  /// them keyed as `produced` would: a reader finding its mask there is of an
  /// iteration the kernel began, and is issued unmasked.
  SmallVector<std::pair<Value, int64_t>> kernelMasks;
  DenseSet<std::pair<Value, int64_t>> fromKernel;
  /// The tail masks' chains: pure operations computing an unmasked access's
  /// mask from the induction variable and loop invariants alone, whose every
  /// reader is another link or that mask operand. The kernel neither carries
  /// nor -- its accesses unmasked -- computes them, and a straight-line
  /// section needing one recomputes it for its iteration.
  SmallPtrSet<Operation *, 8> maskChain;
  /// The chains recomputed wherever they are read, in the kernel too: the
  /// tail-tagged accesses' masks and, under inductive relaxation, the
  /// addresses of the induction. The scheduler dates them freely, so a link
  /// may come after its reader.
  SmallPtrSet<Operation *, 8> remat;
  bool isRemat(Operation *op) const {
    return op && (maskChain.contains(op) || remat.contains(op));
  }

  /// (value, section iteration) -> the instance's result, in straight-line
  /// code and for what the kernel loop leaves behind.
  DenseMap<std::pair<Value, int64_t>, Value> produced;
  bool failedResolve = false;

  // The current section. Iteration `it` has induction value
  // `ivBase + (it + ivShift) * step`, or the constant `bounds->ivAt(it)` when
  // `ivBase` is null; an iteration before 0 reads `incoming`, if allowed.
  Value ivBase;
  int64_t ivShift = 0;
  DenseMap<int64_t, Value> ivCache;
  SmallVector<Value> incoming;
  bool allowIncoming = true;
};

Read PipelineBuilder::readOf(Value operand) {
  if (operand == loop.getInductionVar())
    return {Read::Induction, Value(), 0};
  if (auto arg = dyn_cast<BlockArgument>(operand)) {
    if (arg.getOwner() != loop.getBody())
      return {Read::External, operand, 0};
    Value y = yield.getOperand(arg.getArgNumber() - 1);
    // `plan` refused any yield that is not a body result.
    return {Read::Body, y, 1};
  }
  Operation *def = operand.getDefiningOp();
  if (!def || !index.count(def))
    return {Read::External, operand, 0};
  return {Read::Body, operand, 0};
}

/// The fewest names every value needs, as the least `kunroll` for which each
/// read of instance (d, 0) comes, in walk order, before (d, kunroll) -- the
/// instance that will reuse its register once the kernel's iter_args are
/// coalesced with what is yielded into them. A read by (d, kunroll) itself is
/// the accumulator reading its previous value, and is in time.
///
/// A tie stretches the requirement: the tying op's result shares its operand's
/// register, so the result's readers are the operand's readers too. A tie whose
/// result is the value again is the recurrence itself, one register by the
/// ISA, and adds nothing (SoftwarePipelining.md §8, 0b).
LogicalResult PipelineBuilder::computeUnroll() {
  // Readers of each body value, with the iteration they read it in.
  DenseMap<Value, SmallVector<std::tuple<unsigned, unsigned, unsigned>>>
      readers; // value -> (reader op, operand, distance)
  // A guarded instruction's reads count too (`forEachRead`). It has no result,
  // so it ties nothing: its reads are recorded with no operand to match.
  constexpr unsigned kUntied = ~0u;
  for (auto [r, op] : llvm::enumerate(ops))
    forEachRead(op, [&](Value v, Operation *reader, unsigned k) {
      Read rd = readOf(v);
      if (rd.kind == Read::Body)
        readers[rd.value].push_back({static_cast<unsigned>(r),
                                     reader == op ? k : kUntied,
                                     rd.distance});
    });

  unsigned need = 1;
  for (auto [d, op] : llvm::enumerate(ops))
    for (Value root : remat.contains(op) ? ValueRange() : op->getResults()) {
      SmallVector<Slot> reads;
      SmallPtrSet<Value, 4> visited;
      std::function<void(Value, int64_t)> reach = [&](Value v, int64_t base) {
        for (auto [r, operand, distance] : readers.lookup(v)) {
          int64_t iter = base + distance;
          reads.push_back(slot(r, iter));
          for (TiedOperand tie :
               tiedOperandsOf(ops[r]->getName().stripDialect())) {
            if (tie.operand != operand)
              continue;
            Value result = ops[r]->getResult(tie.result);
            if (result != root && visited.insert(result).second)
              reach(result, iter);
          }
        }
      };
      reach(root, 0);
      unsigned k = 1;
      for (const Slot &rd : reads) {
        while (k <= kMaxUnroll) {
          Slot redefined = slot(d, k);
          if (rd < redefined || (rd.op == d && rd.iter == k))
            break;
          ++k;
        }
      }
      if (k > kMaxUnroll)
        return loop.emitError("a value of this loop stays alive across more "
                              "than ")
               << kMaxUnroll << " iterations of the schedule";
      need = std::max(need, k);
    }
  unroll = llvm::PowerOf2Ceil(need);
  if (unroll > kMaxUnroll)
    return loop.emitError("this schedule would unroll the kernel ")
           << unroll << " times; the limit is " << kMaxUnroll;
  return success();
}

LogicalResult PipelineBuilder::plan() {
  for (Value y : yield.getOperands()) {
    Operation *def = y.getDefiningOp();
    if (!def || !index.count(def))
      return loop.emitError("software pipelining needs every yielded value "
                            "to be computed in the body");
  }

  // Every read must come after what it reads, in walk order: that is what a
  // schedule is, and what lets each instance find its operands emitted.
  for (auto [r, op] : llvm::enumerate(ops))
    for (Value operand : readsOf(op)) {
      Read rd = readOf(operand);
      if (rd.kind != Read::Body)
        continue;
      if (isRemat(rd.value.getDefiningOp()))
        continue; // recomputed where read
      unsigned d = index.lookup(rd.value.getDefiningOp());
      if (!(slot(d, 0) < slot(r, rd.distance)))
        return loop.emitError("the schedule is not one: an operation issues "
                              "before a value it reads");
    }

  if (failed(computeUnroll()))
    return failure();

  // ITER_SLOT: the first loopback instance, past iteration 0, whose window of
  // `unroll * II` cycles reaches back far enough to hold `unroll` instances of
  // every operation -- every phase up to the latest must fit before it.
  int64_t adjusted = maxDate + (static_cast<int64_t>(unroll) - 1) * ii;
  iterIteration = std::max<int64_t>(1, (adjusted + ii - 1) / ii);
  int64_t iterDate = iterIteration * ii;
  kernelFirst = std::max<int64_t>(0, iterDate - unroll * ii + 1);

  SmallVector<Slot> walk;
  for (int64_t l = 0; l <= iterIteration; ++l)
    for (unsigned i = 0; i <= ops.size(); ++i)
      if (dateOf(i, l) <= iterDate)
        walk.push_back(slot(i, l));
  llvm::sort(walk);
  for (const Slot &s : walk)
    (s.date < kernelFirst ? prologue : window).push_back(s);

  // STEADYBAD, as GCC calls it: a kernel that holds an operation other than
  // `unroll` times is short of it on every trip, which is a wrong answer and
  // not a slow one.
  SmallVector<unsigned> per(ops.size() + 1, 0);
  for (const Slot &s : window)
    ++per[s.op];
  for (unsigned c : per)
    if (c != unroll)
      return loop.emitError("internal: the kernel window is not a steady "
                            "state");

  // The exit taken: the loopback of the last iteration, when it is known.
  // With a run-time count the pipeline always leaves by the main drain, after
  // whole trips, and the iterations short of that are peeled ahead of it.
  int64_t trips = bounds ? bounds->tripCount() : 0;
  if (!bounds)
    kernelTrips = 1; // at least one, under the guard
  exitIter = trips - 1;
  int64_t firstKernelExit = iterIteration - unroll + 1;
  if (bounds && trips > 0 && exitIter >= firstKernelExit) {
    int64_t x = exitIter - firstKernelExit;
    int64_t r = x / unroll, j = x % unroll;
    if (j == static_cast<int64_t>(unroll) - 1) {
      kernelTrips = r + 1;
    } else {
      kernelTrips = r;
      partial = true;
      partialExit = firstKernelExit + j;
    }
  }

  // THE KERNEL'S TAIL MASKS. Only the last iteration can be partial, and the
  // kernel's last trip holds instances of iterations up to its last loopback
  // and no further: an iteration's instances come after the loopback that
  // admits it. With a run-time count and K >= 2 that loopback is iteration
  // L0 + T*K - 1 <= M - 2, since T = (M - 1 - L0) >> log2 K leaves the
  // remainder copy 1 to K iterations. At K = 1 that is `peelOne`, below:
  // without it the kernel's last trip is the last iteration. With
  // constant bounds the last iteration the kernel holds is known, and so is
  // whether it is full -- it is the last one when no partial trip follows.
  //
  // The prologue, the remainder copy and every drain keep their masks: which
  // of them holds the last iteration is a run-time fact, and an all-ones
  // mask costs only a prefix.
  //
  // A constant count whose exit falls on the kernel's last loopback leaves
  // the last iteration in the kernel. When that iteration is partial and the
  // body has a tail mask, the last trip is peeled instead -- emitted as the
  // straight-line `partial` trip, masks and all -- so the trips left are of
  // full iterations: one window of code more, for no mask on any trip. A
  // kernel of one trip peels to none, and the pipeline is straight-line
  // code: a hardware loop counted to one is only its overhead.
  auto isTailMasked = [&](Operation *op) {
    return ::isTailMasked(op, loop, step);
  };
  auto lastIterFull = [&] {
    int64_t lastIter = firstKernelExit + kernelTrips * unroll - 1;
    return bounds->ivAt(lastIter) + step <= bounds->ub;
  };
  if (unmaskTail && bounds && kernelTrips >= 1 && !partial &&
      !lastIterFull() &&
      llvm::any_of(ops, isTailMasked)) {
    --kernelTrips;
    partial = true;
    partialExit = firstKernelExit + unroll - 1;
  }
  // A run-time count at kunroll 1 has no remainder copy, and its kernel's
  // last trip is the last iteration. With a tail mask in the body it gets
  // the K >= 2 arrangement at K = 1 instead: T = M - 1 - L0 trips and a
  // remainder copy of one iteration -- one window of code more, for a kernel
  // with no mask.
  if (unmaskTail && !bounds && unroll == 1 && llvm::any_of(ops, isTailMasked))
    peelOne = true;
  bool kernelFull = false;
  if (kernelTrips > 0)
    kernelFull = bounds ? lastIterFull() : unroll >= 2 || peelOne;
  if (kernelFull && unmaskTail)
    for (Operation *op : ops)
      if (isTailMasked(op))
        unmasked.insert(op);

  // The mask chains, from each unmasked access's mask back through pure
  // operations, then pruned to a fixed point: a link must read only the
  // induction variable, invariants or other links in its own iteration, and
  // be read only by links or as an unmasked access's mask.
  if (!unmasked.empty()) {
    SmallVector<Operation *> work;
    for (Operation *op : unmasked)
      if (Operation *def = maskOf(op).getDefiningOp(); def && index.count(def))
        work.push_back(def);
    while (!work.empty()) {
      Operation *op = work.pop_back_val();
      if (!isMemoryEffectFree(op) || !maskChain.insert(op).second)
        continue;
      for (Value operand : op->getOperands())
        if (Operation *def = operand.getDefiningOp(); def && index.count(def))
          work.push_back(def);
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (Operation *op : llvm::to_vector(maskChain)) {
        bool ok = llvm::all_of(op->getOperands(), [&](Value v) {
          Read rd = readOf(v);
          return rd.kind != Read::Body ||
                 (rd.distance == 0 &&
                  maskChain.contains(rd.value.getDefiningOp()));
        });
        for (Value res : op->getResults())
          for (OpOperand &use : res.getUses()) {
            Operation *user = use.getOwner();
            ok &= maskChain.contains(user) ||
                  (unmasked.contains(user) && maskOf(user) == res);
          }
        if (!ok) {
          maskChain.erase(op);
          changed = true;
        }
      }
    }
  }

  // The kernel's iter_args: window instances whose value is read after the
  // window ends -- by the next trip, or by the remainder or the drain after
  // the last one -- or that are the loop's result.
  if (kernelTrips > 0) {
    DenseMap<Value, SmallVector<std::pair<unsigned, unsigned>>> readers;
    for (auto [r, op] : llvm::enumerate(ops))
      for (Value operand : readsOf(op)) {
        Read rd = readOf(operand);
        if (rd.kind == Read::Body)
          readers[rd.value].push_back({static_cast<unsigned>(r), rd.distance});
      }
    DenseSet<Value> yielded(yield.getOperands().begin(),
                            yield.getOperands().end());
    for (const Slot &s : window) {
      if (s.op == loopback())
        continue;
      // A mask-chain link is recomputed where it is needed, never carried.
      bool link = isRemat(ops[s.op]);
      for (Value v : ops[s.op]->getResults()) {
        bool live = yielded.contains(v) && s.iter == iterIteration;
        // A tail mask read after the window only as the mask of an access
        // the kernel unmasks is not carried: that reader is an instance of an
        // iteration the kernel began, a full one, and is issued unmasked too.
        bool maskOnly = false;
        for (auto [r, distance] : readers.lookup(v)) {
          bool after = dateOf(r, s.iter + distance) > iterDate;
          if (unmasked.contains(ops[r]) && maskOf(ops[r]) == v)
            maskOnly |= after;
          else
            live |= after;
        }
        if (live && !link)
          carried.push_back({v, s.iter});
        else if (maskOnly)
          kernelMasks.push_back({v, s.iter});
      }
    }
  }

  LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: II=" << ii << " nstages="
                          << numStages << " kunroll=" << unroll
                          << " iter_slot=" << iterIteration
                          << " kernel_first=" << kernelFirst << " prologue="
                          << prologue.size() << " kernel=" << window.size()
                          << " trips=" << trips << " kernel_trips="
                          << kernelTrips << " partial=" << partial
                          << " carried=" << carried.size() << " unmasked="
                          << unmasked.size() << " kernel_masks="
                          << kernelMasks.size() << "\n");
  return success();
}

Value PipelineBuilder::producedAt(Value v, int64_t iter) {
  if (iter < 0 && allowIncoming) {
    // Before the pipeline: a yielded value is what enters its iter_arg.
    for (auto [j, y] : llvm::enumerate(yield.getOperands()))
      if (y == v)
        return incoming[j];
  }
  auto it = produced.find({v, iter});
  if (it == produced.end()) {
    failedResolve = true;
    return Value();
  }
  return it->second;
}

Value PipelineBuilder::straight(OpBuilder &b, Value operand, int64_t iter) {
  Read rd = readOf(operand);
  switch (rd.kind) {
  case Read::External:
    return rd.value;
  case Read::Induction:
    return inductionAt(b, iter);
  case Read::Body: {
    int64_t from = iter - rd.distance;
    // A mask-chain link of an iteration the kernel ran is not carried out of
    // it: recompute that instance here, from its iteration's induction value.
    Operation *def = rd.value.getDefiningOp();
    if (isRemat(def) && !produced.count({rd.value, from})) {
      unsigned i = index.lookup(def);
      emitStraight(b, slot(i, from));
    }
    return producedAt(rd.value, from);
  }
  }
  llvm_unreachable("unknown read");
}

/// `addd`'s immediate form takes a signed 10-bit value; past it, materialise.
static Value addConstant(OpBuilder &b, Location loc, Value base, int64_t imm) {
  if (imm == 0)
    return base;
  if (imm >= -512 && imm < 512)
    return b.create<AdddImmOp>(loc, base.getType(), base,
                               b.getI64IntegerAttr(imm));
  Value k = b.create<LiOp>(loc, base.getType(), b.getI64IntegerAttr(imm));
  return b.create<AdddOp>(loc, base.getType(), base, k);
}

Value PipelineBuilder::inductionAt(OpBuilder &b, int64_t iter) {
  Type t = loop.getInductionVar().getType();
  if (!ivBase)
    return b.create<LiOp>(loop.getLoc(), t,
                          b.getI64IntegerAttr(bounds->ivAt(iter)));
  Value &v = ivCache[iter];
  if (!v)
    v = addConstant(b, loop.getLoc(), ivBase, (iter + ivShift) * step);
  return v;
}

void PipelineBuilder::emitStraight(OpBuilder &b, const Slot &s) {
  if (s.op == loopback())
    return;
  Operation *op = ops[s.op];
  // A chain link a reader already recomputed for this iteration: the
  // scheduler dates links freely (ModuloProblem charges them nothing and
  // orders no access after them), so a reader may come first.
  if (isRemat(op) && op->getNumResults() &&
      produced.count({op->getResult(0), s.iter}))
    return;
  Value plainMask;
  if (unmasked.contains(op)) {
    Read rd = readOf(maskOf(op));
    if (rd.kind == Read::Body &&
        fromKernel.contains({rd.value, s.iter - rd.distance}))
      plainMask = maskOf(op);
  }
  IRMapping map;
  for (Value operand : readsOf(op))
    if (operand != plainMask)
      if (Value v = straight(b, operand, s.iter))
        map.map(operand, v);
  if (failedResolve)
    return;
  Operation *clone =
      plainMask ? cloneUnmasked(b, op, map) : b.clone(*op, map);
  for (auto [orig, fresh] : llvm::zip(op->getResults(), clone->getResults()))
    produced[{orig, s.iter}] = fresh;
}

FailureOr<lvx_scf::ForOp> PipelineBuilder::buildKernel(OpBuilder &b,
                                                        Value lb, Value ub,
                                                        Value st) {
  Location loc = loop.getLoc();
  SmallVector<Value> inits;
  SmallVector<Type> types;
  for (auto [v, rel] : carried) {
    Value init = producedAt(v, rel - unroll);
    if (!init) {
      // Nothing reads the slot on the first trip; any value of its type will
      // do, and an earlier instance of the same value is the obvious one.
      failedResolve = false;
      for (auto &[key, val] : produced)
        if (key.first == v) {
          init = val;
          break;
        }
      if (!init) {
        loop.emitError("internal: no initial value for an iter_arg of the "
                       "kernel");
        return failure();
      }
    }
    inits.push_back(init);
    types.push_back(v.getType());
  }
  // The kernel's induction variable is read only through `iv` below, so it
  // may count from any iteration of the window: from the first one whose
  // instance reads it, the reads are at 0, 1, ... and the earliest needs no
  // add. Counting from the trip's first iteration instead left every read
  // an `addd` of its own -- one more instruction a trip than the iterations
  // need, which no modulo scheduler was charged for. Shifting both bounds
  // keeps the trip count, and nothing after the kernel reads its induction
  // variable.
  int64_t ivFirst = std::numeric_limits<int64_t>::max();
  for (const Slot &s : window)
    if (s.op != loopback())
      for (Value operand : readsOf(ops[s.op]))
        if (readOf(operand).kind == Read::Induction)
          ivFirst = std::min(ivFirst, s.iter);
  if (ivFirst == std::numeric_limits<int64_t>::max())
    ivFirst = 0;
  if (ivFirst != 0) {
    // A constant bound shifts into a new constant rather than an add.
    auto shift = [&](Value bound) -> Value {
      if (auto li = bound.getDefiningOp<LiOp>())
        if (auto c = dyn_cast<IntegerAttr>(li.getValueAttr()))
          return b.create<LiOp>(loc, bound.getType(),
                                b.getI64IntegerAttr(c.getInt() +
                                                    ivFirst * step));
      return addConstant(b, loc, bound, ivFirst * step);
    };
    Value oldLb = lb, oldUb = ub;
    lb = shift(lb);
    ub = shift(ub);
    // Nothing downstream removes a dead constant, and the allocator would
    // give it a register and the bundler a slot.
    if (auto li = oldLb.getDefiningOp<LiOp>(); li && li->use_empty())
      li->erase();
    if (oldUb != oldLb)
      if (auto li = oldUb.getDefiningOp<LiOp>(); li && li->use_empty())
        li->erase();
  }
  auto kernel = b.create<lvx_scf::ForOp>(loc, types, lb, ub, st, inits);

  OpBuilder::InsertionGuard guard(b);
  Block *body = b.createBlock(&kernel.getRegion());
  body->addArgument(loop.getInductionVar().getType(), loc);
  for (Type t : types)
    body->addArgument(t, loc);
  b.setInsertionPointToStart(body);

  DenseMap<std::pair<Value, int64_t>, Value> slotArg, fresh;
  for (auto [i, c] : llvm::enumerate(carried))
    slotArg[c] = kernel.getRegionIterArgs()[i];
  // Window iteration `l` of a trip has the trip's induction value plus `l`
  // steps.
  DenseMap<int64_t, Value> ivs;
  auto iv = [&](int64_t rel) -> Value {
    Value &v = ivs[rel];
    if (!v)
      v = addConstant(b, loc, kernel.getInductionVar(), (rel - ivFirst) * step);
    return v;
  };

  // Each body access's address over the loop's iterations, and its class:
  // the forms that compare (`comparable`) share one, so two instances of a
  // class are apart in a trip when their bytes do not meet (kKernelAccessAttr).
  AddressContext overLoop = AddressContext::forLoop(loop);
  SmallVector<std::optional<AffineAddress>> accessOf(ops.size());
  SmallVector<int64_t> classOf(ops.size(), -1);
  SmallVector<unsigned> classRep;
  for (auto [k, op] : llvm::enumerate(ops)) {
    // A guard has recursive effects, not the interface: ask about effects,
    // and let accessAddressOf say whether there is one plain access.
    if (isMemoryEffectFree(op))
      continue;
    accessOf[k] = accessAddressOf(op, overLoop);
    if (!accessOf[k] || accessOf[k]->width <= 0)
      continue;
    for (auto [c, rep] : llvm::enumerate(classRep))
      if (comparable(*accessOf[rep], *accessOf[k])) {
        classOf[k] = c;
        break;
      }
    if (classOf[k] < 0) {
      classOf[k] = classRep.size();
      classRep.push_back(k);
    }
  }

  // A chain link of window iteration `it`, cloned where its first reader
  // needs it, from that iteration's induction value; dateKernel dates it.
  DenseMap<std::pair<Value, int64_t>, Value> recomputed;
  std::function<Value(Value, int64_t)> recompute = [&](Value v,
                                                      int64_t it) -> Value {
    if (Value r = recomputed.lookup({v, it}))
      return r;
    Operation *def = v.getDefiningOp();
    IRMapping m;
    for (Value o : readsOf(def)) {
      Read r = readOf(o);
      if (r.kind == Read::External)
        m.map(o, r.value);
      else if (r.kind == Read::Induction)
        m.map(o, iv(it));
      else
        m.map(o, recompute(r.value, it - r.distance));
    }
    Operation *c = b.clone(*def, m);
    for (auto [orig, res] : llvm::zip(def->getResults(), c->getResults()))
      recomputed[{orig, it}] = res;
    return recomputed.lookup({v, it});
  };

  for (const Slot &s : window) {
    if (s.op == loopback())
      continue;
    Operation *op = ops[s.op];
    // A chain link is recomputed at its reader (below); a mask-chain link
    // may feed only masks the kernel does not read.
    if (isRemat(op))
      continue;
    // An unmasked access does not read its mask, which need not be held.
    Value plainMask = unmasked.contains(op) ? maskOf(op) : Value();
    IRMapping map;
    for (Value operand : readsOf(op)) {
      if (operand == plainMask)
        continue;
      Read rd = readOf(operand);
      if (rd.kind == Read::External) {
        map.map(operand, rd.value);
        continue;
      }
      if (rd.kind == Read::Induction) {
        map.map(operand, iv(s.iter));
        continue;
      }
      int64_t from = s.iter - rd.distance;
      if (isRemat(rd.value.getDefiningOp())) {
        map.map(operand, recompute(rd.value, from));
        continue;
      }
      unsigned d = index.lookup(rd.value.getDefiningOp());
      Value v = dateOf(d, from) >= kernelFirst
                    ? fresh.lookup({rd.value, from})
                    : slotArg.lookup({rd.value, from + unroll});
      if (!v) {
        loop.emitError("internal: a kernel instance reads a value the "
                       "kernel does not hold");
        return failure();
      }
      map.map(operand, v);
    }
    Operation *clone = unmasked.contains(op) ? cloneUnmasked(b, op, map)
                                             : b.clone(*op, map);
    clone->setAttr(kKernelCycleAttr, b.getI64IntegerAttr(s.date - kernelFirst));
    if (classOf[s.op] >= 0) {
      const AffineAddress &a = *accessOf[s.op];
      clone->setAttr(kKernelAccessAttr,
                     b.getDenseI64ArrayAttr({classOf[s.op],
                                             a.offset + a.stride * s.iter,
                                             a.width}));
    }
    if (keepDates)
      clone->setAttr(kKernelDateAttr, b.getI64IntegerAttr(s.date - kernelFirst));
    for (auto [orig, res] : llvm::zip(op->getResults(), clone->getResults()))
      fresh[{orig, s.iter}] = res;
  }

  SmallVector<Value> yielded;
  for (auto c : carried)
    yielded.push_back(fresh.lookup(c));
  b.create<lvx_scf::YieldOp>(loc, yielded);
  // An unmasked access leaves its mask's `taild` and `extb*d` unread, and
  // nothing downstream removes a dead instruction: the allocator would give
  // it a register and the bundler a slot. Effect-free ones only -- MLIR
  // counts an unread load as dead too, and an unread load in the body is the
  // schedule's business, not this sweep's.
  // Last first, so a chain dies whole; collected first, since erasing under
  // a reverse iterator invalidates it.
  if (!unmasked.empty()) {
    SmallVector<Operation *> sweep;
    for (Operation &op : body->without_terminator())
      sweep.push_back(&op);
    for (Operation *op : llvm::reverse(sweep))
      if (isMemoryEffectFree(op) && isOpTriviallyDead(op))
        op->erase();
  }
  dateKernel(kernel);
  kernelLoop = kernel;
  return kernel;
}

/// `op`, a masked access in `unmasked`, as the plain access the `maskm` prefix
/// governs: `lq`/`lo`, keeping the load's `variant`, or `sq`/`so`.
Operation *PipelineBuilder::cloneUnmasked(OpBuilder &b, Operation *op,
                                          IRMapping &map) {
  Operation *plain = cloneUnmaskedAccess(b, op, map);
  copyMemoryTags(op, plain); // the same access, so the same object
  return plain;
}

Operation *PipelineBuilder::cloneUnmaskedAccess(OpBuilder &b, Operation *op,
                                                IRMapping &map) {
  // A tail guard's instruction, unguarded: its operands are the region's
  // captures, which the caller mapped (`readsOf`).
  if (auto guarded = dyn_cast<GuardedOp>(op))
    return b.clone(*guarded.guardedOp(), map);
  return plainAccess(b, op, map);
}

} // namespace

Operation *mlir::lvx::plainAccess(OpBuilder &b, Operation *op,
                                  IRMapping &map) {
  Location loc = op->getLoc();
  if (auto ml = dyn_cast<MaskedLoadOp>(op)) {
    Value base = map.lookupOrDefault(ml.getBase());
    Type type = ml.getResult().getType();
    if (widthOf(type) == 4)
      return b.create<LoOp>(loc, type, ml.getVariantAttr(), base,
                            ml.getOffsetAttr(), FormatAttr(), IntegerAttr());
    return b.create<LqOp>(loc, type, ml.getVariantAttr(), base,
                          ml.getOffsetAttr(), FormatAttr(), IntegerAttr());
  }
  auto ms = cast<MaskedStoreOp>(op);
  Value value = map.lookupOrDefault(ms.getValue());
  Value base = map.lookupOrDefault(ms.getBase());
  if (widthOf(value.getType()) == 4)
    return b.create<SoOp>(loc, value, base, ms.getOffsetAttr());
  return b.create<SqOp>(loc, value, base, ms.getOffsetAttr());
}

namespace {

/// Leaves the kernel's schedule for the allocator: the period on the loop, and
/// a cycle on every operation. The window's instances have theirs already.
/// What the construction added -- the induction values of the window's later
/// iterations -- the modulo schedule never placed, so each is dated as late as
/// its earliest reader allows, which is where the bundler can still put it:
/// a register the allocator keeps free from that cycle cannot hold it back.
/// Dating it at its reader instead would let the allocator reuse a register
/// the bundler then has to wait for, which is what cost `mymma` VEC=4 its
/// fourth cycle (SoftwarePipelining.md §8, "Allocating against the kernel's
/// cycles").
void PipelineBuilder::dateKernel(lvx_scf::ForOp kernel) {
  OpBuilder b(kernel);
  kernel->setAttr(kKernelPeriodAttr,
                  b.getI64IntegerAttr(static_cast<int64_t>(unroll) * ii));
  Block *body = kernel.getBody();
  auto cycleOf = [](Operation *op) -> std::optional<int64_t> {
    if (auto a = op->getAttrOfType<IntegerAttr>(kKernelCycleAttr))
      return a.getInt();
    return std::nullopt;
  };
  // Backwards, so a constant feeding an added `addd` sees it dated.
  for (Operation &op : llvm::reverse(body->without_terminator())) {
    if (cycleOf(&op))
      continue;
    int64_t cycle = std::numeric_limits<int64_t>::max();
    for (OpResult res : op.getResults())
      for (OpOperand &use : res.getUses()) {
        Operation *user = body->findAncestorOpInBlock(*use.getOwner());
        std::optional<int64_t> c = user ? cycleOf(user) : std::nullopt;
        // The latency is to the instruction that reads it, a guarded one
        // included; the cycle is its guard's.
        if (c)
          cycle = std::min(cycle, *c - rawLatencyOf(&op, res.getResultNumber(),
                                                    use.getOwner(),
                                                    use.getOperandNumber()));
      }
    if (cycle == std::numeric_limits<int64_t>::max())
      cycle = 0;
    op.setAttr(kKernelCycleAttr, b.getI64IntegerAttr(std::max<int64_t>(0, cycle)));
  }
}

void PipelineBuilder::afterKernel(lvx_scf::ForOp kernel) {
  produced.clear();
  for (auto [i, c] : llvm::enumerate(carried))
    produced[c] = kernel.getResult(i);
  fromKernel.clear();
  fromKernel.insert(kernelMasks.begin(), kernelMasks.end());
  // Nothing after the kernel reads back past its last trip's window, the
  // lifetimes being shorter than `unroll * II`: an iteration before 0 here is
  // a fault, not the loop's init.
  allowIncoming = false;
}

LogicalResult PipelineBuilder::emit() {
  return bounds ? emitConstant() : emitRuntime();
}

LogicalResult PipelineBuilder::emitConstant() {
  OpBuilder b(loop);
  Location loc = loop.getLoc();
  int64_t trips = bounds->tripCount();
  incoming.assign(loop.getInitArgs().begin(), loop.getInitArgs().end());

  if (trips == 0) {
    for (auto [result, init] :
         llvm::zip(loop.getResults(), loop.getInitArgs()))
      result.replaceAllUsesWith(init);
    loop.erase();
    return success();
  }

  Slot exitSlot = slot(loopback(), exitIter);

  // --- Prologue, up to the exit if it is taken there.
  for (const Slot &s : prologue) {
    emitStraight(b, s);
    if (s.op == loopback() && s.iter == exitIter)
      break;
  }

  // --- The kernel loop, `kernelTrips` whole trips. Window iteration `l` of
  // trip `t` is iteration `l + t * unroll`. What it leaves behind is keyed in
  // absolute iterations here, the sections after it being numbered so.
  if (kernelTrips > 0) {
    auto constant = [&](int64_t c) {
      return b.create<LiOp>(loc, loop.getLowerBound().getType(),
                            b.getI64IntegerAttr(c));
    };
    Value lb = constant(bounds->ivAt(0));
    Value ub = constant(bounds->ivAt(kernelTrips * unroll));
    Value st = constant(step * static_cast<int64_t>(unroll));
    FailureOr<lvx_scf::ForOp> kernel = buildKernel(b, lb, ub, st);
    if (failed(kernel))
      return failure();
    int64_t last = (kernelTrips - 1) * unroll;
    for (auto [i, c] : llvm::enumerate(carried))
      produced[{c.first, c.second + last}] = kernel->getResult(i);
    for (auto [v, rel] : kernelMasks)
      fromKernel.insert({v, rel + last});
  }

  // --- The leading part of one more trip, up to its exit.
  if (partial) {
    int64_t shift = kernelTrips * unroll;
    for (const Slot &s : window) {
      emitStraight(b, {s.op, s.iter + shift, s.date + shift * ii});
      if (s.op == loopback() && s.iter == partialExit)
        break;
    }
  }

  // --- The drain: every instance of iterations 0..exit not yet run.
  // `lvx_cms_build_plan`'s epilogue loop, at the one exit taken.
  emitDrain(b, exitIter);

  // --- The loop's results are the last iteration's yielded values.
  SmallVector<Value> results;
  for (Value y : yield.getOperands())
    results.push_back(producedAt(y, exitIter));
  if (failedResolve)
    return loop.emitError("internal: an instance reads a value no emitted "
                          "instance produced");
  for (auto [result, v] : llvm::zip(loop.getResults(), results))
    result.replaceAllUsesWith(v);
  loop.erase();
  return success();
}

void PipelineBuilder::emitDrain(OpBuilder &b, int64_t exitIter) {
  Slot exitSlot = slot(loopback(), exitIter);
  SmallVector<Slot> drain;
  int64_t lo = std::max<int64_t>(0, exitIter - numStages + 1);
  for (int64_t l = lo; l <= exitIter; ++l)
    for (unsigned i = 0; i != ops.size(); ++i) {
      Slot s = slot(i, l);
      if (exitSlot < s)
        drain.push_back(s);
    }
  llvm::sort(drain);
  for (const Slot &s : drain)
    emitStraight(b, s);
}

void PipelineBuilder::emitExit(OpBuilder &b, Value token, BcuCond cond,
                               Value test, int64_t exitIter) {
  Location loc = loop.getLoc();
  auto exit = b.create<lvx_scf::IfOp>(loc, cond, test);
  OpBuilder::InsertionGuard guard(b);
  Operation *fallThrough = exit.getThenBlock()->getTerminator();
  b.setInsertionPoint(fallThrough);
  // What the drain produces lives in the exit's region and is gone after it,
  // and so are the induction values it materialised there: the straight line
  // that continues past the `if` must not read either.
  auto outerProduced = produced;
  auto outerIvs = ivCache;
  emitDrain(b, exitIter);
  SmallVector<Value> results;
  for (Value y : yield.getOperands())
    results.push_back(producedAt(y, exitIter));
  if (!failedResolve) {
    b.create<lvx_scf::BreakOp>(loc, token, results);
    fallThrough->erase();
  }
  produced = std::move(outerProduced);
  ivCache = std::move(outerIvs);
}

LogicalResult PipelineBuilder::emitRuntime() {
  Location loc = loop.getLoc();
  Type t = loop.getInductionVar().getType();
  OpBuilder b(loop);
  auto i64 = [&](int64_t v) { return b.getI64IntegerAttr(v); };
  int64_t k = unroll;
  int64_t l0 = iterIteration - k + 1; // loopbacks the prologue holds

  // --- The count, as SCFToCF computes LOOPDO's. A negative one exits at the
  // first test, which is `dlez` for that reason.
  Value m = b.create<SbfdOp>(loc, t, loop.getLowerBound(),
                             loop.getUpperBound()); // ub - lb
  if (step != 1) {
    m = b.create<AdddImmOp>(loc, t, m, i64(step - 1));
    m = b.create<SrsdImmOp>(loc, t, m, i64(llvm::Log2_64(step)));
  }

  // Shifts by zero are what a unit step and `kunroll` = 1 would otherwise
  // leave in every pipelined loop.
  auto shl = [&](Value v, int64_t by) -> Value {
    return by ? b.create<SlldImmOp>(loc, t, v, i64(by)).getResult() : v;
  };
  // M - c, each made once: the prologue's last exit test is K = 1's count.
  DenseMap<int64_t, Value> mMinus;
  auto minus = [&](int64_t c) {
    Value &v = mMinus[c];
    if (!v)
      v = addConstant(b, loc, m, -c);
    return v;
  };

  auto pipeline = b.create<lvx_scf::LoopOp>(loc, loop.getResultTypes());
  Value token = pipeline.getToken();
  b.setInsertionPointToStart(pipeline.getBody());

  // --- No iteration at all: leave with what the loop was entered with.
  ivBase = loop.getLowerBound();
  ivShift = 0;
  incoming.assign(loop.getInitArgs().begin(), loop.getInitArgs().end());
  allowIncoming = true;
  emitExit(b, token, BcuCond::dlez, m, -1);

  // --- Prologue. Its loopback instance of iteration l is the exit taken when
  // l is the last iteration; the earlier ones having failed, `dlez` on
  // M - (l + 1) is that test.
  for (const Slot &s : prologue) {
    emitStraight(b, s);
    if (s.op == loopback())
      emitExit(b, token, BcuCond::dlez, minus(s.iter + 1), s.iter);
  }

  // --- SETUP: the whole trips, and which of the remainder's exits is taken.
  // Past the prologue M >= L0 + 1, so X is not negative.
  Value trips, which;
  if (k == 1 && !peelOne) {
    trips = minus(l0);
  } else if (k == 1) {
    trips = minus(l0 + 1); // the remainder copy runs the last iteration
  } else {
    Value x = minus(l0 + 1);
    trips = b.create<SrldImmOp>(loc, t, x, i64(llvm::Log2_64(k)));
    which = b.create<AnddImmOp>(loc, t, x, i64(k - 1));
  }

  // --- The kernel, exit-free: `trips` whole trips from the lower bound.
  Value kub = b.create<AdddOp>(loc, t, loop.getLowerBound(),
                               shl(trips, llvm::Log2_64(k * step)));
  Value kst = b.create<LiOp>(loc, t, i64(k * step));
  FailureOr<lvx_scf::ForOp> kernel =
      buildKernel(b, loop.getLowerBound(), kub, kst);
  if (failed(kernel))
    return failure();

  // --- After it, iterations are numbered as the last trip's window: `l` is
  // `kub + (l - K) * step`, and the remainder copy is that window again, K
  // iterations on.
  afterKernel(*kernel);
  ivBase = kub;
  ivShift = -k;
  ivCache.clear();
  int64_t mainExit = iterIteration;
  if (k > 1 || peelOne) {
    for (const Slot &s : window) {
      Slot next{s.op, s.iter + k, s.date + k * ii};
      emitStraight(b, next);
      if (s.op == loopback() && s.iter != iterIteration)
        emitExit(b, token, BcuCond::deqz,
                 addConstant(b, loc, which, -(s.iter - l0)), next.iter);
    }
    mainExit = iterIteration + k;
  }

  // --- The main drain, where the closing instance's exit went.
  emitDrain(b, mainExit);
  SmallVector<Value> results;
  for (Value y : yield.getOperands())
    results.push_back(producedAt(y, mainExit));
  if (failedResolve)
    return loop.emitError("internal: an instance reads a value no emitted "
                          "instance produced");
  b.create<lvx_scf::BreakOp>(loc, token, results);

  for (auto [orig, piped] : llvm::zip(loop.getResults(), pipeline.getResults()))
    orig.replaceAllUsesWith(piped);
  loop.erase();
  return success();
}

/// Pipelines `loop` at the modulo schedule (`dates`, `ii`), its body already
/// stripped of the schedule's attributes. Refuses what the construction
/// cannot build, with a diagnostic, before changing anything; a schedule of
/// one stage is left alone.
/// `dates` with each `lvx.lane` moved to its source's date and each
/// `lvx.concat` to its last part's.
///
/// Both emit nothing -- the allocator places a lane in its tuple and a part
/// in its concat -- so their dates matter only for the stage they fall in,
/// which decides what crosses a stage boundary as a carried version. Dated
/// by the schedule, a lane of a long-latency `lo` lands a stage after the
/// load and the whole quad is carried; a tied consumer of one lane (an
/// accumulator, after -lvx-coalesce) then writes into a quad that is still
/// read whole, which the allocator rightly refuses. Dated with its source,
/// the lane is carried instead, as the pair it is. Moving a lane earlier and
/// a concat no later than its parts only loosens their consumers' arcs: the
/// load's latency is on the lane's consumers already, through the lane.
static SmallVector<int64_t> alignViewDates(lvx_scf::ForOp loop,
                                           ArrayRef<int64_t> dates) {
  SmallVector<int64_t> out(dates);
  DenseMap<Operation *, unsigned> index;
  for (auto [i, op] :
       llvm::enumerate(loop.getBody()->without_terminator()))
    index[&op] = i;
  auto dateOf = [&](Value v) -> std::optional<int64_t> {
    auto it = index.find(v.getDefiningOp());
    if (it == index.end() || it->second >= out.size())
      return std::nullopt;
    return out[it->second];
  };
  // Block order: a view of a view sees its source's final date.
  for (auto [i, op] :
       llvm::enumerate(loop.getBody()->without_terminator())) {
    if (i >= out.size())
      break;
    if (auto lane = dyn_cast<LaneOp>(op)) {
      if (std::optional<int64_t> d = dateOf(lane.getSource()))
        out[i] = *d;
    } else if (auto concat = dyn_cast<ConcatOp>(op)) {
      std::optional<int64_t> last;
      for (Value part : concat.getParts())
        if (std::optional<int64_t> d = dateOf(part))
          last = std::max(last.value_or(*d), *d);
      if (last && *last < out[i])
        out[i] = *last;
    }
  }
  return out;
}

//===----------------------------------------------------------------------===//
// Inductive relaxation (PaCT 1997 section 4; lvx-gcc's
// -mlms-inductive-relaxation), on the kernel the construction built.
//
// Every address the kernel computes from its induction variable is
// `inv + scale * iv + off`: a window iteration's is `addx<scale>d(iv + c,
// inv)`, and an iter_arg holding one is the previous trip's, `scale * st`
// less. Accesses whose bases share `inv` and `scale` differ only by a
// constant, so they can all read ONE register, a pointer carried round the
// kernel and bumped once a trip, each access's displacement absorbing how
// far its address is from the pointer it reads -- which is what the paper's
// relaxed reads of a simple induction are, with GCC's emission adjustment
// (lms_relax_fix_insn) as the displacement. What goes: the window's
// `addd_i`s of the induction, an `addx*d` per stream and iteration, and the
// iter_args that carried addresses from one stage to a later one.
//
// The bump is placed at a cycle every read of the pointer before it precedes
// and every read after it follows by the bump's latency, those after reading
// the bumped value at one trip's stride less, and preferably at the cycle of
// an address instruction that dies, whose issue slot it takes.
//===----------------------------------------------------------------------===//

namespace {
/// `inv + scale * iv + off` over the kernel's induction variable `iv`; `inv`
/// null for none.
struct KernelAffine {
  Value inv;
  int64_t scale = 1;
  int64_t off = 0;
};

class KernelRelaxer {
public:
  KernelRelaxer(lvx_scf::ForOp k, int64_t st)
      : k(k), st(st), numOld(k.getInitArgs().size()) {}
  unsigned run();

private:
  bool outside(Value v) const {
    return !k->isAncestor(v.getParentRegion()->getParentOp());
  }
  std::optional<KernelAffine> affine(Value v, unsigned depth = 0);
  static std::optional<int64_t> cycleOf(Operation *op) {
    if (auto a = op->getAttrOfType<IntegerAttr>(kKernelCycleAttr))
      return a.getInt();
    return std::nullopt;
  }
  void sweep();

  lvx_scf::ForOp k;
  int64_t st;
  /// The iter_args the construction made, before any pointer.
  unsigned numOld;
  DenseMap<Value, std::optional<KernelAffine>> memo;
};
} // namespace

std::optional<KernelAffine> KernelRelaxer::affine(Value v, unsigned depth) {
  if (auto it = memo.find(v); it != memo.end())
    return it->second;
  if (depth > 64)
    return std::nullopt;
  memo[v] = std::nullopt; // a cycle through iter_args is no address
  Block *body = k.getBody();
  std::optional<KernelAffine> r;
  if (v == k.getInductionVar()) {
    r = KernelAffine{Value(), 1, 0};
  } else if (auto arg = dyn_cast<BlockArgument>(v)) {
    if (arg.getOwner() == body && arg.getArgNumber() >= 1 &&
        arg.getArgNumber() <= numOld) {
      Value y = body->getTerminator()->getOperand(arg.getArgNumber() - 1);
      if (std::optional<KernelAffine> a = affine(y, depth + 1))
        r = KernelAffine{a->inv, a->scale, a->off - a->scale * st};
    }
  } else if (Operation *def = v.getDefiningOp();
             def && def->getBlock() == body) {
    auto shifted = [&](Value x, Value y, int64_t n) {
      if (!outside(y))
        return;
      std::optional<KernelAffine> a = affine(x, depth + 1);
      if (a && !a->inv)
        r = KernelAffine{y, n * a->scale, n * a->off};
    };
    if (auto add = dyn_cast<AdddImmOp>(def)) {
      auto c = dyn_cast<IntegerAttr>(add.getSigned10());
      std::optional<KernelAffine> a = affine(add.getOperand(), depth + 1);
      if (c && a)
        r = KernelAffine{a->inv, a->scale, a->off + c.getInt()};
    } else if (auto add = dyn_cast<AdddOp>(def)) {
      shifted(add.getLhs(), add.getRhs(), 1);
      if (!r)
        shifted(add.getRhs(), add.getLhs(), 1);
    } else if (auto x = dyn_cast<Addx2dOp>(def)) {
      shifted(x.getLhs(), x.getRhs(), 2);
    } else if (auto x = dyn_cast<Addx4dOp>(def)) {
      shifted(x.getLhs(), x.getRhs(), 4);
    } else if (auto x = dyn_cast<Addx8dOp>(def)) {
      shifted(x.getLhs(), x.getRhs(), 8);
    } else if (auto x = dyn_cast<Addx16dOp>(def)) {
      shifted(x.getLhs(), x.getRhs(), 16);
    }
  }
  memo[v] = r;
  return r;
}

/// Erases what the kernel no longer reads, last first so a chain dies whole.
/// Effect-free operations only, as buildKernel's own sweep.
void KernelRelaxer::sweep() {
  SmallVector<Operation *> ops;
  for (Operation &op : k.getBody()->without_terminator())
    ops.push_back(&op);
  for (Operation *op : llvm::reverse(ops))
    if (isMemoryEffectFree(op) && isOpTriviallyDead(op))
      op->erase();
}

unsigned KernelRelaxer::run() {
  Block *body = k.getBody();
  auto periodAttr = k->getAttrOfType<IntegerAttr>(kKernelPeriodAttr);
  if (!periodAttr)
    return 0;
  int64_t period = periodAttr.getInt();
  bool keep = llvm::any_of(body->without_terminator(), [](Operation &op) {
    return op.hasAttr(kKernelDateAttr);
  });

  // What each iter_arg yields, as an address, while the memo is valid: it is
  // read again below only for an iter_arg the kernel stops reading.
  SmallVector<std::optional<KernelAffine>> yieldAffine;
  for (unsigned i = 0; i != numOld; ++i)
    yieldAffine.push_back(affine(body->getTerminator()->getOperand(i)));

  struct Read {
    Operation *op;
    Displacement d;
    int64_t total; // displacement + the base's constant
    int64_t cycle;
  };
  llvm::MapVector<std::pair<Value, int64_t>, SmallVector<Read>> groups;
  for (Operation &op : body->without_terminator()) {
    std::optional<Displacement> d = displacementOf(&op);
    std::optional<int64_t> cycle = cycleOf(&op);
    if (!d || !cycle)
      continue;
    std::optional<KernelAffine> a = affine(d->base->get());
    if (!a || !a->inv || !llvm::is_contained({1, 2, 4, 8, 16}, a->scale))
      continue;
    int64_t disp = cast<IntegerAttr>(op.getAttr(d->attr)).getInt();
    groups[{a->inv, a->scale}].push_back({&op, *d, disp + a->off, *cycle});
  }

  // One pointer per group: (group key, off0, the pointer's block argument).
  struct Pointer {
    Value inv;
    int64_t scale, off0;
    Value init;
  };
  SmallVector<Pointer> pointers;
  SmallVector<Value> bumped;
  Location loc = k.getLoc();
  auto *yield = body->getTerminator();
  unsigned relaxed = 0;

  for (auto &[key, reads] : groups) {
    auto [inv, scale] = key;
    int64_t stride = scale * st;
    // Candidate bump cycles: where an address instruction of this group sits
    // (its slot frees), latest first, then every other cycle.
    SmallVector<int64_t> preferred;
    for (const Read &r : reads)
      if (Operation *def = r.d.base->get().getDefiningOp();
          def && def->getBlock() == body)
        if (std::optional<int64_t> c = cycleOf(def))
          preferred.push_back(*c);
    llvm::sort(preferred, std::greater<int64_t>());
    SmallVector<int64_t> candidates(preferred);
    for (int64_t c = period - 1; c >= 0; --c)
      candidates.push_back(c);

    // The bump's latency to an access's base, from the first reader.
    OpBuilder probe(yield);
    // An address register's type, never `inv`'s: an invariant may be an
    // argument pinned to its ABI register, and the pointer must not be.
    Type t = reads.front().d.base->get().getType();
    auto bumpProbe = probe.create<AdddImmOp>(loc, t,
                                             reads.front().d.base->get(),
                                             probe.getI64IntegerAttr(0));
    int64_t lat = std::max<int64_t>(
        1, rawLatencyOf(bumpProbe, 0, reads.front().op,
                        reads.front().d.base->getOperandNumber()));
    bumpProbe->erase();

    // The first position in block order after which reads see the bump.
    std::optional<int64_t> chosen;
    Operation *before = nullptr; // the bump goes before this op
    int64_t off0 = 0;
    for (int64_t c : candidates) {
      if (c + lat > period)
        continue; // the next trip's first reads would not see it
      bool ok = true;
      Operation *at = nullptr;
      int64_t lo = INT64_MAX, hi = INT64_MIN;
      for (const Read &r : reads) {
        bool after = r.cycle > c;
        if (after && r.cycle < c + lat) {
          ok = false;
          break;
        }
        if (after && !at)
          at = r.op;
        if (!after && at) { // a read before the bump, below one after it
          ok = false;
          break;
        }
        int64_t v = r.total - (after ? stride : 0);
        lo = std::min(lo, v);
        hi = std::max(hi, v);
      }
      // off0 so that every displacement fits the short signed 10-bit form.
      if (!ok || hi - lo > 1023)
        continue;
      chosen = c;
      before = at;
      off0 = lo;
      break;
    }
    if (!chosen)
      continue;

    // The pointer: an iter_arg, `inv + scale * lb + off0` on entry.
    OpBuilder pre(k);
    Value lb = k.getLowerBound();
    Value base;
    switch (scale) {
    case 1:
      base = pre.create<AdddOp>(loc, t, lb, inv);
      break;
    case 2:
      base = pre.create<Addx2dOp>(loc, t, lb, inv);
      break;
    case 4:
      base = pre.create<Addx4dOp>(loc, t, lb, inv);
      break;
    case 8:
      base = pre.create<Addx8dOp>(loc, t, lb, inv);
      break;
    default:
      base = pre.create<Addx16dOp>(loc, t, lb, inv);
      break;
    }
    Value init = addConstant(pre, loc, base, off0);
    Value p = body->addArgument(t, loc);

    OpBuilder in(before ? before : yield);
    Value next = addConstant(in, loc, p, stride);
    for (Operation *op = next.getDefiningOp(); op && op->getBlock() == body;
         op = op->getNumOperands() ? op->getOperand(0).getDefiningOp()
                                   : nullptr) {
      op->setAttr(kKernelCycleAttr, in.getI64IntegerAttr(*chosen));
      if (keep)
        op->setAttr(kKernelDateAttr, in.getI64IntegerAttr(*chosen));
      if (op->getNumOperands() && op->getOperand(0) == p)
        break;
    }
    if (auto add = next.getDefiningOp<AdddOp>()) // a materialised stride
      if (Operation *li = add.getRhs().getDefiningOp(); li &&
                                                        li->getBlock() == body) {
        li->setAttr(kKernelCycleAttr, in.getI64IntegerAttr(*chosen));
        if (keep)
          li->setAttr(kKernelDateAttr, in.getI64IntegerAttr(*chosen));
      }

    for (const Read &r : reads) {
      bool after = r.cycle > *chosen;
      r.d.base->set(after ? next : p);
      int64_t disp = r.total - off0 - (after ? stride : 0);
      auto old = cast<IntegerAttr>(r.op->getAttr(r.d.attr));
      r.op->setAttr(r.d.attr, IntegerAttr::get(old.getType(), disp));
      ++relaxed;
    }
    pointers.push_back({inv, scale, off0, init});
    bumped.push_back(next);
    LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: relaxed " << reads.size()
                            << " accesses onto one pointer, scale " << scale
                            << ", bumped by " << stride << " at cycle "
                            << *chosen << "\n");
  }
  if (pointers.empty())
    return 0;
  for (Value v : bumped)
    yield->insertOperands(yield->getNumOperands(), v);
  sweep();

  // The iter_args nothing reads any more: dropped, and a use after the
  // kernel of one that held an address rebuilt from its pointer.
  struct Rebuilt {
    unsigned result;
    unsigned pointer;
    int64_t delta;
  };
  SmallVector<Rebuilt> rebuilt;
  llvm::SmallBitVector drop(numOld);
  for (bool changed = true; changed;) {
    changed = false;
    for (unsigned i = 0; i != numOld; ++i) {
      if (drop[i] || !body->getArgument(1 + i).use_empty())
        continue;
      Value y = yield->getOperand(i);
      std::optional<Rebuilt> rb;
      memo.clear(); // ops are erased from here on
      (void)y;
      if (!k.getResult(i).use_empty()) {
        const std::optional<KernelAffine> &a = yieldAffine[i];
        if (!a)
          continue;
        for (auto [j, ptr] : llvm::enumerate(pointers))
          if (ptr.inv == a->inv && ptr.scale == a->scale)
            // The last trip's value: its pointer, bumped past that trip.
            rb = Rebuilt{i, unsigned(j),
                         a->off - ptr.off0 - ptr.scale * st};
        if (!rb)
          continue;
        rebuilt.push_back(*rb);
      }
      drop.set(i);
      yield->setOperand(i, body->getArgument(1 + i)); // placeholder, unread
      changed = true;
    }
    sweep();
  }

  // Rebuild the loop over the iter_args kept and the pointers.
  SmallVector<Value> inits;
  SmallVector<unsigned> keptOld;
  for (unsigned i = 0; i != numOld; ++i)
    if (!drop[i]) {
      inits.push_back(k.getInitArgs()[i]);
      keptOld.push_back(i);
    }
  for (const Pointer &ptr : pointers)
    inits.push_back(ptr.init);
  SmallVector<Value> yields;
  for (unsigned i : keptOld)
    yields.push_back(yield->getOperand(i));
  for (unsigned j = 0; j != pointers.size(); ++j)
    yields.push_back(yield->getOperand(numOld + j));

  OpBuilder b(k);
  SmallVector<Type> types;
  for (Value v : inits)
    types.push_back(v.getType());
  auto nk = b.create<lvx_scf::ForOp>(loc, types, k.getLowerBound(),
                                     k.getUpperBound(), k.getStep(), inits);
  nk->setDiscardableAttrs(k->getDiscardableAttrDictionary());
  nk.getRegion().takeBody(k.getRegion());
  Block *nb = nk.getBody();
  OpBuilder(yield).create<lvx_scf::YieldOp>(loc, yields);
  yield->erase();
  for (int i = numOld - 1; i >= 0; --i)
    if (drop[i])
      nb->eraseArgument(1 + i);

  // Results: the kept ones in order, then the pointers.
  OpBuilder after(nk->getBlock(), std::next(Block::iterator(nk)));
  for (auto [n, i] : llvm::enumerate(keptOld))
    k.getResult(i).replaceAllUsesWith(nk.getResult(n));
  for (const Rebuilt &rb : rebuilt) {
    Value ptr = nk.getResult(keptOld.size() + rb.pointer);
    k.getResult(rb.result).replaceAllUsesWith(
        addConstant(after, loc, ptr, rb.delta));
  }
  k.erase();
  k = nk;
  return relaxed;
}

/// Relaxes `kernel`'s induction-derived addresses; the number of accesses
/// moved onto a pointer.
static unsigned relaxInductions(lvx_scf::ForOp kernel) {
  std::optional<int64_t> st = constantOf(kernel.getStep());
  if (!st)
    return 0;
  return KernelRelaxer(kernel, *st).run();
}

static LogicalResult buildPipeline(lvx_scf::ForOp loop,
                                   ArrayRef<int64_t> scheduled, int64_t ii,
                                   bool keepDates = false,
                                   bool unmaskTail = true) {
  bool relax = loop->hasAttr(kRelaxAttr);
  std::optional<int64_t> step = constantOf(loop.getStep());
  if (!step || *step <= 0 || !llvm::isPowerOf2_64(*step))
    return loop.emitError("software pipelining needs a constant power-of-two "
                          "step: the trip count is a shift");
  SmallVector<int64_t> dates = alignViewDates(loop, scheduled);
  PipelineBuilder builder(loop, dates, ii, boundsOf(loop), *step, keepDates,
                          unmaskTail, relax);
  if (builder.getNumStages() <= 1)
    return success(); // nothing in flight across the back edge
  if (failed(builder.plan()))
    return failure();
  if (failed(builder.emit()))
    return failure();
  if (relax)
    if (lvx_scf::ForOp kernel = builder.getKernel())
      relaxInductions(kernel);
  return success();
}

/// Removes the schedule's attributes from `loop` and its body.
static void stripSchedule(lvx_scf::ForOp loop) {
  for (Operation &op : loop.getBody()->without_terminator()) {
    op.removeAttr(kDateAttr);
    op.removeAttr(kStageAttr);
  }
  loop->removeAttr(kIIAttr);
  loop->removeAttr(kKeepDatesAttr);
}

namespace {
/// A detached copy of the function holding `loop`, and `loop`'s copy in it,
/// for trying something without committing to it.
struct Trial {
  lvx_func::FuncOp func;
  lvx_scf::ForOp loop;

  explicit Trial(lvx_scf::ForOp original) {
    IRMapping map;
    func = cast<lvx_func::FuncOp>(
        original->getParentOfType<lvx_func::FuncOp>()->clone(map));
    loop = cast<lvx_scf::ForOp>(map.lookup(original.getOperation()));
    stripSchedule(loop);
  }
  ~Trial() { func->erase(); }
};
} // namespace

/// Whether the construction accepts (`dates`, `ii`) for `loop`, tried on a
/// copy so that a refusal leaves the loop intact. The copy keeps the loop's
/// locations, so its diagnostics point where the reader expects.
static LogicalResult checkBuildable(lvx_scf::ForOp loop,
                                    ArrayRef<int64_t> dates, int64_t ii) {
  Trial trial(loop);
  return buildPipeline(trial.loop, dates, ii);
}

struct LVXPipelinePass : public lvx::impl::LVXPipelinePassBase<LVXPipelinePass> {
  using LVXPipelinePassBase::LVXPipelinePassBase;

  void runOnOperation() override {
    lvx_func::FuncOp func = getOperation();
    SmallVector<lvx_scf::ForOp> loops;
    func.walk([&](lvx_scf::ForOp loop) {
      if (!isInnermost(loop))
        return;
      for (Operation &op : loop.getBody()->without_terminator())
        if (op.hasAttr(kDateAttr) || op.hasAttr(kStageAttr)) {
          loops.push_back(loop);
          return;
        }
    });

    for (lvx_scf::ForOp loop : loops) {
      // Per operation, so the schedule survives anything that reorders the
      // body. A positional list on the loop would not.
      int64_t ii = 1;
      StringRef attr = kStageAttr;
      if (auto a = loop->getAttrOfType<IntegerAttr>(kIIAttr)) {
        ii = a.getInt();
        attr = kDateAttr;
      }
      SmallVector<int64_t> dates;
      for (Operation &op : loop.getBody()->without_terminator()) {
        auto a = op.getAttrOfType<IntegerAttr>(attr);
        if (!a || a.getInt() < 0) {
          loop.emitError("some body operations carry `" + attr +
                         "` and some do not: a partial schedule is not a "
                         "schedule");
          return signalPassFailure();
        }
        dates.push_back(a.getInt());
      }
      if (ii <= 0) {
        loop.emitError("`" + Twine(kIIAttr) + "` must be positive");
        return signalPassFailure();
      }
      bool keepDates = loop->hasAttr(kKeepDatesAttr);
      stripSchedule(loop);
      if (inductiveRelaxation)
        loop->setAttr(kRelaxAttr, UnitAttr::get(loop.getContext()));

      // What the construction refuses is an error: the schedule is wrong.
      // That is decided on a clone first, so the loop is still intact.
      if (failed(checkBuildable(loop, dates, ii)))
        return signalPassFailure();
      // What allocation refuses is an outcome: the loop stays as it was.
      if (!pipelineAllocates(loop, dates, ii, maxRegisters)) {
        loop.emitRemark("not software-pipelined: at II = ")
            << ii << " it does not allocate as well as the loop it replaces";
        continue;
      }
      if (failed(buildPipeline(loop, dates, ii, keepDates, unmaskTail)))
        return signalPassFailure();
    }
  }
};

} // namespace

bool mlir::lvx::pipelineAllocates(lvx_scf::ForOp loop,
                                  ArrayRef<int64_t> dates, int64_t ii,
                                  unsigned maxRegisters) {
  // A trial's refusals are its answer, not the user's errors -- but under
  // -debug-only=lvx-pipeline they say why a period was refused.
  ScopedDiagnosticHandler quiet(loop.getContext(), [](Diagnostic &d) {
    LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: trial: " << d.getLocation()
                            << ": " << d.str() << "\n");
    return success();
  });
  AllocationStats before, after;
  bool baseline;
  {
    Trial trial(loop);
    baseline = succeeded(allocateRegisters(trial.func, maxRegisters, &before));
  }
  Trial trial(loop);
  if (failed(buildPipeline(trial.loop, dates, ii))) {
    LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: at II = " << ii
                            << " the pipeline cannot be built\n");
    return false;
  }
  if (failed(allocateRegisters(trial.func, maxRegisters, &after))) {
    LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: at II = " << ii
                            << " the pipeline does not allocate\n");
    return !baseline; // no worse than a function that cannot allocate anyway
  }
  if (!baseline)
    return true;
  LLVM_DEBUG(llvm::dbgs() << "lvx-pipeline: at II = " << ii << " "
                          << after.spilled << " spilled against "
                          << before.spilled << ", " << after.kernelMisses
                          << " kernel misses\n");
  return after.spilled <= before.spilled && after.kernelMisses == 0;
}
