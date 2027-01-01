#pragma once

#include <algorithm>
#include <cassert>
#include <iostream>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "ir.hpp"
#include "regalloc.hpp"

namespace cc98::backend::rv64 {

// RISC-V 64 (RV64GC, LP64 ABI) Code Generator with Linear Scan Register Allocation
class RV64CodeGen {
 public:
  static constexpr int kNumAllocRegs = 11;
  static constexpr const char* kAllocRegs[kNumAllocRegs] = {
      "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11",
  };

  void setDumpRegAlloc(bool v) { dumpRegAlloc_ = v; }
  const std::vector<std::pair<std::string, RegAllocResult>>& allRegAlloc() const {
    return allRegAlloc_;
  }

  void emitModule(const ir::Module& mod, std::ostream& os) {
    allRegAlloc_.clear();
    if (!mod.globals.empty()) {
      os << ".section .data\n";
      os << ".align 3\n";
      for (const auto& g : mod.globals) {
        os << ".globl " << g.name << "\n";
        os << g.name << ":\n";
        if (g.slots == 1) {
          os << "  .dword " << (g.hasInit ? g.initVal : 0) << "\n";
        } else {
          os << "  .zero " << (g.slots * 8) << "\n";
        }
      }
      os << "\n";
    }

    os << ".section .text\n";
    os << ".align 2\n";
    for (const auto& fn : mod.functions) {
      if (!fn->isDecl) emitFunction(*fn, os);
    }
  }

 private:
  // Emit a stack store/load relative to s0 (frame pointer) with arbitrary signed offset
  static void emitStoreFp(const char* srcReg, int negOff, std::ostream& os) {
    int off = -negOff;
    if (off >= -2048 && off <= 2047) {
      os << "  sd " << srcReg << ", " << off << "(s0)\n";
    } else {
      os << "  li t2, " << off << "\n";
      os << "  add t2, s0, t2\n";
      os << "  sd " << srcReg << ", 0(t2)\n";
    }
  }

  static void emitLoadFp(const char* dstReg, int negOff, std::ostream& os) {
    int off = -negOff;
    if (off >= -2048 && off <= 2047) {
      os << "  ld " << dstReg << ", " << off << "(s0)\n";
    } else {
      os << "  li t2, " << off << "\n";
      os << "  add t2, s0, t2\n";
      os << "  ld " << dstReg << ", 0(t2)\n";
    }
  }

  static void emitAddrFp(const char* dstReg, int negOff, std::ostream& os) {
    int off = -negOff;
    if (off >= -2048 && off <= 2047) {
      os << "  addi " << dstReg << ", s0, " << off << "\n";
    } else {
      os << "  li " << dstReg << ", " << off << "\n";
      os << "  add " << dstReg << ", s0, " << dstReg << "\n";
    }
  }

  static void emitAdjustSp(int delta, std::ostream& os) {
    if (delta == 0) return;
    if (delta >= -2048 && delta <= 2047) {
      os << "  addi sp, sp, " << delta << "\n";
    } else {
      os << "  li t2, " << delta << "\n";
      os << "  add sp, sp, t2\n";
    }
  }

