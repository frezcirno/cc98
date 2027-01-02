#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Exact per-instruction liveness interference + Copy Coalescing + empty trampoline bypass.
// Runs after PhiElimPass to eliminate loop back-edge copies and empty critical-edge blocks.
class CopyCoalescePass : public Pass {
 public:
  const char* name() const override { return "copy-coalesce"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    bool anyChanged = false;

    std::unordered_set<int> paramVRegs;
    std::unordered_set<int> allocaVRegs;
    for (const auto& p : fn.params) paramVRegs.insert(p.vreg);
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca && inst->result >= 0) {
          allocaVRegs.insert(inst->result);
        }
      }
    }

    // Iterate coalescing until fixpoint (bounded for safety)
    for (int round = 0; round < 8; ++round) {
      fn.rebuildCFG();

      // Only endpoints of register copies can become representatives. Liveness
      // is independent per vreg, so dropping all other vertices preserves every
      // interference query below. In particular, a large by-value argument
      // should not create a quadratic graph of unrelated argument chunks.
      std::vector<bool> candidate(fn.nextVReg, false);
      bool hasCopies = false;
      for (const auto& bb : fn.blocks) {
        for (const auto& inst : bb->insts) {
          if (inst->op != ir::Opcode::Copy || inst->result < 0 || inst->args.empty() ||
              !inst->args[0].isVReg()) continue;
          candidate[inst->result] = candidate[inst->args[0].vreg] = true;
          hasCopies = true;
        }
      }
      if (!hasCopies) break;

      // 1. Exact backward block liveness for copy candidates
      std::unordered_map<ir::BasicBlock*, std::unordered_set<int>> useSet, defSet, liveIn, liveOut;
      for (auto& bb : fn.blocks) {
        auto& u = useSet[bb.get()];
        auto& d = defSet[bb.get()];
        for (const auto& inst : bb->insts) {
          for (const auto& arg : inst->args) {
            if (arg.isVReg() && candidate[arg.vreg] && !d.count(arg.vreg)) u.insert(arg.vreg);
          }
          if (inst->result >= 0 && candidate[inst->result]) d.insert(inst->result);
        }
      }

      bool livenessChanged = true;
      while (livenessChanged) {
        livenessChanged = false;
        for (auto it = fn.blocks.rbegin(); it != fn.blocks.rend(); ++it) {
          ir::BasicBlock* bb = it->get();
          std::unordered_set<int> newOut;
          for (ir::BasicBlock* s : bb->succs) {
            for (int v : liveIn[s]) newOut.insert(v);
          }
          std::unordered_set<int> newIn = useSet[bb];
          for (int v : newOut) {
            if (!defSet[bb].count(v)) newIn.insert(v);
          }
          if (newOut != liveOut[bb] || newIn != liveIn[bb]) {
            liveOut[bb] = std::move(newOut);
            liveIn[bb] = std::move(newIn);
            livenessChanged = true;
          }
        }
      }

      // 2. Build exact per-instruction interference graph
      std::unordered_map<int, std::unordered_set<int>> interfere;
      for (auto& bb : fn.blocks) {
        std::unordered_set<int> live = liveOut[bb.get()];
        for (auto it = bb->insts.rbegin(); it != bb->insts.rend(); ++it) {
          const ir::Inst* inst = it->get();
          if (inst->result >= 0 && candidate[inst->result]) {
            int d = inst->result;
            int copySrc = (inst->op == ir::Opcode::Copy && !inst->args.empty() &&
                           inst->args[0].isVReg())
                              ? inst->args[0].vreg
                              : -1;
            for (int v : live) {
              if (v != d && v != copySrc) {
                interfere[d].insert(v);
                interfere[v].insert(d);
              }
            }
            live.erase(d);
          }
          for (const auto& arg : inst->args) {
            if (arg.isVReg() && candidate[arg.vreg]) live.insert(arg.vreg);
          }
        }
      }

      // 3. Coalesce non-interfering Copy(dst, src) pairs
      std::unordered_map<int, int> alias;
      auto findRep = [&](int v) {
        while (alias.count(v)) v = alias[v];
        return v;
      };

      bool roundChanged = false;
      for (auto& bb : fn.blocks) {
        for (auto& inst : bb->insts) {
          if (inst->op != ir::Opcode::Copy || inst->result < 0 || inst->args.empty() ||
              !inst->args[0].isVReg()) {
            continue;
          }
          int d = findRep(inst->result);
          int s = findRep(inst->args[0].vreg);
          if (d == s) continue;
          // Never coalesce Alloca vregs (fixed stack frame addresses, not mutable vregs)
          if (allocaVRegs.count(d) || allocaVRegs.count(s)) continue;
          if (paramVRegs.count(d) && paramVRegs.count(s)) continue;
          if (interfere[d].count(s)) continue;

          // Keep parameter vreg as the representative
          int keep = paramVRegs.count(s) ? s : d;
          int drop = (keep == s) ? d : s;
          alias[drop] = keep;
          for (int nb : interfere[drop]) {
            interfere[keep].insert(nb);
            interfere[nb].insert(keep);
          }
          roundChanged = true;
        }
      }

      if (!roundChanged) break;
      anyChanged = true;

      // Apply vreg rewrites and remove self-copies
      for (auto& bb : fn.blocks) {
        for (auto& inst : bb->insts) {
          if (inst->result >= 0) inst->result = findRep(inst->result);
          for (auto& arg : inst->args) {
            if (arg.isVReg()) arg.vreg = findRep(arg.vreg);
          }
        }
        bb->insts.erase(
            std::remove_if(bb->insts.begin(), bb->insts.end(),
                           [](const std::unique_ptr<ir::Inst>& p) {
                             return p->op == ir::Opcode::Copy && p->result >= 0 &&
                                    !p->args.empty() && p->args[0].isVReg() &&
                                    p->args[0].vreg == p->result;
                           }),
            bb->insts.end());
      }
    }

    // 4. Bypass & remove empty trampoline blocks (single `Br target` instruction, non-entry)
    bool bypassed = true;
    while (bypassed) {
      bypassed = false;
      ir::BasicBlock* entry = fn.blocks.front().get();
      for (size_t i = 1; i < fn.blocks.size(); ++i) {
        ir::BasicBlock* bb = fn.blocks[i].get();
        if (bb->insts.size() == 1 && bb->insts[0]->op == ir::Opcode::Br) {
          ir::BasicBlock* target = bb->insts[0]->targetTrue;
          if (!target || target == bb) continue;
          for (auto& other : fn.blocks) {
            if (other->insts.empty()) continue;
            ir::Inst* term = other->insts.back().get();
            if (term->targetTrue == bb) term->targetTrue = target;
            if (term->targetFalse == bb) term->targetFalse = target;
            if (term->switchDefault == bb) term->switchDefault = target;
            for (auto& [cv, tb] : term->switchCases) {
              if (tb == bb) tb = target;
            }
          }
          if (bb != entry) {
            fn.blocks.erase(fn.blocks.begin() + static_cast<ptrdiff_t>(i));
            bypassed = true;
            anyChanged = true;
            break;
          }
        }
      }
    }

    if (anyChanged) fn.rebuildCFG();
    return anyChanged;
  }
};

}  // namespace cc98::opt
