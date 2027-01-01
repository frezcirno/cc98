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

namespace cc98::backend::x86_64 {

class X86CodeGen {
 public:
  static constexpr int kNumAllocRegs = 5;
  static constexpr const char* kAllocRegs[kNumAllocRegs] = {
      "%rbx", "%r12", "%r13", "%r14", "%r15",
  };

  void setDumpRegAlloc(bool v) { dumpRegAlloc_ = v; }
  const std::vector<std::pair<std::string, RegAllocResult>>& allRegAlloc() const {
    return allRegAlloc_;
  }

  void emitModule(const ir::Module& mod, std::ostream& os) {
    allRegAlloc_.clear();
    if (!mod.globals.empty()) {
      os << ".section .data\n";
      os << ".align 8\n";
      for (const auto& g : mod.globals) {
        os << ".globl " << g.name << "\n";
        os << g.name << ":\n";
        if (g.slots == 1) {
          os << "  .quad " << (g.hasInit ? g.initVal : 0) << "\n";
        } else {
          os << "  .zero " << (g.slots * 8) << "\n";
        }
      }
      os << "\n";
    }

    os << ".section .text\n";
    os << ".align 16\n";
    for (const auto& fn : mod.functions) {
      if (!fn->isDecl) emitFunction(*fn, os);
    }
    os << ".section .note.GNU-stack,\"\",@progbits\n";
  }

