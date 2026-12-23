//===- ModuloScheduling.h - The modulo scheduling framework -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The framework/engine split of LVX GCC's late modulo scheduling (LMS,
// lvx-gcc config/lvx/lvx-lms.h), in this IR.
//
// The FRAMEWORK owns everything that is about the loop rather than about how
// to search: the dependence graph over the body once, with each arc's latency
// and iteration distance; the two bounds, RecMII and ResMII; the II ladder;
// and acceptance -- every arc, the modulo reservation table for an engine
// that claims to honour it, and the back half, which is modulo variable
// expansion, register allocation and the pipeline construction
// (`pipelineAllocates`).
//
// An ENGINE chooses dates at one given initiation interval and nothing else.
// Two are built:
//
//   - DSP, decomposed software pipelining: PLC's resource-free schedule at
//     the period, the resources left to `-lvx-schedule`;
//   - RCMS, resource-constrained modulo scheduling as the time-indexed
//     integer program of Dupont de Dinechin's habilitation (2.17), with the
//     minimum cumulative register lifetime (MCRL) as its objective, solved by
//     an external program.
//
// Asked for the same II, two engines differ in the dates and in nothing else,
// which is what lets them be compared on one corpus. See
// lvx-mlir/docs/SoftwarePipelining.md §8, step 6.
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_TRANSFORMS_MODULOSCHEDULING_H
#define MLIR_DIALECT_LVX_TRANSFORMS_MODULOSCHEDULING_H

#include "mlir/Dialect/LVX/IR/LVXScheduling.h"
#include "mlir/Dialect/LVX/Transforms/RegisterAllocation.h"
#include "mlir/Dialect/LVXSCF/IR/LVXSCF.h"
#include "mlir/Support/LLVM.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

#include <array>
#include <memory>
#include <optional>
#include <string>

