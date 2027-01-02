#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Tail-Recursion Elimination (TRE) with Additive Accumulator Introduction:
// Converts both direct tail recursion (`return f(args)`) and associative additive
// recursion (`return other + f(args)`, e.g. `fib(n-1) + fib(n-2)`) into a loop.
class TREPass : public Pass {
 public:
  const char* name() const override { return "tre"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty() || fn.isDecl || fn.isVariadic || fn.ret2 != 0) return false;
    // Skip functions with allocas (looping back to entry would re-use stack slots unsafely)
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca || inst->op == ir::Opcode::DynAlloca) return false;
      }
    }

    // Count vreg uses to verify single-use call results
    std::unordered_map<int, int> useCount;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        for (const auto& arg : inst->args) {
          if (arg.isVReg()) useCount[arg.vreg]++;
        }
        for (const auto& [v, _] : inst->phiIncoming) {
          if (v.isVReg()) useCount[v.vreg]++;
        }
      }
    }

    enum class TailKind { Direct, AddAccum };
    struct TailSite {
      ir::BasicBlock* bb;
      TailKind kind;
      std::vector<ir::Operand> callArgs;
      ir::Operand accumOther;  // for AddAccum
    };

    std::vector<TailSite> sites;
    bool needsAccum = false;

    for (auto& bbPtr : fn.blocks) {
      ir::BasicBlock* bb = bbPtr.get();
      size_t n = bb->insts.size();
      if (n < 2) continue;
      ir::Inst* ret = bb->insts[n - 1].get();
      if (ret->op != ir::Opcode::Ret) continue;

      // Case A: direct tail call: `%c = call @fn(args); ret %c` (or void)
      ir::Inst* prev = bb->insts[n - 2].get();
      if (prev->op == ir::Opcode::Call && prev->callee == fn.name &&
          prev->args.size() == fn.params.size()) {
        bool matchesRet =
            (ret->args.empty() && prev->result < 0) ||
            (ret->args.size() == 1 && ret->args[0].isVReg() && ret->args[0].vreg == prev->result &&
             useCount[prev->result] == 1);
        if (matchesRet) {
          sites.push_back({bb, TailKind::Direct, prev->args, ir::Operand::makeNone()});
          continue;
        }
      }

      // Case B: additive accumulator tail call:
      //   `%c = call @fn(args); %s = add %other, %c; ret %s`
      if (n >= 3 && ret->args.size() == 1 && ret->args[0].isVReg()) {
        ir::Inst* addInst = bb->insts[n - 2].get();
        ir::Inst* callInst = bb->insts[n - 3].get();
        if (addInst->op == ir::Opcode::Add && addInst->result == ret->args[0].vreg &&
            useCount[addInst->result] == 1 && callInst->op == ir::Opcode::Call &&
            callInst->callee == fn.name && callInst->args.size() == fn.params.size() &&
            callInst->result >= 0 && useCount[callInst->result] == 1) {
          ir::Operand other = ir::Operand::makeNone();
          if (addInst->args[0].isVReg() && addInst->args[0].vreg == callInst->result) {
            other = addInst->args[1];
          } else if (addInst->args[1].isVReg() && addInst->args[1].vreg == callInst->result) {
            other = addInst->args[0];
          }
          if (!other.isNone()) {
            sites.push_back({bb, TailKind::AddAccum, callInst->args, other});
            needsAccum = true;
          }
        }
      }
    }

    if (sites.empty()) return false;

    std::unordered_set<ir::BasicBlock*> tailBlocks;
    for (const auto& s : sites) tailBlocks.insert(s.bb);

    // 1. Insert a new preheader block at blocks[0] branching to oldEntry (the new loop header)
    ir::BasicBlock* oldEntry = fn.blocks.front().get();
    auto preheaderPtr = std::make_unique<ir::BasicBlock>("tre.pre." + std::to_string(fn.nextBlockId++));
    ir::BasicBlock* preheader = preheaderPtr.get();
    auto brToLoop = std::make_unique<ir::Inst>();
    brToLoop->op = ir::Opcode::Br;
    brToLoop->targetTrue = oldEntry;
    preheader->insts.push_back(std::move(brToLoop));
    fn.blocks.insert(fn.blocks.begin(), std::move(preheaderPtr));

    // 2. Create Phi nodes at top of oldEntry for each parameter
    std::unordered_map<int, int> paramToPhi;
    std::vector<ir::Inst*> paramPhis;
    for (const auto& p : fn.params) {
      int phiId = fn.allocVReg();
      auto phi = std::make_unique<ir::Inst>();
      phi->op = ir::Opcode::Phi;
      phi->type = p.type;
      phi->result = phiId;
      phi->phiIncoming.push_back({ir::Operand::makeVReg(p.vreg), preheader});
      paramPhis.push_back(phi.get());
      paramToPhi[p.vreg] = phiId;
      oldEntry->insts.insert(oldEntry->insts.begin(), std::move(phi));
    }

    // Rewrite all uses of original param vregs to their new Phi vregs (except in paramPhis)
    std::unordered_set<ir::Inst*> createdPhis(paramPhis.begin(), paramPhis.end());
    auto rewriteParam = [&](ir::Operand& op) {
      if (op.isVReg()) {
        auto it = paramToPhi.find(op.vreg);
        if (it != paramToPhi.end()) op = ir::Operand::makeVReg(it->second);
      }
    };
    for (size_t bi = 1; bi < fn.blocks.size(); ++bi) {
      for (auto& inst : fn.blocks[bi]->insts) {
        if (createdPhis.count(inst.get())) continue;
        for (auto& arg : inst->args) rewriteParam(arg);
        for (auto& [val, _] : inst->phiIncoming) rewriteParam(val);
      }
    }
    for (auto& s : sites) {
      for (auto& arg : s.callArgs) rewriteParam(arg);
      rewriteParam(s.accumOther);
    }

    // 3. If accumulator is needed, add `%acc = phi [0, %preheader], ...` and update non-tail Rets
    ir::Inst* accPhi = nullptr;
    if (needsAccum) {
      int accId = fn.allocVReg();
      auto phi = std::make_unique<ir::Inst>();
      phi->op = ir::Opcode::Phi;
      phi->type = ir::IRType::I64;
      phi->result = accId;
      phi->phiIncoming.push_back({ir::Operand::makeImm(0), preheader});
      accPhi = phi.get();
      oldEntry->insts.insert(oldEntry->insts.begin(), std::move(phi));

      for (size_t bi = 1; bi < fn.blocks.size(); ++bi) {
        ir::BasicBlock* bb = fn.blocks[bi].get();
        if (tailBlocks.count(bb) || bb->insts.empty()) continue;
        ir::Inst* term = bb->insts.back().get();
        if (term->op == ir::Opcode::Ret && term->args.size() == 1) {
          int sumId = fn.allocVReg();
          auto add = std::make_unique<ir::Inst>();
          add->op = ir::Opcode::Add;
          add->type = ir::IRType::I64;
          add->result = sumId;
          add->args = {ir::Operand::makeVReg(accId), term->args[0]};
          term->args[0] = ir::Operand::makeVReg(sumId);
          bb->insts.insert(bb->insts.end() - 1, std::move(add));
        }
      }
    }

    // 4. Rewrite each tail-call block to update Phis and branch back to oldEntry
    for (auto& s : sites) {
      ir::BasicBlock* bb = s.bb;
      if (s.kind == TailKind::Direct) {
        bb->insts.pop_back();  // Ret
        bb->insts.pop_back();  // Call
        if (accPhi) {
          accPhi->phiIncoming.push_back({ir::Operand::makeVReg(accPhi->result), bb});
        }
      } else {
        bb->insts.pop_back();  // Ret
        bb->insts.pop_back();  // Add
        bb->insts.pop_back();  // Call
        int nextAcc = fn.allocVReg();
        auto add = std::make_unique<ir::Inst>();
        add->op = ir::Opcode::Add;
        add->type = ir::IRType::I64;
        add->result = nextAcc;
        add->args = {ir::Operand::makeVReg(accPhi->result), s.accumOther};
        bb->insts.push_back(std::move(add));
        accPhi->phiIncoming.push_back({ir::Operand::makeVReg(nextAcc), bb});
      }

      for (size_t i = 0; i < paramPhis.size(); ++i) {
        paramPhis[i]->phiIncoming.push_back({s.callArgs[i], bb});
      }

      auto br = std::make_unique<ir::Inst>();
      br->op = ir::Opcode::Br;
      br->targetTrue = oldEntry;
      bb->insts.push_back(std::move(br));
    }

    fn.rebuildCFG();
    return true;
  }
};

}  // namespace cc98::opt
