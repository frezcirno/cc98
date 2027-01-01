#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Module-level Function Inlining (supports optional bounded recursive self-inlining for -O3)
class InlinePass : public Pass {
 public:
  explicit InlinePass(size_t maxInsts = 32, bool allowSelfInline = false, int maxSelfUnrolls = 1)
      : maxInsts_(maxInsts), allowSelfInline_(allowSelfInline), maxSelfUnrolls_(maxSelfUnrolls) {}
  const char* name() const override { return allowSelfInline_ ? "self-inline" : "inline"; }

  bool runModule(ir::Module& mod) override {
    bool anyChanged = false;

    for (auto& callerPtr : mod.functions) {
      ir::Function& caller = *callerPtr;
      if (caller.isDecl) continue;

      if (allowSelfInline_) {
        if (caller.isVariadic || caller.ret2 != 0) continue;
        for (int round = 0; round < maxSelfUnrolls_; ++round) {
          // Snapshot current function size and call sites before cloning into itself
          size_t curInsts = 0;
          std::vector<std::pair<size_t, size_t>> selfSites;
          for (size_t bi = 0; bi < caller.blocks.size(); ++bi) {
            curInsts += caller.blocks[bi]->insts.size();
            for (size_t ii = 0; ii < caller.blocks[bi]->insts.size(); ++ii) {
              ir::Inst* inst = caller.blocks[bi]->insts[ii].get();
              if (inst->op == ir::Opcode::Call && inst->callee == caller.name &&
                  inst->args.size() == caller.params.size()) {
                selfSites.push_back({bi, ii});
              }
            }
          }
          if (selfSites.empty() || curInsts > maxInsts_) break;

          // Inline the first self-call site using a frozen snapshot of caller's blocks
          // Note: snapshot via copying block pointers & inst counts before mutation
          inlineSelfCallSite(caller, selfSites[0].first, selfSites[0].second);
          caller.rebuildCFG();
          anyChanged = true;
        }
        continue;
      }

      bool changed = true;
      int inlineBudget = 8;
      while (changed && inlineBudget-- > 0) {
        changed = false;
        for (size_t bi = 0; bi < caller.blocks.size() && !changed; ++bi) {
          ir::BasicBlock* callBB = caller.blocks[bi].get();
          for (size_t ii = 0; ii < callBB->insts.size(); ++ii) {
            ir::Inst* callInst = callBB->insts[ii].get();
            if (callInst->op != ir::Opcode::Call) continue;

            ir::Function* callee = mod.findFunction(callInst->callee);
            if (!isInlineCandidate(caller, callee, callInst->args.size())) continue;

            inlineCallSite(caller, bi, ii, *callee);
            caller.rebuildCFG();
            changed = true;
            anyChanged = true;
            break;
          }
        }
      }
    }
    return anyChanged;
  }

