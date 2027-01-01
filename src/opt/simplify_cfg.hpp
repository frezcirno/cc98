#pragma once

#include <algorithm>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

class SimplifyCFGPass : public Pass {
 public:
  const char* name() const override { return "simplify-cfg"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    bool anyChanged = false;
    bool iterChanged = true;

    while (iterChanged) {
      iterChanged = false;
      fn.rebuildCFG();

      // 1. Fold constant CondBr -> Br (or CondBr with identical targets -> Br)
      for (auto& bb : fn.blocks) {
        if (bb->insts.empty()) continue;
        ir::Inst* term = bb->insts.back().get();
        if (term->op == ir::Opcode::CondBr) {
          if (term->targetTrue == term->targetFalse) {
            term->op = ir::Opcode::Br;
            term->args.clear();
            term->targetFalse = nullptr;
            iterChanged = true;
          } else if (term->args[0].isImm()) {
            ir::BasicBlock* chosen = (term->args[0].imm != 0) ? term->targetTrue : term->targetFalse;
            ir::BasicBlock* dropped = (term->args[0].imm != 0) ? term->targetFalse : term->targetTrue;
            // Remove this block from dropped's phi nodes
            for (auto& inst : dropped->insts) {
              if (inst->op != ir::Opcode::Phi) break;
              inst->phiIncoming.erase(
                  std::remove_if(inst->phiIncoming.begin(), inst->phiIncoming.end(),
                                 [&](const auto& pair) { return pair.second == bb.get(); }),
                  inst->phiIncoming.end());
            }
            term->op = ir::Opcode::Br;
            term->args.clear();
            term->targetTrue = chosen;
            term->targetFalse = nullptr;
            iterChanged = true;
          }
        }
      }

      if (iterChanged) fn.rebuildCFG();

      // 2. Remove unreachable blocks
      std::unordered_set<ir::BasicBlock*> reachable;
      auto dfs = [&](auto& self, ir::BasicBlock* bb) -> void {
        if (!reachable.insert(bb).second) return;
        for (ir::BasicBlock* s : bb->succs) self(self, s);
      };
      dfs(dfs, fn.blocks.front().get());

      if (reachable.size() < fn.blocks.size()) {
        // Strip unreachable predecessors from phi nodes of reachable blocks
        for (auto& bb : fn.blocks) {
          if (!reachable.count(bb.get())) continue;
          for (auto& inst : bb->insts) {
            if (inst->op != ir::Opcode::Phi) break;
            inst->phiIncoming.erase(
                std::remove_if(inst->phiIncoming.begin(), inst->phiIncoming.end(),
                               [&](const auto& pair) { return !reachable.count(pair.second); }),
                inst->phiIncoming.end());
          }
        }
        fn.blocks.erase(
            std::remove_if(fn.blocks.begin(), fn.blocks.end(),
                           [&](const std::unique_ptr<ir::BasicBlock>& b) {
                             return !reachable.count(b.get());
                           }),
            fn.blocks.end());
        iterChanged = true;
        fn.rebuildCFG();
      }

      // 3. Merge A -> B when A ends in unconditional Br B, B != entry, B has sole pred A, no Phis
      for (size_t i = 0; i < fn.blocks.size(); ++i) {
        ir::BasicBlock* a = fn.blocks[i].get();
        if (a->insts.empty()) continue;
        ir::Inst* term = a->insts.back().get();
        if (term->op != ir::Opcode::Br) continue;
        ir::BasicBlock* b = term->targetTrue;
        if (!b || b == a || b == fn.blocks.front().get()) continue;
        if (b->preds.size() != 1 || b->preds[0] != a) continue;
        if (!b->insts.empty() && b->insts.front()->op == ir::Opcode::Phi) continue;

        // Update any Phi in b's successors that referenced b -> now references a
        for (ir::BasicBlock* succ : b->succs) {
          for (auto& inst : succ->insts) {
            if (inst->op != ir::Opcode::Phi) break;
            for (auto& [val, predBB] : inst->phiIncoming) {
              if (predBB == b) predBB = a;
            }
          }
        }

        // Remove A's Br and splice B's instructions into A
        a->insts.pop_back();
        for (auto& inst : b->insts) {
          a->insts.push_back(std::move(inst));
        }
        fn.blocks.erase(
            std::remove_if(fn.blocks.begin(), fn.blocks.end(),
                           [&](const std::unique_ptr<ir::BasicBlock>& p) { return p.get() == b; }),
            fn.blocks.end());
        iterChanged = true;
        break;
      }

      anyChanged |= iterChanged;
    }

    return anyChanged;
  }
};

}  // namespace cc98::opt
