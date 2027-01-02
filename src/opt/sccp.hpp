#pragma once

#include <algorithm>
#include <cstdint>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Sparse Conditional Constant Propagation (Wegman & Zadeck)
class SCCPPass : public Pass {
 public:
  const char* name() const override { return "sccp"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    fn.rebuildCFG();

    enum class State { Top, Const, Bottom };
    struct Lattice {
      State state = State::Top;
      int64_t val = 0;
    };

    std::unordered_map<int, Lattice> lat;
    std::unordered_map<int, std::vector<std::pair<ir::Inst*, ir::BasicBlock*>>> users;

    // Parameters are overdefined (Bottom)
    for (const auto& p : fn.params) {
      lat[p.vreg] = {State::Bottom, 0};
    }

    // Build def-use chains
    for (auto& bb : fn.blocks) {
      for (auto& inst : bb->insts) {
        for (const auto& arg : inst->args) {
          if (arg.isVReg()) users[arg.vreg].push_back({inst.get(), bb.get()});
        }
        for (const auto& [val, _] : inst->phiIncoming) {
          if (val.isVReg()) users[val.vreg].push_back({inst.get(), bb.get()});
        }
      }
    }

    auto getLat = [&](const ir::Operand& op) -> Lattice {
      if (op.isImm()) return {State::Const, op.imm};
      if (op.isVReg()) {
        auto it = lat.find(op.vreg);
        if (it != lat.end()) return it->second;
        return {State::Top, 0};
      }
      return {State::Bottom, 0};
    };

    std::queue<std::pair<ir::BasicBlock*, ir::BasicBlock*>> cfgWork;
    std::queue<int> ssaWork;
    std::set<std::pair<ir::BasicBlock*, ir::BasicBlock*>> execEdges;
    std::unordered_set<ir::BasicBlock*> execBlocks;

    auto updateLat = [&](int vreg, Lattice next) {
      if (vreg < 0) return;
      Lattice cur = lat[vreg];
      if (cur.state == State::Bottom) return;
      if (next.state == State::Top) return;
      if (cur.state == State::Const && next.state == State::Const && cur.val == next.val) return;
      if (cur.state == State::Const && next.state == State::Const && cur.val != next.val) {
        next = {State::Bottom, 0};
      }
      lat[vreg] = next;
      ssaWork.push(vreg);
    };

    auto markEdge = [&](ir::BasicBlock* from, ir::BasicBlock* to) {
      if (!to) return;
      if (execEdges.insert({from, to}).second) {
        cfgWork.push({from, to});
      }
    };

    auto evalPhi = [&](ir::Inst* inst, ir::BasicBlock* bb) {
      Lattice merged = {State::Top, 0};
      for (const auto& [val, predBB] : inst->phiIncoming) {
        if (!execEdges.count({predBB, bb})) continue;
        Lattice vlat = getLat(val);
        if (vlat.state == State::Top) continue;
        if (vlat.state == State::Bottom) {
          merged = {State::Bottom, 0};
          break;
        }
        if (merged.state == State::Top) {
          merged = vlat;
        } else if (merged.val != vlat.val) {
          merged = {State::Bottom, 0};
          break;
        }
      }
      updateLat(inst->result, merged);
    };

    auto evalInst = [&](ir::Inst* inst, ir::BasicBlock* bb) {
      if (inst->op == ir::Opcode::Phi) {
        evalPhi(inst, bb);
        return;
      }
      if (inst->op == ir::Opcode::Br) {
        markEdge(bb, inst->targetTrue);
        return;
      }
      if (inst->op == ir::Opcode::CondBr) {
        Lattice c = getLat(inst->args[0]);
        if (c.state == State::Const) {
          markEdge(bb, c.val != 0 ? inst->targetTrue : inst->targetFalse);
        } else if (c.state == State::Bottom) {
          markEdge(bb, inst->targetTrue);
          markEdge(bb, inst->targetFalse);
        }
        return;
      }
      if (inst->op == ir::Opcode::Switch) {
        Lattice c = getLat(inst->args[0]);
        if (c.state == State::Const) {
          ir::BasicBlock* matched = inst->switchDefault;
          for (const auto& [cv, tb] : inst->switchCases) {
            if (cv == c.val) {
              matched = tb;
              break;
            }
          }
          markEdge(bb, matched);
        } else if (c.state == State::Bottom) {
          markEdge(bb, inst->switchDefault);
          for (const auto& [cv, tb] : inst->switchCases) markEdge(bb, tb);
        }
        return;
      }
      if (inst->result < 0) return;

      if (inst->op == ir::Opcode::Copy) {
        updateLat(inst->result, getLat(inst->args[0]));
        return;
      }

      if (inst->op == ir::Opcode::Select && inst->args.size() == 3) {
        Lattice c = getLat(inst->args[0]);
        if (c.state == State::Top) return;
        if (c.state == State::Const) {
          updateLat(inst->result, getLat(c.val != 0 ? inst->args[1] : inst->args[2]));
        } else {
          Lattice lt = getLat(inst->args[1]);
          Lattice lf = getLat(inst->args[2]);
          if (lt.state == State::Const && lf.state == State::Const && lt.val == lf.val) {
            updateLat(inst->result, lt);
          } else {
            updateLat(inst->result, {State::Bottom, 0});
          }
        }
        return;
      }

      if (inst->op == ir::Opcode::Alloca || inst->op == ir::Opcode::DynAlloca ||
          inst->op == ir::Opcode::Load || inst->op == ir::Opcode::Call ||
          inst->op == ir::Opcode::CallRet2 || inst->op == ir::Opcode::Gep) {
        updateLat(inst->result, {State::Bottom, 0});
        return;
      }

      if (inst->args.size() == 1) {
        Lattice a = getLat(inst->args[0]);
        if (a.state == State::Top) return;
        if (a.state == State::Bottom) {
          updateLat(inst->result, {State::Bottom, 0});
          return;
        }
        int64_t r = 0;
        switch (inst->op) {
          case ir::Opcode::Neg: r = -a.val; break;
          case ir::Opcode::Not: r = ~a.val; break;
          case ir::Opcode::LNot: r = (a.val == 0) ? 1 : 0; break;
          default: updateLat(inst->result, {State::Bottom, 0}); return;
        }
        updateLat(inst->result, {State::Const, r});
        return;
      }

      if (inst->args.size() == 2) {
        Lattice a = getLat(inst->args[0]);
        Lattice b = getLat(inst->args[1]);
        // Mul by 0 is always 0 even if other side is Bottom
        if (inst->op == ir::Opcode::Mul &&
            ((a.state == State::Const && a.val == 0) || (b.state == State::Const && b.val == 0))) {
          updateLat(inst->result, {State::Const, 0});
          return;
        }
        if (a.state == State::Bottom || b.state == State::Bottom) {
          updateLat(inst->result, {State::Bottom, 0});
          return;
        }
        if (a.state == State::Top || b.state == State::Top) return;

        int64_t x = a.val, y = b.val, r = 0;
        switch (inst->op) {
          case ir::Opcode::Add: r = x + y; break;
          case ir::Opcode::Sub: r = x - y; break;
          case ir::Opcode::Mul: r = x * y; break;
          case ir::Opcode::SDiv:
            if (y == 0 || (y == -1 && x == INT64_MIN)) { updateLat(inst->result, {State::Bottom, 0}); return; }
            r = x / y;
            break;
          case ir::Opcode::SRem:
            if (y == 0 || (y == -1 && x == INT64_MIN)) { updateLat(inst->result, {State::Bottom, 0}); return; }
            r = x % y;
            break;
          case ir::Opcode::UDiv:
            if (y == 0) { updateLat(inst->result, {State::Bottom, 0}); return; }
            r = static_cast<int64_t>(static_cast<uint64_t>(x) / static_cast<uint64_t>(y));
            break;
          case ir::Opcode::URem:
            if (y == 0) { updateLat(inst->result, {State::Bottom, 0}); return; }
            r = static_cast<int64_t>(static_cast<uint64_t>(x) % static_cast<uint64_t>(y));
            break;
          case ir::Opcode::And: r = x & y; break;
          case ir::Opcode::Or: r = x | y; break;
          case ir::Opcode::Xor: r = x ^ y; break;
          case ir::Opcode::Shl: r = x << (y & 63); break;
          case ir::Opcode::AShr: r = x >> (y & 63); break;
          case ir::Opcode::LShr:
            r = static_cast<int64_t>(static_cast<uint64_t>(x) >> (y & 63));
            break;
          case ir::Opcode::ICmp: {
            bool cmp = false;
            switch (inst->pred) {
              case ir::ICmpPred::LT: cmp = x < y; break;
              case ir::ICmpPred::LE: cmp = x <= y; break;
              case ir::ICmpPred::GT: cmp = x > y; break;
              case ir::ICmpPred::GE: cmp = x >= y; break;
              case ir::ICmpPred::EQ: cmp = x == y; break;
              case ir::ICmpPred::NE: cmp = x != y; break;
              case ir::ICmpPred::ULT: cmp = static_cast<uint64_t>(x) < static_cast<uint64_t>(y); break;
              case ir::ICmpPred::ULE: cmp = static_cast<uint64_t>(x) <= static_cast<uint64_t>(y); break;
              case ir::ICmpPred::UGT: cmp = static_cast<uint64_t>(x) > static_cast<uint64_t>(y); break;
              case ir::ICmpPred::UGE: cmp = static_cast<uint64_t>(x) >= static_cast<uint64_t>(y); break;
            }
            r = cmp ? 1 : 0;
            break;
          }
          default:
            updateLat(inst->result, {State::Bottom, 0});
            return;
        }
        updateLat(inst->result, {State::Const, r});
        return;
      }
      updateLat(inst->result, {State::Bottom, 0});
    };

    // Seed entry block
    ir::BasicBlock* entry = fn.blocks.front().get();
    execBlocks.insert(entry);
    for (auto& inst : entry->insts) evalInst(inst.get(), entry);

    while (!cfgWork.empty() || !ssaWork.empty()) {
      while (!cfgWork.empty()) {
        auto [from, to] = cfgWork.front();
        cfgWork.pop();
        bool firstVisit = execBlocks.insert(to).second;
        for (auto& inst : to->insts) {
          if (inst->op == ir::Opcode::Phi) {
            evalPhi(inst.get(), to);
          } else if (firstVisit) {
            evalInst(inst.get(), to);
          } else {
            break;
          }
        }
      }
      while (!ssaWork.empty()) {
        int v = ssaWork.front();
        ssaWork.pop();
        for (auto [uInst, uBB] : users[v]) {
          if (execBlocks.count(uBB)) evalInst(uInst, uBB);
        }
      }
    }

    // Rewrite constant vregs to immediates
    bool changed = false;
    auto rewrite = [&](ir::Operand& op) {
      if (op.isVReg()) {
        auto it = lat.find(op.vreg);
        if (it != lat.end() && it->second.state == State::Const) {
          op = ir::Operand::makeImm(it->second.val);
          changed = true;
        }
      }
    };

    for (auto& bb : fn.blocks) {
      if (!execBlocks.count(bb.get())) continue;
      for (auto& inst : bb->insts) {
        for (auto& arg : inst->args) rewrite(arg);
        for (auto& [val, _] : inst->phiIncoming) rewrite(val);
      }
    }

    return changed;
  }
};

}  // namespace cc98::opt
