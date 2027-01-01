#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// SSA Phi Deconstruction:
// 1. Split critical edges targeting blocks that have Phi nodes.
// 2. Lower parallel Phi copies into sequential Copy instructions (breaking cycles via temp vregs).
class PhiElimPass : public Pass {
 public:
  const char* name() const override { return "phi-elim"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    fn.rebuildCFG();

    bool hasAnyPhi = false;
    for (const auto& bb : fn.blocks) {
      if (!bb->insts.empty() && bb->insts.front()->op == ir::Opcode::Phi) {
        hasAnyPhi = true;
        break;
      }
    }
    if (!hasAnyPhi) return false;

    // 1. Split critical edges: P -> S where P has >1 succ and S has Phis
    std::vector<std::pair<ir::BasicBlock*, ir::BasicBlock*>> critEdges;
    for (const auto& bb : fn.blocks) {
      if (bb->insts.empty() || bb->insts.front()->op != ir::Opcode::Phi) continue;
      for (ir::BasicBlock* pred : bb->preds) {
        if (pred->succs.size() > 1) {
          critEdges.push_back({pred, bb.get()});
        }
      }
    }

    for (auto [pred, succ] : critEdges) {
      ir::BasicBlock* mid = fn.createBlock("crit");
      auto br = std::make_unique<ir::Inst>();
      br->op = ir::Opcode::Br;
      br->targetTrue = succ;
      mid->insts.push_back(std::move(br));

      ir::Inst* predTerm = pred->insts.back().get();
      if (predTerm->targetTrue == succ) predTerm->targetTrue = mid;
      if (predTerm->targetFalse == succ) predTerm->targetFalse = mid;
      if (predTerm->switchDefault == succ) predTerm->switchDefault = mid;
      for (auto& [cv, tb] : predTerm->switchCases) {
        if (tb == succ) tb = mid;
      }

      for (auto& inst : succ->insts) {
        if (inst->op != ir::Opcode::Phi) break;
        for (auto& [val, fromBB] : inst->phiIncoming) {
          if (fromBB == pred) fromBB = mid;
        }
      }
    }
    fn.rebuildCFG();

    // 2. Collect parallel copies per predecessor block: pred -> list of (dstVReg, srcOperand)
    std::unordered_map<ir::BasicBlock*, std::vector<std::pair<int, ir::Operand>>> copiesByPred;
    for (auto& bb : fn.blocks) {
      for (auto& inst : bb->insts) {
        if (inst->op != ir::Opcode::Phi) break;
        for (const auto& [val, predBB] : inst->phiIncoming) {
          if (val.isVReg() && val.vreg == inst->result) continue;
          copiesByPred[predBB].push_back({inst->result, val});
        }
      }
      // Remove all Phi instructions from this block
      bb->insts.erase(
          std::remove_if(bb->insts.begin(), bb->insts.end(),
                         [](const std::unique_ptr<ir::Inst>& p) { return p->op == ir::Opcode::Phi; }),
          bb->insts.end());
    }

    // 3. Sequentialize parallel copies into each predecessor right before its terminator
    for (auto& [predBB, pending] : copiesByPred) {
      std::vector<std::unique_ptr<ir::Inst>> emitted;

      auto emitCopy = [&](int dst, ir::Operand src) {
        auto c = std::make_unique<ir::Inst>();
        c->op = ir::Opcode::Copy;
        c->type = ir::IRType::I64;
        c->result = dst;
        c->args = {std::move(src)};
        emitted.push_back(std::move(c));
      };

      while (!pending.empty()) {
        // Find a copy (dst <- src) whose dst is not used as a src by any other pending copy
        int readyIdx = -1;
        for (size_t i = 0; i < pending.size(); ++i) {
          int dst = pending[i].first;
          bool dstNeededAsSrc = false;
          for (size_t j = 0; j < pending.size(); ++j) {
            if (i == j) continue;
            if (pending[j].second.isVReg() && pending[j].second.vreg == dst) {
              dstNeededAsSrc = true;
              break;
            }
          }
          if (!dstNeededAsSrc) {
            readyIdx = static_cast<int>(i);
            break;
          }
        }

        if (readyIdx >= 0) {
          auto [dst, src] = pending[readyIdx];
          pending.erase(pending.begin() + readyIdx);
          emitCopy(dst, src);
        } else {
          // Break a cycle by saving pending[0].first into a fresh temp vreg
          int cycleDst = pending[0].first;
          int tmp = fn.allocVReg();
          emitCopy(tmp, ir::Operand::makeVReg(cycleDst));
          for (auto& [d, s] : pending) {
            if (s.isVReg() && s.vreg == cycleDst) {
              s = ir::Operand::makeVReg(tmp);
            }
          }
        }
      }

      // Insert emitted copies right before predBB's terminator
      auto insertPos = predBB->insts.end() - 1;
      for (auto& inst : emitted) {
        insertPos = predBB->insts.insert(insertPos, std::move(inst)) + 1;
      }
    }

    return true;
  }
};

}  // namespace cc98::opt
