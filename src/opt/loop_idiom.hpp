#pragma once

#include <memory>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Loop Idiom Recognition (SSA form):
// Recognizes rotated single-block byte-fill loops:
//   for (i = init; i <= limit; i++) base[i] = const_byte;
// and replaces them with a single libc `memset(base + init, val, count)` call.
class LoopIdiomPass : public Pass {
 public:
  const char* name() const override { return "loop-idiom"; }

  bool runModule(ir::Module& mod) override {
    bool anyChanged = false;
    bool needMemsetDecl = false;

    for (auto& fnPtr : mod.functions) {
      ir::Function& fn = *fnPtr;
      if (fn.isDecl || fn.blocks.empty()) continue;
      if (runOnFunction(fn, needMemsetDecl)) {
        fn.rebuildCFG();
        anyChanged = true;
      }
    }

    if (needMemsetDecl && !mod.findFunction("memset")) {
      mod.createFunction("memset", ir::IRType::Ptr, /*isDecl=*/true);
    }
    return anyChanged;
  }

 private:
  bool runOnFunction(ir::Function& fn, bool& needMemsetDecl) {
    bool changed = false;

    for (auto& bbPtr : fn.blocks) {
      ir::BasicBlock* L = bbPtr.get();
      if (L->preds.size() != 2 || L->insts.size() != 6) continue;

      ir::BasicBlock* preheader = nullptr;
      bool selfLoop = false;
      for (ir::BasicBlock* p : L->preds) {
        if (p == L) selfLoop = true;
        else preheader = p;
      }
      if (!selfLoop || !preheader) continue;

      ir::Inst* term = L->insts.back().get();
      if (term->op != ir::Opcode::CondBr || term->targetTrue != L || !term->targetFalse ||
          term->targetFalse == L || term->args.empty() || !term->args[0].isVReg()) {
        continue;
      }
      ir::BasicBlock* exitBB = term->targetFalse;
      int condVReg = term->args[0].vreg;

      // Collect all defs inside L
      std::unordered_set<int> defsInL;
      for (const auto& inst : L->insts) {
        if (inst->result >= 0) defsInL.insert(inst->result);
      }

      // Must have exactly 1 Phi, 1 Gep(stride=1), 1 Store(memWidth=1), 1 Add(+1), 1 ICmp(LT/LE)
      ir::Inst* phi = nullptr;
      ir::Inst* gep = nullptr;
      ir::Inst* st = nullptr;
      ir::Inst* add = nullptr;
      ir::Inst* cmp = nullptr;
      bool ok = true;

      for (size_t i = 0; i + 1 < L->insts.size(); ++i) {
        ir::Inst* inst = L->insts[i].get();
        switch (inst->op) {
          case ir::Opcode::Phi:
            if (phi) ok = false;
            phi = inst;
            break;
          case ir::Opcode::Gep:
            if (gep || inst->gepStride != 1) ok = false;
            gep = inst;
            break;
          case ir::Opcode::Store:
            if (st || inst->memVolatile || inst->memWidth != 1) ok = false;
            st = inst;
            break;
          case ir::Opcode::Add:
            if (add) ok = false;
            add = inst;
            break;
          case ir::Opcode::ICmp:
            if (cmp) ok = false;
            cmp = inst;
            break;
          default:
            ok = false;
            break;
        }
      }
      if (!ok || !phi || !gep || !st || !add || !cmp) continue;

      // Validate induction variable Phi: %iv = phi [%init, %preheader], [%iv_next, %L]
      if (phi->phiIncoming.size() != 2 || phi->result < 0) continue;
      ir::Operand initOp, backOp;
      for (const auto& [op, pred] : phi->phiIncoming) {
        if (pred == preheader) initOp = op;
        else if (pred == L) backOp = op;
      }
      if (initOp.isNone() || !backOp.isVReg() || backOp.vreg != add->result) continue;
      if (initOp.isVReg() && defsInL.count(initOp.vreg)) continue;

      // Validate %iv_next = add %iv, 1
      if (add->args.size() != 2 || !add->args[0].isVReg() || add->args[0].vreg != phi->result ||
          !add->args[1].isImm() || add->args[1].imm != 1) {
        continue;
      }

      // Validate %ptr = gep %base, %iv, stride=1
      if (gep->args.size() != 2 || !gep->args[1].isVReg() || gep->args[1].vreg != phi->result) {
        continue;
      }
      ir::Operand baseOp = gep->args[0];
      if (baseOp.isVReg() && defsInL.count(baseOp.vreg)) continue;

      // Validate store %val, %ptr (constant byte 0..255)
      if (st->args.size() != 2 || !st->args[0].isImm() || st->args[0].imm < 0 ||
          st->args[0].imm > 255 || !st->args[1].isVReg() || st->args[1].vreg != gep->result) {
        continue;
      }
      int64_t fillByte = st->args[0].imm;

      // Validate %cmp = icmp (LE|LT) %iv_next, %limit
      if (cmp->result != condVReg || cmp->args.size() != 2 ||
          (cmp->pred != ir::ICmpPred::LE && cmp->pred != ir::ICmpPred::LT) ||
          !cmp->args[0].isVReg() || cmp->args[0].vreg != add->result) {
        continue;
      }
      ir::Operand limitOp = cmp->args[1];
      if (limitOp.isVReg() && defsInL.count(limitOp.vreg)) continue;

      // Ensure no vreg defined in L is used outside L
      bool usedOutside = false;
      for (const auto& otherBB : fn.blocks) {
        if (otherBB.get() == L) continue;
        for (const auto& inst : otherBB->insts) {
          for (const auto& a : inst->args) {
            if (a.isVReg() && defsInL.count(a.vreg)) usedOutside = true;
          }
          for (const auto& [op, _] : inst->phiIncoming) {
            if (op.isVReg() && defsInL.count(op.vreg)) usedOutside = true;
          }
        }
      }
      if (usedOutside) continue;

      // Compute count and start pointer
      std::vector<std::unique_ptr<ir::Inst>> newInsts;
      ir::Operand startPtr = baseOp;
      if (!(initOp.isImm() && initOp.imm == 0)) {
        auto startGep = std::make_unique<ir::Inst>();
        startGep->op = ir::Opcode::Gep;
        startGep->result = fn.newVReg();
        startGep->type = ir::IRType::Ptr;
        startGep->args = {baseOp, initOp};
        startGep->gepStride = 1;
        startPtr = ir::Operand::makeVReg(startGep->result);
        newInsts.push_back(std::move(startGep));
      }

      ir::Operand countOp;
      if (initOp.isImm() && limitOp.isImm()) {
        int64_t cnt = (cmp->pred == ir::ICmpPred::LE) ? (limitOp.imm - initOp.imm + 1)
                                                      : (limitOp.imm - initOp.imm);
        if (cnt <= 0) continue;
        countOp = ir::Operand::makeImm(cnt);
      } else {
        auto sub = std::make_unique<ir::Inst>();
        sub->op = ir::Opcode::Sub;
        sub->result = fn.newVReg();
        sub->type = ir::IRType::I64;
        sub->args = {limitOp, initOp};
        countOp = ir::Operand::makeVReg(sub->result);
        newInsts.push_back(std::move(sub));
        if (cmp->pred == ir::ICmpPred::LE) {
          auto plus1 = std::make_unique<ir::Inst>();
          plus1->op = ir::Opcode::Add;
          plus1->result = fn.newVReg();
          plus1->type = ir::IRType::I64;
          plus1->args = {countOp, ir::Operand::makeImm(1)};
          countOp = ir::Operand::makeVReg(plus1->result);
          newInsts.push_back(std::move(plus1));
        }
      }

      auto call = std::make_unique<ir::Inst>();
      call->op = ir::Opcode::Call;
      call->callee = "memset";
      call->result = -1;
      call->type = ir::IRType::Void;
      call->args = {startPtr, ir::Operand::makeImm(fillByte), countOp};
      newInsts.push_back(std::move(call));

      auto br = std::make_unique<ir::Inst>();
      br->op = ir::Opcode::Br;
      br->targetTrue = exitBB;
      newInsts.push_back(std::move(br));

      L->insts = std::move(newInsts);
      needMemsetDecl = true;
      changed = true;
    }

    return changed;
  }
};

}  // namespace cc98::opt
