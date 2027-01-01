#pragma once

#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "dom.hpp"
#include "pass.hpp"

namespace cc98::opt {

// Dominator-tree scoped Global Value Numbering / CSE for pure instructions
class GVNPass : public Pass {
 public:
  const char* name() const override { return "gvn"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    DomTree dom;
    dom.build(fn);

    bool changed = false;
    std::unordered_map<int, ir::Operand> replacements;
    std::vector<std::unordered_map<std::string, int>> scopes;

    auto resolve = [&](ir::Operand& op) {
      while (op.isVReg()) {
        auto it = replacements.find(op.vreg);
        if (it == replacements.end()) break;
        op = it->second;
      }
    };

    auto lookupExpr = [&](const std::string& key) -> int {
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        auto found = it->find(key);
        if (found != it->end()) return found->second;
      }
      return -1;
    };

    auto dfs = [&](auto& self, ir::BasicBlock* bb) -> void {
      scopes.emplace_back();
      for (auto& instPtr : bb->insts) {
        ir::Inst* inst = instPtr.get();
        for (auto& arg : inst->args) resolve(arg);
        for (auto& [val, _] : inst->phiIncoming) resolve(val);

        if (!isPureGVNCandidate(inst->op) || inst->result < 0) continue;

        std::string key = makeKey(*inst);
        int existing = lookupExpr(key);
        if (existing >= 0) {
          replacements[inst->result] = ir::Operand::makeVReg(existing);
          changed = true;
        } else {
          scopes.back()[key] = inst->result;
        }
      }
      for (ir::BasicBlock* child : dom.children[bb]) {
        self(self, child);
      }
      scopes.pop_back();
    };

    dfs(dfs, fn.blocks.front().get());

    if (changed) {
      for (auto& bb : fn.blocks) {
        for (auto& inst : bb->insts) {
          for (auto& arg : inst->args) resolve(arg);
          for (auto& [val, _] : inst->phiIncoming) resolve(val);
        }
      }
    }

    return changed;
  }

 private:
  static bool isPureGVNCandidate(ir::Opcode op) {
    switch (op) {
      case ir::Opcode::Add:
      case ir::Opcode::Sub:
      case ir::Opcode::Mul:
      case ir::Opcode::And:
      case ir::Opcode::Or:
      case ir::Opcode::Xor:
      case ir::Opcode::Shl:
      case ir::Opcode::AShr:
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

  static bool isCommutative(const ir::Inst& inst) {
    switch (inst.op) {
      case ir::Opcode::Add:
      case ir::Opcode::Mul:
      case ir::Opcode::And:
      case ir::Opcode::Or:
      case ir::Opcode::Xor:
        return true;
      case ir::Opcode::ICmp:
        return inst.pred == ir::ICmpPred::EQ || inst.pred == ir::ICmpPred::NE;
      default:
        return false;
    }
  }

  static std::string makeKey(const ir::Inst& inst) {
    std::ostringstream os;
    os << static_cast<int>(inst.op);
    if (inst.op == ir::Opcode::ICmp) os << ":" << static_cast<int>(inst.pred);
    if (inst.op == ir::Opcode::Gep) os << ":" << inst.gepStride;
    if (inst.args.size() == 2 && isCommutative(inst)) {
      std::string s0 = ir::formatOperand(inst.args[0]);
      std::string s1 = ir::formatOperand(inst.args[1]);
      if (s0 > s1) std::swap(s0, s1);
      os << "(" << s0 << "," << s1 << ")";
    } else {
      os << "(";
      for (size_t i = 0; i < inst.args.size(); ++i) {
        if (i > 0) os << ",";
        os << ir::formatOperand(inst.args[i]);
      }
      os << ")";
    }
    return os.str();
  }
};

}  // namespace cc98::opt
