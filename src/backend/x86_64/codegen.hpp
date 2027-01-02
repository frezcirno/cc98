#pragma once

#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <ostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ir.hpp"
#include "regalloc.hpp"

namespace cc98::backend::x86_64 {

class X86CodeGen {
 public:
  // Outgoing arguments are shuffled in parallel, so argument registers
  // are available between calls as well as in leaf functions.
  static constexpr int kNumCallerSaved = 6;
  static constexpr int kNumCalleeSaved = 5;
  // Reserve xmm0 and xmm1 as scratch registers for instructions with mixed inputs.
  static constexpr int kNumFP = 14;
  static constexpr int kNumGPR = kNumCallerSaved + kNumCalleeSaved;
  static constexpr int kNumAllocRegs = kNumGPR + kNumFP;
  static constexpr const char* kAllocRegs[kNumAllocRegs] = {
      "%r10", "%r11", "%r8", "%r9", "%rsi", "%rdi",
      "%rbx", "%r12", "%r13", "%r14", "%r15",
      "%xmm2", "%xmm3", "%xmm4", "%xmm5", "%xmm6", "%xmm7", "%xmm8",
      "%xmm9", "%xmm10", "%xmm11", "%xmm12", "%xmm13", "%xmm14", "%xmm15",
  };

  void setDumpRegAlloc(bool v) { dumpRegAlloc_ = v; }
  struct FuncRegAlloc {
    std::string name;
    RegAllocResult ra;
    const char* const* regNames;
    int numRegs;
  };
  const std::vector<FuncRegAlloc>& allRegAlloc() const { return allRegAlloc_; }

