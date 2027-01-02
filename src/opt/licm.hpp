#pragma once

#include <algorithm>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "const_fold_dce.hpp"
#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Natural Loop Detection + Pure Function Analysis + Loop-Invariant Code Motion (LICM)
class LICMPass : public Pass {
 public:
  const char* name() const override { return "licm"; }

  bool runModule(ir::Module& mod) override {
    // A pure call can still trap or diverge on a zero-trip path. Start with
    // straight-line, non-trapping leaves. Close over already proven callees
    // only, so neither loops nor recursive cycles become speculatable.
    std::unordered_set<std::string> safeCalls;
    bool changed;
    do {
      changed = false;
      for (const auto& fn : mod.functions) {
        if (fn->isDecl || fn->blocks.size() != 1 || safeCalls.count(fn->name)) continue;
        const auto& insts = fn->blocks.front()->insts;
        if (insts.empty() || insts.back()->op != ir::Opcode::Ret) continue;
        bool safe = true;
        for (const auto& inst : insts) {
          if (isHoistable(inst->op) || inst->op == ir::Opcode::Ret) continue;
          if (inst->op == ir::Opcode::Call && !inst->indirect && safeCalls.count(inst->callee)) continue;
          safe = false;
          break;
        }
        if (safe) {
          safeCalls.insert(fn->name);
          changed = true;
        }
      }
    } while (changed);

    // Pure loops may diverge. They can move only when the original first
    // iteration necessarily starts with the call.
    std::unordered_set<std::string> pureLoops;
    for (const auto& fn : mod.functions) {
      if (fn->isDecl || fn->blocks.size() < 2) continue;
      bool pure = true;
      for (const auto& bb : fn->blocks) {
        for (const auto& inst : bb->insts) {
          if (!isHoistable(inst->op) && !inst->isTerminator() && inst->op != ir::Opcode::Phi) {
            pure = false;
            break;
          }
        }
        if (!pure) break;
      }
      if (pure) pureLoops.insert(fn->name);
    }

    bool anyHoisted = false;
    for (auto& fn : mod.functions) {
      if (fn->isDecl) continue;
      if (runOnFunction(*fn, safeCalls, pureLoops)) {
        fn->rebuildCFG();
        anyHoisted = true;
      }
    }
    return anyHoisted;
  }

 private:
  // Prove the initial guard using only entry values of header phis. Bail
  // out on any unknown or potentially effectful instruction along the path.
  static ir::Inst* firstBodyCall(ir::BasicBlock* header, ir::BasicBlock* preheader) {
    size_t n = header->insts.size();
    if (n < 2) return nullptr;
    auto& term = *header->insts.back();
    auto& cmp = *header->insts[n - 2];
    if (cmp.op != ir::Opcode::ICmp || term.op != ir::Opcode::CondBr ||
        !term.args[0].isVReg() || term.args[0].vreg != cmp.result) return nullptr;
    ir::Inst initial = cmp;
    for (size_t i = 0; i + 2 < n; ++i) {
      auto& phi = *header->insts[i];
      if (phi.op != ir::Opcode::Phi) return nullptr;
      for (auto& arg : initial.args) {
        if (!arg.isVReg() || arg.vreg != phi.result) continue;
        for (const auto& [value, from] : phi.phiIncoming) {
          if (from == preheader && value.isImm()) arg = value;
        }
      }
    }
    auto taken = ConstFoldDCEPass::tryFold(initial);
    if (!taken.isImm()) return nullptr;
    auto* body = taken.imm ? term.targetTrue : term.targetFalse;
    if (body == header || body->insts.empty()) return nullptr;
    auto* first = body->insts.front().get();
    return first->op == ir::Opcode::Call ? first : nullptr;
  }

  bool runOnFunction(ir::Function& fn, const std::unordered_set<std::string>& safeCalls,
                     const std::unordered_set<std::string>& pureLoops) {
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

        ir::Inst* guaranteed = pureLoops.empty() ? nullptr : firstBodyCall(header, preheader);
        bool hoisted = true;
        while (hoisted) {
          hoisted = false;
          for (ir::BasicBlock* bb : dom.rpo) {
            if (!loopBlocks.count(bb)) continue;
            for (auto it = bb->insts.begin(); it != bb->insts.end();) {
              ir::Inst* inst = it->get();
              bool canHoist = isHoistable(inst->op);
              if (inst->op == ir::Opcode::Call && !inst->indirect && inst->ret2 == 0) {
                canHoist = safeCalls.count(inst->callee) ||
                           (inst == guaranteed && pureLoops.count(inst->callee));
              }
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

        // Materialize & hoist loop-invariant Global base addresses used in Gep
        // (up to 2 per loop when the loop has no calls, to avoid spilling).
        bool loopHasCall = false;
        std::unordered_map<std::string, int> globalGepCount;
        for (ir::BasicBlock* bb : loopBlocks) {
          for (const auto& inst : bb->insts) {
            if (inst->op == ir::Opcode::Call) loopHasCall = true;
            if (inst->op == ir::Opcode::Gep && !inst->args.empty() && inst->args[0].isGlobal()) {
              globalGepCount[inst->args[0].globalName]++;
            }
          }
        }
        if (!loopHasCall && !globalGepCount.empty() && globalGepCount.size() <= 2) {
          for (const auto& [gname, cnt] : globalGepCount) {
            int baseVReg = fn.newVReg();
            auto mat = std::make_unique<ir::Inst>();
            mat->op = ir::Opcode::Gep;
            mat->result = baseVReg;
            mat->type = ir::IRType::Ptr;
            mat->args = {ir::Operand::makeGlobal(gname), ir::Operand::makeImm(0)};
            mat->gepStride = 1;
            preheader->insts.insert(preheader->insts.end() - 1, std::move(mat));
            for (ir::BasicBlock* bb : loopBlocks) {
              for (auto& inst : bb->insts) {
                if (inst->op == ir::Opcode::Gep && !inst->args.empty() &&
                    inst->args[0].isGlobal() && inst->args[0].globalName == gname) {
                  inst->args[0] = ir::Operand::makeVReg(baseVReg);
                }
              }
            }
            anyChanged = true;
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
      case ir::Opcode::LShr:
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
