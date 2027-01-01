#pragma once

#include <algorithm>
#include <memory>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Branchless If-Conversion (SSA form):
// Converts small pure triangle (`if (c) x = f(x);`) and diamond (`if (c) x = a; else x = b;`)
// control-flow patterns into straight-line `select` instructions, eliminating branch mispredictions.
class IfConvertPass : public Pass {
 public:
  const char* name() const override { return "if-convert"; }

  static bool isPureSpeculatable(const ir::Inst* inst) {
    switch (inst->op) {
      case ir::Opcode::Add:
      case ir::Opcode::Sub:
      case ir::Opcode::Mul:
      case ir::Opcode::And:
      case ir::Opcode::Or:
      case ir::Opcode::Xor:
      case ir::Opcode::Shl:
      case ir::Opcode::AShr:
      case ir::Opcode::LShr:
      case ir::Opcode::Neg:
      case ir::Opcode::Not:
      case ir::Opcode::LNot:
      case ir::Opcode::ICmp:
      case ir::Opcode::Copy:
      case ir::Opcode::Select:
        return true;
      default:
        return false;
    }
  }

  static bool isSimplePureBlock(const ir::BasicBlock* bb, const ir::BasicBlock* expectedPred,
                                const ir::BasicBlock* expectedSucc, size_t maxPureInsts = 2) {
    if (!bb || bb->preds.size() != 1 || bb->preds[0] != expectedPred) return false;
    if (bb->insts.empty()) return false;
    const ir::Inst* term = bb->insts.back().get();
    if (term->op != ir::Opcode::Br || term->targetTrue != expectedSucc) return false;
    if (bb->insts.size() - 1 > maxPureInsts) return false;
    for (size_t i = 0; i + 1 < bb->insts.size(); ++i) {
      if (!isPureSpeculatable(bb->insts[i].get())) return false;
    }
    return true;
  }

  static bool operandsEqual(const ir::Operand& a, const ir::Operand& b) {
    if (a.kind != b.kind) return false;
    if (a.isImm()) return a.imm == b.imm;
    if (a.isVReg()) return a.vreg == b.vreg;
    if (a.isGlobal()) return a.globalName == b.globalName;
    return true;
  }