  void emitModule(const ir::Module& mod, std::ostream& os) {
    allRegAlloc_.clear();
    definedFuncs_.clear();
    for (const auto& fn : mod.functions) {
      if (!fn->isDecl) definedFuncs_.insert(fn->name);
    }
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
        os << ".type " << g.name << ", @object\n";
        os << ".size " << g.name << ", " << g.size << "\n";
        os << g.name << ":\n";
        if (!g.hasInit) {
          os << "  .zero " << g.size << "\n";
          continue;
        }
        int emitted = 0;
        for (const auto& d : g.data) {
          switch (d.kind) {
            case ir::DataItem::Kind::Int:
              os << (d.size == 1 ? "  .byte " : d.size == 2 ? "  .short " : d.size == 4 ? "  .long " : "  .quad ")
                 << d.val << "\n";
              break;
            case ir::DataItem::Kind::Sym:
              os << "  .quad " << d.sym;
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

    jumpTables_.str("");
    jumpTables_.clear();
    os << ".section .text\n";
    os << ".align 16\n";
    for (const auto& fn : mod.functions) {
      if (!fn->isDecl) {
        std::ostringstream fnBuf;
        emitFunction(*fn, fnBuf);
        peepholeEmit(fnBuf.str(), os);
      }
    }
    if (!jumpTables_.str().empty()) {
      os << ".section .rodata\n";
      os << ".align 4\n";
      os << jumpTables_.str();
    }
    os << ".section .note.GNU-stack,\"\",@progbits\n";
  }

 private:
  static void peepholeEmit(const std::string& raw, std::ostream& os) {
    std::vector<std::string> lines;
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) lines.push_back(line);

    auto parseMov = [](const std::string& s, std::string& a, std::string& b) -> bool {
      if (s.rfind("  movq ", 0) != 0) return false;
      size_t comma = s.find(", ", 7);
      if (comma == std::string::npos) return false;
      a = s.substr(7, comma - 7);
      b = s.substr(comma + 2);
      return true;
    };

    for (size_t i = 0; i < lines.size(); ++i) {
      std::string a1, b1;
      if (parseMov(lines[i], a1, b1) && a1 == b1) continue;

      // Drop redundant `jmp .L` immediately followed by `.L:`
      if (i + 1 < lines.size() && lines[i].rfind("  jmp ", 0) == 0) {
        std::string target = lines[i].substr(6);
        if (lines[i + 1] == target + ":") continue;
      }

      os << lines[i] << "\n";

      // Drop `movq B, A` immediately following `movq A, B`
      if (i + 1 < lines.size() && !a1.empty()) {
        std::string a2, b2;
        if (parseMov(lines[i + 1], a2, b2) && a2 == b1 && b2 == a1) {
          ++i;
        }
      }
    }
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

  static const char* ccSuffix(ir::ICmpPred p) {
    switch (p) {
      case ir::ICmpPred::LT: return "l";
      case ir::ICmpPred::LE: return "le";
      case ir::ICmpPred::GT: return "g";
      case ir::ICmpPred::GE: return "ge";
      case ir::ICmpPred::EQ: return "e";
      case ir::ICmpPred::NE: return "ne";
      case ir::ICmpPred::ULT: return "b";
      case ir::ICmpPred::ULE: return "be";
      case ir::ICmpPred::UGT: return "a";
      case ir::ICmpPred::UGE: return "ae";
    }
    return "e";
  }
  static void emitParallelMoves(std::vector<std::pair<std::string, std::string>>& regMoves,
                                std::ostream& os) {
    // Sequentialize parallel register moves using %rax to break cycles
    while (!regMoves.empty()) {
      int ready = -1;
      for (size_t i = 0; i < regMoves.size(); ++i) {
        bool needed = false;
        for (size_t j = 0; j < regMoves.size(); ++j) {
          if (i != j && regMoves[j].second == regMoves[i].first) {
            needed = true;
            break;
          }
        }
        if (!needed) {
          ready = static_cast<int>(i);
          break;
        }
      }
      if (ready >= 0) {
        os << "  movq " << regMoves[ready].second << ", " << regMoves[ready].first << "\n";
        regMoves.erase(regMoves.begin() + ready);
      } else {
        std::string cycleDst = regMoves[0].first;
        os << "  movq " << cycleDst << ", %rax\n";
        for (auto& mv : regMoves) {
          if (mv.second == cycleDst) mv.second = "%rax";
        }
      }
    }
  }

  void emitFunction(const ir::Function& fn, std::ostream& os) {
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

    int curNumRegs = kNumAllocRegs;
    ra_ = RegisterAllocator::allocate(fn, kNumCallerSaved, kNumCalleeSaved, kNumFP);
    allRegAlloc_.push_back({fn.name, ra_, activeRegNames_, curNumRegs});
    if (dumpRegAlloc_) {
      RegisterAllocator::dump(fn, ra_, activeRegNames_, std::cerr);
    }

    savedRegs_.assign(ra_.usedCalleeRegs.begin(), ra_.usedCalleeRegs.end());
    savedBytes_ = static_cast<int>(savedRegs_.size()) * 8;

    spillOffset_.clear();
    allocaOffset_.clear();
    int localTop = savedBytes_;

    auto allocBytes = [&](int bytes, int align = 8) {
      int aligned = ((bytes + 7) / 8) * 8;
      localTop = (localTop + aligned + align - 1) & -align;
      return localTop;
    };

    // Variadic functions: register save area (6 GPRs + 8 XMMs) for va_arg
    vaSaveOff_ = 0;
    if (fn.isVariadic) vaSaveOff_ = allocBytes(176);
    ret2SaveOff_ = hasRet2Call ? allocBytes(8) : 0;

    // Reserve stack slots for Allocas and spilled vregs only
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

    // Keep %rsp 16-byte aligned below %rbp: total = savedBytes_ + subBytes_
    int alignedTotal = ((localTop + 15) / 16) * 16;
    subBytes_ = alignedTotal - savedBytes_;

    // Classify parameters (System V): GPR, XMM or stack
    numGpParams_ = 0;
    numFpParams_ = 0;
    numStackParams_ = 0;
    for (const auto& p : fn.params) {
      if (p.onStack) {
        ++numStackParams_;
      } else if (p.isFloat) {
        if (numFpParams_ < 8) ++numFpParams_;
        else ++numStackParams_;
      } else {
        if (numGpParams_ < 6) ++numGpParams_;
        else ++numStackParams_;
      }
    }

    frameless_ = !hasCall && !hasDynAlloca_ && savedRegs_.empty() && allocaOffset_.empty() &&
                 spillOffset_.empty() && numStackParams_ == 0 && !fn.isVariadic;

    if (!fn.isStatic) os << ".globl " << fn.name << "\n";
    os << ".type " << fn.name << ", @function\n";
    os << fn.name << ":\n";
    if (!frameless_) {
      os << "  pushq %rbp\n";
      os << "  movq %rsp, %rbp\n";
      for (int r : savedRegs_) {
        os << "  pushq " << activeRegNames_[r] << "\n";
      }
      if (subBytes_ > 0) {
        os << "  subq $" << subBytes_ << ", %rsp\n";
      }
    }

    static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
    if (fn.isVariadic) {
      for (int k = 0; k < 6; ++k) {
        os << "  movq " << argRegs[k] << ", " << (-vaSaveOff_ + 8 * k) << "(%rbp)\n";
      }
      for (int k = 0; k < 8; ++k) {
        os << "  movsd %xmm" << k << ", " << (-vaSaveOff_ + 48 + 16 * k) << "(%rbp)\n";
      }
    }
    // Move incoming System V AMD64 ABI parameters safely (handling reg-to-reg cycles in leaf fns)
    std::vector<std::pair<std::string, std::string>> regMoves;  // (dst, src)
    {
      int gpIdx = 0;
      for (const auto& p : fn.params) {
        if (p.isFloat || p.onStack) continue;
        if (gpIdx >= 6) break;
        const char* src = argRegs[gpIdx++];
        auto rit = ra_.regOf.find(p.vreg);
        if (rit != ra_.regOf.end()) {
          std::string dst = activeRegNames_[rit->second];
          if (dst != src) regMoves.push_back({dst, src});
        } else {
          storeVReg(p.vreg, src, os);
        }
      }
    }
    emitParallelMoves(regMoves, os);
    // Float parameters arrive in %xmm0-7: move them after the GPR parallel moves
    // (functions may allocate %rdi/%rsi/... which still hold incoming GPR args before)
    {
      int fpIdx = 0;
      for (const auto& p : fn.params) {
        if (!p.isFloat || p.onStack) continue;
        if (fpIdx >= 8) break;
        std::string xr = "%xmm" + std::to_string(fpIdx++);
        const char* dst = physRegOfVReg(p.vreg);
        if (dst) {
          os << "  movq " << xr << ", " << dst << "\n";
        } else {
          os << "  movq " << xr << ", %rax\n";
          storeVReg(p.vreg, "%rax", os);
        }
      }
    }
    {
      int gpIdx = 0, fpIdx = 0, stackIdx = 0;
      for (const auto& p : fn.params) {
        bool inReg = !p.onStack && (p.isFloat ? (fpIdx++ < 8) : (gpIdx++ < 6));
        if (inReg) continue;
        int callerOff = 16 + stackIdx++ * 8;
        os << "  movq " << callerOff << "(%rbp), %rax\n";
        storeVReg(p.vreg, "%rax", os);
      }
    }
    // Re-establish the 64-bit register invariant for narrow integer params (SysV AMD64 callers
    // such as gcc/clang may only populate the low 32/16/8 bits, e.g. `movl $-1, %edx`).
    auto subReg = [](const char* r, int width) -> std::string {
      std::string s(r);
      if (s.size() >= 2 && s[0] == '%' && s[1] == 'r') {
        if (s[2] >= '0' && s[2] <= '9') {
          if (width == 4) return s + "d";
          if (width == 2) return s + "w";
          return s + "b";
        }
        if (s == "%rbx") return width == 4 ? "%ebx" : (width == 2 ? "%bx" : "%bl");
        if (s == "%rsi") return width == 4 ? "%esi" : (width == 2 ? "%si" : "%sil");
        if (s == "%rdi") return width == 4 ? "%edi" : (width == 2 ? "%di" : "%dil");
        if (s == "%rax") return width == 4 ? "%eax" : (width == 2 ? "%ax" : "%al");
      }
      return s;
    };
    for (const auto& p : fn.params) {
      if (p.extWidth == 0 || p.isFloat || p.onStack) continue;
      const char* dst = physRegOfVReg(p.vreg);
      if (!dst && !ra_.spilled.count(p.vreg)) continue;
      const char* target = dst ? dst : "%rax";
      if (!dst) loadOperand(ir::Operand::makeVReg(p.vreg), "%rax", os);
      std::string sr = subReg(target, p.extWidth);
      if (p.extWidth == 4) {
        if (p.extUnsigned) {
          os << "  movl " << sr << ", " << sr << "\n";
        } else {
          os << "  movslq " << sr << ", " << target << "\n";
        }
      } else if (p.extWidth == 2) {
        os << (p.extUnsigned ? "  movzwq " : "  movswq ") << sr << ", " << target << "\n";
      } else if (p.extWidth == 1) {
        os << (p.extUnsigned ? "  movzbq " : "  movsbq ") << sr << ", " << target << "\n";
      }
      if (!dst) storeVReg(p.vreg, "%rax", os);
    }

    // Count vreg uses to enable ICmp + CondBr fusion when ICmp result is single-use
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
        // Branch fusion: single-use ICmp immediately followed by CondBr
        if (i + 2 == n && bb->insts[i]->op == ir::Opcode::ICmp &&
            bb->insts[i + 1]->op == ir::Opcode::CondBr &&
            bb->insts[i + 1]->args[0].isVReg() &&
            bb->insts[i + 1]->args[0].vreg == bb->insts[i]->result &&
            useCount[bb->insts[i]->result] == 1) {
          emitFusedCmpBr(fn, *bb->insts[i], *bb->insts[i + 1], nextBB, os);
          break;
        }
        // Branch fusion: single-use LNot immediately followed by CondBr
        if (i + 2 == n && bb->insts[i]->op == ir::Opcode::LNot &&
            bb->insts[i + 1]->op == ir::Opcode::CondBr &&
            bb->insts[i + 1]->args[0].isVReg() &&
            bb->insts[i + 1]->args[0].vreg == bb->insts[i]->result &&
            useCount[bb->insts[i]->result] == 1) {
          emitFusedLNotBr(fn, *bb->insts[i], *bb->insts[i + 1], nextBB, os);
          break;
        }
        // Memory addressing fusion: single-use Gep(base, idx, 1|2|4|8) + Load/Store
        if (i + 1 < n && bb->insts[i]->op == ir::Opcode::Gep &&
            useCount[bb->insts[i]->result] == 1 &&
            (bb->insts[i]->gepStride == 1 || bb->insts[i]->gepStride == 2 ||
             bb->insts[i]->gepStride == 4 || bb->insts[i]->gepStride == 8)) {
          const ir::Inst& gep = *bb->insts[i];
          const ir::Inst& nxt = *bb->insts[i + 1];
          if (nxt.op == ir::Opcode::Load && nxt.args[0].isVReg() &&
              nxt.args[0].vreg == gep.result) {
            emitFusedGepLoad(gep, nxt, os);
            ++i;
            continue;
          }
          if (nxt.op == ir::Opcode::Store && nxt.args[1].isVReg() &&
              nxt.args[1].vreg == gep.result) {
            emitFusedGepStore(gep, nxt, os);
            ++i;
            continue;
          }
        }
        emitInst(fn, *bb->insts[i], nextBB, os);
      }
    }
    os << "\n";
  }

