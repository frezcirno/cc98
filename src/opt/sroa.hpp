#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pass.hpp"

namespace cc98::opt {

// Scalar Replacement of Aggregates (SROA):
// Splits non-escaping stack allocas whose accesses are all non-overlapping,
// uniform-width constant-offset scalar Loads/Stores into independent 1-slot
// allocas so Mem2RegPass can promote aggregate fields directly to SSA vregs.
class SROAPass : public Pass {
 public:
  const char* name() const override { return "sroa"; }

  bool run(ir::Function& fn) override {
    if (fn.blocks.empty()) return false;
    ir::BasicBlock* entry = fn.blocks.front().get();

    struct PtrDerived {
      int baseAlloca = -1;
      int64_t offset = 0;
    };
    std::unordered_map<int, int64_t> allocaBytes;
    std::unordered_map<int, PtrDerived> derived;

    for (const auto& inst : entry->insts) {
      if (inst->op == ir::Opcode::Alloca && inst->result >= 0 && inst->allocSlots > 0) {
        allocaBytes[inst->result] = static_cast<int64_t>(inst->allocSlots) * 8;
        derived[inst->result] = {inst->result, 0};
      }
    }
    if (allocaBytes.empty()) return false;

    // Propagate constant-offset Geps to fixed point
    bool grew = true;
    while (grew) {
      grew = false;
      for (const auto& bb : fn.blocks) {
        for (const auto& inst : bb->insts) {
          if (inst->op == ir::Opcode::Gep && inst->result >= 0 && !derived.count(inst->result) &&
              inst->args.size() == 2 && inst->args[0].isVReg() && inst->args[1].isImm()) {
            auto it = derived.find(inst->args[0].vreg);
            if (it != derived.end()) {
              int64_t off = it->second.offset + inst->args[1].imm * inst->gepStride;
              derived[inst->result] = {it->second.baseAlloca, off};
              grew = true;
            }
          }
        }
      }
    }

    struct FieldSpec {
      int width = 0;
      bool fp32 = false;
    };
    std::unordered_set<int> badAllocas;
    std::unordered_map<int, std::unordered_map<int64_t, FieldSpec>> fieldsOf;

    auto markEscapeOp = [&](const ir::Operand& op) {
      if (op.isVReg()) {
        auto it = derived.find(op.vreg);
        if (it != derived.end()) badAllocas.insert(it->second.baseAlloca);
      }
    };

    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca) continue;
        if (inst->op == ir::Opcode::Gep && inst->result >= 0 && derived.count(inst->result)) {
          // Derived Gep itself is fine; its index is Imm so args[1] cannot be a vreg.
          continue;
        }
        if (inst->op == ir::Opcode::Load && !inst->memVolatile && inst->args.size() == 1 &&
            inst->args[0].isVReg()) {
          auto it = derived.find(inst->args[0].vreg);
          if (it != derived.end()) {
            int base = it->second.baseAlloca;
            int64_t off = it->second.offset;
            if (off < 0 || off + inst->memWidth > allocaBytes[base]) {
              badAllocas.insert(base);
            } else {
              auto& fmap = fieldsOf[base];
              auto fit = fmap.find(off);
              if (fit == fmap.end()) {
                fmap[off] = {inst->memWidth, inst->memFloat32};
              } else if (fit->second.width != inst->memWidth || fit->second.fp32 != inst->memFloat32) {
                badAllocas.insert(base);
              }
            }
            continue;
          }
        }
        if (inst->op == ir::Opcode::Store && !inst->memVolatile && inst->args.size() == 2 &&
            inst->args[1].isVReg()) {
          // Stored value must not be a derived pointer
          markEscapeOp(inst->args[0]);
          auto it = derived.find(inst->args[1].vreg);
          if (it != derived.end()) {
            int base = it->second.baseAlloca;
            int64_t off = it->second.offset;
            if (off < 0 || off + inst->memWidth > allocaBytes[base]) {
              badAllocas.insert(base);
            } else {
              auto& fmap = fieldsOf[base];
              auto fit = fmap.find(off);
              if (fit == fmap.end()) {
                fmap[off] = {inst->memWidth, inst->memFloat32};
              } else if (fit->second.width != inst->memWidth || fit->second.fp32 != inst->memFloat32) {
                badAllocas.insert(base);
              }
            }
            continue;
          }
        }
        for (const auto& a : inst->args) markEscapeOp(a);
        for (const auto& [v, _] : inst->phiIncoming) markEscapeOp(v);
      }
    }

    // Check for overlapping field intervals and skip single-field 0-offset allocas (mem2reg already handles them)
    std::unordered_map<int, std::unordered_map<int64_t, int>> replacementSlot;
    for (const auto& [base, fmap] : fieldsOf) {
      if (badAllocas.count(base) || fmap.empty()) continue;
      if (fmap.size() == 1 && fmap.begin()->first == 0 && allocaBytes[base] == 8) continue;

      std::vector<std::pair<int64_t, int>> spans;
      spans.reserve(fmap.size());
      for (const auto& [off, spec] : fmap) spans.push_back({off, spec.width});
      std::sort(spans.begin(), spans.end());
      bool overlap = false;
      for (size_t i = 1; i < spans.size(); ++i) {
        if (spans[i - 1].first + spans[i - 1].second > spans[i].first) {
          overlap = true;
          break;
        }
      }
      if (overlap) continue;

      auto& slotMap = replacementSlot[base];
      for (const auto& [off, _] : spans) {
        auto a = std::make_unique<ir::Inst>();
        a->op = ir::Opcode::Alloca;
        a->type = ir::IRType::Ptr;
        a->result = fn.allocVReg();
        a->allocSlots = 1;
        a->allocAlign = 8;
        slotMap[off] = a->result;
        entry->insts.insert(entry->insts.begin(), std::move(a));
      }
    }

    if (replacementSlot.empty()) return false;

    for (auto& bb : fn.blocks) {
      for (auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Load && inst->args[0].isVReg()) {
          auto dit = derived.find(inst->args[0].vreg);
          if (dit != derived.end()) {
            auto rit = replacementSlot.find(dit->second.baseAlloca);
            if (rit != replacementSlot.end()) {
              inst->args[0] = ir::Operand::makeVReg(rit->second.at(dit->second.offset));
            }
          }
        } else if (inst->op == ir::Opcode::Store && inst->args[1].isVReg()) {
          auto dit = derived.find(inst->args[1].vreg);
          if (dit != derived.end()) {
            auto rit = replacementSlot.find(dit->second.baseAlloca);
            if (rit != replacementSlot.end()) {
              inst->args[1] = ir::Operand::makeVReg(rit->second.at(dit->second.offset));
            }
          }
        }
      }
    }

    return true;
  }
};

}  // namespace cc98::opt
