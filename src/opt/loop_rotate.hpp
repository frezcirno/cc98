#pragma once

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Loop Rotation: converts top-tested loops (header: phi* + icmp + condbr body, exit)
// into bottom-tested loops (guard in preheader, back-edge test in latch) so the inner
// loop executes a single conditional branch with zero unconditional back-edge jmp.
class LoopRotatePass : public Pass {
 public:
  const char* name() const override { return "loop-rotate"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    bool anyChanged = false;
    bool changed = true;

    while (changed) {
      changed = false;
      DomTree dom;
      dom.build(fn);

      for (auto& tailPtr : fn.blocks) {
        ir::BasicBlock* latch = tailPtr.get();
        if (!dom.isReachable(latch) || latch->insts.empty()) continue;
        if (latch->insts.back()->op != ir::Opcode::Br) continue;
        ir::BasicBlock* header = latch->insts.back()->targetTrue;
        if (!header || header == latch || !dom.dominates(header, latch)) continue;

        // Collect natural loop body
        std::unordered_set<ir::BasicBlock*> loopBlocks;
        loopBlocks.insert(header);
        if (loopBlocks.insert(latch).second) {
          std::queue<ir::BasicBlock*> q;
          q.push(latch);
          while (!q.empty()) {
            ir::BasicBlock* cur = q.front();
            q.pop();
            for (ir::BasicBlock* p : cur->preds) {
              if (loopBlocks.insert(p).second) q.push(p);
            }
          }
        }

        // Require exactly 2 preds of header: 1 outside preheader (Br header) + 1 inside latch
        if (header->preds.size() != 2) continue;
        ir::BasicBlock* preheader = nullptr;
        for (ir::BasicBlock* p : header->preds) {
          if (p != latch) preheader = p;
        }
        if (!preheader || loopBlocks.count(preheader) || preheader->insts.empty() ||
            preheader->insts.back()->op != ir::Opcode::Br ||
            preheader->insts.back()->targetTrue != header) {
          continue;
        }

        // Header must contain ONLY: Phi* + single ICmp + CondBr(icmp, body, exit)
        if (header->insts.size() < 2) continue;
        ir::Inst* term = header->insts.back().get();
        ir::Inst* cmp = header->insts[header->insts.size() - 2].get();
        if (term->op != ir::Opcode::CondBr || cmp->op != ir::Opcode::ICmp) continue;
        if (!term->args[0].isVReg() || term->args[0].vreg != cmp->result) continue;

        bool onlyPhisBeforeCmp = true;
        for (size_t i = 0; i + 2 < header->insts.size(); ++i) {
          if (header->insts[i]->op != ir::Opcode::Phi) {
            onlyPhisBeforeCmp = false;
            break;
          }
        }
        if (!onlyPhisBeforeCmp) continue;

        ir::BasicBlock* body = term->targetTrue;
        ir::BasicBlock* exitBB = term->targetFalse;
        if (!body || !exitBB || !loopBlocks.count(body) || loopBlocks.count(exitBB)) continue;
        if (body == header) continue;
        // Require exitBB to have header as its sole predecessor so we can safely insert exit Phis
        if (exitBB->preds.size() != 1 || exitBB->preds[0] != header) continue;

        // Build maps of header Phi -> (preheader value, latch value)
        std::unordered_map<int, ir::Operand> preMap, latchMap;
        std::vector<int> headerPhis;
        for (size_t i = 0; i + 2 < header->insts.size(); ++i) {
          ir::Inst* phi = header->insts[i].get();
          headerPhis.push_back(phi->result);
          for (const auto& [val, predBB] : phi->phiIncoming) {
            if (predBB == preheader) preMap[phi->result] = val;
            if (predBB == latch) latchMap[phi->result] = val;
          }
        }

        // Make sure cmp's result is not used outside header
        bool cmpUsedElsewhere = false;
        for (const auto& bb : fn.blocks) {
          if (bb.get() == header) continue;
          for (const auto& inst : bb->insts) {
            for (const auto& arg : inst->args) {
              if (arg.isVReg() && arg.vreg == cmp->result) cmpUsedElsewhere = true;
            }
            for (const auto& [v, _] : inst->phiIncoming) {
              if (v.isVReg() && v.vreg == cmp->result) cmpUsedElsewhere = true;
            }
          }
        }
        if (cmpUsedElsewhere) continue;

        // Helper to substitute operands using a map
        auto subst = [](ir::Operand op, const std::unordered_map<int, ir::Operand>& m) {
          if (op.isVReg()) {
            auto it = m.find(op.vreg);
            if (it != m.end()) return it->second;
          }
          return op;
        };

        // Outside uses of header Phis must all be dominated by exitBB; uses reached through
        // other loop exits (e.g. an early `return ts;` inside the body) keep seeing the header
        // Phi itself and would be broken by the exit-Phi rewrite below.
        bool badOutsideUse = false;
        {
          std::unordered_set<int> phiSet(headerPhis.begin(), headerPhis.end());
          for (const auto& bb : fn.blocks) {
            if (loopBlocks.count(bb.get())) continue;
            bool uses = false;
            for (const auto& inst : bb->insts) {
              for (const auto& arg : inst->args) {
                if (arg.isVReg() && phiSet.count(arg.vreg)) uses = true;
              }
              for (const auto& [v, pred] : inst->phiIncoming) {
                if (v.isVReg() && phiSet.count(v.vreg) &&
                    (!dom.isReachable(pred) || !dom.dominates(exitBB, pred))) {
                  badOutsideUse = true;
                }
              }
            }
            if (uses && (!dom.isReachable(bb.get()) || !dom.dominates(exitBB, bb.get()))) badOutsideUse = true;
          }
        }
        if (badOutsideUse) continue;

        // 1. For any header Phi used outside the loop, insert a merging Phi in exitBB
        std::unordered_map<int, int> outsidePhiMap;
        std::unordered_set<int> createdExitPhis;
        for (int phiId : headerPhis) {
          bool usedOutside = false;
          for (const auto& bb : fn.blocks) {
            if (loopBlocks.count(bb.get())) continue;
            for (const auto& inst : bb->insts) {
              for (const auto& arg : inst->args) {
                if (arg.isVReg() && arg.vreg == phiId) usedOutside = true;
              }
              for (const auto& [v, _] : inst->phiIncoming) {
                if (v.isVReg() && v.vreg == phiId) usedOutside = true;
              }
            }
          }
          if (usedOutside) {
            int exitVReg = fn.allocVReg();
            auto exitPhi = std::make_unique<ir::Inst>();
            exitPhi->op = ir::Opcode::Phi;
            exitPhi->type = ir::IRType::I64;
            exitPhi->result = exitVReg;
            exitPhi->phiIncoming.push_back({preMap[phiId], preheader});
            exitPhi->phiIncoming.push_back({latchMap[phiId], latch});
            exitBB->insts.insert(exitBB->insts.begin(), std::move(exitPhi));
            outsidePhiMap[phiId] = exitVReg;
            createdExitPhis.insert(exitVReg);
          }
        }

        if (!outsidePhiMap.empty()) {
          for (auto& bb : fn.blocks) {
            if (loopBlocks.count(bb.get())) continue;
            for (auto& inst : bb->insts) {
              if (inst->op == ir::Opcode::Phi && bb.get() == exitBB &&
                  createdExitPhis.count(inst->result)) {
                continue;
              }
              for (auto& arg : inst->args) {
                if (arg.isVReg() && outsidePhiMap.count(arg.vreg)) {
                  arg = ir::Operand::makeVReg(outsidePhiMap[arg.vreg]);
                }
              }
              for (auto& [v, _] : inst->phiIncoming) {
                if (v.isVReg() && outsidePhiMap.count(v.vreg)) {
                  v = ir::Operand::makeVReg(outsidePhiMap[v.vreg]);
                }
              }
            }
          }
        }

        // 2. Replace preheader's Br header with guard ICmp + CondBr(header, exitBB)
        preheader->insts.pop_back();
        int preCmpId = fn.allocVReg();
        auto preCmp = std::make_unique<ir::Inst>();
        preCmp->op = ir::Opcode::ICmp;
        preCmp->type = ir::IRType::I64;
        preCmp->pred = cmp->pred;
        preCmp->result = preCmpId;
        preCmp->args = {subst(cmp->args[0], preMap), subst(cmp->args[1], preMap)};
        preheader->insts.push_back(std::move(preCmp));

        auto preBr = std::make_unique<ir::Inst>();
        preBr->op = ir::Opcode::CondBr;
        preBr->args = {ir::Operand::makeVReg(preCmpId)};
        preBr->targetTrue = header;
        preBr->targetFalse = exitBB;
        preheader->insts.push_back(std::move(preBr));

        // 3. Replace latch's Br header with bottom-test ICmp + CondBr(header, exitBB)
        latch->insts.pop_back();
        int latchCmpId = fn.allocVReg();
        auto latchCmp = std::make_unique<ir::Inst>();
        latchCmp->op = ir::Opcode::ICmp;
        latchCmp->type = ir::IRType::I64;
        latchCmp->pred = cmp->pred;
        latchCmp->result = latchCmpId;
        latchCmp->args = {subst(cmp->args[0], latchMap), subst(cmp->args[1], latchMap)};
        latch->insts.push_back(std::move(latchCmp));

        auto latchBr = std::make_unique<ir::Inst>();
        latchBr->op = ir::Opcode::CondBr;
        latchBr->args = {ir::Operand::makeVReg(latchCmpId)};
        latchBr->targetTrue = header;
        latchBr->targetFalse = exitBB;
        latch->insts.push_back(std::move(latchBr));

        // 4. Replace header's ICmp + CondBr with unconditional Br body
        header->insts.pop_back();  // CondBr
        header->insts.pop_back();  // ICmp
        auto hdrBr = std::make_unique<ir::Inst>();
        hdrBr->op = ir::Opcode::Br;
        hdrBr->targetTrue = body;
        header->insts.push_back(std::move(hdrBr));

        fn.rebuildCFG();
        changed = true;
        anyChanged = true;
        break;
      }
    }

    return anyChanged;
  }
};

}  // namespace cc98::opt