  void emitFusedLNotBr(const ir::Function& fn, const ir::Inst& lnot, const ir::Inst& br,
                       const ir::BasicBlock* nextBB, std::ostream& os) {
    const char* reg = physRegOf(lnot.args[0]);
    if (!reg) {
      loadOperand(lnot.args[0], "%rax", os);
      reg = "%rax";
    }
    os << "  testq " << reg << ", " << reg << "\n";
    // LNot flips truthiness: jump to targetTrue when reg == 0 (je), targetFalse when reg != 0 (jne)
    if (br.targetTrue == nextBB && br.targetFalse != nextBB) {
      os << "  jne " << labelOf(fn, br.targetFalse) << "\n";
    } else {
      os << "  je " << labelOf(fn, br.targetTrue) << "\n";
      if (br.targetFalse != nextBB) {
        os << "  jmp " << labelOf(fn, br.targetFalse) << "\n";
      }
    }
  }

  std::string formatMemExpr(const ir::Inst& gep, const char* scratchBase, const char* scratchIdx,
                            std::ostream& os) {
    const char* base = physRegOf(gep.args[0]);
    if (!base) {
      loadOperand(gep.args[0], scratchBase, os);
      base = scratchBase;
    }
    if (gep.args[1].isImm() && fitsImm32(gep.args[1].imm * gep.gepStride)) {
      int64_t off = gep.args[1].imm * gep.gepStride;
      return (off == 0 ? "" : std::to_string(off)) + "(" + std::string(base) + ")";
    }
    const char* idx = physRegOf(gep.args[1]);
    if (!idx) {
      loadOperand(gep.args[1], scratchIdx, os);
      idx = scratchIdx;
    }
    return "(" + std::string(base) + ", " + std::string(idx) + ", " +
           std::to_string(gep.gepStride) + ")";
  }

  void emitFusedGepLoad(const ir::Inst& gep, const ir::Inst& ld, std::ostream& os) {
    std::string addr = formatMemExpr(gep, "%rax", "%rcx", os);
    emitLoadFrom(addr, ld, os);
  }

  // Width/sign/float-aware load from a memory operand string into ld.result
  void emitLoadFrom(const std::string& addr, const ir::Inst& ld, std::ostream& os) {
    if (const char* fp = fpReg(ld.result)) {
      os << (ld.memFloat32 ? "  movss " : "  movsd ") << addr << ", " << fp << "\n";
      return;
    }
    const char* dstPhys = physRegOfVReg(ld.result);
    const char* dst = dstPhys ? dstPhys : "%rax";
    if (ld.memFloat32) {
      os << "  movss " << addr << ", %xmm0\n";
      os << "  cvtss2sd %xmm0, %xmm0\n";
      os << "  movq %xmm0, " << dst << "\n";
    } else if (ld.memWidth == 1) {
      os << (ld.memUnsigned ? "  movzbq " : "  movsbq ") << addr << ", " << dst << "\n";
    } else if (ld.memWidth == 2) {
      os << (ld.memUnsigned ? "  movzwq " : "  movswq ") << addr << ", " << dst << "\n";
    } else if (ld.memWidth == 4) {
      if (ld.memUnsigned) {
        os << "  movl " << addr << ", %eax\n";
        if (std::string(dst) != "%rax") os << "  movq %rax, " << dst << "\n";
      } else {
        os << "  movslq " << addr << ", " << dst << "\n";
      }
    } else {
      os << "  movq " << addr << ", " << dst << "\n";
    }
    if (!dstPhys) storeVReg(ld.result, dst, os);
  }

  // Width/float-aware store of st.args[0] to a memory operand string (clobbers %rax/%xmm0)
  void emitStoreTo(const std::string& addr, const ir::Inst& st, std::ostream& os) {
    if (st.args[0].isVReg()) {
      if (const char* fp = fpReg(st.args[0].vreg)) {
        os << (st.memFloat32 ? "  movss " : "  movsd ") << fp << ", " << addr << "\n";
        return;
      }
    }
    if (st.memFloat32) {
      loadOperand(st.args[0], "%rax", os);
      os << "  movq %rax, %xmm0\n";
      os << "  cvtsd2ss %xmm0, %xmm0\n";
      os << "  movss %xmm0, " << addr << "\n";
      return;
    }
    if (st.args[0].isImm() && fitsImm32(st.args[0].imm)) {
      int64_t v = st.args[0].imm;
      if (st.memWidth == 1)
        os << "  movb $" << (v & 0xff) << ", " << addr << "\n";
      else if (st.memWidth == 2)
        os << "  movw $" << (v & 0xffff) << ", " << addr << "\n";
      else if (st.memWidth == 4)
        os << "  movl $" << static_cast<int32_t>(v) << ", " << addr << "\n";
      else
        os << "  movq $" << v << ", " << addr << "\n";
      return;
    }
    if (st.memWidth == 8) {
      const char* valReg = physRegOf(st.args[0]);
      if (!valReg) {
        loadOperand(st.args[0], "%rax", os);
        valReg = "%rax";
      }
      os << "  movq " << valReg << ", " << addr << "\n";
      return;
    }
    loadOperand(st.args[0], "%rax", os);
    if (st.memWidth == 1) os << "  movb %al, " << addr << "\n";
    else if (st.memWidth == 2) os << "  movw %ax, " << addr << "\n";
    else os << "  movl %eax, " << addr << "\n";
  }

  void emitFusedGepStore(const ir::Inst& gep, const ir::Inst& st, std::ostream& os) {
    std::string addr = formatMemExpr(gep, "%rcx", "%rdx", os);
    emitStoreTo(addr, st, os);
  }

