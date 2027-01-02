#pragma once

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Promotes non-address-taken scalar allocas into SSA registers with Phi nodes (Cytron et al.)
class Mem2RegPass : public Pass {
 public:
  const char* name() const override { return "mem2reg"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;

    // 1. Find candidate scalar allocas (allocSlots == 1)
    std::unordered_set<int> promotable;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca && inst->allocSlots == 1) {
          promotable.insert(inst->result);
        }
      }
    }
    if (promotable.empty()) return false;

    // 2. Disqualify any alloca whose address escapes (used outside Load.args[0] or Store.args[1])
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Load) {
          // args[0] is fine
          continue;
        }
        if (inst->op == ir::Opcode::Store) {
          // args[0] is the value being stored: if it's an alloca, its address escapes!
          if (inst->args[0].isVReg()) promotable.erase(inst->args[0].vreg);
          continue;
        }
        for (const auto& arg : inst->args) {
          if (arg.isVReg()) promotable.erase(arg.vreg);
        }
        for (const auto& [val, _] : inst->phiIncoming) {
          if (val.isVReg()) promotable.erase(val.vreg);
        }
      }
    }
    if (promotable.empty()) return false;

    // Only promote allocas accessed with a single uniform width (no type punning through memory)
    {
      std::unordered_map<int, int> width;
      std::unordered_map<int, bool> f32;
      for (const auto& bb : fn.blocks) {
        for (const auto& inst : bb->insts) {
          int a = -1;
          if (inst->op == ir::Opcode::Load && inst->args[0].isVReg()) a = inst->args[0].vreg;
          if (inst->op == ir::Opcode::Store && inst->args[1].isVReg()) a = inst->args[1].vreg;
          if (a < 0 || !promotable.count(a)) continue;
          if (inst->memVolatile || inst->memFloat32) {
            // Keep 32-bit float allocas in memory so cvtsd2ss/cvtss2sd rounding is preserved.
            promotable.erase(a);
            continue;
          }
          auto it = width.find(a);
          if (it == width.end()) {
            width[a] = inst->memWidth;
            f32[a] = inst->memFloat32;
          } else if (it->second != inst->memWidth || f32[a] != inst->memFloat32) {
            promotable.erase(a);
          }
        }
      }
    }
    if (promotable.empty()) return false;

    DomTree dom;
    dom.build(fn);

    // 3. Seed live-in sets from loads that precede the first local store.
    // A block can be both a definition and a live-in block (e.g. ++x).
    std::unordered_map<int, std::unordered_set<ir::BasicBlock*>> liveIn;
    std::unordered_map<int, std::unordered_set<ir::BasicBlock*>> defBlocks;
    for (auto& bb : fn.blocks) {
      if (!dom.isReachable(bb.get())) continue;
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Store && inst->args[1].isVReg() &&
            promotable.count(inst->args[1].vreg)) {
          defBlocks[inst->args[1].vreg].insert(bb.get());
        } else if (inst->op == ir::Opcode::Load && inst->args[0].isVReg()) {
          int id = inst->args[0].vreg;
          if (promotable.count(id) && !defBlocks[id].count(bb.get())) {
            liveIn[id].insert(bb.get());
          }
        }
      }
    }

    // 4. Insert Phi nodes at iterated dominance frontiers
    // Map: phi Inst* -> which alloca vreg it represents
    std::unordered_map<ir::Inst*, int> phiToAlloca;
    for (int allocaId : promotable) {
      // Work backwards until a definition kills the incoming value.
      // Defining blocks that also read the old value are already seeds.
      auto& live = liveIn[allocaId];
      auto& defs = defBlocks[allocaId];
      if (live.empty() || defs.empty()) continue;
      std::vector<ir::BasicBlock*> pending(live.begin(), live.end());
      while (!pending.empty()) {
        ir::BasicBlock* b = pending.back();
        pending.pop_back();
        for (ir::BasicBlock* pred : b->preds) {
          if (dom.isReachable(pred) && !defs.count(pred) && live.insert(pred).second) {
            pending.push_back(pred);
          }
        }
      }

      std::unordered_set<ir::BasicBlock*> hasPhi;
      std::queue<ir::BasicBlock*> worklist;
      for (ir::BasicBlock* db : defs) worklist.push(db);

      while (!worklist.empty()) {
        ir::BasicBlock* x = worklist.front();
        worklist.pop();
        for (ir::BasicBlock* y : dom.df[x]) {
          if (live.count(y) && hasPhi.insert(y).second) {
            auto phi = std::make_unique<ir::Inst>();
            phi->op = ir::Opcode::Phi;
            phi->type = ir::IRType::I64;
            phi->result = fn.allocVReg();
            ir::Inst* raw = phi.get();
            y->insts.insert(y->insts.begin(), std::move(phi));
            phiToAlloca[raw] = allocaId;
            if (!defs.count(y)) {
              worklist.push(y);
            }
          }
        }
      }
    }

    // 5. Rename variables along Dominator Tree DFS
    std::unordered_map<int, std::vector<ir::Operand>> stacks;
    for (int allocaId : promotable) {
      stacks[allocaId].push_back(ir::Operand::makeImm(0));  // default undef -> 0
    }
    std::unordered_map<int, ir::Operand> replacements;
    std::unordered_set<ir::Inst*> toRemove;

    auto resolve = [&](ir::Operand& op) {
      while (op.isVReg()) {
        auto it = replacements.find(op.vreg);
        if (it == replacements.end()) break;
        op = it->second;
      }
    };

    auto rename = [&](auto& self, ir::BasicBlock* bb) -> void {
      std::unordered_map<int, int> pushCount;

      for (auto& instPtr : bb->insts) {
        ir::Inst* inst = instPtr.get();
        if (inst->op == ir::Opcode::Phi) {
          auto it = phiToAlloca.find(inst);
          if (it != phiToAlloca.end()) {
            int allocaId = it->second;
            stacks[allocaId].push_back(ir::Operand::makeVReg(inst->result));
            pushCount[allocaId]++;
          }
          continue;
        }

        // Rewrite operands first
        for (auto& arg : inst->args) resolve(arg);

        if (inst->op == ir::Opcode::Alloca && promotable.count(inst->result)) {
          toRemove.insert(inst);
        } else if (inst->op == ir::Opcode::Load && inst->args[0].isVReg() &&
                   promotable.count(inst->args[0].vreg)) {
          int allocaId = inst->args[0].vreg;
          replacements[inst->result] = stacks[allocaId].back();
          toRemove.insert(inst);
        } else if (inst->op == ir::Opcode::Store && inst->args[1].isVReg() &&
                   promotable.count(inst->args[1].vreg)) {
          int allocaId = inst->args[1].vreg;
          stacks[allocaId].push_back(inst->args[0]);
          pushCount[allocaId]++;
          toRemove.insert(inst);
        }
      }

      // Fill Phi incoming values for each successor
      for (ir::BasicBlock* succ : bb->succs) {
        for (auto& instPtr : succ->insts) {
          ir::Inst* inst = instPtr.get();
          if (inst->op != ir::Opcode::Phi) break;
          auto it = phiToAlloca.find(inst);
          if (it != phiToAlloca.end()) {
            ir::Operand val = stacks[it->second].back();
            resolve(val);
            inst->phiIncoming.push_back({val, bb});
          }
        }
      }

      for (ir::BasicBlock* child : dom.children[bb]) {
        self(self, child);
      }

      for (const auto& [allocaId, cnt] : pushCount) {
        for (int i = 0; i < cnt; ++i) stacks[allocaId].pop_back();
      }
    };

    rename(rename, fn.blocks.front().get());

    // Final sweep to resolve any remaining references (e.g. in unreachable blocks) and erase dead insts
    for (auto& bb : fn.blocks) {
      for (auto& inst : bb->insts) {
        for (auto& arg : inst->args) resolve(arg);
        for (auto& [val, _] : inst->phiIncoming) resolve(val);
      }
      bb->insts.erase(
          std::remove_if(bb->insts.begin(), bb->insts.end(),
                         [&](const std::unique_ptr<ir::Inst>& p) { return toRemove.count(p.get()) > 0; }),
          bb->insts.end());
    }

    return true;
  }
};

}  // namespace cc98::opt
