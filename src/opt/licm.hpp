#pragma once

#include <algorithm>
#include <queue>
#include <unordered_set>
#include <vector>

#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Natural Loop Detection + Loop-Invariant Code Motion (LICM)
class LICMPass : public Pass {
 public:
  const char* name() const override { return "licm"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    DomTree dom;
    dom.build(fn);

    bool anyChanged = false;

    // 1. Discover natural loops via back-edges (tail -> header where header dominates tail)
    for (auto& tailPtr : fn.blocks) {
      ir::BasicBlock* tail = tailPtr.get();
      if (!dom.isReachable(tail)) continue;
      for (ir::BasicBlock* header : tail->succs) {
        if (!dom.dominates(header, tail)) continue;

        // Collect natural loop body by reverse BFS from tail to header
        std::unordered_set<ir::BasicBlock*> loopBlocks;
        loopBlocks.insert(header);
        if (loopBlocks.insert(tail).second) {
          std::queue<ir::BasicBlock*> q;
          q.push(tail);
          while (!q.empty()) {
            ir::BasicBlock* cur = q.front();
            q.pop();
            for (ir::BasicBlock* p : cur->preds) {
              if (loopBlocks.insert(p).second) q.push(p);
            }
          }
        }

        // Find unique outside preheader ending in unconditional Br header
        ir::BasicBlock* preheader = nullptr;
        int outsidePreds = 0;
        for (ir::BasicBlock* p : header->preds) {
          if (!loopBlocks.count(p)) {
            ++outsidePreds;
            preheader = p;
          }
        }
        if (outsidePreds != 1 || !preheader || preheader->insts.empty() ||
            preheader->insts.back()->op != ir::Opcode::Br ||
            preheader->insts.back()->targetTrue != header) {
          continue;
        }

        // Collect all vregs defined inside the loop
        std::unordered_set<int> loopDefs;
        for (ir::BasicBlock* bb : loopBlocks) {
          for (const auto& inst : bb->insts) {
            if (inst->result >= 0) loopDefs.insert(inst->result);
          }
        }

        // Iteratively hoist loop-invariant pure instructions into preheader
        bool hoisted = true;
        while (hoisted) {
          hoisted = false;
          for (ir::BasicBlock* bb : dom.rpo) {
            if (!loopBlocks.count(bb)) continue;
            for (auto it = bb->insts.begin(); it != bb->insts.end();) {
              ir::Inst* inst = it->get();
              if (isHoistable(inst->op) && inst->result >= 0 &&
                  isLoopInvariant(*inst, loopDefs)) {
                loopDefs.erase(inst->result);
                auto owned = std::move(*it);
                it = bb->insts.erase(it);
                preheader->insts.insert(preheader->insts.end() - 1, std::move(owned));
                hoisted = true;
                anyChanged = true;
              } else {
                ++it;
              }
            }
          }
        }
      }
    }

    return anyChanged;
  }

 private:
  static bool isHoistable(ir::Opcode op) {
    switch (op) {
      case ir::Opcode::Add:
      case ir::Opcode::Sub:
      case ir::Opcode::Mul:
      case ir::Opcode::And:
      case ir::Opcode::Or:
      case ir::Opcode::Xor:
      case ir::Opcode::Shl:
      case ir::Opcode::AShr:
      case ir::Opcode::Neg:
      case ir::Opcode::Not:
      case ir::Opcode::LNot:
      case ir::Opcode::ICmp:
      case ir::Opcode::Gep:
        return true;
      default:
        return false;
    }
  }

  static bool isLoopInvariant(const ir::Inst& inst, const std::unordered_set<int>& loopDefs) {
    for (const auto& arg : inst.args) {
      if (arg.isVReg() && loopDefs.count(arg.vreg)) return false;
    }
    return true;
  }
};

}  // namespace cc98::opt