  void emitFusedCmpBr(const ir::Function& fn, const ir::Inst& cmp, const ir::Inst& br,
                      const ir::BasicBlock* nextBB, std::ostream& os) {
    const char* lhsReg = physRegOf(cmp.args[0]);
    if (!lhsReg) {
      loadOperand(cmp.args[0], "%rax", os);
      lhsReg = "%rax";
    }
    if (cmp.args[1].isImm() && fitsImm32(cmp.args[1].imm)) {
      os << "  cmpq $" << cmp.args[1].imm << ", " << lhsReg << "\n";
    } else if (const char* rhsReg = physRegOf(cmp.args[1])) {
      os << "  cmpq " << rhsReg << ", " << lhsReg << "\n";
    } else {
      loadOperand(cmp.args[1], "%rcx", os);
      os << "  cmpq %rcx, " << lhsReg << "\n";
    }
    auto jccName = [](ir::ICmpPred p) -> std::string { return std::string("j") + ccSuffix(p); };

    // Branch inversion: if true target is fallthrough nextBB, invert condition to jump to false target
    if (br.targetTrue == nextBB && br.targetFalse != nextBB) {
      os << "  " << jccName(invertPred(cmp.pred)) << " " << labelOf(fn, br.targetFalse) << "\n";
    } else {
      os << "  " << jccName(cmp.pred) << " " << labelOf(fn, br.targetTrue) << "\n";
      if (br.targetFalse != nextBB) {
        os << "  jmp " << labelOf(fn, br.targetFalse) << "\n";
      }
    }
  }

  std::string labelOf(const ir::Function& fn, const ir::BasicBlock* bb) const {
    return ".L" + fn.name + "_" + bb->name;
  }