 private:
  void emitFunction(const ir::Function& fn, std::ostream& os) {
    ra_ = LinearScanAllocator::allocate(fn, kNumAllocRegs);
    allRegAlloc_.push_back({fn.name, ra_});
    if (dumpRegAlloc_) {
      LinearScanAllocator::dump(fn, ra_, kAllocRegs, std::cerr);
    }

    savedRegs_.assign(ra_.usedRegs.begin(), ra_.usedRegs.end());
    savedBytes_ = static_cast<int>(savedRegs_.size()) * 8;

    spillOffset_.clear();
    allocaOffset_.clear();
    int localTop = savedBytes_;

    auto allocBytes = [&](int bytes) {
      int aligned = ((bytes + 7) / 8) * 8;
      localTop += aligned;
      return localTop;
    };

    // Reserve stack slots for Allocas and spilled vregs only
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

    // Keep %rsp 16-byte aligned below %rbp: total = savedBytes_ + subBytes
    int alignedTotal = ((localTop + 15) / 16) * 16;
    int subBytes = alignedTotal - savedBytes_;

    os << ".globl " << fn.name << "\n";
    os << ".type " << fn.name << ", @function\n";
    os << fn.name << ":\n";
    os << "  pushq %rbp\n";
    os << "  movq %rsp, %rbp\n";
    for (int r : savedRegs_) {
      os << "  pushq " << kAllocRegs[r] << "\n";
    }
    if (subBytes > 0) {
      os << "  subq $" << subBytes << ", %rsp\n";
    }

    // Move incoming System V AMD64 ABI parameters to their allocated reg or spill slot
    static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
    for (size_t i = 0; i < fn.params.size(); ++i) {
      int vreg = fn.params[i].vreg;
      if (i < 6) {
        storeVReg(vreg, argRegs[i], os);
      } else {
        int callerOff = 16 + static_cast<int>(i - 6) * 8;
        os << "  movq " << callerOff << "(%rbp), %rax\n";
        storeVReg(vreg, "%rax", os);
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
      os << "  movq $" << op.imm << ", " << reg << "\n";
    } else if (op.isGlobal()) {
      os << "  leaq " << op.globalName << "(%rip), " << reg << "\n";
    } else if (op.isVReg()) {
      auto ait = allocaOffset_.find(op.vreg);
      if (ait != allocaOffset_.end()) {
        os << "  leaq -" << ait->second << "(%rbp), " << reg << "\n";
      } else {
        auto rit = ra_.regOf.find(op.vreg);
        if (rit != ra_.regOf.end()) {
          if (std::string(kAllocRegs[rit->second]) != reg)
            os << "  movq " << kAllocRegs[rit->second] << ", " << reg << "\n";
        } else {
          os << "  movq -" << spillOffset_.at(op.vreg) << "(%rbp), " << reg << "\n";
        }
      }
    }
  }

  void storeVReg(int vreg, const char* reg, std::ostream& os) {
    if (vreg < 0) return;
    auto rit = ra_.regOf.find(vreg);
    if (rit != ra_.regOf.end()) {
      if (std::string(kAllocRegs[rit->second]) != reg)
        os << "  movq " << reg << ", " << kAllocRegs[rit->second] << "\n";
    } else {
      auto sit = spillOffset_.find(vreg);
      if (sit != spillOffset_.end()) {
        os << "  movq " << reg << ", -" << sit->second << "(%rbp)\n";
      }
    }
  }

  void emitInst(const ir::Function& fn, const ir::Inst& inst, std::ostream& os) {
    switch (inst.op) {
      case ir::Opcode::Alloca:
        break;
      case ir::Opcode::Load:
        loadOperand(inst.args[0], "%rax", os);
        os << "  movq (%rax), %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Store:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  movq %rax, (%rcx)\n";
        break;
      case ir::Opcode::Gep:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        if (inst.gepStride != 1) {
          os << "  imulq $" << inst.gepStride << ", %rcx, %rcx\n";
        }
        os << "  addq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Add:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  addq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Sub:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  subq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Mul:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  imulq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::SDiv:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  cqto\n";
        os << "  idivq %rcx\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::SRem:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  cqto\n";
        os << "  idivq %rcx\n";
        storeVReg(inst.result, "%rdx", os);
        break;
      case ir::Opcode::And:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  andq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Or:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  orq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Xor:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  xorq %rcx, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Shl:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  salq %cl, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::AShr:
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  sarq %cl, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Neg:
        loadOperand(inst.args[0], "%rax", os);
        os << "  negq %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Not:
        loadOperand(inst.args[0], "%rax", os);
        os << "  notq %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::LNot:
        loadOperand(inst.args[0], "%rax", os);
        os << "  testq %rax, %rax\n";
        os << "  sete %al\n";
        os << "  movzbq %al, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::ICmp: {
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  cmpq %rcx, %rax\n";
        const char* setcc = "sete";
        switch (inst.pred) {
          case ir::ICmpPred::LT: setcc = "setl"; break;
          case ir::ICmpPred::LE: setcc = "setle"; break;
          case ir::ICmpPred::GT: setcc = "setg"; break;
          case ir::ICmpPred::GE: setcc = "setge"; break;
          case ir::ICmpPred::EQ: setcc = "sete"; break;
          case ir::ICmpPred::NE: setcc = "setne"; break;
        }
        os << "  " << setcc << " %al\n";
        os << "  movzbq %al, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      }
      case ir::Opcode::Copy:
        loadOperand(inst.args[0], "%rax", os);
        storeVReg(inst.result, "%rax", os);
        break;
      case ir::Opcode::Br:
        os << "  jmp " << labelOf(fn, inst.targetTrue) << "\n";
        break;
      case ir::Opcode::CondBr:
        loadOperand(inst.args[0], "%rax", os);
        os << "  testq %rax, %rax\n";
        os << "  jne " << labelOf(fn, inst.targetTrue) << "\n";
        os << "  jmp " << labelOf(fn, inst.targetFalse) << "\n";
        break;
      case ir::Opcode::Ret:
        if (!inst.args.empty()) {
          loadOperand(inst.args[0], "%rax", os);
        }
        if (savedBytes_ > 0) {
          os << "  leaq -" << savedBytes_ << "(%rbp), %rsp\n";
          for (auto it = savedRegs_.rbegin(); it != savedRegs_.rend(); ++it) {
            os << "  popq " << kAllocRegs[*it] << "\n";
          }
          os << "  popq %rbp\n";
        } else {
          os << "  leave\n";
        }
        os << "  ret\n";
        break;
      case ir::Opcode::Call: {
        size_t stackArgCount = inst.args.size() > 6 ? inst.args.size() - 6 : 0;
        bool pad = (stackArgCount % 2) != 0;
        if (pad) os << "  subq $8, %rsp\n";

        for (int i = static_cast<int>(inst.args.size()) - 1; i >= 0; --i) {
          loadOperand(inst.args[i], "%rax", os);
          os << "  pushq %rax\n";
        }

        static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
        size_t regArgCount = std::min<size_t>(inst.args.size(), 6);
        for (size_t i = 0; i < regArgCount; ++i) {
          os << "  popq " << argRegs[i] << "\n";
        }

        os << "  xorl %eax, %eax\n";
        os << "  call " << inst.callee << "\n";

        size_t cleanup = (stackArgCount + (pad ? 1 : 0)) * 8;
        if (cleanup > 0) os << "  addq $" << cleanup << ", %rsp\n";
        if (inst.result >= 0) storeVReg(inst.result, "%rax", os);
        break;
      }
      case ir::Opcode::Phi:
        assert(false && "phi must be lowered before x86 codegen");
        break;
    }
  }

  bool dumpRegAlloc_ = false;
  RegAllocResult ra_;
  std::vector<std::pair<std::string, RegAllocResult>> allRegAlloc_;
  std::vector<int> savedRegs_;
  int savedBytes_ = 0;
  std::unordered_map<int, int> spillOffset_;
  std::unordered_map<int, int> allocaOffset_;
};

}  // namespace cc98::backend::x86_64
