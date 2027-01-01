#pragma once

#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Hot-Cold / Trace-based Basic Block Layout (runs right before codegen):
// Places fallthrough successors adjacent to their predecessors and sinks cold blocks
// (return / abort / exit blocks) to the end of the function to minimize unconditional `jmp`s.
class BlockLayoutPass : public Pass {
 public:
  const char* name() const override { return "block-layout"; }

  static bool isColdBlock(const ir::BasicBlock* bb, const ir::BasicBlock* entry) {
    if (!bb || bb == entry || bb->insts.empty()) return false;
    if (bb->insts.back()->op == ir::Opcode::Ret) return true;
    for (const auto& inst : bb->insts) {
      if (inst->op == ir::Opcode::Call &&
          (inst->callee == "abort" || inst->callee == "exit")) {
        return true;
      }
    }
    return false;
  }

  bool run(ir::Function& fn) override {
    if (fn.blocks.size() <= 2) return false;

    ir::BasicBlock* entry = fn.blocks[0].get();
    std::unordered_set<ir::BasicBlock*> coldSet;
    for (const auto& bb : fn.blocks) {
      if (isColdBlock(bb.get(), entry)) coldSet.insert(bb.get());
    }

    std::vector<ir::BasicBlock*> order;
    order.reserve(fn.blocks.size());
    std::unordered_set<ir::BasicBlock*> visited;

    auto traceFrom = [&](ir::BasicBlock* start) {
      ir::BasicBlock* cur = start;
      while (cur && visited.insert(cur).second) {
        order.push_back(cur);
        if (cur->insts.empty()) break;
        const ir::Inst* term = cur->insts.back().get();
        ir::BasicBlock* next = nullptr;
        if (term->op == ir::Opcode::Br) {
          if (term->targetTrue && !visited.count(term->targetTrue) &&
              !coldSet.count(term->targetTrue)) {
            next = term->targetTrue;
          }
        } else if (term->op == ir::Opcode::CondBr) {
          bool fOk = term->targetFalse && !visited.count(term->targetFalse) &&
                     !coldSet.count(term->targetFalse);
          bool tOk = term->targetTrue && !visited.count(term->targetTrue) &&
                     !coldSet.count(term->targetTrue);
          // Prefer natural fallthrough (targetFalse) if both are hot
          if (fOk) next = term->targetFalse;
          else if (tOk) next = term->targetTrue;
        }
        cur = next;
      }
    };

    // 1. Hot trace starting from entry
    traceFrom(entry);

    // 2. Remaining hot blocks in original order
    for (const auto& bb : fn.blocks) {
      if (!visited.count(bb.get()) && !coldSet.count(bb.get())) {
        traceFrom(bb.get());
      }
    }

    // 3. Sink cold blocks to the end
    for (const auto& bb : fn.blocks) {
      if (!visited.count(bb.get())) {
        visited.insert(bb.get());
        order.push_back(bb.get());
      }
    }

    // Check if order actually changed
    bool changed = false;
    for (size_t i = 0; i < order.size(); ++i) {
      if (fn.blocks[i].get() != order[i]) {
        changed = true;
        break;
      }
    }
    if (!changed) return false;

    std::unordered_map<ir::BasicBlock*, std::unique_ptr<ir::BasicBlock>> map;
    for (auto& bb : fn.blocks) {
      map[bb.get()] = std::move(bb);
    }
    fn.blocks.clear();
    for (ir::BasicBlock* b : order) {
      fn.blocks.push_back(std::move(map[b]));
    }
    fn.rebuildCFG();
    return true;
  }
};

}  // namespace cc98::opt