  void loadOperand(const ir::Operand& op, const char* reg, std::ostream& os) {
    if (op.isImm()) {
      if (fitsImm32(op.imm))
        os << "  movq $" << op.imm << ", " << reg << "\n";
      else
        os << "  movabsq $" << op.imm << ", " << reg << "\n";
    } else if (op.isGlobal()) {
      os << "  leaq " << op.globalName << "(%rip), " << reg << "\n";
    } else if (op.isVReg()) {
      auto ait = allocaOffset_.find(op.vreg);
      if (ait != allocaOffset_.end()) {
        os << "  leaq -" << ait->second << "(%rbp), " << reg << "\n";
      } else {
        auto rit = ra_.regOf.find(op.vreg);
        if (rit != ra_.regOf.end()) {
          if (std::string(activeRegNames_[rit->second]) != reg)
            os << "  movq " << activeRegNames_[rit->second] << ", " << reg << "\n";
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
      if (std::string(activeRegNames_[rit->second]) != reg)
        os << "  movq " << reg << ", " << activeRegNames_[rit->second] << "\n";
    } else {
      auto sit = spillOffset_.find(vreg);
      if (sit != spillOffset_.end()) {
        os << "  movq " << reg << ", -" << sit->second << "(%rbp)\n";
      }
    }
  }

  const char* physRegOf(const ir::Operand& op) const {
    if (!op.isVReg() || allocaOffset_.count(op.vreg)) return nullptr;
    auto it = ra_.regOf.find(op.vreg);
    return it != ra_.regOf.end() ? activeRegNames_[it->second] : nullptr;
  }

  const char* physRegOfVReg(int vreg) const {
    if (vreg < 0) return nullptr;
    auto it = ra_.regOf.find(vreg);
    return it != ra_.regOf.end() ? activeRegNames_[it->second] : nullptr;
  }

  const char* fpReg(int vreg) const {
    auto it = ra_.regOf.find(vreg);
    return it != ra_.regOf.end() && it->second >= kNumGPR ? kAllocRegs[it->second] : nullptr;
  }

  // Return an existing scalar register or materialize one in the scratch register.
  const char* floatOperand(const ir::Operand& value, bool single, const char* scratch, std::ostream& os) {
    if (value.isVReg()) {
      if (const char* fp = fpReg(value.vreg)) return fp;
    }
    if (single && value.isImm()) {
      double d;
      std::memcpy(&d, &value.imm, sizeof(d));
      float f = static_cast<float>(d);
      uint32_t bits;
      std::memcpy(&bits, &f, sizeof(f));
      os << "  movl $" << bits << ", %eax\n  movd %eax, " << scratch << "\n";
    } else {
      loadOperand(value, "%rax", os);
      os << "  movq %rax, " << scratch << "\n";
      if (single) os << "  cvtsd2ss " << scratch << ", " << scratch << "\n";
    }
    return scratch;
  }

  static bool fitsImm32(int64_t v) { return v >= -2147483648LL && v <= 2147483647LL; }

  void emitBinOpX86(const char* opName, const ir::Inst& inst, std::ostream& os,
                    bool commutative = false) {
    const char* dstPhys = physRegOfVReg(inst.result);
    const char* lhsPhys = physRegOf(inst.args[0]);
    const char* rhsPhys = physRegOf(inst.args[1]);
    // 3-address Add/Sub with immediate via leaq: 1 ins instead of mov + add/sub
    if (dstPhys && lhsPhys && std::string(dstPhys) != lhsPhys && inst.args[1].isImm() &&
        (inst.op == ir::Opcode::Add || inst.op == ir::Opcode::Sub)) {
      int64_t off = (inst.op == ir::Opcode::Add) ? inst.args[1].imm : -inst.args[1].imm;
      if (fitsImm32(off)) {
        os << "  leaq " << off << "(" << lhsPhys << "), " << dstPhys << "\n";
        return;
      }
    }
    // 3-address reg+reg Add via leaq: 1 ins instead of mov + add
    if (inst.op == ir::Opcode::Add && dstPhys && lhsPhys && rhsPhys &&
        std::string(dstPhys) != lhsPhys && std::string(dstPhys) != rhsPhys) {
      os << "  leaq (" << lhsPhys << ", " << rhsPhys << ", 1), " << dstPhys << "\n";
      return;
    }
    // Commutative in-place shortcut: dst already holds rhs -> apply op with lhs directly!
    if (commutative && dstPhys && rhsPhys && std::string(dstPhys) == rhsPhys) {
      if (inst.args[0].isImm() && fitsImm32(inst.args[0].imm)) {
        os << "  " << opName << " $" << inst.args[0].imm << ", " << dstPhys << "\n";
      } else if (lhsPhys) {
        os << "  " << opName << " " << lhsPhys << ", " << dstPhys << "\n";
      } else {
        loadOperand(inst.args[0], "%rcx", os);
        os << "  " << opName << " %rcx, " << dstPhys << "\n";
      }
      return;
    }
    // Compute directly in dstPhys if it doesn't alias rhs
    const char* target = (dstPhys && (!rhsPhys || std::string(dstPhys) != rhsPhys)) ? dstPhys : "%rax";
    loadOperand(inst.args[0], target, os);
    if (inst.args[1].isImm() && fitsImm32(inst.args[1].imm)) {
      os << "  " << opName << " $" << inst.args[1].imm << ", " << target << "\n";
    } else if (rhsPhys) {
      os << "  " << opName << " " << rhsPhys << ", " << target << "\n";
    } else {
      loadOperand(inst.args[1], "%rcx", os);
      os << "  " << opName << " %rcx, " << target << "\n";
    }
    if (target != dstPhys) storeVReg(inst.result, target, os);
  }

  void emitInst(const ir::Function& fn, const ir::Inst& inst,
                const ir::BasicBlock* nextBB, std::ostream& os) {
    switch (inst.op) {
      case ir::Opcode::Alloca:
        break;
      case ir::Opcode::DynAlloca: {
        loadOperand(inst.args[0], "%rax", os);
        os << "  addq $15, %rax\n";
        os << "  andq $-16, %rax\n";
        os << "  subq %rax, %rsp\n";
        const char* dst = physRegOfVReg(inst.result);
        if (dst) {
          os << "  movq %rsp, " << dst << "\n";
        } else {
          storeVReg(inst.result, "%rsp", os);
        }
        break;
      }
      case ir::Opcode::Load: {
        const char* ptrReg = physRegOf(inst.args[0]);
        if (!ptrReg) {
          loadOperand(inst.args[0], "%rax", os);
          ptrReg = "%rax";
        }
        emitLoadFrom(std::string("(") + ptrReg + ")", inst, os);
        break;
      }
      case ir::Opcode::Store: {
        const char* ptrReg = physRegOf(inst.args[1]);
        if (!ptrReg) {
          loadOperand(inst.args[1], "%rcx", os);
          ptrReg = "%rcx";
        }
        emitStoreTo(std::string("(") + ptrReg + ")", inst, os);
        break;
      }
      case ir::Opcode::Gep: {
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* rhsPhys = physRegOf(inst.args[1]);
        const char* basePhys = physRegOf(inst.args[0]);
        if (inst.args[1].isImm() && fitsImm32(inst.args[1].imm * inst.gepStride)) {
          int64_t off = inst.args[1].imm * inst.gepStride;
          const char* target = dstPhys ? dstPhys : "%rax";
          if (basePhys && off != 0) {
            os << "  leaq " << off << "(" << basePhys << "), " << target << "\n";
          } else {
            loadOperand(inst.args[0], target, os);
            if (off != 0) os << "  addq $" << off << ", " << target << "\n";
          }
          if (!dstPhys) storeVReg(inst.result, target, os);
        } else if (inst.gepStride == 1 || inst.gepStride == 2 || inst.gepStride == 4 ||
                   inst.gepStride == 8) {
          const char* b = basePhys;
          if (!b) {
            loadOperand(inst.args[0], "%rax", os);
            b = "%rax";
          }
          const char* idx = rhsPhys;
          if (!idx) {
            loadOperand(inst.args[1], "%rcx", os);
            idx = "%rcx";
          }
          const char* target = dstPhys ? dstPhys : "%rax";
          os << "  leaq (" << b << ", " << idx << ", " << inst.gepStride << "), " << target << "\n";
          if (!dstPhys) storeVReg(inst.result, target, os);
        } else {
          const char* target =
              (dstPhys && (!rhsPhys || std::string(dstPhys) != rhsPhys)) ? dstPhys : "%rax";
          loadOperand(inst.args[0], target, os);
          loadOperand(inst.args[1], "%rcx", os);
          if (inst.gepStride > 0 && (inst.gepStride & (inst.gepStride - 1)) == 0) {
            int shift = __builtin_ctzll(static_cast<unsigned long long>(inst.gepStride));
            os << "  shlq $" << shift << ", %rcx\n";
          } else {
            os << "  imulq $" << inst.gepStride << ", %rcx, %rcx\n";
          }
          os << "  addq %rcx, " << target << "\n";
          if (target != dstPhys) storeVReg(inst.result, target, os);
        }
        break;
      }
      case ir::Opcode::Add:
        emitBinOpX86("addq", inst, os, /*commutative=*/true);
        break;
      case ir::Opcode::Sub:
        emitBinOpX86("subq", inst, os);
        break;
      case ir::Opcode::Mul: {
        // Strength-reduce multiply by power-of-2 constant into salq
        if (inst.args[1].isImm() && inst.args[1].imm > 1 &&
            (inst.args[1].imm & (inst.args[1].imm - 1)) == 0) {
          int shift = __builtin_ctzll(static_cast<unsigned long long>(inst.args[1].imm));
          const char* dstPhys = physRegOfVReg(inst.result);
          const char* target = dstPhys ? dstPhys : "%rax";
          loadOperand(inst.args[0], target, os);
          os << "  salq $" << shift << ", " << target << "\n";
          if (!dstPhys) storeVReg(inst.result, target, os);
        } else {
          emitBinOpX86("imulq", inst, os, /*commutative=*/true);
        }
        break;
      }
      case ir::Opcode::SDiv:
      case ir::Opcode::SRem: {
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        int id = divLabelCounter_++;
        std::string slowLbl = ".Ldiv_slow_" + std::to_string(id);
        std::string doneLbl = ".Ldiv_done_" + std::to_string(id);
        // Fast path: if both operands are non-negative and < 2^31, %rdx becomes 0 and
        // 32-bit unsigned `divl %ecx` is ~2.5x faster than 64-bit `idivq %rcx`.
        os << "  movq %rax, %rdx\n";
        os << "  orq %rcx, %rdx\n";
        os << "  shrq $31, %rdx\n";
        os << "  jne " << slowLbl << "\n";
        os << "  divl %ecx\n";
        os << "  jmp " << doneLbl << "\n";
        os << slowLbl << ":\n";
        os << "  cqto\n";
        os << "  idivq %rcx\n";
        os << doneLbl << ":\n";
        storeVReg(inst.result, inst.op == ir::Opcode::SDiv ? "%rax" : "%rdx", os);
        break;
      }
      case ir::Opcode::UDiv:
      case ir::Opcode::URem: {
        loadOperand(inst.args[0], "%rax", os);
        loadOperand(inst.args[1], "%rcx", os);
        os << "  xorl %edx, %edx\n";
        os << "  divq %rcx\n";
        storeVReg(inst.result, inst.op == ir::Opcode::UDiv ? "%rax" : "%rdx", os);
        break;
      }
      case ir::Opcode::FAdd:
      case ir::Opcode::FSub:
      case ir::Opcode::FMul:
      case ir::Opcode::FDiv: {
        const char* op = inst.op == ir::Opcode::FAdd ? "add" : inst.op == ir::Opcode::FSub ? "sub"
                         : inst.op == ir::Opcode::FMul ? "mul" : "div";
        const char* dst = fpReg(inst.result);
        const char* rhs = floatOperand(inst.args[1], inst.fp32, "%xmm1", os);
        // A dying RHS may occupy the destination. Keep it intact until the
        // two-address instruction has consumed it, even for sub/div.
        const char* tmp = (dst && dst != rhs) ? dst : "%xmm0";
        const char* lhs = floatOperand(inst.args[0], inst.fp32, tmp, os);
        if (lhs != tmp) os << "  movaps " << lhs << ", " << tmp << "\n";
        os << "  " << op << (inst.fp32 ? "ss " : "sd ") << rhs << ", " << tmp << "\n";
        if (dst) {
          if (dst != tmp) os << "  movaps " << tmp << ", " << dst << "\n";
        } else {
          if (inst.fp32) os << "  cvtss2sd %xmm0, %xmm0\n";
          const char* gp = physRegOfVReg(inst.result);
          os << "  movq %xmm0, " << (gp ? gp : "%rax") << "\n";
          if (!gp) storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::FNeg: {
        const char* dst = fpReg(inst.result);
        const char* src = inst.args[0].isVReg() ? fpReg(inst.args[0].vreg) : nullptr;
        if (dst || src) {
          const char* tmp = dst ? dst : "%xmm0";
          const char* in = floatOperand(inst.args[0], false, tmp, os);
          if (in != tmp) os << "  movaps " << in << ", " << tmp << "\n";
          os << "  movabsq $-9223372036854775808, %rax\n";
          os << "  movq %rax, %xmm1\n";
          os << "  xorpd %xmm1, " << tmp << "\n";
          if (!dst) {
            const char* gp = physRegOfVReg(inst.result);
            os << "  movq " << tmp << ", " << (gp ? gp : "%rax") << "\n";
            if (!gp) storeVReg(inst.result, "%rax", os);
          }
        } else {
          loadOperand(inst.args[0], "%rax", os);
          os << "  btcq $63, %rax\n";
          storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::FCmp: {
        // ucomisd: CF/ZF/PF; unordered (NaN) compares are false except `!=`
        const char* lhs = floatOperand(inst.args[0], false, "%xmm0", os);
        const char* rhs = floatOperand(inst.args[1], false, "%xmm1", os);
        switch (inst.pred) {
          case ir::ICmpPred::GT:
          case ir::ICmpPred::UGT:
            os << "  ucomisd " << rhs << ", " << lhs << "\n  seta %al\n";
            break;
          case ir::ICmpPred::GE:
          case ir::ICmpPred::UGE:
            os << "  ucomisd " << rhs << ", " << lhs << "\n  setae %al\n";
            break;
          case ir::ICmpPred::LT:
          case ir::ICmpPred::ULT:
            os << "  ucomisd " << lhs << ", " << rhs << "\n  seta %al\n";
            break;
          case ir::ICmpPred::LE:
          case ir::ICmpPred::ULE:
            os << "  ucomisd " << lhs << ", " << rhs << "\n  setae %al\n";
            break;
          case ir::ICmpPred::EQ:
            os << "  ucomisd " << rhs << ", " << lhs << "\n  sete %al\n  setnp %cl\n  andb %cl, %al\n";
            break;
          case ir::ICmpPred::NE:
            os << "  ucomisd " << rhs << ", " << lhs << "\n  setne %al\n  setp %cl\n  orb %cl, %al\n";
            break;
        }
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* dst = dstPhys ? dstPhys : "%rax";
        os << "  movzbq %al, " << dst << "\n";
        if (!dstPhys) storeVReg(inst.result, dst, os);
        break;
      }
      case ir::Opcode::F32Round:
      case ir::Opcode::F32Pack:
      case ir::Opcode::F32Unpack: {
        loadOperand(inst.args[0], "%rax", os);
        os << "  movq %rax, %xmm0\n";
        if (inst.op != ir::Opcode::F32Unpack) os << "  cvtsd2ss %xmm0, %xmm0\n";
        if (inst.op == ir::Opcode::F32Pack) os << "  movd %xmm0, %eax\n";
        else os << "  cvtss2sd %xmm0, %xmm0\n  movq %xmm0, %rax\n";
        storeVReg(inst.result, "%rax", os);
        break;
      }
      case ir::Opcode::UIToFP:
      case ir::Opcode::SIToFP: {
        loadOperand(inst.args[0], "%rax", os);
        const char* dst = fpReg(inst.result);
        const char* target = dst ? dst : "%xmm0";
        std::string cvt = std::string(inst.fp32 ? "  cvtsi2ssq %rax, " : "  cvtsi2sdq %rax, ") + target + "\n";
        if (inst.op == ir::Opcode::UIToFP) {
          // For the upper half, shift with a sticky low bit before conversion.
          os << "  testq %rax, %rax\n  jns 1f\n  movq %rax, %rcx\n"
                "  shrq $1, %rax\n  andl $1, %ecx\n  orq %rcx, %rax\n" << cvt;
          os << (inst.fp32 ? "  addss " : "  addsd ") << target << ", " << target << "\n  jmp 2f\n1:\n";
        }
        os << cvt;
        if (inst.op == ir::Opcode::UIToFP) os << "2:\n";
        if (!dst) {
          if (inst.fp32) os << "  cvtss2sd %xmm0, %xmm0\n";
          os << "  movq %xmm0, %rax\n";
          storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::FPToUI:
      case ir::Opcode::FPToSI: {
        const char* src = floatOperand(inst.args[0], false, "%xmm0", os);
        if (inst.op == ir::Opcode::FPToUI) {
          if (std::string(src) != "%xmm0") os << "  movaps " << src << ", %xmm0\n";
          os << "  movabsq $0x43e0000000000000, %rcx\n  movq %rcx, %xmm1\n"
                "  ucomisd %xmm1, %xmm0\n  jb 1f\n  subsd %xmm1, %xmm0\n"
                "  cvttsd2siq %xmm0, %rax\n  btsq $63, %rax\n  jmp 2f\n1:\n";
          os << "  cvttsd2siq %xmm0, %rax\n2:\n";
        } else {
          os << "  cvttsd2siq " << src << ", %rax\n";
        }
        storeVReg(inst.result, "%rax", os);
        break;
      }
      case ir::Opcode::CallRet2: {
        if (const char* fp = fpReg(inst.result)) {
          os << "  movsd -" << ret2SaveOff_ << "(%rbp), " << fp << "\n";
        } else if (const char* dstPhys = physRegOfVReg(inst.result)) {
          os << "  movq -" << ret2SaveOff_ << "(%rbp), " << dstPhys << "\n";
        } else {
          os << "  movq -" << ret2SaveOff_ << "(%rbp), %rax\n";
          storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::VaStart: {
        loadOperand(inst.args[0], "%rdx", os);
        os << "  movl $" << 8 * numGpParams_ << ", (%rdx)\n";
        os << "  movl $" << 48 + 16 * numFpParams_ << ", 4(%rdx)\n";
        os << "  leaq " << 16 + 8 * numStackParams_ << "(%rbp), %rcx\n";
        os << "  movq %rcx, 8(%rdx)\n";
        os << "  leaq " << -vaSaveOff_ << "(%rbp), %rcx\n";
        os << "  movq %rcx, 16(%rdx)\n";
        break;
      }
      case ir::Opcode::And:
        emitBinOpX86("andq", inst, os, /*commutative=*/true);
        break;
      case ir::Opcode::Or:
        emitBinOpX86("orq", inst, os, /*commutative=*/true);
        break;
      case ir::Opcode::Xor:
        emitBinOpX86("xorq", inst, os, /*commutative=*/true);
        break;
      case ir::Opcode::Shl: {
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* target = dstPhys ? dstPhys : "%rax";
        if (inst.args[1].isImm()) {
          loadOperand(inst.args[0], target, os);
          os << "  salq $" << (inst.args[1].imm & 63) << ", " << target << "\n";
        } else {
          // Load shift count to %rcx BEFORE writing target (in case target aliases args[1])
          loadOperand(inst.args[1], "%rcx", os);
          loadOperand(inst.args[0], target, os);
          os << "  salq %cl, " << target << "\n";
        }
        if (!dstPhys) storeVReg(inst.result, target, os);
        break;
      }
      case ir::Opcode::AShr:
      case ir::Opcode::LShr: {
        const char* shiftOp = (inst.op == ir::Opcode::LShr) ? "shrq" : "sarq";
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* target = dstPhys ? dstPhys : "%rax";
        if (inst.args[1].isImm()) {
          loadOperand(inst.args[0], target, os);
          os << "  " << shiftOp << " $" << (inst.args[1].imm & 63) << ", " << target << "\n";
        } else {
          loadOperand(inst.args[1], "%rcx", os);
          loadOperand(inst.args[0], target, os);
          os << "  " << shiftOp << " %cl, " << target << "\n";
        }
        if (!dstPhys) storeVReg(inst.result, target, os);
        break;
      }
      case ir::Opcode::Neg: {
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* target = dstPhys ? dstPhys : "%rax";
        loadOperand(inst.args[0], target, os);
        os << "  negq " << target << "\n";
        if (!dstPhys) storeVReg(inst.result, target, os);
        break;
      }
      case ir::Opcode::Not: {
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* target = dstPhys ? dstPhys : "%rax";
        loadOperand(inst.args[0], target, os);
        os << "  notq " << target << "\n";
        if (!dstPhys) storeVReg(inst.result, target, os);
        break;
      }
      case ir::Opcode::LNot: {
        const char* srcReg = physRegOf(inst.args[0]);
        if (!srcReg) {
          loadOperand(inst.args[0], "%rax", os);
          srcReg = "%rax";
        }
        os << "  testq " << srcReg << ", " << srcReg << "\n";
        os << "  sete %al\n";
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* dst = dstPhys ? dstPhys : "%rax";
        os << "  movzbq %al, " << dst << "\n";
        if (!dstPhys) storeVReg(inst.result, dst, os);
        break;
      }
      case ir::Opcode::ICmp: {
        const char* lhsReg = physRegOf(inst.args[0]);
        if (!lhsReg) {
          loadOperand(inst.args[0], "%rax", os);
          lhsReg = "%rax";
        }
        if (inst.args[1].isImm() && fitsImm32(inst.args[1].imm)) {
          os << "  cmpq $" << inst.args[1].imm << ", " << lhsReg << "\n";
        } else if (const char* rhsReg = physRegOf(inst.args[1])) {
          os << "  cmpq " << rhsReg << ", " << lhsReg << "\n";
        } else {
          loadOperand(inst.args[1], "%rcx", os);
          os << "  cmpq %rcx, " << lhsReg << "\n";
        }
        os << "  set" << ccSuffix(inst.pred) << " %al\n";
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* dst = dstPhys ? dstPhys : "%rax";
        os << "  movzbq %al, " << dst << "\n";
        if (!dstPhys) storeVReg(inst.result, dst, os);
        break;
      }
      case ir::Opcode::Select: {
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* condPhys = physRegOf(inst.args[0]);
        const char* tPhys = physRegOf(inst.args[1]);
        const char* fPhys = physRegOf(inst.args[2]);
        if (dstPhys && tPhys && std::string(dstPhys) == tPhys &&
            (!condPhys || std::string(dstPhys) != condPhys)) {
          const char* fReg = (fPhys && std::string(fPhys) != dstPhys) ? fPhys : "%rcx";
          if (std::string(fReg) == "%rcx") loadOperand(inst.args[2], "%rcx", os);
          const char* cReg = condPhys;
          if (!cReg) {
            loadOperand(inst.args[0], "%rax", os);
            cReg = "%rax";
          }
          os << "  testq " << cReg << ", " << cReg << "\n";
          os << "  cmoveq " << fReg << ", " << dstPhys << "\n";
        } else if (dstPhys && fPhys && std::string(dstPhys) == fPhys &&
                   (!condPhys || std::string(dstPhys) != condPhys)) {
          const char* tReg = (tPhys && std::string(tPhys) != dstPhys) ? tPhys : "%rcx";
          if (std::string(tReg) == "%rcx") loadOperand(inst.args[1], "%rcx", os);
          const char* cReg = condPhys;
          if (!cReg) {
            loadOperand(inst.args[0], "%rax", os);
            cReg = "%rax";
          }
          os << "  testq " << cReg << ", " << cReg << "\n";
          os << "  cmovneq " << tReg << ", " << dstPhys << "\n";
        } else {
          loadOperand(inst.args[0], "%rdx", os);
          loadOperand(inst.args[2], "%rax", os);
          loadOperand(inst.args[1], "%rcx", os);
          os << "  testq %rdx, %rdx\n";
          os << "  cmovneq %rcx, %rax\n";
          storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::Copy: {
        const char* dstPhys = physRegOfVReg(inst.result);
        if (dstPhys) {
          loadOperand(inst.args[0], dstPhys, os);
        } else {
          loadOperand(inst.args[0], "%rax", os);
          storeVReg(inst.result, "%rax", os);
        }
        break;
      }
      case ir::Opcode::Br:
        if (inst.targetTrue != nextBB) {
          os << "  jmp " << labelOf(fn, inst.targetTrue) << "\n";
        }
        break;
      case ir::Opcode::CondBr: {
        const char* condReg = physRegOf(inst.args[0]);
        if (!condReg) {
          loadOperand(inst.args[0], "%rax", os);
          condReg = "%rax";
        }
        os << "  testq " << condReg << ", " << condReg << "\n";
        if (inst.targetTrue == nextBB && inst.targetFalse != nextBB) {
          os << "  je " << labelOf(fn, inst.targetFalse) << "\n";
        } else {
          os << "  jne " << labelOf(fn, inst.targetTrue) << "\n";
          if (inst.targetFalse != nextBB) {
            os << "  jmp " << labelOf(fn, inst.targetFalse) << "\n";
          }
        }
        break;
      }
      case ir::Opcode::Switch: {
        // PIC-safe O(1) PC-relative jump table in .rodata
        int64_t minC = inst.switchCases[0].first;
        int64_t maxC = minC;
        std::unordered_map<int64_t, ir::BasicBlock*> caseMap;
        for (const auto& [cv, tb] : inst.switchCases) {
          if (cv < minC) minC = cv;
          if (cv > maxC) maxC = cv;
          caseMap[cv] = tb;
        }
        int64_t range = maxC - minC + 1;
        std::string jtLbl = ".Ljt_" + std::to_string(jtCounter_++);
        std::string defLbl = labelOf(fn, inst.switchDefault);

        jumpTables_ << jtLbl << ":\n";
        for (int64_t v = minC; v <= maxC; ++v) {
          auto it = caseMap.find(v);
          std::string tLbl = (it != caseMap.end()) ? labelOf(fn, it->second) : defLbl;
          jumpTables_ << "  .long " << tLbl << " - " << jtLbl << "\n";
        }

        loadOperand(inst.args[0], "%rax", os);
        if (minC != 0) os << "  subq $" << minC << ", %rax\n";
        os << "  cmpq $" << range << ", %rax\n";
        os << "  jae " << defLbl << "\n";
        os << "  leaq " << jtLbl << "(%rip), %rcx\n";
        os << "  movslq (%rcx, %rax, 4), %rdx\n";
        os << "  addq %rcx, %rdx\n";
        os << "  jmp *%rdx\n";
        break;
      }
      case ir::Opcode::Ret:
        if (fn.ret2 != 0 && inst.args.size() >= 2) {
          bool f0 = fn.retFloat, f1 = fn.ret2 == 2;
          if (!f0 && !f1) {
            loadOperand(inst.args[0], "%rax", os);
            loadOperand(inst.args[1], "%rdx", os);
          } else if (f0 && f1) {
            loadOperand(inst.args[0], "%rax", os);
            os << "  movq %rax, %xmm0\n";
            loadOperand(inst.args[1], "%rax", os);
            os << "  movq %rax, %xmm1\n";
          } else if (!f0 && f1) {
            loadOperand(inst.args[1], "%rcx", os);
            os << "  movq %rcx, %xmm0\n";
            loadOperand(inst.args[0], "%rax", os);
          } else {
            loadOperand(inst.args[0], "%rcx", os);
            os << "  movq %rcx, %xmm0\n";
            loadOperand(inst.args[1], "%rax", os);
          }
        } else if (!inst.args.empty()) {
          loadOperand(inst.args[0], "%rax", os);
          if (fn.retFloat) os << "  movq %rax, %xmm0\n";
        }
        if (!frameless_) {
          if (savedBytes_ > 0) {
            if (subBytes_ > 0 || hasDynAlloca_) {
              os << "  leaq -" << savedBytes_ << "(%rbp), %rsp\n";
            }
            for (auto it = savedRegs_.rbegin(); it != savedRegs_.rend(); ++it) {
              os << "  popq " << activeRegNames_[*it] << "\n";
            }
            os << "  popq %rbp\n";
          } else {
            os << "  leave\n";
          }
        }
        os << "  ret\n";
        break;
      case ir::Opcode::Call: {
        auto saved = ra_.saveAtCall.find(&inst);
        const uint32_t mask = saved == ra_.saveAtCall.end() ? 0 : saved->second;
        for (uint32_t bits = mask; bits; bits &= bits - 1) {
          int r = __builtin_ctz(bits);
          os << "  movq " << kAllocRegs[r] << ", -" << callSaveOff_[r] << "(%rbp)\n";
        }
        size_t first = inst.indirect ? 1 : 0;
        std::vector<size_t> gpArgs, fpArgs, stackArgs;
        for (size_t i = first; i < inst.args.size(); ++i) {
          size_t ai = i - first;
          bool isF = ai < inst.argFloat.size() && inst.argFloat[ai];
          bool forceStack = ai < inst.argStack.size() && inst.argStack[ai];
          if (forceStack) {
            stackArgs.push_back(i);
          } else if (isF) {
            if (fpArgs.size() < 8) fpArgs.push_back(i);
            else stackArgs.push_back(i);
          } else {
            if (gpArgs.size() < 6) gpArgs.push_back(i);
            else stackArgs.push_back(i);
          }
        }
        bool pad = (stackArgs.size() % 2) != 0;
        if (pad) os << "  subq $8, %rsp\n";
        for (auto it = stackArgs.rbegin(); it != stackArgs.rend(); ++it) {
          loadOperand(inst.args[*it], "%rax", os);
          os << "  pushq %rax\n";
        }
        for (size_t k = 0; k < fpArgs.size(); ++k) {
          loadOperand(inst.args[fpArgs[k]], "%rax", os);
          os << "  movq %rax, %xmm" << k << "\n";
        }
        // Materialize non-register sources only after all outgoing register
        // arguments (including the indirect call target) have been shuffled.
        static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
        std::vector<std::pair<std::string, std::string>> moves;
        std::vector<std::pair<size_t, const char*>> deferred;
        auto prepare = [&](size_t index, const char* dst) {
          if (const char* src = physRegOf(inst.args[index])) {
            if (std::string(src) != dst) moves.emplace_back(dst, src);
          } else {
            deferred.emplace_back(index, dst);
          }
        };
        for (size_t k = 0; k < gpArgs.size(); ++k) prepare(gpArgs[k], argRegs[k]);
        if (inst.indirect) prepare(0, "%r11");
        emitParallelMoves(moves, os);
        for (auto [index, dst] : deferred) loadOperand(inst.args[index], dst, os);
        // External / indirect (possibly variadic, e.g. printf) calls need %al = #vector regs
        if (inst.indirect || !definedFuncs_.count(inst.callee)) {
          if (fpArgs.empty())
            os << "  xorl %eax, %eax\n";
          else
            os << "  movl $" << fpArgs.size() << ", %eax\n";
        }
        if (inst.indirect)
          os << "  call *%r11\n";
        else
          os << "  call " << inst.callee << "\n";

        size_t cleanup = (stackArgs.size() + (pad ? 1 : 0)) * 8;
        if (cleanup > 0) os << "  addq $" << cleanup << ", %rsp\n";
        if (inst.ret2 == 1) {
          os << "  movq " << (inst.retFloat ? "%rax" : "%rdx") << ", -" << ret2SaveOff_ << "(%rbp)\n";
        } else if (inst.ret2 == 2) {
          os << "  movsd " << (inst.retFloat ? "%xmm1" : "%xmm0") << ", -" << ret2SaveOff_ << "(%rbp)\n";
        }
        if (inst.result >= 0) {
          if (inst.retFloat) {
            os << "  movq %xmm0, %rax\n";
          } else {
            switch (inst.retExt) {
              case 1: os << "  movsbq %al, %rax\n"; break;
              case 2: os << "  movzbl %al, %eax\n"; break;
              case 3: os << "  movswq %ax, %rax\n"; break;
              case 4: os << "  movzwl %ax, %eax\n"; break;
              case 5: os << "  movslq %eax, %rax\n"; break;
              case 6: os << "  movl %eax, %eax\n"; break;
              default: break;
            }
          }
          storeVReg(inst.result, "%rax", os);
        }
        for (uint32_t bits = mask; bits; bits &= bits - 1) {
          int r = __builtin_ctz(bits);
          os << "  movq -" << callSaveOff_[r] << "(%rbp), " << kAllocRegs[r] << "\n";
        }
        break;
      }
      case ir::Opcode::Phi:
        assert(false && "phi must be lowered before x86 codegen");
        break;
    }
  }

  bool dumpRegAlloc_ = false;
  bool frameless_ = false;
  bool hasDynAlloca_ = false;
  const char* const* activeRegNames_ = kAllocRegs;
  RegAllocResult ra_;
  int callSaveOff_[kNumCallerSaved] = {};
  std::vector<FuncRegAlloc> allRegAlloc_;
  std::vector<int> savedRegs_;
  int savedBytes_ = 0;
  int subBytes_ = 0;
  int divLabelCounter_ = 0;
  int vaSaveOff_ = 0;
  int ret2SaveOff_ = 0;
  int numGpParams_ = 0;
  int numFpParams_ = 0;
  int numStackParams_ = 0;
  int jtCounter_ = 0;
  std::ostringstream jumpTables_;
  std::unordered_set<std::string> definedFuncs_;
  std::unordered_map<int, int> spillOffset_;
  std::unordered_map<int, int> allocaOffset_;
};

}  // namespace cc98::backend::x86_64
