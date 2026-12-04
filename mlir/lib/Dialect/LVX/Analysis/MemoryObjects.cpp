//===- MemoryObjects.cpp - Which accesses provably touch disjoint storage -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Dialect/LVX/Analysis/MemoryObjects.h"
#include "mlir/Dialect/LVX/Analysis/AddressAnalysis.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Interfaces/ViewLikeInterface.h"

using namespace mlir;
using namespace mlir::lvx;

MemoryObject mlir::lvx::memoryObjectOf(Value memref, bool assumeDistinct) {
  MemoryObject o;
  Value v = memref;
  while (true) {
    Operation *def = v.getDefiningOp();
    if (!def)
      break;
    if (def->hasTrait<OpTrait::DistinctObjectsTrait>()) {
      unsigned k = cast<OpResult>(v).getResultNumber();
      o.distinct.push_back({def, k});
      v = def->getOperand(k);
      continue;
    }
    if (auto view = dyn_cast<ViewLikeOpInterface>(def)) {
      if (view.getViewDest() != v)
        return o; // a result that is not the view: untraced
      v = view.getViewSource();
      continue;
    }
    break;
  }
  if (auto arg = dyn_cast<BlockArgument>(v)) {
    auto func = dyn_cast<func::FuncOp>(arg.getOwner()->getParentOp());
    if (!func || arg.getOwner() != &func.getBody().front())
      return o; // a loop's iter_arg, a successor operand: untraced
    o.root = v;
    o.isolated = assumeDistinct ||
                 func.getArgAttr(arg.getArgNumber(), kAssertNoaliasAttr);
    return o;
  }
  Operation *def = v.getDefiningOp();
  if (def && hasSingleEffect<MemoryEffects::Allocate>(def, v)) {
    o.root = v;
    o.isolated = true;
  }
  return o;
}

bool mlir::lvx::provablyDisjoint(const MemoryObject &a, const MemoryObject &b) {
  for (auto [opA, kA] : a.distinct)
    for (auto [opB, kB] : b.distinct)
      if (opA == opB && kA != kB)
        return true;
  if (!a.root || !b.root || a.root == b.root)
    return false;
  return a.isolated || b.isolated;
}

void mlir::lvx::tagAccess(Operation *access, const MemoryObject &object,
                          llvm::DenseMap<void *, int64_t> &ids) {
  Builder b(access->getContext());
  auto idOf = [&](void *key) {
    auto [it, fresh] = ids.try_emplace(key, (int64_t)ids.size());
    return it->second;
  };
  if (object.root)
    access->setAttr(kObjectAttr,
                    b.getDenseI64ArrayAttr(
                        {idOf(object.root.getAsOpaquePointer()),
                         object.isolated ? 1 : 0}));
  if (!object.distinct.empty()) {
    SmallVector<int64_t> pairs;
    for (auto [op, k] : object.distinct) {
      pairs.push_back(idOf(op));
      pairs.push_back(k);
    }
    access->setAttr(kDistinctAttr, b.getDenseI64ArrayAttr(pairs));
  }
}

void mlir::lvx::copyMemoryTags(Operation *from, Operation *to) {
  for (StringRef name :
       {kObjectAttr.data(), kDistinctAttr.data(), kFrameAttr.data()})
    if (Attribute a = from->getAttr(name))
      to->setAttr(name, a);
}

void mlir::lvx::tagFrameAccesses(Value frameBase) {
  UnitAttr unit = UnitAttr::get(frameBase.getContext());
  // The frame base as the access's BASE (its role from LVXMemoryAccess.inc),
  // not as a stored value or a register offset.
  for (Operation *op : frameBase.getUsers())
    if (baseOf(op) == frameBase)
      op->setAttr(kFrameAttr, unit);
}

bool mlir::lvx::accessesDisjoint(Operation *a, Operation *b) {
  if (a->hasAttr(kFrameAttr) != b->hasAttr(kFrameAttr))
    return true;
  auto da = a->getAttrOfType<DenseI64ArrayAttr>(kDistinctAttr);
  auto db = b->getAttrOfType<DenseI64ArrayAttr>(kDistinctAttr);
  if (da && db)
    for (size_t i = 0; i + 1 < da.size(); i += 2)
      for (size_t j = 0; j + 1 < db.size(); j += 2)
        if (da[i] == db[j] && da[i + 1] != db[j + 1])
          return true;
  auto oa = a->getAttrOfType<DenseI64ArrayAttr>(kObjectAttr);
  auto ob = b->getAttrOfType<DenseI64ArrayAttr>(kObjectAttr);
  if (!oa || !ob || oa.size() != 2 || ob.size() != 2 || oa[0] == ob[0])
    return false;
  return oa[1] || ob[1];
}
