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
  static constexpr int kNumCallerSaved = 4;
  static constexpr int kNumCalleeSaved = 11;
  static constexpr int kNumAllocRegs = kNumCallerSaved + kNumCalleeSaved;
  static constexpr const char* kAllocRegs[kNumAllocRegs] = {
      "t3", "t4", "t5", "t6",                                            // caller-saved (non-arg)
      "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11" // callee-saved
  };

  void setDumpRegAlloc(bool v) { dumpRegAlloc_ = v; }
  const std::vector<std::pair<std::string, RegAllocResult>>& allRegAlloc() const {
    return allRegAlloc_;
  }

  void emitModule(const ir::Module& mod, std::ostream& os) {
    allRegAlloc_.clear();
    if (!mod.strings.empty()) {
      os << ".section .rodata\n";
      for (const auto& s : mod.strings) {
        os << s.label << ":\n";
        os << "  .asciz " << s.raw << "\n";
      }
      os << "\n";
    }
    if (!mod.globals.empty()) {
      os << ".section .data\n";
      for (const auto& g : mod.globals) {
        if (!g.isStatic) os << ".globl " << g.name << "\n";
        os << ".p2align " << __builtin_ctz(static_cast<unsigned>(g.align > 0 ? g.align : 1)) << "\n";
        os << g.name << ":\n";
        if (!g.hasInit) {
          os << "  .zero " << g.size << "\n";
          continue;
        }
        int emitted = 0;
        for (const auto& d : g.data) {
          switch (d.kind) {
            case ir::DataItem::Kind::Int:
              os << (d.size == 1 ? "  .byte " : d.size == 2 ? "  .half " : d.size == 4 ? "  .word " : "  .dword ")
                 << d.val << "\n";
              break;
            case ir::DataItem::Kind::Sym:
              os << "  .dword " << d.sym;
              if (d.val > 0) os << "+" << d.val;
              else if (d.val < 0) os << d.val;
              os << "\n";
              break;
            case ir::DataItem::Kind::Zero:
              os << "  .zero " << d.size << "\n";
              break;
          }
          emitted += d.size;
        }
        if (emitted < g.size) os << "  .zero " << (g.size - emitted) << "\n";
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
    ra_ = RegisterAllocator::allocate(fn, kNumCallerSaved, kNumCalleeSaved);
    allRegAlloc_.push_back({fn.name, ra_});
    if (dumpRegAlloc_) {
      RegisterAllocator::dump(fn, ra_, kAllocRegs, std::cerr);
    }

    savedRegs_.assign(ra_.usedCalleeRegs.begin(), ra_.usedCalleeRegs.end());
    spillOffset_.clear();
    allocaOffset_.clear();

    // Layout below s0:
    //   if variadic: -8(s0)..-64(s0): contiguous register save area (a0..a7)
    //   followed by saved ra, saved s0, saved s1..s11, allocas, spilled vregs
    varArgAreaOff_ = fn.isVariadic ? 64 : 0;
    numGpParams_ = 0;
    for (const auto& p : fn.params) {
      if (!p.isFloat) ++numGpParams_;
    }
    int raOff = varArgAreaOff_ + 8;
    int s0Off = varArgAreaOff_ + 16;
    int savedBaseOff = varArgAreaOff_ + 24;
    int localTop = s0Off + static_cast<int>(savedRegs_.size()) * 8;

    auto allocBytes = [&](int bytes, int align = 8) {
      int aligned = ((bytes + 7) / 8) * 8;
      localTop = (localTop + aligned + align - 1) & -align;
      return localTop;
    };

    bool hasCall = false;
    bool hasRet2Call = false;
    hasDynAlloca_ = false;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Call) {
          hasCall = true;
          if (inst->ret2 != 0) hasRet2Call = true;
        }
        if (inst->op == ir::Opcode::CallRet2) hasRet2Call = true;
        if (inst->op == ir::Opcode::DynAlloca) hasDynAlloca_ = true;
      }
    }
    ret2SaveOff_ = hasRet2Call ? allocBytes(8) : 0;

    for (int i = 0; i < kNumCallerSaved; ++i) {
      if (ra_.callSaveMask & (1u << i)) callSaveOff_[i] = allocBytes(8);
    }
    for (const auto& p : fn.params) {
      if (!ra_.regOf.count(p.vreg) && !spillOffset_.count(p.vreg)) {
        spillOffset_[p.vreg] = allocBytes(8);
      }
    }
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Alloca) {
          if (!allocaOffset_.count(inst->result))
            allocaOffset_[inst->result] = allocBytes(inst->allocSlots * 8, inst->allocAlign);
        } else if (inst->result >= 0 && !ra_.regOf.count(inst->result)) {
          if (!spillOffset_.count(inst->result))
            spillOffset_[inst->result] = allocBytes(8);
        }
      }
    }

    frameSize_ = ((localTop + 15) / 16) * 16;

    frameless_ = !hasCall && !hasDynAlloca_ && !fn.isVariadic && savedRegs_.empty() &&
                 allocaOffset_.empty() && spillOffset_.empty() && fn.params.size() <= 8;

    os << ".globl " << fn.name << "\n";
    os << ".type " << fn.name << ", @function\n";
    os << fn.name << ":\n";
    if (!frameless_) {
      emitAdjustSp(-frameSize_, os);
      if (frameSize_ <= 2047) {
        os << "  addi t0, sp, " << frameSize_ << "\n";
      } else {
        os << "  li t0, " << frameSize_ << "\n";
        os << "  add t0, sp, t0\n";
      }
      if (fn.isVariadic) {
        static const char* vaRegs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
        for (int i = 0; i < 8; ++i) {
          os << "  sd " << vaRegs[i] << ", " << (-64 + i * 8) << "(t0)\n";
        }
      }
      os << "  sd ra, " << (-raOff) << "(t0)\n";
      os << "  sd s0, " << (-s0Off) << "(t0)\n";
      os << "  mv s0, t0\n";

      for (size_t i = 0; i < savedRegs_.size(); ++i) {
        emitStoreFp(kAllocRegs[savedRegs_[i]], savedBaseOff + static_cast<int>(i) * 8, os);
      }
    }

    // Move incoming LP64D parameters (a0..a7 / fa0..fa7, then 0(s0), 8(s0), ...)
    static const char* argRegs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
    static const char* fargRegs[8] = {"fa0", "fa1", "fa2", "fa3", "fa4", "fa5", "fa6", "fa7"};
    {
      int gpIdx = 0, fpIdx = 0, stackIdx = 0;
      for (const auto& p : fn.params) {
        if (!p.onStack && p.isFloat && fpIdx < 8) {
          os << "  fmv.x.d t0, " << fargRegs[fpIdx++] << "\n";
          storeVReg(p.vreg, "t0", os);
        } else if (!p.onStack && !p.isFloat && gpIdx < 8) {
          storeVReg(p.vreg, argRegs[gpIdx++], os);
        } else {
          int callerOff = stackIdx++ * 8;
          os << "  ld t0, " << callerOff << "(s0)\n";
          storeVReg(p.vreg, "t0", os);
        }
      }
    }

    std::unordered_map<int, int> useCount;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        for (const auto& arg : inst->args) {
          if (arg.isVReg()) useCount[arg.vreg]++;
        }
      }
    }

    for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
      const auto& bb = fn.blocks[bi];
      const ir::BasicBlock* nextBB = (bi + 1 < fn.blocks.size()) ? fn.blocks[bi + 1].get() : nullptr;
      os << labelOf(fn, bb.get()) << ":\n";
      const size_t n = bb->insts.size();
      for (size_t i = 0; i < n; ++i) {
        if (i + 2 == n && bb->insts[i]->op == ir::Opcode::ICmp &&
            bb->insts[i + 1]->op == ir::Opcode::CondBr &&
            bb->insts[i + 1]->args[0].isVReg() &&
            bb->insts[i + 1]->args[0].vreg == bb->insts[i]->result &&
            useCount[bb->insts[i]->result] == 1) {
          emitFusedCmpBr(fn, *bb->insts[i], *bb->insts[i + 1], nextBB, os);
          break;
        }
        emitInst(fn, *bb->insts[i], nextBB, os);
      }
    }
    os << "\n";
  }

  static ir::ICmpPred invertPred(ir::ICmpPred p) {
    switch (p) {
      case ir::ICmpPred::LT: return ir::ICmpPred::GE;
      case ir::ICmpPred::LE: return ir::ICmpPred::GT;
      case ir::ICmpPred::GT: return ir::ICmpPred::LE;
      case ir::ICmpPred::GE: return ir::ICmpPred::LT;
      case ir::ICmpPred::EQ: return ir::ICmpPred::NE;
      case ir::ICmpPred::NE: return ir::ICmpPred::EQ;
      case ir::ICmpPred::ULT: return ir::ICmpPred::UGE;
      case ir::ICmpPred::ULE: return ir::ICmpPred::UGT;
      case ir::ICmpPred::UGT: return ir::ICmpPred::ULE;
      case ir::ICmpPred::UGE: return ir::ICmpPred::ULT;
    }
    return ir::ICmpPred::NE;
  }

  void emitFusedCmpBr(const ir::Function& fn, const ir::Inst& cmp, const ir::Inst& br,
                      const ir::BasicBlock* nextBB, std::ostream& os) {
    const char* r0 = resolveSrc(cmp.args[0], "t0", os);
    const char* r1 = resolveSrc(cmp.args[1], "t1", os);
    auto bccName = [](ir::ICmpPred p) -> const char* {
      switch (p) {
        case ir::ICmpPred::LT: return "blt";
        case ir::ICmpPred::LE: return "ble";
        case ir::ICmpPred::GT: return "bgt";
        case ir::ICmpPred::GE: return "bge";
        case ir::ICmpPred::EQ: return "beq";
        case ir::ICmpPred::NE: return "bne";
        case ir::ICmpPred::ULT: return "bltu";
        case ir::ICmpPred::ULE: return "bleu";
        case ir::ICmpPred::UGT: return "bgtu";
        case ir::ICmpPred::UGE: return "bgeu";
      }
      return "beq";
    };
    if (br.targetTrue == nextBB && br.targetFalse != nextBB) {
      os << "  " << bccName(invertPred(cmp.pred)) << " " << r0 << ", " << r1 << ", "
         << labelOf(fn, br.targetFalse) << "\n";
    } else {
      os << "  " << bccName(cmp.pred) << " " << r0 << ", " << r1 << ", "
         << labelOf(fn, br.targetTrue) << "\n";
      if (br.targetFalse != nextBB) {
        os << "  j " << labelOf(fn, br.targetFalse) << "\n";
      }
    }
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

  static bool fitsImm12(int64_t v) { return v >= -2048 && v <= 2047; }

  const char* resolveSrc(const ir::Operand& op, const char* scratch, std::ostream& os) {
    if (op.isImm() && op.imm == 0) return "x0";
    if (op.isVReg() && !allocaOffset_.count(op.vreg)) {
      auto it = ra_.regOf.find(op.vreg);
      if (it != ra_.regOf.end()) return kAllocRegs[it->second];
    }
    loadOperand(op, scratch, os);
    return scratch;
  }

  const char* resolveDst(int vreg) const {
    if (vreg < 0) return "t0";
    auto it = ra_.regOf.find(vreg);
    return it != ra_.regOf.end() ? kAllocRegs[it->second] : "t0";
  }

  void finishDst(int vreg, const char* dst, std::ostream& os) {
    if (vreg >= 0 && !ra_.regOf.count(vreg)) {
      storeVReg(vreg, dst, os);
    }
  }

  void emitBinOpRV(const char* mnem, const ir::Inst& inst, std::ostream& os,
                   const char* immMnem = nullptr) {
    const char* rd = resolveDst(inst.result);
    if (immMnem && inst.args[1].isImm() && fitsImm12(inst.args[1].imm)) {
      const char* r0 = resolveSrc(inst.args[0], "t0", os);
      os << "  " << immMnem << " " << rd << ", " << r0 << ", " << inst.args[1].imm << "\n";
      finishDst(inst.result, rd, os);
      return;
    }
    const char* r0 = resolveSrc(inst.args[0], "t0", os);
    const char* r1 = resolveSrc(inst.args[1], "t1", os);
    os << "  " << mnem << " " << rd << ", " << r0 << ", " << r1 << "\n";
    finishDst(inst.result, rd, os);
  }

  void emitInst(const ir::Function& fn, const ir::Inst& inst,
                const ir::BasicBlock* nextBB, std::ostream& os) {
    switch (inst.op) {
      case ir::Opcode::Alloca:
        break;
      case ir::Opcode::DynAlloca: {
        loadOperand(inst.args[0], "t0", os);
        os << "  addi t0, t0, 15\n";
        os << "  andi t0, t0, -16\n";
        os << "  sub sp, sp, t0\n";
        const char* rd = resolveDst(inst.result);
        os << "  mv " << rd << ", sp\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Load: {
        const char* p = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        if (inst.memFloat32) {
          os << "  flw ft0, 0(" << p << ")\n";
          os << "  fcvt.d.s ft0, ft0\n";
          os << "  fmv.x.d " << rd << ", ft0\n";
        } else {
          const char* mnem = inst.memWidth == 1   ? (inst.memUnsigned ? "lbu" : "lb")
                             : inst.memWidth == 2 ? (inst.memUnsigned ? "lhu" : "lh")
                             : inst.memWidth == 4 ? (inst.memUnsigned ? "lwu" : "lw")
                                                  : "ld";
          os << "  " << mnem << " " << rd << ", 0(" << p << ")\n";
        }
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Store: {
        const char* v = resolveSrc(inst.args[0], "t0", os);
        const char* p = resolveSrc(inst.args[1], "t1", os);
        if (inst.memFloat32) {
          os << "  fmv.d.x ft0, " << v << "\n";
          os << "  fcvt.s.d ft0, ft0\n";
          os << "  fsw ft0, 0(" << p << ")\n";
        } else {
          const char* mnem = inst.memWidth == 1 ? "sb" : inst.memWidth == 2 ? "sh" : (inst.memWidth == 4 ? "sw" : "sd");
          os << "  " << mnem << " " << v << ", 0(" << p << ")\n";
        }
        break;
      }
      case ir::Opcode::Gep: {
        const char* base = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        if (inst.args[1].isImm()) {
          int64_t off = inst.args[1].imm * inst.gepStride;
          if (off == 0) {
            if (std::string(rd) != base) os << "  mv " << rd << ", " << base << "\n";
          } else if (off >= -2048 && off <= 2047) {
            os << "  addi " << rd << ", " << base << ", " << off << "\n";
          } else {
            os << "  li t2, " << off << "\n";
            os << "  add " << rd << ", " << base << ", t2\n";
          }
        } else {
          const char* idx = resolveSrc(inst.args[1], "t1", os);
          if (inst.gepStride != 1) {
            os << "  li t2, " << inst.gepStride << "\n";
            os << "  mul t1, " << idx << ", t2\n";
            os << "  add " << rd << ", " << base << ", t1\n";
          } else {
            os << "  add " << rd << ", " << base << ", " << idx << "\n";
          }
        }
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Add: emitBinOpRV("add", inst, os, "addi"); break;
      case ir::Opcode::Sub:
        if (inst.args[1].isImm() && fitsImm12(-inst.args[1].imm)) {
          const char* r0 = resolveSrc(inst.args[0], "t0", os);
          const char* rd = resolveDst(inst.result);
          os << "  addi " << rd << ", " << r0 << ", " << (-inst.args[1].imm) << "\n";
          finishDst(inst.result, rd, os);
        } else {
          emitBinOpRV("sub", inst, os);
        }
        break;
      case ir::Opcode::Mul:
        if (inst.args[1].isImm() && inst.args[1].imm > 1 &&
            (inst.args[1].imm & (inst.args[1].imm - 1)) == 0) {
          int shift = __builtin_ctzll(static_cast<unsigned long long>(inst.args[1].imm));
          const char* r0 = resolveSrc(inst.args[0], "t0", os);
          const char* rd = resolveDst(inst.result);
          os << "  slli " << rd << ", " << r0 << ", " << shift << "\n";
          finishDst(inst.result, rd, os);
        } else {
          emitBinOpRV("mul", inst, os);
        }
        break;
      case ir::Opcode::SDiv: emitBinOpRV("div", inst, os); break;
      case ir::Opcode::SRem: emitBinOpRV("rem", inst, os); break;
      case ir::Opcode::And: emitBinOpRV("and", inst, os, "andi"); break;
      case ir::Opcode::Or: emitBinOpRV("or", inst, os, "ori"); break;
      case ir::Opcode::Xor: emitBinOpRV("xor", inst, os, "xori"); break;
      case ir::Opcode::Shl: emitBinOpRV("sll", inst, os, "slli"); break;
      case ir::Opcode::AShr: emitBinOpRV("sra", inst, os, "srai"); break;
      case ir::Opcode::LShr: emitBinOpRV("srl", inst, os, "srli"); break;
      case ir::Opcode::Neg: {
        const char* r0 = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        os << "  neg " << rd << ", " << r0 << "\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Not: {
        const char* r0 = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        os << "  not " << rd << ", " << r0 << "\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::LNot: {
        const char* r0 = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        os << "  seqz " << rd << ", " << r0 << "\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::ICmp: {
        const char* r0 = resolveSrc(inst.args[0], "t0", os);
        const char* r1 = resolveSrc(inst.args[1], "t1", os);
        const char* rd = resolveDst(inst.result);
        switch (inst.pred) {
          case ir::ICmpPred::LT:
            os << "  slt " << rd << ", " << r0 << ", " << r1 << "\n";
            break;
          case ir::ICmpPred::GT:
            os << "  slt " << rd << ", " << r1 << ", " << r0 << "\n";
            break;
          case ir::ICmpPred::LE:
            os << "  slt " << rd << ", " << r1 << ", " << r0 << "\n";
            os << "  xori " << rd << ", " << rd << ", 1\n";
            break;
          case ir::ICmpPred::GE:
            os << "  slt " << rd << ", " << r0 << ", " << r1 << "\n";
            os << "  xori " << rd << ", " << rd << ", 1\n";
            break;
          case ir::ICmpPred::EQ:
            os << "  sub " << rd << ", " << r0 << ", " << r1 << "\n";
            os << "  seqz " << rd << ", " << rd << "\n";
            break;
          case ir::ICmpPred::NE:
            os << "  sub " << rd << ", " << r0 << ", " << r1 << "\n";
            os << "  snez " << rd << ", " << rd << "\n";
            break;
          case ir::ICmpPred::ULT:
            os << "  sltu " << rd << ", " << r0 << ", " << r1 << "\n";
            break;
          case ir::ICmpPred::UGT:
            os << "  sltu " << rd << ", " << r1 << ", " << r0 << "\n";
            break;
          case ir::ICmpPred::ULE:
            os << "  sltu " << rd << ", " << r1 << ", " << r0 << "\n";
            os << "  xori " << rd << ", " << rd << ", 1\n";
            break;
          case ir::ICmpPred::UGE:
            os << "  sltu " << rd << ", " << r0 << ", " << r1 << "\n";
            os << "  xori " << rd << ", " << rd << ", 1\n";
            break;
        }
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Select: {
        int id = selLabelCounter_++;
        std::string tLbl = ".Lsel_t_" + std::to_string(id);
        std::string eLbl = ".Lsel_e_" + std::to_string(id);
        const char* c = resolveSrc(inst.args[0], "t0", os);
        const char* rd = resolveDst(inst.result);
        os << "  bnez " << c << ", " << tLbl << "\n";
        loadOperand(inst.args[2], rd, os);
        os << "  j " << eLbl << "\n";
        os << tLbl << ":\n";
        loadOperand(inst.args[1], rd, os);
        os << eLbl << ":\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Copy: {
        const char* rd = resolveDst(inst.result);
        loadOperand(inst.args[0], rd, os);
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::Br:
        if (inst.targetTrue != nextBB) {
          os << "  j " << labelOf(fn, inst.targetTrue) << "\n";
        }
        break;
      case ir::Opcode::CondBr: {
        const char* c = resolveSrc(inst.args[0], "t0", os);
        os << "  bnez " << c << ", " << labelOf(fn, inst.targetTrue) << "\n";
        if (inst.targetFalse != nextBB) {
          os << "  j " << labelOf(fn, inst.targetFalse) << "\n";
        }
        break;
      }
      case ir::Opcode::Switch: {
        const char* c = resolveSrc(inst.args[0], "t0", os);
        for (const auto& [cv, tb] : inst.switchCases) {
          os << "  li t1, " << cv << "\n";
          os << "  beq " << c << ", t1, " << labelOf(fn, tb) << "\n";
        }
        if (inst.switchDefault != nextBB) {
          os << "  j " << labelOf(fn, inst.switchDefault) << "\n";
        }
        break;
      }
      case ir::Opcode::Ret:
        if (!inst.args.empty()) {
          if (fn.retFloat) {
            loadOperand(inst.args[0], "t0", os);
            os << "  fmv.d.x fa0, t0\n";
          } else {
            loadOperand(inst.args[0], "a0", os);
          }
          if (inst.args.size() == 2) {
            if (fn.ret2 == 2) {
              loadOperand(inst.args[1], "t0", os);
              os << "  fmv.d.x " << (fn.retFloat ? "fa1" : "fa0") << ", t0\n";
            } else {
              loadOperand(inst.args[1], fn.retFloat ? "a0" : "a1", os);
            }
          }
        }
        if (!frameless_) {
          int raOff = varArgAreaOff_ + 8;
          int s0Off = varArgAreaOff_ + 16;
          int savedBaseOff = varArgAreaOff_ + 24;
          for (size_t i = 0; i < savedRegs_.size(); ++i) {
            emitLoadFp(kAllocRegs[savedRegs_[i]], savedBaseOff + static_cast<int>(i) * 8, os);
          }
          emitLoadFp("ra", raOff, os);
          if (hasDynAlloca_) {
            os << "  mv t0, s0\n";
            emitLoadFp("s0", s0Off, os);
            os << "  mv sp, t0\n";
          } else {
            emitLoadFp("s0", s0Off, os);
            emitAdjustSp(frameSize_, os);
          }
        }
        os << "  ret\n";
        break;
      case ir::Opcode::Call: {
        auto saved = ra_.saveAtCall.find(&inst);
        const uint32_t mask = saved == ra_.saveAtCall.end() ? 0 : saved->second;
        for (uint32_t bits = mask; bits; bits &= bits - 1) {
          int r = __builtin_ctz(bits);
          emitStoreFp(kAllocRegs[r], callSaveOff_[r], os);
        }
        static const char* argRegs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
        static const char* fargRegs[8] = {"fa0", "fa1", "fa2", "fa3", "fa4", "fa5", "fa6", "fa7"};
        size_t firstArg = inst.indirect ? 1 : 0;
        size_t numArgs = inst.args.size() > firstArg ? inst.args.size() - firstArg : 0;
        std::vector<size_t> regGp, regFp, stackIdxs;
        for (size_t i = 0; i < numArgs; ++i) {
          bool isF = i < inst.argFloat.size() && inst.argFloat[i];
          bool forceStack = i < inst.argStack.size() && inst.argStack[i];
          if (forceStack) {
            stackIdxs.push_back(firstArg + i);
          } else if (isF && regFp.size() < 8) {
            regFp.push_back(firstArg + i);
          } else if (!isF && regGp.size() < 8) {
            regGp.push_back(firstArg + i);
          } else {
            stackIdxs.push_back(firstArg + i);
          }
        }
        int stackArgBytes = static_cast<int>(((stackIdxs.size() * 8 + 15) / 16) * 16);
        if (stackArgBytes > 0) {
          emitAdjustSp(-stackArgBytes, os);
          for (size_t s = 0; s < stackIdxs.size(); ++s) {
            loadOperand(inst.args[stackIdxs[s]], "t0", os);
            os << "  sd t0, " << (s * 8) << "(sp)\n";
          }
        }
        for (size_t i = 0; i < regGp.size(); ++i) {
          loadOperand(inst.args[regGp[i]], argRegs[i], os);
        }
        for (size_t i = 0; i < regFp.size(); ++i) {
          loadOperand(inst.args[regFp[i]], "t0", os);
          os << "  fmv.d.x " << fargRegs[i] << ", t0\n";
        }
        if (inst.indirect) {
          loadOperand(inst.args[0], "t1", os);
          os << "  jalr ra, t1, 0\n";
        } else {
          os << "  call " << inst.callee << "\n";
        }
        if (stackArgBytes > 0) emitAdjustSp(stackArgBytes, os);
        if (inst.ret2 == 1) {
          emitStoreFp(inst.retFloat ? "a0" : "a1", ret2SaveOff_, os);
        } else if (inst.ret2 == 2) {
          os << "  fmv.x.d t0, " << (inst.retFloat ? "fa1" : "fa0") << "\n";
          emitStoreFp("t0", ret2SaveOff_, os);
        }
        if (inst.result >= 0) {
          if (inst.retFloat) {
            os << "  fmv.x.d a0, fa0\n";
          } else {
            switch (inst.retExt) {
              case 1: os << "  slli a0, a0, 56\n  srai a0, a0, 56\n"; break;
              case 2: os << "  andi a0, a0, 255\n"; break;
              case 3: os << "  slli a0, a0, 48\n  srai a0, a0, 48\n"; break;
              case 4: os << "  slli a0, a0, 48\n  srli a0, a0, 48\n"; break;
              case 5: os << "  sext.w a0, a0\n"; break;
              case 6: os << "  slli a0, a0, 32\n  srli a0, a0, 32\n"; break;
              default: break;
            }
          }
          storeVReg(inst.result, "a0", os);
        }
        for (uint32_t bits = mask; bits; bits &= bits - 1) {
          int r = __builtin_ctz(bits);
          emitLoadFp(kAllocRegs[r], callSaveOff_[r], os);
        }
        break;
      }
      case ir::Opcode::UDiv: emitBinOpRV("divu", inst, os, nullptr); break;
      case ir::Opcode::URem: emitBinOpRV("remu", inst, os, nullptr); break;
      case ir::Opcode::FAdd:
      case ir::Opcode::FSub:
      case ir::Opcode::FMul:
      case ir::Opcode::FDiv: {
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  fmv.d.x ft0, t0\n";
        os << "  fmv.d.x ft1, t1\n";
        const char* fop = inst.op == ir::Opcode::FAdd   ? "fadd.d"
                          : inst.op == ir::Opcode::FSub ? "fsub.d"
                          : inst.op == ir::Opcode::FMul ? "fmul.d"
                                                        : "fdiv.d";
        if (inst.fp32) {
          os << "  fcvt.s.d ft0, ft0\n  fcvt.s.d ft1, ft1\n";
          os << "  " << std::string(fop, 5) << "s ft0, ft0, ft1\n  fcvt.d.s ft0, ft0\n";
        } else {
          os << "  " << fop << " ft0, ft0, ft1\n";
        }
        const char* rd = resolveDst(inst.result);
        os << "  fmv.x.d " << rd << ", ft0\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::FNeg: {
        loadOperand(inst.args[0], "t0", os);
        os << "  fmv.d.x ft0, t0\n";
        os << "  fneg.d ft0, ft0\n";
        const char* rd = resolveDst(inst.result);
        os << "  fmv.x.d " << rd << ", ft0\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::FCmp: {
        loadOperand(inst.args[0], "t0", os);
        loadOperand(inst.args[1], "t1", os);
        os << "  fmv.d.x ft0, t0\n";
        os << "  fmv.d.x ft1, t1\n";
        const char* rd = resolveDst(inst.result);
        switch (inst.pred) {
          case ir::ICmpPred::EQ: os << "  feq.d " << rd << ", ft0, ft1\n"; break;
          case ir::ICmpPred::NE:
            os << "  feq.d " << rd << ", ft0, ft1\n";
            os << "  xori " << rd << ", " << rd << ", 1\n";
            break;
          case ir::ICmpPred::LT:
          case ir::ICmpPred::ULT: os << "  flt.d " << rd << ", ft0, ft1\n"; break;
          case ir::ICmpPred::LE:
          case ir::ICmpPred::ULE: os << "  fle.d " << rd << ", ft0, ft1\n"; break;
          case ir::ICmpPred::GT:
          case ir::ICmpPred::UGT: os << "  flt.d " << rd << ", ft1, ft0\n"; break;
          case ir::ICmpPred::GE:
          case ir::ICmpPred::UGE: os << "  fle.d " << rd << ", ft1, ft0\n"; break;
        }
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::F32Round:
      case ir::Opcode::F32Pack:
      case ir::Opcode::F32Unpack: {
        loadOperand(inst.args[0], "t0", os);
        os << (inst.op == ir::Opcode::F32Unpack ? "  fmv.w.x ft0, t0\n" : "  fmv.d.x ft0, t0\n");
        if (inst.op != ir::Opcode::F32Unpack) os << "  fcvt.s.d ft0, ft0\n";
        if (inst.op != ir::Opcode::F32Pack) os << "  fcvt.d.s ft0, ft0\n";
        os << "  fmv.x.d t0, ft0\n";
        storeVReg(inst.result, "t0", os);
        break;
      }
      case ir::Opcode::UIToFP:
      case ir::Opcode::SIToFP: {
        loadOperand(inst.args[0], "t0", os);
        os << (inst.fp32 ? "  fcvt.s." : "  fcvt.d.")
           << (inst.op == ir::Opcode::UIToFP ? "lu" : "l") << " ft0, t0\n";
        if (inst.fp32) os << "  fcvt.d.s ft0, ft0\n";
        const char* rd = resolveDst(inst.result);
        os << "  fmv.x.d " << rd << ", ft0\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::FPToUI:
      case ir::Opcode::FPToSI: {
        loadOperand(inst.args[0], "t0", os);
        os << "  fmv.d.x ft0, t0\n";
        const char* rd = resolveDst(inst.result);
        os << (inst.op == ir::Opcode::FPToUI ? "  fcvt.lu.d " : "  fcvt.l.d ") << rd << ", ft0, rtz\n";
        finishDst(inst.result, rd, os);
        break;
      }
      case ir::Opcode::VaStart: {
        // RV64 LP64 va_list is a void* pointing at the next variadic arg in the contiguous save area.
        loadOperand(inst.args[0], "t0", os);
        int startOff = varArgAreaOff_ - 8 * numGpParams_;
        emitAddrFp("t1", startOff, os);
        os << "  sd t1, 0(t0)\n";
        break;
      }
      case ir::Opcode::CallRet2: {
        emitLoadFp("t0", ret2SaveOff_, os);
        storeVReg(inst.result, "t0", os);
        break;
      }
      case ir::Opcode::Phi:
        assert(false && "phi must be lowered before rv64 codegen");
        break;
    }
  }

  bool dumpRegAlloc_ = false;
  bool frameless_ = false;
  bool hasDynAlloca_ = false;
  int ret2SaveOff_ = 0;
  RegAllocResult ra_;
  int callSaveOff_[kNumCallerSaved] = {};
  std::vector<std::pair<std::string, RegAllocResult>> allRegAlloc_;
  std::vector<int> savedRegs_;
  int frameSize_ = 0;
  int varArgAreaOff_ = 0;
  int numGpParams_ = 0;
  int selLabelCounter_ = 0;
  std::unordered_map<int, int> spillOffset_;
  std::unordered_map<int, int> allocaOffset_;
};

}  // namespace cc98::backend::rv64
