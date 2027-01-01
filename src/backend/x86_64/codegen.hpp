#pragma once

#include <algorithm>
#include <cassert>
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
  static constexpr int kNumCallerSaved = 2;
  static constexpr int kNumCalleeSaved = 5;
  static constexpr int kNumAllocRegs = kNumCallerSaved + kNumCalleeSaved;
  static constexpr const char* kAllocRegs[kNumAllocRegs] = {
      "%r10", "%r11",                         // caller-saved (non-arg)
      "%rbx", "%r12", "%r13", "%r14", "%r15", // callee-saved
  };

  // Leaf functions have no calls, so %r8, %r9, %rsi, %rdi are also freely allocatable
  static constexpr int kLeafNumCallerSaved = 6;
  static constexpr int kLeafNumAllocRegs = kLeafNumCallerSaved + kNumCalleeSaved;
  static constexpr const char* kLeafAllocRegs[kLeafNumAllocRegs] = {
      "%r10", "%r11", "%r8", "%r9", "%rsi", "%rdi", // caller-saved
      "%rbx", "%r12", "%r13", "%r14", "%r15",       // callee-saved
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
      os << ".align 8\n";
      for (const auto& g : mod.globals) {
        os << ".globl " << g.name << "\n";
        os << g.name << ":\n";
        if (!g.initStr.empty()) {
          os << "  .asciz " << g.initStr << "\n";
        } else if (!g.initList.empty()) {
          for (int64_t v : g.initList) {
            os << "  .quad " << v << "\n";
          }
          if (static_cast<int>(g.initList.size()) < g.slots) {
            os << "  .zero " << ((g.slots - static_cast<int>(g.initList.size())) * 8) << "\n";
          }
        } else if (!g.initSym.empty()) {
          os << "  .quad " << g.initSym << "\n";
        } else if (g.slots == 1) {
          os << "  .quad " << (g.hasInit ? g.initVal : 0) << "\n";
        } else {
          os << "  .zero " << (g.slots * 8) << "\n";
        }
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
    }
    return ir::ICmpPred::NE;
  }
  void emitFunction(const ir::Function& fn, std::ostream& os) {
    bool hasCall = false;
    for (const auto& bb : fn.blocks) {
      for (const auto& inst : bb->insts) {
        if (inst->op == ir::Opcode::Call) {
          hasCall = true;
          break;
        }
      }
      if (hasCall) break;
    }

    int curNumRegs = 0;
    if (!hasCall) {
      activeRegNames_ = kLeafAllocRegs;
      curNumRegs = kLeafNumAllocRegs;
      ra_ = LinearScanAllocator::allocate(fn, kLeafNumCallerSaved, kNumCalleeSaved);
    } else {
      activeRegNames_ = kAllocRegs;
      curNumRegs = kNumAllocRegs;
      ra_ = LinearScanAllocator::allocate(fn, kNumCallerSaved, kNumCalleeSaved);
    }
    allRegAlloc_.push_back({fn.name, ra_, activeRegNames_, curNumRegs});
    if (dumpRegAlloc_) {
      LinearScanAllocator::dump(fn, ra_, activeRegNames_, std::cerr);
    }

    savedRegs_.assign(ra_.usedCalleeRegs.begin(), ra_.usedCalleeRegs.end());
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

    // Keep %rsp 16-byte aligned below %rbp: total = savedBytes_ + subBytes_
    int alignedTotal = ((localTop + 15) / 16) * 16;
    subBytes_ = alignedTotal - savedBytes_;

    frameless_ = !hasCall && savedRegs_.empty() && allocaOffset_.empty() && spillOffset_.empty() &&
                 fn.params.size() <= 6;

    os << ".globl " << fn.name << "\n";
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

    // Move incoming System V AMD64 ABI parameters safely (handling reg-to-reg cycles in leaf fns)
    static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
    std::vector<std::pair<std::string, std::string>> regMoves;  // (dst, src)
    for (size_t i = 0; i < fn.params.size() && i < 6; ++i) {
      int vreg = fn.params[i].vreg;
      auto rit = ra_.regOf.find(vreg);
      if (rit != ra_.regOf.end()) {
        std::string dst = activeRegNames_[rit->second];
        if (dst != argRegs[i]) regMoves.push_back({dst, argRegs[i]});
      } else {
        storeVReg(vreg, argRegs[i], os);
      }
    }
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
    for (size_t i = 6; i < fn.params.size(); ++i) {
      int callerOff = 16 + static_cast<int>(i - 6) * 8;
      os << "  movq " << callerOff << "(%rbp), %rax\n";
      storeVReg(fn.params[i].vreg, "%rax", os);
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
    const char* dstPhys = physRegOfVReg(ld.result);
    const char* dst = dstPhys ? dstPhys : "%rax";
    if (ld.memWidth == 1)
      os << (ld.memUnsigned ? "  movzbq " : "  movsbq ") << addr << ", " << dst << "\n";
    else if (ld.memWidth == 4)
      os << "  movslq " << addr << ", " << dst << "\n";
    else
      os << "  movq " << addr << ", " << dst << "\n";
    if (!dstPhys) storeVReg(ld.result, dst, os);
  }

  void emitFusedGepStore(const ir::Inst& gep, const ir::Inst& st, std::ostream& os) {
    std::string addr = formatMemExpr(gep, "%rcx", "%rdx", os);
    if (st.args[0].isImm() && fitsImm32(st.args[0].imm)) {
      if (st.memWidth == 1)
        os << "  movb $" << (st.args[0].imm & 0xff) << ", " << addr << "\n";
      else if (st.memWidth == 4)
        os << "  movl $" << st.args[0].imm << ", " << addr << "\n";
      else
        os << "  movq $" << st.args[0].imm << ", " << addr << "\n";
      return;
    }
    if (st.memWidth == 1) {
      loadOperand(st.args[0], "%rax", os);
      os << "  movb %al, " << addr << "\n";
    } else if (st.memWidth == 4) {
      loadOperand(st.args[0], "%rax", os);
      os << "  movl %eax, " << addr << "\n";
    } else {
      const char* valReg = physRegOf(st.args[0]);
      if (!valReg) {
        loadOperand(st.args[0], "%rax", os);
        valReg = "%rax";
      }
      os << "  movq " << valReg << ", " << addr << "\n";
    }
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
    auto jccName = [](ir::ICmpPred p) -> const char* {
      switch (p) {
        case ir::ICmpPred::LT: return "jl";
        case ir::ICmpPred::LE: return "jle";
        case ir::ICmpPred::GT: return "jg";
        case ir::ICmpPred::GE: return "jge";
        case ir::ICmpPred::EQ: return "je";
        case ir::ICmpPred::NE: return "jne";
      }
      return "je";
    };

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
      case ir::Opcode::Load: {
        const char* ptrReg = physRegOf(inst.args[0]);
        if (!ptrReg) {
          loadOperand(inst.args[0], "%rax", os);
          ptrReg = "%rax";
        }
        const char* dstPhys = physRegOfVReg(inst.result);
        const char* dst = dstPhys ? dstPhys : "%rax";
        if (inst.memWidth == 1) {
          os << (inst.memUnsigned ? "  movzbq (" : "  movsbq (") << ptrReg << "), " << dst << "\n";
        } else if (inst.memWidth == 4) {
          os << "  movslq (" << ptrReg << "), " << dst << "\n";
        } else {
          os << "  movq (" << ptrReg << "), " << dst << "\n";
        }
        if (!dstPhys) storeVReg(inst.result, dst, os);
        break;
      }
      case ir::Opcode::Store: {
        const char* ptrReg = physRegOf(inst.args[1]);
        if (!ptrReg) {
          loadOperand(inst.args[1], "%rcx", os);
          ptrReg = "%rcx";
        }
        if (inst.args[0].isImm() && fitsImm32(inst.args[0].imm)) {
          if (inst.memWidth == 1)
            os << "  movb $" << (inst.args[0].imm & 0xff) << ", (" << ptrReg << ")\n";
          else if (inst.memWidth == 4)
            os << "  movl $" << inst.args[0].imm << ", (" << ptrReg << ")\n";
          else
            os << "  movq $" << inst.args[0].imm << ", (" << ptrReg << ")\n";
        } else if (inst.memWidth == 1) {
          loadOperand(inst.args[0], "%rax", os);
          os << "  movb %al, (" << ptrReg << ")\n";
        } else if (inst.memWidth == 4) {
          loadOperand(inst.args[0], "%rax", os);
          os << "  movl %eax, (" << ptrReg << ")\n";
        } else {
          const char* valReg = physRegOf(inst.args[0]);
          if (!valReg) {
            loadOperand(inst.args[0], "%rax", os);
            valReg = "%rax";
          }
          os << "  movq " << valReg << ", (" << ptrReg << ")\n";
        }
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
        if (!inst.args.empty()) {
          loadOperand(inst.args[0], "%rax", os);
        }
        if (!frameless_) {
          if (savedBytes_ > 0) {
            if (subBytes_ > 0) {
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
        size_t stackArgCount = inst.args.size() > 6 ? inst.args.size() - 6 : 0;
        bool pad = (stackArgCount % 2) != 0;
        if (pad) os << "  subq $8, %rsp\n";

        // Push stack arguments (7th+) in reverse order
        for (int i = static_cast<int>(inst.args.size()) - 1; i >= 6; --i) {
          loadOperand(inst.args[i], "%rax", os);
          os << "  pushq %rax\n";
        }

        // Load first 6 arguments directly into SysV ABI registers (disjoint from kAllocRegs!)
        static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
        size_t regArgCount = std::min<size_t>(inst.args.size(), 6);
        for (size_t i = 0; i < regArgCount; ++i) {
          loadOperand(inst.args[i], argRegs[i], os);
        }

        // Only external (possibly variadic, e.g. printf) calls need %al = 0
        if (!definedFuncs_.count(inst.callee)) {
          os << "  xorl %eax, %eax\n";
        }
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
  bool frameless_ = false;
  const char* const* activeRegNames_ = kAllocRegs;
  RegAllocResult ra_;
  std::vector<FuncRegAlloc> allRegAlloc_;
  std::vector<int> savedRegs_;
  int savedBytes_ = 0;
  int subBytes_ = 0;
  int divLabelCounter_ = 0;
  int jtCounter_ = 0;
  std::ostringstream jumpTables_;
  std::unordered_set<std::string> definedFuncs_;
  std::unordered_map<int, int> spillOffset_;
  std::unordered_map<int, int> allocaOffset_;
};

}  // namespace cc98::backend::x86_64
