#pragma once

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "pass.hpp"

namespace cc98::opt {

// Constant folding, algebraic simplification, trivial phi & copy propagation, and DCE
class ConstFoldDCEPass : public Pass {
 public:
  const char* name() const override { return "const-fold-dce"; }

  bool run(ir::Function& fn) override {
    bool anyChanged = false;
    bool iterChanged = true;

    while (iterChanged) {
      iterChanged = false;
      std::unordered_map<int, ir::Operand> replacements;

      auto resolve = [&](ir::Operand& op) {
        while (op.isVReg()) {
          auto it = replacements.find(op.vreg);
          if (it == replacements.end()) break;
          op = it->second;
          iterChanged = true;
        }
      };

      // 1. Fold constants, simplify algebraic identities & trivial phis
      for (auto& bb : fn.blocks) {
        for (auto& instPtr : bb->insts) {
          ir::Inst* inst = instPtr.get();
          for (auto& arg : inst->args) resolve(arg);
          for (auto& [val, _] : inst->phiIncoming) resolve(val);

          if (inst->result < 0) continue;

          ir::Operand folded = tryFold(*inst);
          if (!folded.isNone()) {
            replacements[inst->result] = folded;
            iterChanged = true;
          }
        }
      }

      // Apply replacements everywhere
      if (!replacements.empty()) {
        for (auto& bb : fn.blocks) {
          for (auto& inst : bb->insts) {
            for (auto& arg : inst->args) resolve(arg);
            for (auto& [val, _] : inst->phiIncoming) resolve(val);
          }
        }
      }

      // 2. Dead Code Elimination: count uses of every vreg
      std::unordered_map<int, int> useCount;
      for (const auto& bb : fn.blocks) {
        for (const auto& inst : bb->insts) {
          for (const auto& arg : inst->args) {
            if (arg.isVReg()) useCount[arg.vreg]++;
          }
          for (const auto& [val, _] : inst->phiIncoming) {
            if (val.isVReg()) useCount[val.vreg]++;
          }
        }
      }

      for (auto& bb : fn.blocks) {
        size_t before = bb->insts.size();
        bb->insts.erase(
            std::remove_if(bb->insts.begin(), bb->insts.end(),
                           [&](const std::unique_ptr<ir::Inst>& p) {
                             if (p->memVolatile || isSideEffecting(p->op)) return false;
                             if (p->result < 0) return false;
                             return useCount[p->result] == 0;
                           }),
            bb->insts.end());
        if (bb->insts.size() != before) iterChanged = true;
      }

      anyChanged |= iterChanged;
    }

    return anyChanged;
  }

 private:
  static bool isSideEffecting(ir::Opcode op) {
    return op == ir::Opcode::VaStart || op == ir::Opcode::DynAlloca || op == ir::Opcode::Store ||
           op == ir::Opcode::Call || op == ir::Opcode::Br || op == ir::Opcode::CondBr ||
           op == ir::Opcode::Switch || op == ir::Opcode::Ret;
  }

  static bool sameOperand(const ir::Operand& a, const ir::Operand& b) {
    if (a.kind != b.kind) return false;
    if (a.isImm()) return a.imm == b.imm;
    if (a.isVReg()) return a.vreg == b.vreg;
    if (a.isGlobal()) return a.globalName == b.globalName;
    return true;
  }

