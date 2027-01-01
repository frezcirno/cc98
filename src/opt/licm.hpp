#pragma once

#include <algorithm>
#include <queue>
#include <string>
#include <unordered_set>
#include <vector>

#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Natural Loop Detection + Pure Function Analysis + Loop-Invariant Code Motion (LICM)
class LICMPass : public Pass {
 public:
  const char* name() const override { return "licm"; }

  bool runModule(ir::Module& mod) override {
    // 1. Identify pure functions (no Load/Store/Alloca and only call other pure functions)
    std::unordered_set<std::string> pureFuncs;
    for (const auto& fn : mod.functions) {
      if (!fn->isDecl) pureFuncs.insert(fn->name);
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto& fn : mod.functions) {
        if (!pureFuncs.count(fn->name)) continue;
        bool isPure = true;
        for (const auto& bb : fn->blocks) {
          for (const auto& inst : bb->insts) {
            if (inst->op == ir::Opcode::Load || inst->op == ir::Opcode::Store ||
                inst->op == ir::Opcode::Alloca) {
              isPure = false;
              break;
            }
            if (inst->op == ir::Opcode::Call && !pureFuncs.count(inst->callee)) {
              isPure = false;
              break;
            }
          }
          if (!isPure) break;
        }
        if (!isPure) {
          pureFuncs.erase(fn->name);
          changed = true;
        }
      }
    }

    bool anyHoisted = false;
    for (auto& fn : mod.functions) {
      if (fn->isDecl) continue;
      if (runOnFunction(*fn, pureFuncs)) {
        fn->rebuildCFG();
        anyHoisted = true;
      }
    }
    return anyHoisted;
  }

 private:
  bool runOnFunction(ir::Function& fn, const std::unordered_set<std::string>& pureFuncs) {
    if (fn.blocks.empty()) return false;
    DomTree dom;
    dom.build(fn);

    bool anyChanged = false;

    for (auto& tailPtr : fn.blocks) {
      ir::BasicBlock* tail = tailPtr.get();
      if (!dom.isReachable(tail)) continue;
      for (ir::BasicBlock* header : tail->succs) {
        if (!dom.dominates(header, tail)) continue;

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

        std::unordered_set<int> loopDefs;
        for (ir::BasicBlock* bb : loopBlocks) {
          for (const auto& inst : bb->insts) {
            if (inst->result >= 0) loopDefs.insert(inst->result);
          }
        }

        bool hoisted = true;
        while (hoisted) {
          hoisted = false;
          for (ir::BasicBlock* bb : dom.rpo) {
            if (!loopBlocks.count(bb)) continue;
            for (auto it = bb->insts.begin(); it != bb->insts.end();) {
              ir::Inst* inst = it->get();
              bool canHoist = isHoistable(inst->op) ||
                              (inst->op == ir::Opcode::Call && pureFuncs.count(inst->callee) > 0);
              if (canHoist && inst->result >= 0 && isLoopInvariant(*inst, loopDefs)) {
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
