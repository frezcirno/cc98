#pragma once

#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Induction Variable Strength Reduction (IVSR) for rotated single-block inner loops:
// Transforms expensive strided indexing like `B[k][j]` (gep base, k, stride=256 + gep row, j, 8)
// into a pointer induction variable initialized in the preheader and advanced by `+256` per iter.
class IVSRPass : public Pass {
 public:
  const char* name() const override { return "ivsr"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.size() < 2) return false;
    bool anyChanged = false;

    for (auto& bbPtr : fn.blocks) {
      ir::BasicBlock* L = bbPtr.get();
      if (L->preds.size() != 2 || L->insts.empty()) continue;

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

      std::unordered_set<int> defsInL;
      std::unordered_map<int, ir::Inst*> defInst;
      std::unordered_map<int, int> useCount;
      for (const auto& inst : L->insts) {
        if (inst->result >= 0) {
          defsInL.insert(inst->result);
          defInst[inst->result] = inst.get();
        }
        for (const auto& a : inst->args) {
          if (a.isVReg()) useCount[a.vreg]++;
        }
        for (const auto& [op, _] : inst->phiIncoming) {
          if (op.isVReg()) useCount[op.vreg]++;
        }
      }

      // Check uses outside L too
      std::unordered_set<int> usedOutside;
      for (const auto& other : fn.blocks) {
        if (other.get() == L) continue;
        for (const auto& inst : other->insts) {
          for (const auto& a : inst->args) {
            if (a.isVReg() && defsInL.count(a.vreg)) usedOutside.insert(a.vreg);
          }
          for (const auto& [op, _] : inst->phiIncoming) {
            if (op.isVReg() && defsInL.count(op.vreg)) usedOutside.insert(op.vreg);
          }
        }
      }

      // Identify basic induction variables: %iv = phi [%init, %preheader], [%iv_next, %L]
      // where %iv_next = add %iv, imm_step
      struct BasicIV {
        int phiVReg;
        ir::Operand initOp;
        int64_t step;
      };
      std::unordered_map<int, BasicIV> ivMap;
      for (const auto& inst : L->insts) {
        if (inst->op != ir::Opcode::Phi || inst->phiIncoming.size() != 2 || inst->result < 0) {
          continue;
        }
        ir::Operand initOp, backOp;
        for (const auto& [op, pred] : inst->phiIncoming) {
          if (pred == preheader) initOp = op;
          else if (pred == L) backOp = op;
        }
        if (initOp.isNone() || !backOp.isVReg()) continue;
        if (initOp.isVReg() && defsInL.count(initOp.vreg)) continue;
        auto it = defInst.find(backOp.vreg);
        if (it == defInst.end()) continue;
        ir::Inst* add = it->second;
        if (add->op == ir::Opcode::Add && add->args.size() == 2 && add->args[0].isVReg() &&
            add->args[0].vreg == inst->result && add->args[1].isImm() && add->args[1].imm != 0) {
          ivMap[inst->result] = {inst->result, initOp, add->args[1].imm};
        }
      }
      if (ivMap.empty()) continue;

      auto isLoopInvariant = [&](const ir::Operand& op) {
        return !op.isVReg() || !defsInL.count(op.vreg);
      };

      // Find expensive strided Gep: %row = gep %base, %iv, stride=S (S > 8)
      // Optional chained invariant Gep: %elem = gep %row, %col, stride=S2
      int reducedCount = 0;
      for (size_t i = 0; i < L->insts.size() && reducedCount < 2; ++i) {
        ir::Inst* rowGep = L->insts[i].get();
        if (rowGep->op != ir::Opcode::Gep || rowGep->result < 0 || rowGep->gepStride <= 8 ||
            rowGep->args.size() != 2 || !rowGep->args[1].isVReg()) {
          continue;
        }
        auto ivIt = ivMap.find(rowGep->args[1].vreg);
        if (ivIt == ivMap.end() || !isLoopInvariant(rowGep->args[0])) continue;
        if (usedOutside.count(rowGep->result)) continue;

        const BasicIV& iv = ivIt->second;
        int64_t byteStep = rowGep->gepStride * iv.step;

        // Check if rowGep is solely consumed by an invariant-offset Gep (%elem = gep %row, %col, S2)
        ir::Inst* chainedGep = nullptr;
        if (useCount[rowGep->result] == 1) {
          for (const auto& cand : L->insts) {
            if (cand->op == ir::Opcode::Gep && cand->result >= 0 && cand->args.size() == 2 &&
                cand->args[0].isVReg() && cand->args[0].vreg == rowGep->result &&
                isLoopInvariant(cand->args[1]) && !usedOutside.count(cand->result)) {
              chainedGep = cand.get();
              break;
            }
          }
        }

        // Emit initial pointer in preheader
        ir::Operand p0 = rowGep->args[0];
        if (!(iv.initOp.isImm() && iv.initOp.imm == 0)) {
          auto initRow = std::make_unique<ir::Inst>();
          initRow->op = ir::Opcode::Gep;
          initRow->result = fn.newVReg();
          initRow->type = ir::IRType::Ptr;
          initRow->args = {p0, iv.initOp};
          initRow->gepStride = rowGep->gepStride;
          p0 = ir::Operand::makeVReg(initRow->result);
          preheader->insts.insert(preheader->insts.end() - 1, std::move(initRow));
        }
        if (chainedGep) {
          auto initElem = std::make_unique<ir::Inst>();
          initElem->op = ir::Opcode::Gep;
          initElem->result = fn.newVReg();
          initElem->type = ir::IRType::Ptr;
          initElem->args = {p0, chainedGep->args[1]};
          initElem->gepStride = chainedGep->gepStride;
          p0 = ir::Operand::makeVReg(initElem->result);
          preheader->insts.insert(preheader->insts.end() - 1, std::move(initElem));
        }

        int ptrPhiVReg = fn.newVReg();
        int ptrNextVReg = fn.newVReg();

        auto ptrPhi = std::make_unique<ir::Inst>();
        ptrPhi->op = ir::Opcode::Phi;
        ptrPhi->result = ptrPhiVReg;
        ptrPhi->type = ir::IRType::Ptr;
        ptrPhi->phiIncoming = {{p0, preheader}, {ir::Operand::makeVReg(ptrNextVReg), L}};

        auto ptrStep = std::make_unique<ir::Inst>();
        ptrStep->op = ir::Opcode::Gep;
        ptrStep->result = ptrNextVReg;
        ptrStep->type = ir::IRType::Ptr;
        ptrStep->args = {ir::Operand::makeVReg(ptrPhiVReg), ir::Operand::makeImm(1)};
        ptrStep->gepStride = static_cast<int>(byteStep);

        int replaceVReg = chainedGep ? chainedGep->result : rowGep->result;
        for (auto& inst : L->insts) {
          for (auto& a : inst->args) {
            if (a.isVReg() && a.vreg == replaceVReg) {
              a = ir::Operand::makeVReg(ptrPhiVReg);
            }
          }
        }

        // Insert ptrPhi at top of L and ptrStep right before any fused ICmp+CondBr pair
        L->insts.insert(L->insts.begin(), std::move(ptrPhi));
        size_t insertPos = L->insts.size() - 1;
        if (L->insts.size() >= 2 && L->insts.back()->op == ir::Opcode::CondBr &&
            L->insts[L->insts.size() - 2]->op == ir::Opcode::ICmp &&
            !L->insts.back()->args.empty() && L->insts.back()->args[0].isVReg() &&
            L->insts.back()->args[0].vreg == L->insts[L->insts.size() - 2]->result) {
          insertPos = L->insts.size() - 2;
        }
        L->insts.insert(L->insts.begin() + static_cast<std::ptrdiff_t>(insertPos),
                        std::move(ptrStep));
        ++i;  // account for inserted phi
        ++reducedCount;
        anyChanged = true;
      }
    }

    return anyChanged;
  }
};

}  // namespace cc98::opt