 private:
  void inlineSelfCallSite(ir::Function& fn, size_t callBBIdx, size_t callInstIdx) {
    // Deep-clone `fn` into a temporary standalone Function, then inline that clone into `fn`
    ir::Function snap(fn.name, fn.retType, false);
    snap.params = fn.params;
    std::unordered_map<const ir::BasicBlock*, ir::BasicBlock*> bmap;
    for (const auto& bb : fn.blocks) {
      snap.blocks.push_back(std::make_unique<ir::BasicBlock>(bb->name));
      bmap[bb.get()] = snap.blocks.back().get();
    }
    for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
      ir::BasicBlock* dst = snap.blocks[bi].get();
      for (const auto& inst : fn.blocks[bi]->insts) {
        auto c = std::make_unique<ir::Inst>(*inst);
        if (c->targetTrue) c->targetTrue = bmap[c->targetTrue];
        if (c->targetFalse) c->targetFalse = bmap[c->targetFalse];
        if (c->switchDefault) c->switchDefault = bmap[c->switchDefault];
        for (auto& [cv, tb] : c->switchCases) tb = bmap[tb];
        for (auto& [v, pbb] : c->phiIncoming) pbb = bmap[pbb];
        dst->insts.push_back(std::move(c));
      }
    }
    inlineCallSite(fn, callBBIdx, callInstIdx, snap);
  }
  bool isInlineCandidate(const ir::Function& caller, const ir::Function* callee,
                         size_t argCount) const {
    if (!callee || callee->isDecl || callee->isVariadic || callee->ret2 != 0) return false;
    if (callee->name == caller.name || callee->name == "main") return false;
    if (callee->blocks.empty() || callee->params.size() != argCount) return false;

    size_t total = 0;
    for (const auto& bb : callee->blocks) {
      total += bb->insts.size();
      for (const auto& inst : bb->insts) {
        // Avoid inlining recursive callees
        if (inst->op == ir::Opcode::Call && inst->callee == callee->name) return false;
      }
    }
    return total <= maxInsts_;
  }

  void inlineCallSite(ir::Function& caller, size_t callBBIdx, size_t callInstIdx,
                      const ir::Function& callee) {
    ir::BasicBlock* callBB = caller.blocks[callBBIdx].get();
    std::unique_ptr<ir::Inst> callOwned = std::move(callBB->insts[callInstIdx]);
    int callResult = callOwned->result;
    std::vector<ir::Operand> callArgs = callOwned->args;

    // 1. Create afterBB containing instructions after the call
    ir::BasicBlock* afterBB = caller.createBlock("inl.after");
    for (size_t k = callInstIdx + 1; k < callBB->insts.size(); ++k) {
      afterBB->insts.push_back(std::move(callBB->insts[k]));
    }
    callBB->insts.resize(callInstIdx);

    // Update Phi nodes in original successors of callBB: pred callBB -> afterBB
    for (ir::BasicBlock* succ : callBB->succs) {
      for (auto& inst : succ->insts) {
        if (inst->op != ir::Opcode::Phi) break;
        for (auto& [val, predBB] : inst->phiIncoming) {
          if (predBB == callBB) predBB = afterBB;
        }
      }
    }

    // 2. Map callee blocks -> freshly created blocks in caller
    std::unordered_map<const ir::BasicBlock*, ir::BasicBlock*> blockMap;
    for (const auto& cbb : callee.blocks) {
      blockMap[cbb.get()] = caller.createBlock("inl." + callee.name);
    }

    // Map callee vregs -> operands in caller
    std::unordered_map<int, ir::Operand> valMap;
    for (size_t i = 0; i < callee.params.size(); ++i) {
      valMap[callee.params[i].vreg] = callArgs[i];
    }
    for (const auto& cbb : callee.blocks) {
      for (const auto& inst : cbb->insts) {
        if (inst->result >= 0) {
          valMap[inst->result] = ir::Operand::makeVReg(caller.allocVReg());
        }
      }
    }

    auto remapOp = [&](const ir::Operand& op) -> ir::Operand {
      if (op.isVReg()) {
        auto it = valMap.find(op.vreg);
        if (it != valMap.end()) return it->second;
      }
      return op;
    };

    // 3. Clone instructions into caller
    std::vector<std::pair<ir::Operand, ir::BasicBlock*>> retIncoming;
    ir::BasicBlock* callerEntry = caller.blocks.front().get();

    for (const auto& cbb : callee.blocks) {
      ir::BasicBlock* dstBB = blockMap[cbb.get()];
      for (const auto& inst : cbb->insts) {
        if (inst->op == ir::Opcode::Ret) {
          if (callResult >= 0) {
            ir::Operand rv = inst->args.empty() ? ir::Operand::makeImm(0) : remapOp(inst->args[0]);
            retIncoming.push_back({rv, dstBB});
          }
          auto br = std::make_unique<ir::Inst>();
          br->op = ir::Opcode::Br;
          br->targetTrue = afterBB;
          dstBB->insts.push_back(std::move(br));
          continue;
        }

        auto cloned = std::make_unique<ir::Inst>();
        cloned->op = inst->op;
        cloned->type = inst->type;
        cloned->pred = inst->pred;
        cloned->callee = inst->callee;
        cloned->allocSlots = inst->allocSlots;
        cloned->gepStride = inst->gepStride;
        cloned->memWidth = inst->memWidth;
        cloned->memUnsigned = inst->memUnsigned;
        cloned->memFloat32 = inst->memFloat32;
        cloned->argFloat = inst->argFloat;
        cloned->retFloat = inst->retFloat;
        cloned->retExt = inst->retExt;
        cloned->indirect = inst->indirect;
        cloned->argStack = inst->argStack;
        cloned->ret2 = inst->ret2;
        if (inst->result >= 0) cloned->result = valMap[inst->result].vreg;
        for (const auto& arg : inst->args) cloned->args.push_back(remapOp(arg));
        if (inst->targetTrue) cloned->targetTrue = blockMap[inst->targetTrue];
        if (inst->targetFalse) cloned->targetFalse = blockMap[inst->targetFalse];
        if (inst->switchDefault) cloned->switchDefault = blockMap[inst->switchDefault];
        for (const auto& [cv, tb] : inst->switchCases) {
          cloned->switchCases.push_back({cv, blockMap[tb]});
        }
        for (const auto& [v, pbb] : inst->phiIncoming) {
          cloned->phiIncoming.push_back({remapOp(v), blockMap[pbb]});
        }

        if (cloned->op == ir::Opcode::Alloca) {
          // Hoist cloned allocas to caller's entry block
          auto pos = callerEntry->insts.begin();
          while (pos != callerEntry->insts.end() && (*pos)->op == ir::Opcode::Alloca) ++pos;
          callerEntry->insts.insert(pos, std::move(cloned));
        } else {
          dstBB->insts.push_back(std::move(cloned));
        }
      }
    }

    // 4. Connect callBB -> clonedEntry
    auto entryBr = std::make_unique<ir::Inst>();
    entryBr->op = ir::Opcode::Br;
    entryBr->targetTrue = blockMap[callee.blocks.front().get()];
    callBB->insts.push_back(std::move(entryBr));

    // 5. Merge return values into callResult at the top of afterBB
    if (callResult >= 0 && !retIncoming.empty()) {
      auto phi = std::make_unique<ir::Inst>();
      phi->op = ir::Opcode::Phi;
      phi->type = ir::IRType::I64;
      phi->result = callResult;
      phi->phiIncoming = std::move(retIncoming);
      afterBB->insts.insert(afterBB->insts.begin(), std::move(phi));
    }
  }

  size_t maxInsts_;
  bool allowSelfInline_;
  int maxSelfUnrolls_;
};

}  // namespace cc98::opt