namespace mlir {
namespace lvx {

class ParametricLabelCorrecting;

/// On a loop: its dates are to be kept, not only its stages. Set by the
/// framework for an engine whose dates fit the modulo reservation table,
/// which DSP's do not.
constexpr llvm::StringLiteral kKeepDatesAttr = "lvx.keep_dates";
/// On a loop: build its pipeline with inductive relaxation (Pipeline.cpp),
/// in the feasibility test's trials as in the construction itself.
constexpr llvm::StringLiteral kRelaxAttr = "lvx.inductive_relaxation";

/// The tail-tagged accesses' private mask chains in `body`: pure operations
/// read only by one another or as a `kTailMaskAttr` access's mask. The
/// kernel computes none of them, and straight-line code recomputes one where
/// it is read, so the scheduler charges them nothing and orders nothing
/// after them.
llvm::SmallPtrSet<Operation *, 8> tailMaskChains(Block &body);

/// The address chains inductive relaxation folds into pointers: `addd_i`,
/// `addd` and `addx<N>d` computing `inv + scale * iv + c` from `loop`'s
/// induction variable and invariants, read only by one another and as an
/// access's base. Recomputed wherever read, like `tailMaskChains`. With
/// `charged`, one link per (inv, scale) stream that stands for its bump.
llvm::SmallPtrSet<Operation *, 8>
relaxableAddressChains(lvx_scf::ForOp loop,
                       SmallVectorImpl<Operation *> *charged = nullptr);
/// On a kernel op, when its loop kept its dates: the cycle in the kernel the
/// engine gave it, which `-lvx-schedule` releases it at and places first.
/// An op the construction or the allocator added has none, and fills what
/// the dated ones leave.
constexpr llvm::StringLiteral kKernelDateAttr = "lvx.kernel_date";

/// On a loop: every lexically BACKWARD loop-carried memory dependence of its
/// body -- from an access to one that precedes it in the body, in a later
/// iteration -- is at a distance of this many iterations or more. Lexically
/// FORWARD dependences are unrestricted. This is the vectorizer's legality
/// condition, the length of the longest vector the loop can be executed in,
/// and Cray's IVDEP when unbounded; it is NOT a claim that the iterations are
/// independent. GCC's `loop->safelen`, with its sentinel: kIvdepSafelen.
/// Set by `-lvx-affine-safelen`, carried by `-affine-super-vectorize`,
/// `-lower-affine` and `-convert-to-lvx`, and read when the memory arcs are
/// built. A transformation after which one iteration covers k of the old
/// ones must divide it by k (kIvdepSafelen excepted) or drop it.
constexpr llvm::StringLiteral kSafelenAttr = "lvx.safelen";
/// No backward dependence at any distance: `#pragma GCC ivdep`'s INT_MAX.
constexpr int64_t kIvdepSafelen = 2147483647;
/// On a loop: the remainder loop of a loop `-lvx-unroll` unrolled with a
/// run-time trip count, fewer trips than the factor. Not worth pipelining,
/// and not pipelined.
constexpr llvm::StringLiteral kUnrollRemainderAttr = "lvx.unroll_remainder";
/// On an `lvx.guarded` in a loop: the guard is true on every trip of its loop
/// but the last -- `-lvx-unroll remainder=guard`'s tail copies, whose guard
/// tests the original bound, which the unrolled loop's rounded-up bound
/// passes by less than one trip. `-lvx-pipeline` drops it in the kernel,
/// which holds no instance of the last trip, as it drops a `taild` mask.
constexpr llvm::StringLiteral kTailGuardAttr = "lvx.tail_guard";
/// On a masked access in a loop: its mask is the original loop's tail mask,
/// all lanes set on every trip but the last -- `-lvx-unroll`'s copies of a
/// loop under its own tail mask, rounded up, whose masks test the original
/// bound at the copy's own offset. `-lvx-pipeline` drops it in the kernel,
/// as it drops `kTailGuardAttr`.
constexpr llvm::StringLiteral kTailMaskAttr = "lvx.tail_mask";
/// On a memory access in a software-pipelined kernel: `[class, offset,
/// width]`, what `-lvx-pipeline` knew of its address before allocation, for
/// the bundler, which sees one trip after it. Two accesses of one class
/// differ only by their offsets within a trip -- the same loop-invariant
/// symbols and stride, at the instance's iteration -- so if their bytes
/// `[offset, offset + width)` do not meet, they are apart. Different classes
/// say nothing. After allocation the addresses are mostly carried block
/// arguments, which the bundler's one-block analysis cannot relate.
constexpr llvm::StringLiteral kKernelAccessAttr = "lvx.kernel_access";
/// The farthest memory arc carried as an arc; GCC's LVX_LMS_MAX_DELTA.
constexpr int64_t kMaxMemoryDistance = 8;

/// Where an arc came from: GCC's `lvx_lms_arc_kind`, restricted to what this
/// IR has. SSA leaves no register anti or output dependence but a tie's, and
/// `lvx_scf.for` has no early exit, so there is no control kind.
enum class ModuloArcKind {
  RegRaw,   ///< a value read, possibly in a later iteration
  RegWar,   ///< a tie: the reader of the tied operand precedes the overwrite
  MemIntra, ///< two accesses, one a write, in one iteration
  MemCross, ///< the same pair across the back edge, at distance one, or
            ///< at `lvx.safelen` for a backward one
};

/// One arc of the dependence graph. At initiation interval II it constrains a
/// modulo schedule as
///
///   date(dst) - date(src) >= theta - omega * II.
///
/// The graph is over the loop body once, one node per body operation, with
/// the distance carried here rather than by copying the body.
struct ModuloArc {
  unsigned src;
  unsigned dst;
  int64_t theta;
  int64_t omega;
  ModuloArcKind kind;
  /// For a register flow arc, the cycle after its own issue that the reader
  /// reads the value in: where the value's occupancy ends (`write` below
  /// being where it starts), as the kernel allocator counts it.
  int64_t read = 1;
};

/// What one operation reserves when it issues, in `Resource.yml`'s counters.
using ResourceVector = std::array<unsigned, kNumResources>;

/// The problem one engine is asked to schedule: GCC's `lvx_lms_problem`.
struct ModuloProblem {
  lvx_scf::ForOp loop;
  /// The body in program order, terminator excluded. Node i is ops[i].
  SmallVector<Operation *> ops;
  /// Whether the body reads the induction variable, in which case node
  /// `ops.size()` stands for its increment: the `lvx_scf.for` step is
  /// implicit in the body, but the kernel materialises it, one `addd` an
  /// iteration, and an engine that was not charged for it leaves no slot for
  /// it. It has an `addd`'s reservation, an arc to each reader and its own
  /// recurrence, and no operation; an engine dates it like any node, and only
  /// the operations' dates are written.
  bool induction = false;
  SmallVector<ModuloArc> arcs;
  /// Per operation, what it reserves. A BCU prefix is charged one BCU on
  /// every op that carries it: the bundler shares one syllable between ops
  /// with the same prefix, so this is an upper bound, and lvx-gcc found the
  /// cost of the opposite error -- its model left prefixes out, and gas
  /// refused the bundles.
  SmallVector<ResourceVector> demand;
  /// Per operation, the registers its value occupies -- 1 for a single, 2
  /// for a pair, 4 for a quad -- or 0 when no operation of the loop reads it.
  /// The weight MCRL prices a lifetime by.
  SmallVector<unsigned> width;
  /// Per node, the cycle after its issue that its value is written in.
  SmallVector<int64_t> write;
  /// Per node, the registers of its value when the code after the loop reads
  /// it -- a yielded value whose loop result has a use -- else 0.
  SmallVector<unsigned> exitWidth;
  /// The registers live through the loop: values defined before it and read
  /// in the body, which the body's own values cannot have.
  unsigned liveThrough = 0;
  int64_t recMII = 1;
  int64_t resMII = 1;
  /// The smallest `lvx.safelen` whose backward memory arcs were left out for
  /// reaching farther than kMaxMemoryDistance, if any. Leaving them out is
  /// sound only while fewer iterations than that are in flight, which the
  /// ladder checks: GCC's `dropped_safelen`.
  std::optional<int64_t> droppedSafelen;

