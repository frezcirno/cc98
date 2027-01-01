#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ir.hpp"

namespace cc98::opt {

// Cooper-Harvey-Kennedy iterative Dominator Tree & Dominance Frontier
struct DomTree {
  std::vector<ir::BasicBlock*> rpo;
  std::unordered_map<ir::BasicBlock*, int> rpoIndex;
  std::unordered_map<ir::BasicBlock*, ir::BasicBlock*> idom;
  std::unordered_map<ir::BasicBlock*, std::vector<ir::BasicBlock*>> children;
  std::unordered_map<ir::BasicBlock*, std::unordered_set<ir::BasicBlock*>> df;

  void build(ir::Function& fn) {
    rpo.clear();
    rpoIndex.clear();
    idom.clear();
    children.clear();
    df.clear();

    if (fn.blocks.empty()) return;
    fn.rebuildCFG();

    ir::BasicBlock* entry = fn.blocks.front().get();

    // Compute postorder DFS from entry, then reverse for RPO
    std::unordered_set<ir::BasicBlock*> visited;
    std::vector<ir::BasicBlock*> postorder;
    auto dfs = [&](auto& self, ir::BasicBlock* bb) -> void {
      visited.insert(bb);
      for (ir::BasicBlock* succ : bb->succs) {
        if (!visited.count(succ)) self(self, succ);
      }
      postorder.push_back(bb);
    };
    dfs(dfs, entry);

    rpo.assign(postorder.rbegin(), postorder.rend());
    for (size_t i = 0; i < rpo.size(); ++i) {
      rpoIndex[rpo[i]] = static_cast<int>(i);
    }

    auto intersect = [&](ir::BasicBlock* b1, ir::BasicBlock* b2) {
      while (b1 != b2) {
        while (rpoIndex[b1] > rpoIndex[b2]) b1 = idom[b1];
        while (rpoIndex[b2] > rpoIndex[b1]) b2 = idom[b2];
      }
      return b1;
    };

    idom[entry] = entry;
    bool changed = true;
    while (changed) {
      changed = false;
      for (size_t i = 1; i < rpo.size(); ++i) {
        ir::BasicBlock* b = rpo[i];
        ir::BasicBlock* newIdom = nullptr;
        for (ir::BasicBlock* p : b->preds) {
          if (idom.count(p)) {
            if (!newIdom)
              newIdom = p;
            else
              newIdom = intersect(p, newIdom);
          }
        }
        if (newIdom && idom[b] != newIdom) {
          idom[b] = newIdom;
          changed = true;
        }
      }
    }

    for (ir::BasicBlock* b : rpo) {
      if (b != entry && idom.count(b)) {
        children[idom[b]].push_back(b);
      }
    }

    // Compute Dominance Frontiers
    for (ir::BasicBlock* b : rpo) {
      int reachablePreds = 0;
      for (ir::BasicBlock* p : b->preds) {
        if (idom.count(p)) ++reachablePreds;
      }
      if (reachablePreds < 2) continue;
      for (ir::BasicBlock* p : b->preds) {
        if (!idom.count(p)) continue;
        ir::BasicBlock* runner = p;
        while (runner != idom[b]) {
          df[runner].insert(b);
          runner = idom[runner];
        }
      }
    }
  }

  bool isReachable(ir::BasicBlock* bb) const { return rpoIndex.count(bb) > 0; }

  // Returns true if block `a` dominates block `b`
  bool dominates(ir::BasicBlock* a, ir::BasicBlock* b) const {
    if (!a || !b || !idom.count(b)) return false;
    ir::BasicBlock* cur = b;
    while (cur != a) {
      auto it = idom.find(cur);
      if (it == idom.end() || it->second == cur) return false;
      cur = it->second;
    }
    return true;
  }
};

}  // namespace cc98::opt
