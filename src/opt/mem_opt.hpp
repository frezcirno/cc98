#pragma once

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "pass.hpp"

namespace cc98::opt {

// Block-local Store-to-Load Forwarding and Dead Store Elimination (DSE)
class MemOptPass : public Pass {
 public:
  const char* name() const override { return "mem-opt"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;

    // Collect direct Alloca vregs (two distinct Alloca vregs never alias each other)
    std::unordered_set<int> allocas;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca && inst->result >= 0) {
          allocas.insert(inst->result);
        }
      }
    }

    auto addrKey = [](const ir::Operand& op) -> std::string {
      if (op.isVReg()) return "v:" + std::to_string(op.vreg);
      if (op.isGlobal()) return "g:" + op.globalName;
      return "";
    };

    auto isAllocaKey = [&](const std::string& k) -> bool {
      if (k.size() <= 2 || k[0] != 'v') return false;
      int id = std::stoi(k.substr(2));
      return allocas.count(id) > 0;
    };

    bool changed = false;
    std::unordered_map<int, ir::Operand> replacements;
    std::unordered_set<ir::Inst*> deadInsts;

    auto resolve = [&](ir::Operand& op) {
      while (op.isVReg()) {
        auto it = replacements.find(op.vreg);
        if (it == replacements.end()) break;
        op = it->second;
      }
    };

    for (auto& bb : fn.blocks) {
      struct KnownVal {
        ir::Operand val;
        int width;
      };
      struct LastStore {
        ir::Inst* inst;
        int width;
      };
      std::unordered_map<std::string, KnownVal> known;
      std::unordered_map<std::string, LastStore> lastStore;

      for (auto& instPtr : bb->insts) {
        ir::Inst* inst = instPtr.get();
        for (auto& arg : inst->args) resolve(arg);

        if (inst->memVolatile || inst->op == ir::Opcode::VaStart || inst->op == ir::Opcode::Call) {
          // Do not forward or eliminate accesses across an observable memory operation.
          known.clear();
          lastStore.clear();
        } else if (inst->op == ir::Opcode::Store) {
          std::string key = addrKey(inst->args[1]);
          if (key.empty()) {
            known.clear();
            lastStore.clear();
            continue;
          }
          // DSE: if previous store to exact same address with <= width was never observed
          auto lsIt = lastStore.find(key);
          if (lsIt != lastStore.end() && lsIt->second.width <= inst->memWidth) {
            deadInsts.insert(lsIt->second.inst);
            changed = true;
          }
          // Invalidate potentially aliasing entries
          if (isAllocaKey(key)) {
            for (auto it = known.begin(); it != known.end();) {
              if (it->first != key && !isAllocaKey(it->first))
                it = known.erase(it);
              else
                ++it;
            }
            for (auto it = lastStore.begin(); it != lastStore.end();) {
              if (it->first != key && !isAllocaKey(it->first))
                it = lastStore.erase(it);
              else
                ++it;
            }
          } else {
            known.clear();
            lastStore.clear();
          }
          known[key] = {inst->args[0], inst->memWidth};
          lastStore[key] = {inst, inst->memWidth};
        } else if (inst->op == ir::Opcode::Load) {
          std::string key = addrKey(inst->args[0]);
          if (!key.empty()) {
            auto kIt = known.find(key);
            if (kIt != known.end() && kIt->second.width == inst->memWidth && inst->memWidth == 8) {
              replacements[inst->result] = kIt->second.val;
              deadInsts.insert(inst);
              changed = true;
              continue;
            }
            // Memory at key (or aliasing) is now observed -> cannot DSE prior stores
            if (isAllocaKey(key)) {
              lastStore.erase(key);
              for (auto it = lastStore.begin(); it != lastStore.end();) {
                if (!isAllocaKey(it->first))
                  it = lastStore.erase(it);
                else
                  ++it;
              }
            } else {
              lastStore.clear();
            }
          } else {
            lastStore.clear();
          }
        }
      }
    }

    if (changed) {
      for (auto& bb : fn.blocks) {
        for (auto& inst : bb->insts) {
          for (auto& arg : inst->args) resolve(arg);
          for (auto& [val, _] : inst->phiIncoming) resolve(val);
        }
        bb->insts.erase(
            std::remove_if(bb->insts.begin(), bb->insts.end(),
                           [&](const std::unique_ptr<ir::Inst>& p) {
                             return deadInsts.count(p.get()) > 0;
                           }),
            bb->insts.end());
      }
    }

    return changed;
  }
};

}  // namespace cc98::opt
