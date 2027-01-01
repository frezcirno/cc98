#pragma once

#include <algorithm>
#include <iostream>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ir.hpp"

namespace cc98::backend {

struct LiveInterval {
  int vreg = -1;
  int start = std::numeric_limits<int>::max();
  int end = -1;
  bool crossesCall = false;
};

struct RegAllocResult {
  std::vector<LiveInterval> intervals;
  std::unordered_map<int, int> regOf;  // vreg -> physical register index [0, numRegs)
  std::unordered_set<int> spilled;     // vregs spilled to stack
  std::set<int> usedRegs;              // physical register indices actually used
};

class LinearScanAllocator {
 public:
  static RegAllocResult allocate(const ir::Function& fn, int numRegs) {
    RegAllocResult res;
    if (fn.blocks.empty()) return res;

    // Identify alloca vregs (compile-time stack addresses, not allocated to registers)
    std::unordered_set<int> allocaVRegs;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca && inst->result >= 0) {
          allocaVRegs.insert(inst->result);
        }
      }
    }

    // 1. Assign sequential program points to instructions and record Call positions
    std::unordered_map<const ir::BasicBlock*, int> bbStart, bbEnd;
    std::vector<int> callPositions;
    int curPos = 0;
    for (const auto& bb : fn.blocks) {
      bbStart[bb.get()] = curPos;
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Call) callPositions.push_back(curPos);
        ++curPos;
      }
      bbEnd[bb.get()] = curPos > bbStart[bb.get()] ? curPos - 1 : curPos;
    }

    // 2. Compute per-block Use and Def sets
    std::unordered_map<const ir::BasicBlock*, std::unordered_set<int>> useSet, defSet;
    for (const auto& bb : fn.blocks) {
      auto& u = useSet[bb.get()];
      auto& d = defSet[bb.get()];
      for (const auto& inst : bb->insts) {
        for (const auto& arg : inst->args) {
          if (arg.isVReg() && !allocaVRegs.count(arg.vreg) && !d.count(arg.vreg)) {
            u.insert(arg.vreg);
          }
        }
        if (inst->result >= 0 && !allocaVRegs.count(inst->result)) {
          d.insert(inst->result);
        }
      }
    }

    // 3. Backward iterative liveness analysis
    std::unordered_map<const ir::BasicBlock*, std::unordered_set<int>> liveIn, liveOut;
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto it = fn.blocks.rbegin(); it != fn.blocks.rend(); ++it) {
        const ir::BasicBlock* bb = it->get();
        std::unordered_set<int> newOut;
        for (const ir::BasicBlock* succ : bb->succs) {
          for (int v : liveIn[succ]) newOut.insert(v);
        }
        std::unordered_set<int> newIn = useSet[bb];
        for (int v : newOut) {
          if (!defSet[bb].count(v)) newIn.insert(v);
        }
        if (newOut != liveOut[bb] || newIn != liveIn[bb]) {
          liveOut[bb] = std::move(newOut);
          liveIn[bb] = std::move(newIn);
          changed = true;
        }
      }
    }

    // 4. Build LiveIntervals for each non-alloca vreg
    std::unordered_map<int, LiveInterval> intervalMap;
    auto touch = [&](int vreg, int pos) {
      if (vreg < 0 || allocaVRegs.count(vreg)) return;
      auto& iv = intervalMap[vreg];
      iv.vreg = vreg;
      if (pos < iv.start) iv.start = pos;
      if (pos > iv.end) iv.end = pos;
    };

    // Parameters are live at entry (-1)
    for (const auto& p : fn.params) {
      touch(p.vreg, -1);
    }

    for (const auto& bb : fn.blocks) {
      int bStart = bbStart[bb.get()];
      int bEnd = bbEnd[bb.get()];
      for (int v : liveIn[bb.get()]) {
        touch(v, bStart);
      }
      for (int v : liveOut[bb.get()]) {
        touch(v, bStart);
        touch(v, bEnd);
      }
      int pos = bStart;
      for (const auto& inst : bb->insts) {
        for (const auto& arg : inst->args) {
          if (arg.isVReg()) touch(arg.vreg, pos);
        }
        if (inst->result >= 0) touch(inst->result, pos);
        ++pos;
      }
    }

    for (auto& [vreg, iv] : intervalMap) {
      for (int cp : callPositions) {
        if (iv.start < cp && iv.end > cp) {
          iv.crossesCall = true;
          break;
        }
      }
      res.intervals.push_back(iv);
    }

    std::sort(res.intervals.begin(), res.intervals.end(),
              [](const LiveInterval& a, const LiveInterval& b) {
                if (a.start != b.start) return a.start < b.start;
                return a.vreg < b.vreg;
              });

    // 5. Linear Scan Register Allocation
    std::vector<int> freeRegs;
    for (int r = numRegs - 1; r >= 0; --r) freeRegs.push_back(r);

    struct ActiveEntry {
      int vreg;
      int end;
      int reg;
    };
    std::vector<ActiveEntry> active;

    auto sortActive = [&]() {
      std::sort(active.begin(), active.end(),
                [](const ActiveEntry& a, const ActiveEntry& b) { return a.end < b.end; });
    };

    for (const auto& cur : res.intervals) {
      // Expire old intervals
      active.erase(
          std::remove_if(active.begin(), active.end(),
                         [&](const ActiveEntry& e) {
                           if (e.end < cur.start) {
                             freeRegs.push_back(e.reg);
                             return true;
                           }
                           return false;
                         }),
          active.end());

      if (!freeRegs.empty()) {
        int r = freeRegs.back();
        freeRegs.pop_back();
        res.regOf[cur.vreg] = r;
        res.usedRegs.insert(r);
        active.push_back({cur.vreg, cur.end, r});
        sortActive();
      } else if (!active.empty() && active.back().end > cur.end) {
        // Spill the active interval ending farthest in the future
        ActiveEntry victim = active.back();
        active.pop_back();
        res.regOf.erase(victim.vreg);
        res.spilled.insert(victim.vreg);
        res.regOf[cur.vreg] = victim.reg;
        res.usedRegs.insert(victim.reg);
        active.push_back({cur.vreg, cur.end, victim.reg});
        sortActive();
      } else {
        res.spilled.insert(cur.vreg);
      }
    }

    return res;
  }

  static void dump(const ir::Function& fn, const RegAllocResult& res,
                   const char* const* regNames, std::ostream& os) {
    os << "=== RegAlloc @" << fn.name << " (" << res.regOf.size() << " in regs, "
       << res.spilled.size() << " spilled) ===\n";
    for (const auto& iv : res.intervals) {
      os << "  %" << iv.vreg << " [" << iv.start << ", " << iv.end << "]";
      if (iv.crossesCall) os << " (crosses-call)";
      auto it = res.regOf.find(iv.vreg);
      if (it != res.regOf.end()) {
        os << " -> " << regNames[it->second] << "\n";
      } else {
        os << " -> SPILL\n";
      }
    }
  }
};

}  // namespace cc98::backend