  void emitFunction(const ir::Function& fn, std::ostream& os) {
    ra_ = LinearScanAllocator::allocate(fn, kNumAllocRegs);
    allRegAlloc_.push_back({fn.name, ra_});
    if (dumpRegAlloc_) {
      LinearScanAllocator::dump(fn, ra_, kAllocRegs, std::cerr);
    }

    savedRegs_.assign(ra_.usedRegs.begin(), ra_.usedRegs.end());
    spillOffset_.clear();
    allocaOffset_.clear();

    // Layout below s0:
    //   -8(s0):  saved ra
    //   -16(s0): saved s0
    //   -24(s0), ...: saved s1..s11
    //   followed by allocas and spilled vregs
    int localTop = 16 + static_cast<int>(savedRegs_.size()) * 8;

    auto allocBytes = [&](int bytes) {
      int aligned = ((bytes + 7) / 8) * 8;
      localTop += aligned;
      return localTop;
    };

    for (const auto& p : fn.params) {
      if (!ra_.regOf.count(p.vreg) && !spillOffset_.count(p.vreg)) {
        spillOffset_[p.vreg] = allocBytes(8);
      }
    }
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca) {
          if (!allocaOffset_.count(inst->result))
            allocaOffset_[inst->result] = allocBytes(inst->allocSlots * 8);
        } else if (inst->result >= 0 && !ra_.regOf.count(inst->result)) {
          if (!spillOffset_.count(inst->result))
            spillOffset_[inst->result] = allocBytes(8);
        }
      }
    }

    frameSize_ = ((localTop + 15) / 16) * 16;

    os << ".globl " << fn.name << "\n";
    os << ".type " << fn.name << ", @function\n";
    os << fn.name << ":\n";
    emitAdjustSp(-frameSize_, os);
    // Temporarily compute s0 = sp + frameSize_ using t0
    if (frameSize_ <= 2047) {
      os << "  sd ra, " << (frameSize_ - 8) << "(sp)\n";
      os << "  sd s0, " << (frameSize_ - 16) << "(sp)\n";
      os << "  addi s0, sp, " << frameSize_ << "\n";
    } else {
      os << "  li t0, " << frameSize_ << "\n";
      os << "  add t0, sp, t0\n";
      os << "  sd ra, -8(t0)\n";
      os << "  sd s0, -16(t0)\n";
      os << "  mv s0, t0\n";
    }

    for (size_t i = 0; i < savedRegs_.size(); ++i) {
      emitStoreFp(kAllocRegs[savedRegs_[i]], 24 + static_cast<int>(i) * 8, os);
    }

    // Move incoming LP64 parameters (a0..a7, then 0(s0), 8(s0), ...)
    static const char* argRegs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
    for (size_t i = 0; i < fn.params.size(); ++i) {
      int vreg = fn.params[i].vreg;
      if (i < 8) {
        storeVReg(vreg, argRegs[i], os);
      } else {
        int callerOff = static_cast<int>(i - 8) * 8;
        os << "  ld t0, " << callerOff << "(s0)\n";
        storeVReg(vreg, "t0", os);
      }
    }

    for (const auto& bb : fn.blocks) {
      os << labelOf(fn, bb.get()) << ":\n";
      for (const auto& inst : bb->insts) {
        emitInst(fn, *inst, os);
      }
    }
    os << "\n";
  }

  std::string labelOf(const ir::Function& fn, const ir::BasicBlock* bb) const {
    return ".L" + fn.name + "_" + bb->name;
  }

  void loadOperand(const ir::Operand& op, const char* reg, std::ostream& os) {
    if (op.isImm()) {
      os << "  li " << reg << ", " << op.imm << "\n";
    } else if (op.isGlobal()) {
      os << "  la " << reg << ", " << op.globalName << "\n";
    } else if (op.isVReg()) {
      auto ait = allocaOffset_.find(op.vreg);
      if (ait != allocaOffset_.end()) {
        emitAddrFp(reg, ait->second, os);
      } else {
        auto rit = ra_.regOf.find(op.vreg);
        if (rit != ra_.regOf.end()) {
          if (std::string(kAllocRegs[rit->second]) != reg)
            os << "  mv " << reg << ", " << kAllocRegs[rit->second] << "\n";
        } else {
          emitLoadFp(reg, spillOffset_.at(op.vreg), os);
        }
      }
    }
  }

  void storeVReg(int vreg, const char* reg, std::ostream& os) {
    if (vreg < 0) return;
    auto rit = ra_.regOf.find(vreg);
    if (rit != ra_.regOf.end()) {
      if (std::string(kAllocRegs[rit->second]) != reg)
        os << "  mv " << kAllocRegs[rit->second] << ", " << reg << "\n";
    } else {
      auto sit = spillOffset_.find(vreg);
      if (sit != spillOffset_.end()) {
        emitStoreFp(reg, sit->second, os);
      }
    }
  }

  void emitInst(const ir::Function& fn, const ir::Inst& inst, std::ostream& os) {
    switch (inst.op) {
      case ir::Opcode::Alloca:
        break;
      case ir::Opcode::Load:
        loadOperand(inst.args[0], "t0", os);
        os << "  ld t0, 0(t0)\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Store:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  sd t0, 0(t1)\n";
        break;
      case ir::Opcode::Gep:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        if (inst.gepStride != 1) {
          os << "  li t2, " << inst.gepStride << "\n";
          os << "  mul t1, t1, t2\n";
        }
        os << "  add t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Add:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  add t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Sub:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  sub t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Mul:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  mul t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::SDiv:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  div t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::SRem:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  rem t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::And:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  and t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Or:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  or t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Xor:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  xor t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Shl:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  sll t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::AShr:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  sra t0, t0, t1\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Neg:
        loadOperand(inst.args[0], "t0", os);
        os << "  neg t0, t0\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Not:
        loadOperand(inst.args[0], "t0", os);
        os << "  not t0, t0\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::LNot:
        loadOperand(inst.args[0], "t0", os);
        os << "  seqz t0, t0\n";
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::ICmp:
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        switch (inst.pred) {
          case ir::ICmpPred::LT:
            os << "  slt t0, t0, t1\n";
            break;
          case ir::ICmpPred::GT:
            os << "  slt t0, t1, t0\n";
            break;
          case ir::ICmpPred::LE:
            os << "  slt t0, t1, t0\n";
            os << "  xori t0, t0, 1\n";
            break;
          case ir::ICmpPred::GE:
            os << "  slt t0, t0, t1\n";
            os << "  xori t0, t0, 1\n";
            break;
          case ir::ICmpPred::EQ:
            os << "  sub t0, t0, t1\n";
            os << "  seqz t0, t0\n";
            break;
          case ir::ICmpPred::NE:
            os << "  sub t0, t0, t1\n";
            os << "  snez t0, t0\n";
            break;
        }
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Copy:
        loadOperand(inst.args[0], "t0", os);
        storeVReg(inst.result, "t0", os);
        break;
      case ir::Opcode::Br:
        os << "  j " << labelOf(fn, inst.targetTrue) << "\n";
        break;
      case ir::Opcode::CondBr:
        loadOperand(inst.args[0], "t0", os);
        os << "  bnez t0, " << labelOf(fn, inst.targetTrue) << "\n";
        os << "  j " << labelOf(fn, inst.targetFalse) << "\n";
        break;
      case ir::Opcode::Ret:
        if (!inst.args.empty()) {
          loadOperand(inst.args[0], "a0", os);
        }
        for (size_t i = 0; i < savedRegs_.size(); ++i) {
          emitLoadFp(kAllocRegs[savedRegs_[i]], 24 + static_cast<int>(i) * 8, os);
        }
        emitLoadFp("ra", 8, os);
        emitLoadFp("s0", 16, os);
        emitAdjustSp(frameSize_, os);
        os << "  ret\n";
        break;
      case ir::Opcode::Call: {
        size_t stackArgCount = inst.args.size() > 8 ? inst.args.size() - 8 : 0;
        int stackArgBytes = static_cast<int>(((stackArgCount * 8 + 15) / 16) * 16);
        if (stackArgBytes > 0) {
          emitAdjustSp(-stackArgBytes, os);
          for (size_t i = 8; i < inst.args.size(); ++i) {
            loadOperand(inst.args[i], "t0", os);
            os << "  sd t0, " << ((i - 8) * 8) << "(sp)\n";
          }
        }
        static const char* argRegs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
        size_t regArgCount = std::min<size_t>(inst.args.size(), 8);
        for (size_t i = 0; i < regArgCount; ++i) {
          loadOperand(inst.args[i], argRegs[i], os);
        }
        os << "  call " << inst.callee << "\n";
        if (stackArgBytes > 0) emitAdjustSp(stackArgBytes, os);
        if (inst.result >= 0) storeVReg(inst.result, "a0", os);
        break;
      }
      case ir::Opcode::Phi:
        assert(false && "phi must be lowered before rv64 codegen");
        break;
    }
  }

  bool dumpRegAlloc_ = false;
  RegAllocResult ra_;
  std::vector<std::pair<std::string, RegAllocResult>> allRegAlloc_;
  std::vector<int> savedRegs_;
  int frameSize_ = 0;
  std::unordered_map<int, int> spillOffset_;
  std::unordered_map<int, int> allocaOffset_;
};

}  // namespace cc98::backend::rv64