  bool run(ir::Function& fn) override {
    if (fn.blocks.size() < 3) return false;
    bool anyChanged = false;

    bool changed = true;
    while (changed) {
      changed = false;
      fn.rebuildCFG();

      for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
        ir::BasicBlock* P = fn.blocks[bi].get();
        if (P->insts.empty()) continue;
        ir::Inst* term = P->insts.back().get();
        if (term->op != ir::Opcode::CondBr || term->args.empty()) continue;

        ir::BasicBlock* T = term->targetTrue;
        ir::BasicBlock* F = term->targetFalse;
        if (!T || !F || T == F || T == P || F == P) continue;

        ir::Operand cond = term->args[0];
        bool condInverted = false;
        if (cond.isVReg()) {
          for (const auto& inst : P->insts) {
            if (inst->op == ir::Opcode::LNot && inst->result == cond.vreg && !inst->args.empty()) {
              cond = inst->args[0];
              condInverted = true;
              break;
            }
          }
        }

        // Case 1: Triangle P -> T -> F and P -> F (merge = F, side = T)
        // or Triangle P -> F -> T and P -> T (merge = T, side = F)
        ir::BasicBlock* side = nullptr;
        ir::BasicBlock* merge = nullptr;
        bool sideIsTrue = false;

        if (isSimplePureBlock(T, P, F) && F->preds.size() == 2) {
          side = T;
          merge = F;
          sideIsTrue = true;
        } else if (isSimplePureBlock(F, P, T) && T->preds.size() == 2) {
          side = F;
          merge = T;
          sideIsTrue = false;
        }
        if (condInverted) sideIsTrue = !sideIsTrue;

        if (side && merge) {
          // Verify all Phis in merge only reference P and side
          bool ok = true;
          size_t phiCount = 0;
          for (const auto& inst : merge->insts) {
            if (inst->op != ir::Opcode::Phi) break;
            ++phiCount;
            if (inst->phiIncoming.size() != 2) {
              ok = false;
              break;
            }
          }
          if (!ok || phiCount > 4) continue;

          // Remove P's CondBr
          P->insts.pop_back();

          // Move side's pure instructions into P
          for (size_t k = 0; k + 1 < side->insts.size(); ++k) {
            P->insts.push_back(std::move(side->insts[k]));
          }

          // Convert merge's Phis into Select instructions in P
          for (size_t k = 0; k < phiCount; ++k) {
            ir::Inst* phi = merge->insts[k].get();
            ir::Operand vSide, vPred;
            for (const auto& inc : phi->phiIncoming) {
              if (inc.second == side) vSide = inc.first;
              else if (inc.second == P) vPred = inc.first;
            }
            ir::Operand tVal = sideIsTrue ? vSide : vPred;
            ir::Operand fVal = sideIsTrue ? vPred : vSide;

            auto sel = std::make_unique<ir::Inst>();
            sel->result = phi->result;
            sel->type = phi->type;
            if (operandsEqual(tVal, fVal)) {
              sel->op = ir::Opcode::Copy;
              sel->args = {tVal};
            } else {
              sel->op = ir::Opcode::Select;
              sel->args = {cond, tVal, fVal};
            }
            P->insts.push_back(std::move(sel));
          }

          // Erase Phis from merge
          merge->insts.erase(merge->insts.begin(), merge->insts.begin() + phiCount);

          // Append Br merge to P
          auto br = std::make_unique<ir::Inst>();
          br->op = ir::Opcode::Br;
          br->targetTrue = merge;
          P->insts.push_back(std::move(br));

          // Remove dead side block
          fn.blocks.erase(
              std::remove_if(fn.blocks.begin(), fn.blocks.end(),
                             [&](const std::unique_ptr<ir::BasicBlock>& b) { return b.get() == side; }),
              fn.blocks.end());

          changed = true;
          anyChanged = true;
          break;
        }

        // Case 2: Diamond P -> T -> M and P -> F -> M
        if (!T->insts.empty() && T->insts.back()->op == ir::Opcode::Br &&
            !F->insts.empty() && F->insts.back()->op == ir::Opcode::Br &&
            T->insts.back()->targetTrue == F->insts.back()->targetTrue) {
          ir::BasicBlock* M = T->insts.back()->targetTrue;
          if (!M || M == P || M == T || M == F || M->preds.size() != 2) continue;
          if (!isSimplePureBlock(T, P, M) || !isSimplePureBlock(F, P, M)) continue;

          bool ok = true;
          size_t phiCount = 0;
          for (const auto& inst : M->insts) {
            if (inst->op != ir::Opcode::Phi) break;
            ++phiCount;
            if (inst->phiIncoming.size() != 2) {
              ok = false;
              break;
            }
          }
          if (!ok || phiCount > 4) continue;

          P->insts.pop_back();
          for (size_t k = 0; k + 1 < T->insts.size(); ++k) P->insts.push_back(std::move(T->insts[k]));
          for (size_t k = 0; k + 1 < F->insts.size(); ++k) P->insts.push_back(std::move(F->insts[k]));

          for (size_t k = 0; k < phiCount; ++k) {
            ir::Inst* phi = M->insts[k].get();
            ir::Operand vT, vF;
            for (const auto& inc : phi->phiIncoming) {
              if (inc.second == T) vT = inc.first;
              else if (inc.second == F) vF = inc.first;
            }
            if (condInverted) std::swap(vT, vF);
            auto sel = std::make_unique<ir::Inst>();
            sel->result = phi->result;
            sel->type = phi->type;
            if (operandsEqual(vT, vF)) {
              sel->op = ir::Opcode::Copy;
              sel->args = {vT};
            } else {
              sel->op = ir::Opcode::Select;
              sel->args = {cond, vT, vF};
            }
            P->insts.push_back(std::move(sel));
          }

          M->insts.erase(M->insts.begin(), M->insts.begin() + phiCount);

          auto br = std::make_unique<ir::Inst>();
          br->op = ir::Opcode::Br;
          br->targetTrue = M;
          P->insts.push_back(std::move(br));

          fn.blocks.erase(
              std::remove_if(fn.blocks.begin(), fn.blocks.end(),
                             [&](const std::unique_ptr<ir::BasicBlock>& b) {
                               return b.get() == T || b.get() == F;
                             }),
              fn.blocks.end());

          changed = true;
          anyChanged = true;
          break;
        }
      }
    }

    if (anyChanged) fn.rebuildCFG();
    return anyChanged;
  }
};

}  // namespace cc98::opt