 public:
  static ir::Operand tryFold(const ir::Inst& inst) {
    if (inst.op == ir::Opcode::Copy) {
      return inst.args[0];
    }

    if (inst.op == ir::Opcode::Select && inst.args.size() == 3) {
      if (inst.args[0].isImm()) {
        return inst.args[0].imm != 0 ? inst.args[1] : inst.args[2];
      }
      if (sameOperand(inst.args[1], inst.args[2])) {
        return inst.args[1];
      }
      return ir::Operand::makeNone();
    }

    if (inst.op == ir::Opcode::Phi) {
      if (inst.phiIncoming.empty()) return ir::Operand::makeNone();
      ir::Operand unique = ir::Operand::makeNone();
      for (const auto& [val, _] : inst.phiIncoming) {
        // Ignore self-references in phi (e.g. %x = phi [%x, %loop], [%init, %entry])
        if (val.isVReg() && val.vreg == inst.result) continue;
        if (unique.isNone()) {
          unique = val;
        } else if (!sameOperand(unique, val)) {
          return ir::Operand::makeNone();
        }
      }
      return unique;
    }

    // Unary constant folding
    if (inst.args.size() == 1 && inst.args[0].isImm()) {
      int64_t v = inst.args[0].imm;
      switch (inst.op) {
        case ir::Opcode::Neg: return ir::Operand::makeImm(-v);
        case ir::Opcode::Not: return ir::Operand::makeImm(~v);
        case ir::Opcode::LNot: return ir::Operand::makeImm(v == 0 ? 1 : 0);
        default: break;
      }
    }

    // Binary constant folding & algebraic identities
    if (inst.args.size() == 2) {
      const auto& a = inst.args[0];
      const auto& b = inst.args[1];

      if (a.isImm() && b.isImm()) {
        int64_t x = a.imm, y = b.imm;
        switch (inst.op) {
          case ir::Opcode::Add: return ir::Operand::makeImm(x + y);
          case ir::Opcode::Sub: return ir::Operand::makeImm(x - y);
          case ir::Opcode::Mul: return ir::Operand::makeImm(x * y);
          case ir::Opcode::SDiv:
            if (y == 0 || (y == -1 && x == INT64_MIN)) return ir::Operand::makeNone();
            return ir::Operand::makeImm(x / y);
          case ir::Opcode::SRem:
            if (y == 0 || (y == -1 && x == INT64_MIN)) return ir::Operand::makeNone();
            return ir::Operand::makeImm(x % y);
          case ir::Opcode::UDiv:
            if (y == 0) return ir::Operand::makeNone();
            return ir::Operand::makeImm(static_cast<int64_t>(static_cast<uint64_t>(x) / static_cast<uint64_t>(y)));
          case ir::Opcode::URem:
            if (y == 0) return ir::Operand::makeNone();
            return ir::Operand::makeImm(static_cast<int64_t>(static_cast<uint64_t>(x) % static_cast<uint64_t>(y)));
          case ir::Opcode::And: return ir::Operand::makeImm(x & y);
          case ir::Opcode::Or: return ir::Operand::makeImm(x | y);
          case ir::Opcode::Xor: return ir::Operand::makeImm(x ^ y);
          case ir::Opcode::Shl: return ir::Operand::makeImm(x << (y & 63));
          case ir::Opcode::AShr: return ir::Operand::makeImm(x >> (y & 63));
          case ir::Opcode::LShr:
            return ir::Operand::makeImm(
                static_cast<int64_t>(static_cast<uint64_t>(x) >> (y & 63)));
          case ir::Opcode::ICmp: {
            bool r = false;
            switch (inst.pred) {
              case ir::ICmpPred::LT: r = x < y; break;
              case ir::ICmpPred::LE: r = x <= y; break;
              case ir::ICmpPred::GT: r = x > y; break;
              case ir::ICmpPred::GE: r = x >= y; break;
              case ir::ICmpPred::EQ: r = x == y; break;
              case ir::ICmpPred::NE: r = x != y; break;
              case ir::ICmpPred::ULT: r = static_cast<uint64_t>(x) < static_cast<uint64_t>(y); break;
              case ir::ICmpPred::ULE: r = static_cast<uint64_t>(x) <= static_cast<uint64_t>(y); break;
              case ir::ICmpPred::UGT: r = static_cast<uint64_t>(x) > static_cast<uint64_t>(y); break;
              case ir::ICmpPred::UGE: r = static_cast<uint64_t>(x) >= static_cast<uint64_t>(y); break;
            }
            return ir::Operand::makeImm(r ? 1 : 0);
          }
          default: break;
        }
      }

      // Algebraic identities
      if (inst.op == ir::Opcode::Add) {
        if (b.isImm() && b.imm == 0) return a;
        if (a.isImm() && a.imm == 0) return b;
      } else if (inst.op == ir::Opcode::Sub) {
        if (b.isImm() && b.imm == 0) return a;
        if (sameOperand(a, b)) return ir::Operand::makeImm(0);
      } else if (inst.op == ir::Opcode::Mul) {
        if ((b.isImm() && b.imm == 0) || (a.isImm() && a.imm == 0)) return ir::Operand::makeImm(0);
        if (b.isImm() && b.imm == 1) return a;
        if (a.isImm() && a.imm == 1) return b;
      } else if (inst.op == ir::Opcode::SDiv) {
        if (b.isImm() && b.imm == 1) return a;
      }
    }

    return ir::Operand::makeNone();
  }
};

}  // namespace cc98::opt
