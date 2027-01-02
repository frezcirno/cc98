#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Small Inner-Loop Unrolling (-O3):
// Unrolls rotated single-block constant-trip inner loops (either fully when small,
// or by 4x/2x when trip count is an exact multiple) to amortize branch and IV overhead.
class LoopUnrollPass : public Pass {
 public:
  const char* name() const override { return "loop-unroll"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.size() < 2) return false;
    bool anyChanged = false;

    for (auto& bbPtr : fn.blocks) {
      ir::BasicBlock* L = bbPtr.get();
      if (L->preds.size() != 2 || L->insts.size() < 3 || L->insts.size() > 18) continue;

      ir::BasicBlock* preheader = nullptr;
      bool selfLoop = false;
      for (ir::BasicBlock* p : L->preds) {
        if (p == L) selfLoop = true;
        else preheader = p;
      }
      if (!selfLoop || !preheader || preheader->insts.empty()) continue;
      if (preheader->insts.back()->op != ir::Opcode::Br ||
          preheader->insts.back()->targetTrue != L) {
        continue;
      }

      ir::Inst* term = L->insts.back().get();
      ir::Inst* cmp = L->insts[L->insts.size() - 2].get();
      if (term->op != ir::Opcode::CondBr || cmp->op != ir::Opcode::ICmp) continue;
      if (!term->args[0].isVReg() || term->args[0].vreg != cmp->result) continue;
      if (term->targetTrue != L || term->targetFalse == L) continue;
      ir::BasicBlock* exitBB = term->targetFalse;

      // Disallow calls, allocas, or terminators inside L
      size_t firstNonPhi = 0;
      bool okBody = true;
      std::vector<ir::Inst*> phis;
      std::unordered_map<int, ir::Inst*> defInL;
      for (size_t i = 0; i + 1 < L->insts.size(); ++i) {
        ir::Inst* in = L->insts[i].get();
        if (in->op == ir::Opcode::Phi) {
          if (firstNonPhi != i || in->phiIncoming.size() != 2 || in->result < 0) {
            okBody = false;
            break;
          }
          phis.push_back(in);
          ++firstNonPhi;
        } else if (in->op == ir::Opcode::Call || in->op == ir::Opcode::Alloca ||
                   in->op == ir::Opcode::DynAlloca || in->op == ir::Opcode::VaStart ||
                   in->op == ir::Opcode::CallRet2 || in->isTerminator()) {
          okBody = false;
          break;
        }
        if (in->result >= 0) defInL[in->result] = in;
      }
      if (!okBody || phis.empty()) continue;

      // Make sure cmp->result is only used by term (and nothing non-Phi inside L is used outside L
      // except through exitBB Phis)
      std::unordered_set<int> defsSet;
      for (const auto& [v, _] : defInL) defsSet.insert(v);
      bool badOutsideUse = false;
      for (const auto& other : fn.blocks) {
        if (other.get() == L) continue;
        for (const auto& in : other->insts) {
          for (const auto& a : in->args) {
            if (a.isVReg() && defsSet.count(a.vreg)) badOutsideUse = true;
          }
          for (const auto& [v, pbb] : in->phiIncoming) {
            if (v.isVReg() && defsSet.count(v.vreg)) {
              if (other.get() != exitBB || pbb != L || v.vreg == cmp->result) badOutsideUse = true;
            }
          }
        }
      }
      if (badOutsideUse) continue;
      for (size_t i = firstNonPhi; i + 2 < L->insts.size(); ++i) {
        for (const auto& a : L->insts[i]->args) {
          if (a.isVReg() && a.vreg == cmp->result) badOutsideUse = true;
        }
      }
      if (badOutsideUse) continue;

      // Match constant-trip counting IV tested by cmp:
      // cmp: ICmp(LT/LE/NE, ivNext, boundImm) where iv = Phi([initImm, preheader], [ivNext, L])
      // and ivNext = Add(iv, stepImm) with stepImm > 0
      if (!cmp->args[0].isVReg() || !cmp->args[1].isImm()) continue;
      if (cmp->pred != ir::ICmpPred::LT && cmp->pred != ir::ICmpPred::LE &&
          cmp->pred != ir::ICmpPred::NE) {
        continue;
      }
      int ivNextVReg = cmp->args[0].vreg;
      int64_t bound = cmp->args[1].imm;
      ir::Inst* ivPhi = nullptr;
      int64_t initVal = 0;
      for (ir::Inst* p : phis) {
        ir::Operand preOp, backOp;
        for (const auto& [op, pbb] : p->phiIncoming) {
          if (pbb == preheader) preOp = op;
          else if (pbb == L) backOp = op;
        }
        if (preOp.isImm() && backOp.isVReg() && backOp.vreg == ivNextVReg) {
          ivPhi = p;
          initVal = preOp.imm;
          break;
        }
      }
      if (!ivPhi) continue;
      auto addIt = defInL.find(ivNextVReg);
      if (addIt == defInL.end()) continue;
      ir::Inst* addInst = addIt->second;
      if (addInst->op != ir::Opcode::Add || addInst->args.size() != 2 ||
          !addInst->args[0].isVReg() || addInst->args[0].vreg != ivPhi->result ||
          !addInst->args[1].isImm() || addInst->args[1].imm <= 0) {
        continue;
      }
      int64_t step = addInst->args[1].imm;

      // Compute exact trip count (the body in L executes once BEFORE cmp is checked!)
      int64_t trips = 0;
      if (cmp->pred == ir::ICmpPred::LT) {
        if (initVal + step >= bound) trips = 1;
        else trips = 1 + (bound - 1 - initVal) / step;
      } else if (cmp->pred == ir::ICmpPred::LE) {
        if (initVal + step > bound) trips = 1;
        else trips = 1 + (bound - initVal) / step;
      } else {  // NE
        if (bound <= initVal || (bound - initVal) % step != 0) continue;
        trips = (bound - initVal) / step;
      }
      if (trips < 2 || trips > 1024) continue;

      size_t bodyLen = L->insts.size() - 2 - firstNonPhi;  // excludes Phis, cmp, CondBr
      int factor = 1;
      if (trips <= 16 && static_cast<size_t>(trips) * bodyLen <= 64) {
        factor = static_cast<int>(trips);  // full unroll!
      } else if (trips % 4 == 0 && 4 * bodyLen <= 48) {
        factor = 4;
      } else if (trips % 2 == 0 && 2 * bodyLen <= 32) {
        factor = 2;
      }
      if (factor <= 1) continue;

      bool fullUnroll = (factor == trips);

      // Snapshot original body instructions [firstNonPhi .. size - 3] and latch incoming operands
      std::vector<std::unique_ptr<ir::Inst>> origBody;
      for (size_t i = firstNonPhi; i + 2 < L->insts.size(); ++i) {
        origBody.push_back(std::make_unique<ir::Inst>(*L->insts[i]));
      }
      ir::Inst origCmp = *cmp;

      std::unordered_map<int, ir::Operand> latchOpOfPhi;
      std::unordered_map<int, ir::Operand> preOpOfPhi;
      for (ir::Inst* p : phis) {
        for (const auto& [op, pbb] : p->phiIncoming) {
          if (pbb == L) latchOpOfPhi[p->result] = op;
          else if (pbb == preheader) preOpOfPhi[p->result] = op;
        }
      }

      auto remap = [](const ir::Operand& op, const std::unordered_map<int, ir::Operand>& env) {
        if (op.isVReg()) {
          auto it = env.find(op.vreg);
          if (it != env.end()) return it->second;
        }
        return op;
      };

      // Rebuild L's non-Phi instructions for `factor` unrolled iterations
      L->insts.resize(firstNonPhi);
      std::unordered_map<int, ir::Operand> env;
      if (fullUnroll) {
        for (ir::Inst* p : phis) env[p->result] = preOpOfPhi[p->result];
      }

      int finalCmpVReg = -1;
      std::unordered_map<int, ir::Operand> lastIterMap;
      for (int rep = 0; rep < factor; ++rep) {
        std::unordered_map<int, ir::Operand> iterMap = env;
        for (const auto& tmpl : origBody) {
          auto c = std::make_unique<ir::Inst>(*tmpl);
          for (auto& a : c->args) a = remap(a, iterMap);
          if (c->result >= 0) {
            int nr = (rep == 0 && !fullUnroll) ? c->result : fn.allocVReg();
            iterMap[tmpl->result] = ir::Operand::makeVReg(nr);
            c->result = nr;
          }
          L->insts.push_back(std::move(c));
        }
        if (rep + 1 == factor && !fullUnroll) {
          auto c = std::make_unique<ir::Inst>(origCmp);
          for (auto& a : c->args) a = remap(a, iterMap);
          finalCmpVReg = fn.allocVReg();
          c->result = finalCmpVReg;
          L->insts.push_back(std::move(c));
        }
        if (rep + 1 == factor) lastIterMap = iterMap;
        // Advance loop-carried Phi values for next unrolled replica
        std::unordered_map<int, ir::Operand> nextEnv = iterMap;
        for (ir::Inst* p : phis) {
          nextEnv[p->result] = remap(latchOpOfPhi[p->result], iterMap);
        }
        env = std::move(nextEnv);
      }

      // Update exitBB Phis that read values from L (at the exit of the final replica)
      for (auto& in : exitBB->insts) {
        if (in->op != ir::Opcode::Phi) break;
        for (auto& [v, pbb] : in->phiIncoming) {
          if (pbb == L) v = remap(v, lastIterMap);
        }
      }

      if (fullUnroll) {
        // Remove Phis from L and terminate with unconditional Br exitBB
        L->insts.erase(L->insts.begin(), L->insts.begin() + static_cast<std::ptrdiff_t>(firstNonPhi));
        auto br = std::make_unique<ir::Inst>();
        br->op = ir::Opcode::Br;
        br->targetTrue = exitBB;
        L->insts.push_back(std::move(br));
        fn.rebuildCFG();
      } else {
        // Update L's Phis back-edge incoming values to post-K values
        for (ir::Inst* p : phis) {
          for (auto& [v, pbb] : p->phiIncoming) {
            if (pbb == L) v = env[p->result];
          }
        }
        auto br = std::make_unique<ir::Inst>();
        br->op = ir::Opcode::CondBr;
        br->args = {ir::Operand::makeVReg(finalCmpVReg)};
        br->targetTrue = L;
        br->targetFalse = exitBB;
        L->insts.push_back(std::move(br));
      }

      anyChanged = true;
    }

    return anyChanged;
  }
};

}  // namespace cc98::opt
