#pragma once

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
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
  int segments = 0;
};

struct RegAllocResult {
  std::vector<LiveInterval> intervals;
  std::unordered_map<int, int> regOf;  // vreg -> physical register index [0, numRegs)
  std::unordered_set<int> spilled;     // vregs spilled to stack
  // A bit identifies a physical caller-save register that needs a local
  // save/reload around this particular call.
  std::unordered_map<const ir::Inst*, uint32_t> saveAtCall;
  uint32_t callSaveMask = 0;
  std::set<int> usedRegs;              // all physical register indices used
  std::set<int> usedCalleeRegs;        // subset in [numCallerSaved, numRegs)
};

class RegisterAllocator {
 public:
  // Registers [0, numCallerSaved) are caller-saved.
  // Callee-saved GPRs follow, then optional caller-saved scalar FP registers.
  static RegAllocResult allocate(const ir::Function& fn, int numCallerSaved, int numCalleeSaved,
                                 int numFP = 0) {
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

    // 1. Number program points in layout order
    std::unordered_map<const ir::BasicBlock*, int> bbStart, bbEnd;
    int curPos = 0;
    for (const auto& bb : fn.blocks) {
      bbStart[bb.get()] = curPos;
      curPos += static_cast<int>(bb->insts.size());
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

    // 4. Work backwards within each block. A read and the following write
    // occupy different slots, so an instruction may reuse its last input.
    // Slot zero holds all incoming parameters until the prologue is done.
    struct Range {
      LiveInterval iv;
      std::vector<std::pair<int, int>> spans;  // inclusive, block-local
      std::vector<const ir::Inst*> calls;
      int hint = -1;
      // Intersect representations allowed by every definition and use after
      // phi elimination. Untyped copies, call arguments and mixed uses force
      // the canonical GPR representation.
      unsigned fpKinds = 3;  // bit 0 binary32, bit 1 binary64
      bool hasFPOp = false;
      double references = 0;
      double callCost = 0;
      int length = 0;

      void add(int first, int last) {
        spans.emplace_back(first, last);
        length += last - first + 1;
        iv.start = std::min(iv.start, (first + 1) / 2 - 1);
        iv.end = std::max(iv.end, (last + 1) / 2 - 1);
      }
    };
    std::vector<Range> ranges(fn.nextVReg);
    for (const auto& p : fn.params) {
      ranges[p.vreg].add(0, 0);
      ranges[p.vreg].fpKinds = 0;
    }

    // Approximate loop weight from layout back edges. This heuristic affects
    // spill costs only. It never participates in liveness or correctness.
    std::vector<int> depthDelta(curPos + 1);
    for (const auto& bb : fn.blocks) {
      for (auto* succ : bb->succs) {
        if (bbStart[succ] <= bbStart[bb.get()]) {
          ++depthDelta[bbStart[succ]];
          --depthDelta[bbEnd[bb.get()] + 1];
        }
      }
    }
    int depth = 0;
    for (const auto& bb : fn.blocks) {
      int start = bbStart[bb.get()], end = bbEnd[bb.get()];
      depth += depthDelta[start];
      const int weight = 1 << (2 * std::min(3, depth));
      std::unordered_map<int, int> last;
      for (int v : liveOut[bb.get()]) last[v] = 2 * end + 2;
      int pos = end;
      for (auto it = bb->insts.rbegin(); it != bb->insts.rend(); ++it, --pos) {
        const auto& inst = **it;
        bool arithmetic = inst.op == ir::Opcode::FAdd || inst.op == ir::Opcode::FSub ||
                          inst.op == ir::Opcode::FMul || inst.op == ir::Opcode::FDiv;
        bool isFNeg = inst.op == ir::Opcode::FNeg;
        bool isFCmp = inst.op == ir::Opcode::FCmp;
        bool isIToFP = inst.op == ir::Opcode::SIToFP || inst.op == ir::Opcode::UIToFP;
        bool isFPToI = inst.op == ir::Opcode::FPToSI || inst.op == ir::Opcode::FPToUI;
        unsigned defFpKind = arithmetic ? (inst.fp32 ? 1 : 2)
                             : isFNeg   ? 2
                             : isIToFP  ? (inst.fp32 ? 1 : 2)
                                        : 0;
        unsigned useFpKind = arithmetic ? (inst.fp32 ? 1 : 2)
                             : (isFNeg || isFCmp || isFPToI) ? 2
                                                             : 0;
        unsigned memKind = inst.memFloat32 ? 1 : (inst.memWidth == 8 ? 2 : 0);
        bool fpCompute = arithmetic || isFNeg || isFCmp || isIToFP || isFPToI;
        int d = inst.result;
        if (d >= 0 && !allocaVRegs.count(d)) {
          auto live = last.find(d);
          int write = 2 * pos + 2;
          ranges[d].add(write, live == last.end() ? write : live->second);
          ranges[d].references += weight;
          ranges[d].fpKinds &= inst.op == ir::Opcode::Load ? memKind : defFpKind;
          ranges[d].hasFPOp |= (arithmetic || isFNeg || isIToFP);
          if (live != last.end()) last.erase(live);
        }
        // At this point last excludes the call result and arguments dying
        // here, even at block entry or when a coalesced vreg is redefined.
        if (inst.op == ir::Opcode::Call) {
          for (const auto& item : last) {
            auto& range = ranges[item.first];
            range.calls.push_back(&inst);
            range.callCost += 2 * weight;
          }
        }
        for (const auto& arg : inst.args) {
          if (!arg.isVReg() || allocaVRegs.count(arg.vreg)) continue;
          last.emplace(arg.vreg, 2 * pos + 1);
          auto& src = ranges[arg.vreg];
          src.references += weight;
          bool stored = inst.op == ir::Opcode::Store && &arg == &inst.args.front();
          src.fpKinds &= stored ? memKind : useFpKind;
          src.hasFPOp |= fpCompute;
          if (inst.op == ir::Opcode::Copy && d >= 0) {
            src.hint = d;
            ranges[d].hint = arg.vreg;
          }
        }
      }
      for (const auto& [v, finish] : last) ranges[v].add(2 * start + 1, finish);
    }

    // 5. Allocate high spill-cost values first. A single physical register
    // covers all segments of a value, but unrelated values can fill holes.
    // One mask per slot avoids building a quadratic interference matrix.
    assert(numRegs > 0 && numRegs + numFP < 32);
    const uint32_t all = (1u << numRegs) - 1;
    const uint32_t floats = ((1u << numFP) - 1) << numRegs;
    const uint32_t caller = (1u << numCallerSaved) - 1;
    std::vector<uint32_t> occupied(2 * curPos + 1);
    std::vector<std::pair<double, int>> order;
    for (int v = 0; v < fn.nextVReg; ++v) {
      auto& range = ranges[v];
      if (range.spans.empty()) continue;
      range.iv.vreg = v;
      range.iv.crossesCall = !range.calls.empty();
      range.iv.segments = static_cast<int>(range.spans.size());
      order.emplace_back(-range.references / std::sqrt(range.length), v);
    }
    std::sort(order.begin(), order.end());
    for (const auto& [score, v] : order) {
      const auto& range = ranges[v];
      res.intervals.push_back(range.iv);
      const bool preferFP = range.fpKinds && range.hasFPOp && !range.iv.crossesCall;
      uint32_t free = preferFP ? (all | floats) : all;
      for (auto [first, last] : range.spans) {
        for (int i = first; i <= last && free; ++i) free &= ~occupied[i];
        if (!free) break;
      }
      if (free & floats) free &= floats;
      if (range.iv.crossesCall) {
        // Prefer callee-saved locations. Split around calls only if the
        // estimated save/reload cost is lower than spilling every reference.
        if ((free & ~caller) || range.references <= range.callCost) free &= ~caller;
      }
      if (!free) {
        res.spilled.insert(v);
        continue;
      }
      int reg = __builtin_ctz(free);
      auto hint = res.regOf.find(range.hint);
      if (hint != res.regOf.end() && (free & (1u << hint->second))) reg = hint->second;
      uint32_t mask = 1u << reg;
      for (auto [first, last] : range.spans) {
        for (int i = first; i <= last; ++i) occupied[i] |= mask;
      }
      res.regOf[v] = reg;
      res.usedRegs.insert(reg);
      if (reg >= numRegs) continue;
      if (reg >= numCallerSaved) {
        res.usedCalleeRegs.insert(reg);
      } else if (range.iv.crossesCall) {
        res.callSaveMask |= mask;
        for (auto* call : range.calls) res.saveAtCall[call] |= mask;
      }
    }
    std::sort(res.intervals.begin(), res.intervals.end(), [](const auto& a, const auto& b) {
      return a.start != b.start ? a.start < b.start : a.vreg < b.vreg;
    });

    return res;
  }

  static void dump(const ir::Function& fn, const RegAllocResult& res,
                   const char* const* regNames, std::ostream& os) {
    os << "=== RegAlloc @" << fn.name << " (" << res.regOf.size() << " in regs, "
       << res.spilled.size() << " spilled, " << res.usedCalleeRegs.size()
       << " callee-saved) ===\n";
    for (const auto& iv : res.intervals) {
      os << "  %" << iv.vreg << " [" << iv.start << ", " << iv.end << "]";
      os << " (" << iv.segments << " segments)";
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
