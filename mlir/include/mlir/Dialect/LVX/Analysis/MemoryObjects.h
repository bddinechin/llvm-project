//===- MemoryObjects.h - Which accesses provably touch disjoint storage ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The memory objects of a function, for the two places that need to know
// whether two accesses can touch the same storage: `-lvx-affine-safelen`,
// on memrefs, and the schedulers, on LVX ops, which see only base registers
// and so read what `-convert-to-lvx` wrote on each access.
//
// AN OBJECT is the memref an access reaches after looking through every view
// (subview, cast, reinterpret_cast, ...) and every `memref.distinct_objects`:
// a function argument, an allocation, or an access whose chain ends in
// something else, which is UNTRACED and assumed to touch anything.
//
// TWO ACCESSES ARE DISJOINT when
//   - they reach different results of one `memref.distinct_objects`, whose
//     operands are asserted pairwise disjoint; or
//   - they reach different objects and either object is ISOLATED: its
//     storage is reached only through it. An allocation is isolated as a
//     fact. A function argument is isolated when it carries
//     `lvx.assert_noalias` -- Cray's `#pragma mta assert noalias *x`: "x
//     points to memory which is only accessed through x", for the whole
//     function. That is a statement about storage, NOT LLVM's `noalias`,
//     which is about the provenance of the pointers an access is based on.
//     With `assumeDistinct`, every argument is isolated: the affine
//     analysis's own premise that distinct memref values never alias, made
//     an option rather than an accident.
// Two accesses to the SAME object are never disjoint here: views of one
// buffer may overlap, and that is the dependence test's to decide.
//
// THE FRAME is an object of its own, and more isolated than any other: the
// slots `-lvx-allocate-registers` lays out below the stack pointer (spills,
// callee-saved registers, $ra) are reached only through the frame base it
// creates, no address of one is ever formed or passed on, and nothing else
// in the function addresses the stack. So a frame access (`kFrameAttr`) is
// disjoint from every access that is not one, tagged or not; two frame
// accesses are told apart by their offsets (AddressAnalysis.h).
//
//===----------------------------------------------------------------------===//

#ifndef MLIR_DIALECT_LVX_ANALYSIS_MEMORYOBJECTS_H
#define MLIR_DIALECT_LVX_ANALYSIS_MEMORYOBJECTS_H

#include "mlir/IR/Operation.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

namespace mlir {
namespace lvx {

/// On a memref argument of a `func.func`: Cray's `assert noalias`.
constexpr llvm::StringLiteral kAssertNoaliasAttr = "lvx.assert_noalias";
/// On an LVX access: `[object, isolated]`, the function-local id of the
/// object it reaches and whether that object is isolated. Absent: untraced.
constexpr llvm::StringLiteral kObjectAttr = "lvx.object";
/// On an LVX access: `[group, member, ...]`, one pair per
/// `memref.distinct_objects` its chain passed through.
constexpr llvm::StringLiteral kDistinctAttr = "lvx.distinct";
/// On an LVX access: it addresses this function's own frame.
constexpr llvm::StringLiteral kFrameAttr = "lvx.frame";

/// What a memref reaches.
struct MemoryObject {
  /// The object, or null when the chain ends somewhere untraceable.
  Value root;
  bool isolated = false;
  /// (distinct_objects op, result number), one per such op on the chain.
  SmallVector<std::pair<Operation *, unsigned>, 1> distinct;
};

/// Looks through views and `memref.distinct_objects` from `memref`.
MemoryObject memoryObjectOf(Value memref, bool assumeDistinct);

/// Whether accesses through `a` and `b` provably touch disjoint storage.
bool provablyDisjoint(const MemoryObject &a, const MemoryObject &b);

/// Writes `kObjectAttr`/`kDistinctAttr` on `access` for `object`, numbering
/// objects and distinct_objects ops in `ids` (one map per function).
void tagAccess(Operation *access, const MemoryObject &object,
               llvm::DenseMap<void *, int64_t> &ids);

/// Copies the tags from `from` to `to`, where `to` replaces `from` or is the
/// access `from` lowers to.
void copyMemoryTags(Operation *from, Operation *to);

/// Marks every memory access whose base is `frameBase` with `kFrameAttr`.
/// Only for the frame base the allocator creates: the claim is that nothing
/// else reaches that storage.
void tagFrameAccesses(Value frameBase);

/// Whether two LVX accesses provably touch disjoint storage.
bool accessesDisjoint(Operation *a, Operation *b);

} // namespace lvx
} // namespace mlir

#endif // MLIR_DIALECT_LVX_ANALYSIS_MEMORYOBJECTS_H