  /// The nodes an engine dates: the operations, then the induction.
  unsigned numNodes() const { return ops.size() + (induction ? 1 : 0); }

  /// max(RecMII, ResMII): where the ladder starts.
  int64_t lower() const { return std::max(recMII, resMII); }

  /// Builds the problem for `loop`'s body. Fails, with an error on the loop,
  /// on a dependence circuit of distance zero, which no period satisfies.
  /// `addressAnalysis` off keeps the conservative memory arcs between two
  /// accesses the object tags do not separate (for measurement).
  static FailureOr<ModuloProblem> build(lvx_scf::ForOp loop,
                                        bool addressAnalysis = true);

  /// Adds the graph to `g`: node 0 a source with a zero arc to every
  /// operation, operation i as node i + 1.
  void addTo(ParametricLabelCorrecting &g) const;
};

/// The first arc `dates` violates at `ii`, if any.
std::optional<std::string> checkDependences(const ModuloProblem &p, int64_t ii,
                                            ArrayRef<int64_t> dates);

/// The first (resource, row) the dates oversubscribe at `ii`, if any.
std::optional<std::string> checkResources(const ModuloProblem &p, int64_t ii,
                                          ArrayRef<int64_t> dates);

/// An engine: asked for a schedule at a given II and nothing else. GCC's
/// `lvx_lms_engine`, whose prepare/finish pair is the constructor and the
/// destructor here: the per-loop work an engine must not redo per interval
/// belongs in the constructor.
class ModuloEngine {
public:
  virtual ~ModuloEngine();
  virtual StringRef name() const = 0;
  /// Whether the dates satisfy the modulo reservation table. DSP's do not --
  /// its resources are `-lvx-schedule`'s -- and the framework checks the
  /// table only for an engine that says they do.
  virtual bool honoursResources() const = 0;
  /// Fills `dates`, one per node, and returns true; or returns
  /// false with `why` naming the obstacle. Any search of the engine's own
  /// happens inside, so two engines asked for the same II differ in one
  /// thing only.
  virtual bool scheduleAtII(int64_t ii, SmallVectorImpl<int64_t> &dates,
                            std::string &why) = 0;
};

/// DSP: PLC's earliest resource-free schedule at the period.
std::unique_ptr<ModuloEngine> createDSPEngine(const ModuloProblem &p);

/// RCMS's knobs: GCC's `-mlms-rcms-*`.
struct RCMSOptions {
  /// The program run to solve one model, as
  /// `<solver> <model.lp> <solution> <seconds>`. The compiler never learns a
  /// solver's flags: a new solver is a new wrapper (lvx-csw/validation/cms).
  std::string solver;
  unsigned seconds = 10;
  /// Keep each model, and its solution, in this directory.
  std::string dir;
  /// Intervals of slack above the critical path in the horizon.
  unsigned margin = 1;
  /// 0 feasibility, 1 the makespan, 2 MCRL, 3 MMRP (the minimum maximum
  /// register pressure, R), 4 MMRP then MCRL (one solve, R weighted above
  /// any MCRL).
  unsigned objective = 2;
  /// A bound on R under any objective, the RCISP of Dinechin 2006 §3.6; or
  /// `pool`, the allocatable registers less those live through the loop.
  std::optional<unsigned> maxPressure;
  bool pool = false;
  /// The allocatable pool, for `pool`: -lvx-allocate-registers' max-registers.
  unsigned registers = 59;
  /// The dependence and lifetime rows: one per arc over the average date
  /// (aggregated), or one per arc and date (disaggregated, LAO's default and
  /// the stronger relaxation). Same formulation, so the same optimum.
  bool aggregated = false;
};

/// RCMS: the time-indexed integer program, solved by `options.solver`.
std::unique_ptr<ModuloEngine> createRCMSEngine(const ModuloProblem &p,
                                               const RCMSOptions &options);

/// What the ladder settled on.
struct ModuloSchedule {
  int64_t ii = 0;
  /// One per node, the operations' from zero.
  SmallVector<int64_t> dates;
  /// Whether the schedule spans more than one stage. One that does not has
  /// nothing crossing the back edge and is left unpipelined.
  bool pipelined = false;
  /// Whether the dates fit the modulo reservation table, so that the kernel
  /// can keep them through `-lvx-schedule`.
  bool fitsResources = false;
};

/// How far past its first interval the ladder goes: GCC's
/// `try_ii <= first_ii + 8`.
constexpr int64_t kMaxPeriodRaise = 8;

/// The ladder: asks `engine` for a schedule at each II from `p.lower()`
/// upward and accepts the first whose dates satisfy every arc, the modulo
/// reservation table when the engine honours it, and allocate as well as
/// the loop. Returns nothing when no II up to `kMaxPeriodRaise` past the
/// first passes; `why` then names the last refusal. `lastII`, when given,
/// stops the ladder there instead.
std::optional<ModuloSchedule>
scheduleLoop(const ModuloProblem &p, ModuloEngine &engine,
             unsigned maxRegisters, std::string &why,
             std::optional<int64_t> lastII = std::nullopt);

/// Records `s` as the schedule `-lvx-pipeline` consumes: `lvx.date` on each
/// body operation and `lvx.ii` on the loop, and `lvx.keep_dates` when the
/// dates fit the reservation table.
void annotateSchedule(const ModuloProblem &p, const ModuloSchedule &s);

/// What the driver is told: which engine, and the framework's knobs.
struct ModuloDriverOptions {
  /// "dsp" or "rcms".
  std::string engine = "dsp";
  unsigned maxRegisters = 59;
  /// Also record the period as `lvx.period`, for tests.
  bool annotatePeriod = false;
  /// When RCMS finds no schedule, ask DSP.
  bool fallback = true;
  /// Mark a schedule whose dates fit the reservation table `lvx.keep_dates`.
  bool keepDates = true;
  /// Exact memory distances from the addresses (AddressAnalysis.h).
  bool addressAnalysis = true;
  /// Inductive relaxation, where it schedules no slower: a loop is tried
  /// plain, then relaxed up to the plain period, and keeps the relaxed
  /// schedule only at no more period and no more stages x period (fill and
  /// drain) -- marked on the loop (kRelaxAttr) for -lvx-pipeline. A loop
  /// with no plain schedule is tried relaxed over the whole ladder.
  bool inductiveRelaxation = true;
  RCMSOptions rcms;
};

/// Modulo-schedules every innermost `lvx_scf.for` of `func` with the engine
/// `options` names, and annotates those whose schedule is accepted and spans
/// more than one stage. A loop with no accepted schedule is left alone, with
/// a remark. Fails only on a loop no period can schedule.
LogicalResult moduloScheduleFunction(lvx_func::FuncOp func,
                                     const ModuloDriverOptions &options);

/// Whether `loop` is innermost: modulo scheduling is for innermost loops.
bool isInnermostLoop(lvx_scf::ForOp loop);

/// The format `-lvx-schedule` will give `op`, so the resources an engine is
/// charged are the ones the bundler will charge. Read, not set: the
/// pipeliner rewrites immediates after scheduling, and a format fixed now
/// would outlive the value it was chosen for. Defined in Schedule.cpp, beside
/// the bundler that owns the rule.
std::optional<Format> formatOf(Operation *op);

/// Whether `op` needs a BCU prefix syllable. Defined in Schedule.cpp.
bool needsBcuPrefix(Operation *op);

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_TRANSFORMS_MODULOSCHEDULING_H
