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
  std::set<int> usedRegs;              // all physical register indices used
  std::set<int> usedCalleeRegs;        // subset in [numCallerSaved, numRegs)
};

class LinearScanAllocator {
 public:
  // Registers [0, numCallerSaved) are caller-saved (cannot hold values across Call).
  // Registers [numCallerSaved, numCallerSaved + numCalleeSaved) are callee-saved.
  static RegAllocResult allocate(const ir::Function& fn, int numCallerSaved, int numCalleeSaved) {
    RegAllocResult res;
    if (fn.blocks.empty()) return res;
    const int numRegs = numCallerSaved + numCalleeSaved;

    std::unordered_set<int> allocaVRegs;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca && inst->result >= 0) {
          allocaVRegs.insert(inst->result);
        }
      }
    }

    // 1. Sequential program points & Call positions
    std::unordered_map<const ir::BasicBlock*, int> bbStart, bbEnd;
    std::vector<std::pair<int, int>> calls;  // (pos, result vreg)
    int curPos = 0;
    for (const auto& bb : fn.blocks) {
      bbStart[bb.get()] = curPos;
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Call) calls.push_back({curPos, inst->result});
        ++curPos;
      }
      bbEnd[bb.get()] = curPos > bbStart[bb.get()] ? curPos - 1 : curPos;
    }

    // 2. Per-block Use / Def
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

    // 3. Backward iterative liveness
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

    // 4. Build LiveIntervals
    std::unordered_map<int, LiveInterval> intervalMap;
    auto touch = [&](int vreg, int pos) {
      if (vreg < 0 || allocaVRegs.count(vreg)) return;
      auto& iv = intervalMap[vreg];
      iv.vreg = vreg;
      if (pos < iv.start) iv.start = pos;
      if (pos > iv.end) iv.end = pos;
    };

    for (const auto& p : fn.params) touch(p.vreg, -1);

    for (const auto& bb : fn.blocks) {
      int bStart = bbStart[bb.get()];
      int bEnd = bbEnd[bb.get()];
      for (int v : liveIn[bb.get()]) touch(v, bStart);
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
      for (const auto& [cp, callRes] : calls) {
        // A vreg that is live-in to a block starting with a Call has iv.start == cp
        // (and vreg != callRes); it still crosses that call if used after cp.
        if ((iv.start < cp || (iv.start == cp && vreg != callRes)) && iv.end > cp) {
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

    // Collect Copy coalescing hints: Copy(dst, src) prefers same physical register
    std::unordered_map<int, int> copyHint;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Copy && inst->result >= 0 && !inst->args.empty() &&
            inst->args[0].isVReg()) {
          int dst = inst->result;
          int src = inst->args[0].vreg;
          if (!copyHint.count(dst)) copyHint[dst] = src;
          if (!copyHint.count(src)) copyHint[src] = dst;
        }
      }
    }

    // 5. Linear Scan with separate caller-saved and callee-saved free pools
    std::vector<int> freeCaller, freeCallee;
    for (int r = numCallerSaved - 1; r >= 0; --r) freeCaller.push_back(r);
    for (int r = numRegs - 1; r >= numCallerSaved; --r) freeCallee.push_back(r);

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

    auto recordReg = [&](int vreg, int reg) {
      res.regOf[vreg] = reg;
      res.usedRegs.insert(reg);
      if (reg >= numCallerSaved) res.usedCalleeRegs.insert(reg);
    };

    auto takeSpecific = [](std::vector<int>& pool, int targetReg) -> bool {
      auto it = std::find(pool.begin(), pool.end(), targetReg);
      if (it == pool.end()) return false;
      pool.erase(it);
      return true;
    };

    for (const auto& cur : res.intervals) {
      // Expire old intervals (e.end <= cur.start allows in-place reuse of dying operand regs)
      active.erase(
          std::remove_if(active.begin(), active.end(),
                         [&](const ActiveEntry& e) {
                           if (e.end <= cur.start) {
                             if (e.reg < numCallerSaved)
                               freeCaller.push_back(e.reg);
                             else
                               freeCallee.push_back(e.reg);
                             return true;
                           }
                           return false;
                         }),
          active.end());

      int chosen = -1;
      // Check Copy coalescing hint first
      auto hIt = copyHint.find(cur.vreg);
      if (hIt != copyHint.end()) {
        auto rIt = res.regOf.find(hIt->second);
        if (rIt != res.regOf.end()) {
          int prefReg = rIt->second;
          if (!cur.crossesCall && prefReg < numCallerSaved && takeSpecific(freeCaller, prefReg)) {
            chosen = prefReg;
          } else if (prefReg >= numCallerSaved && takeSpecific(freeCallee, prefReg)) {
            chosen = prefReg;
          }
        }
      }

      if (chosen < 0 && !cur.crossesCall && !freeCaller.empty()) {
        chosen = freeCaller.back();
        freeCaller.pop_back();
      } else if (chosen < 0 && !freeCallee.empty()) {
        chosen = freeCallee.back();
        freeCallee.pop_back();
      }

      if (chosen >= 0) {
        recordReg(cur.vreg, chosen);
        active.push_back({cur.vreg, cur.end, chosen});
        sortActive();
      } else {
        // Find the farthest-ending compatible active victim to spill
        int victimIdx = -1;
        for (int i = static_cast<int>(active.size()) - 1; i >= 0; --i) {
          if (cur.crossesCall && active[i].reg < numCallerSaved) continue;
          if (active[i].end > cur.end) {
            victimIdx = i;
          }
          break;
        }
        if (victimIdx >= 0) {
          ActiveEntry victim = active[victimIdx];
          active.erase(active.begin() + victimIdx);
          res.regOf.erase(victim.vreg);
          res.spilled.insert(victim.vreg);
          recordReg(cur.vreg, victim.reg);
          active.push_back({cur.vreg, cur.end, victim.reg});
          sortActive();
        } else {
          res.spilled.insert(cur.vreg);
        }
      }
    }

    return res;
  }

  static void dump(const ir::Function& fn, const RegAllocResult& res,
                   const char* const* regNames, std::ostream& os) {
    os << "=== RegAlloc @" << fn.name << " (" << res.regOf.size() << " in regs, "
       << res.spilled.size() << " spilled, " << res.usedCalleeRegs.size()
       << " callee-saved) ===\n";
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
