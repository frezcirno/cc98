#pragma once
#include <iostream>
#include <memory>
#include <ostream>
#include <string>
#include <vector>
#include <cassert>
#include <cstdarg>
#include "backend.hpp"
#include "type.hpp"

class X86Register : public Register
{

public:
  const char* getName() const override
  {
    return name;
  }

  int getSize() const override
  {
    return size;
  }

  X86Register(const char* name, int size)
    : name(name)
    , size(size)
  {}

private:
  const char* name;
  int size;
};

class X86Helper : public AsmHelper
{
public:
  enum class WriteTarget
  {
    TEXT,
    DATA,
  };

  enum Directive
  {
    ALIGN = 0,
    ASCIIZ,
    BYTE,
    DATA,
    SPACE,
    TEXT,
    WORD
  };

  X86Helper()
  {
    // Caller-saved scratch registers (excluding %rax, %rdx, %rcx which are
    // reserved for return values, division/modulo, setcc, and variable shifts).
    registers = {
      std::make_shared<X86Register>("%r8", 8),  std::make_shared<X86Register>("%r9", 8),
      std::make_shared<X86Register>("%r10", 8), std::make_shared<X86Register>("%r11", 8),
      std::make_shared<X86Register>("%rdi", 8), std::make_shared<X86Register>("%rsi", 8),
    };
  }



  const char* toString(Directive d)
  {
    static const char* DirectiveStrings[] = {
      [ALIGN] = ".align",
      [ASCIIZ] = ".asciiz",
      [BYTE] = ".byte",
      [DATA] = ".data",
      [SPACE] = ".space",
      [TEXT] = ".text",
      [WORD] = ".word",
    };
    return DirectiveStrings[d];
  }

public:
  /**
   * after writing to the buffer call this to "release" the program
   */
  void writeProgram(std::ostream& os)
  {
    os << ".section .data\n";
    os << ".align 16\n";
    os << dataSection;

    os << ".section .text\n";
    os << ".align 16\n";
    os << textSection;
    os << ".section .note.GNU-stack,\"\",@progbits\n";
  }

  void writef(WriteTarget t, const char* fmt, ...)
  {
    va_list args;
    va_start(args, fmt);
    writevf(t, fmt, args);
    va_end(args);
  }

  void writevf(WriteTarget t, const char* fmt, va_list args)
  {
    char buffer[1024];
    vsnprintf(buffer, sizeof(buffer), fmt, args);

    if (t == WriteTarget::TEXT)
      textSection.append(buffer);
    else
      dataSection.append(buffer);
  }

  void writePrologue() {}

  void writeEpilogue() {}

  void writeString(WriteTarget t, const char* s)
  {
    writef(t, ".string \"%s\"\n", s);
  }

  void writeInt(WriteTarget t, int i)
  {
    writef(t, ".int %d\n", i);
  }

  void writeFloat(WriteTarget t, float f)
  {
    writef(t, ".float %f\n", f);
  }

  void writeLabel(WriteTarget t, const char* labelName)
  {
    writef(t, "%s:\n", labelName);
  }

  void writeFunctionPrologue(Symbol* sym)
  {
    const char* name = sym->getName();
    writef(WriteTarget::TEXT, ".globl %s\n", name);
    writef(WriteTarget::TEXT, ".type %s, @function\n", name);
    writef(WriteTarget::TEXT, "%s:\n", name);

    writef(WriteTarget::TEXT, "pushq %%rbp\n");
    writef(WriteTarget::TEXT, "movq %%rsp, %%rbp\n");
    writef(WriteTarget::TEXT, "__CC98_STACK_ALLOC__\n");

    // Spill System V AMD64 ABI parameters into their local stack slots
    static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
    const auto& params = sym->getType()->params;
    for (size_t i = 0; i < params.size(); ++i) {
      if (i < 6) {
        writef(WriteTarget::TEXT, "movq %s, -%d(%%rbp)\n", argRegs[i], params[i]->place);
      } else {
        int callerOffset = 16 + static_cast<int>(i - 6) * 8;
        writef(WriteTarget::TEXT, "movq %d(%%rbp), %%rax\n", callerOffset);
        writef(WriteTarget::TEXT, "movq %%rax, -%d(%%rbp)\n", params[i]->place);
      }
    }
  }

  void setFunctionStackSize(int stackSize) override
  {
    int aligned = ((stackSize + 15) / 16) * 16;
    std::string replacement =
      aligned > 0 ? ("subq $" + std::to_string(aligned) + ", %rsp\n") : "";
    const std::string token = "__CC98_STACK_ALLOC__\n";
    size_t pos = textSection.rfind(token);
    if (pos != std::string::npos)
      textSection.replace(pos, token.size(), replacement);
  }

  void writeFunctionEpilogue()
  {
    writef(WriteTarget::TEXT, "leave\n");
    writef(WriteTarget::TEXT, "ret\n");
  }

  void writeGlobalData(const char* label, const char* val)
  {
    writef(WriteTarget::DATA, "%s:\n", label);
    writef(WriteTarget::DATA, ".string \"%s\"\n", val);
  }

  /**
   * Generate code for op two values, and return the std::make_shared<Value>
   *
   * If both values are immediate, the result is immediate
   * The now value may reuse op1 or op2 if they are rvalues
   */
  std::shared_ptr<Value> writeArithOrdered(const char* op, std::shared_ptr<Value> lhs,
                                           std::shared_ptr<Value> rhs)
  {
    // mov lhs, %rax
    // add rhs, %rax
    // return Value(%rax)

    std::shared_ptr<Value> r = moveToFreeRegister(lhs);

    if (rhs->isImmediate())
      writef(WriteTarget::TEXT,
             "%sq $%d, %s\n",
             op,
             rhs->getImm()->getInt(),
             r->getRegister()->getName());
    else if (rhs->isInRegister())
      writef(WriteTarget::TEXT,
             "%sq %s, %s\n",
             op,
             rhs->getRegister()->getName(),
             r->getRegister()->getName());
    else
      writef(WriteTarget::TEXT,
             "%sq -%d(%%rbp), %s\n",
             op,
             rhs->sym->place,
             r->getRegister()->getName());

    return r;
  }

  std::shared_ptr<Value> writeAdd(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("add", lhs, rhs);
  }

  std::shared_ptr<Value> writeSub(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("sub", lhs, rhs);
  }

  std::shared_ptr<Value> writeMul(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("imul", lhs, rhs);
  }

  std::shared_ptr<Value> writeDivMod(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs,
                                     bool isMod)
  {
    if (lhs->isImmediate())
      writef(WriteTarget::TEXT, "movq $%d, %%rax\n", lhs->getImm()->getInt());
    else if (lhs->isInMemory())
      writef(WriteTarget::TEXT, "movq -%d(%%rbp), %%rax\n", lhs->sym->place);
    else
      writef(WriteTarget::TEXT, "movq %s, %%rax\n", lhs->getRegister()->getName());

    std::shared_ptr<Value> r_rhs = moveToFreeRegister(rhs);
    writef(WriteTarget::TEXT, "cqto\n");
    writef(WriteTarget::TEXT, "idivq %s\n", r_rhs->getRegister()->getName());

    std::shared_ptr<Register> resReg =
      (r_rhs->isRValue() && r_rhs->isInRegister()) ? r_rhs->getRegister() : allocateRegister();
    writef(WriteTarget::TEXT, "movq %s, %s\n", isMod ? "%rdx" : "%rax", resReg->getName());
    return std::make_shared<Value>(resReg);
  }

  std::shared_ptr<Value> writeDiv(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeDivMod(lhs, rhs, false);
  }

  std::shared_ptr<Value> writeMod(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeDivMod(lhs, rhs, true);
  }

  std::shared_ptr<Value> writeAnd(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("and", lhs, rhs);
  }

  std::shared_ptr<Value> writeOr(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("or", lhs, rhs);
  }

  std::shared_ptr<Value> writeXor(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeArithOrdered("xor", lhs, rhs);
  }

  std::shared_ptr<Value> writeShift(const char* op, std::shared_ptr<Value> lhs,
                                    std::shared_ptr<Value> rhs)
  {
    std::shared_ptr<Value> r = moveToFreeRegister(lhs);
    if (rhs->isImmediate()) {
      writef(WriteTarget::TEXT, "%sq $%d, %s\n", op, rhs->getImm()->getInt(),
             r->getRegister()->getName());
    } else {
      if (rhs->isInMemory())
        writef(WriteTarget::TEXT, "movq -%d(%%rbp), %%rcx\n", rhs->sym->place);
      else
        writef(WriteTarget::TEXT, "movq %s, %%rcx\n", rhs->getRegister()->getName());
      writef(WriteTarget::TEXT, "%sq %%cl, %s\n", op, r->getRegister()->getName());
    }
    return r;
  }

  std::shared_ptr<Value> writeShl(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeShift("sal", lhs, rhs);
  }

  std::shared_ptr<Value> writeShr(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeShift("sar", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmp(const char* setcc, std::shared_ptr<Value> lhs,
                                  std::shared_ptr<Value> rhs)
  {
    std::shared_ptr<Value> r = writeArithOrdered("cmp", lhs, rhs);
    writef(WriteTarget::TEXT, "%s %%al\n", setcc);
    writef(WriteTarget::TEXT, "movzbq %%al, %s\n", r->getRegister()->getName());
    return r;
  }

  std::shared_ptr<Value> writeCmpLt(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("setl", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmpGt(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("setg", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmpLe(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("setle", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmpGe(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("setge", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmpEq(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("sete", lhs, rhs);
  }

  std::shared_ptr<Value> writeCmpNe(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    return writeCmp("setne", lhs, rhs);
  }

  /**
   * negate x = -x
   */
  std::shared_ptr<Value> writeNeg(std::shared_ptr<Value> lhs)
  {
    std::shared_ptr<Value> r = moveToFreeRegister(lhs);
    writef(WriteTarget::TEXT, "negq %s\n", r->getRegister()->getName());
    return r;
  }

  /**
   * not x = {
   *  1 if x == 0,
   *  0 otherwise
   * }
   */
  std::shared_ptr<Value> writeNot(std::shared_ptr<Value> lhs)
  {
    // testq %reg, %reg
    // sete %al
    // movzbq %al, %reg
    std::shared_ptr<Value> r = moveToFreeRegister(lhs);
    writef(WriteTarget::TEXT,
           "testq %s, %s\n",
           r->getRegister()->getName(),
           r->getRegister()->getName());
    writef(WriteTarget::TEXT, "sete %%al\n");
    writef(WriteTarget::TEXT, "movzbq %%al, %s\n", r->getRegister()->getName());
    return r;
  }

  /**
   * reverse x = ~x
   */
  std::shared_ptr<Value> writeRev(std::shared_ptr<Value> lhs)
  {
    std::shared_ptr<Value> r = moveToFreeRegister(lhs);
    writef(WriteTarget::TEXT, "notq %s\n", r->getRegister()->getName());
    return r;
  }

  /**
   * lhs = rhs
   * The lhs must be an lvalue
   * Return the std::make_shared<Value> of lhs
   */
  std::shared_ptr<Value> writeAssign(std::shared_ptr<Value> lhs, std::shared_ptr<Value> rhs)
  {
    if (lhs->isInMemory()) {
      if (rhs->isImmediate())   // immediate -> memory
        writef(
          WriteTarget::TEXT, "movq $%d, -%d(%%rbp)\n", rhs->getImm()->getInt(), lhs->sym->place);
      else if (rhs->isInMemory()) {   // memory -> memory
        std::shared_ptr<Register> reg = allocateRegister();
        writef(WriteTarget::TEXT, "movq -%d(%%rbp), %s\n", rhs->sym->place, reg->getName());
        writef(WriteTarget::TEXT, "movq %s, -%d(%%rbp)\n", reg->getName(), lhs->sym->place);
      } else   // register -> memory
        writef(WriteTarget::TEXT,
               "movq %s, -%d(%%rbp)\n",
               rhs->getRegister()->getName(),
               lhs->sym->place);
    } else {
      if (rhs->isImmediate())   // immediate -> register
        writef(WriteTarget::TEXT,
               "movq $%d, %s\n",
               rhs->getImm()->getInt(),
               lhs->getRegister()->getName());
      else if (rhs->isInMemory())   // memory -> register
        writef(WriteTarget::TEXT,
               "movq -%d(%%rbp), %s\n",
               rhs->sym->place,
               lhs->getRegister()->getName());
      else   // register -> register
        writef(WriteTarget::TEXT,
               "movq %s, %s\n",
               rhs->getRegister()->getName(),
               lhs->getRegister()->getName());
    }

    return lhs;
  }

  std::shared_ptr<Register> allocateRegister(int size = 8)
  {
    for (auto& reg : registers) {
      if (reg->getSize() == size && reg.use_count() == 1)   // not in use
        return reg;
    }
    return nullptr;
  }

  /**
   * Load a value into a register
   * If the value is an immediate, load it into a register
   * If the value is in memory, load it into a register
   * If the value is in a register, return the register
   */
  std::shared_ptr<Value> moveToFreeRegister(std::shared_ptr<Value> val)
  {
    if (val->isRValue() && val->isInRegister())
      return val;

    std::shared_ptr<Register> reg = allocateRegister();
    if (val->isImmediate())
      writef(WriteTarget::TEXT, "movq $%d, %s\n", val->getImm()->getInt(), reg->getName());
    else if (val->isInMemory())   // In Memory
      writef(WriteTarget::TEXT, "movq -%d(%%rbp), %s\n", val->sym->place, reg->getName());
    else
      writef(WriteTarget::TEXT, "movq %s, %s\n", val->getRegister()->getName(), reg->getName());

    return std::make_shared<Value>(reg);
  }

  /**
   * Dereference a value specified by lhs, i.e. *lhs
   */
  std::shared_ptr<Value> writeLoad(std::shared_ptr<Value> lhs)
  {
    if (lhs->isInMemory()) {
      // load pointer to register, then dereference
      std::shared_ptr<Register> reg = allocateRegister();
      writef(WriteTarget::TEXT, "movq -%d(%%rbp), %s\n", lhs->sym->place, reg->getName());
      writef(WriteTarget::TEXT, "movq (%s), %s\n", reg->getName(), reg->getName());
      return std::make_shared<Value>(reg);
    } else if (lhs->isInRegister()) {
      // dereference: movq (%reg), %reg
      std::shared_ptr<Register> reg = (lhs->isRValue() ? lhs->getRegister() : allocateRegister());
      writef(WriteTarget::TEXT, "movq (%s), %s\n", lhs->getRegister()->getName(), reg->getName());
      return std::make_shared<Value>(reg);
    } else {   // immediate
      std::shared_ptr<Register> reg = allocateRegister();
      writef(WriteTarget::TEXT, "movq $%d, %s\n", lhs->getImm()->getInt(), reg->getName());
      return std::make_shared<Value>(reg);
    }
  }

  std::shared_ptr<Value> writeStore(std::shared_ptr<Value> addr, std::shared_ptr<Value> rhs)
  {
    std::shared_ptr<Value> ptrReg = moveToFreeRegister(addr);
    if (rhs->isImmediate()) {
      writef(WriteTarget::TEXT, "movq $%d, (%s)\n", rhs->getImm()->getInt(),
             ptrReg->getRegister()->getName());
    } else if (rhs->isInMemory()) {
      writef(WriteTarget::TEXT, "movq -%d(%%rbp), %%rax\n", rhs->sym->place);
      writef(WriteTarget::TEXT, "movq %%rax, (%s)\n", ptrReg->getRegister()->getName());
    } else {
      writef(WriteTarget::TEXT, "movq %s, (%s)\n", rhs->getRegister()->getName(),
             ptrReg->getRegister()->getName());
    }
    return rhs;
  }

  void writeInc(std::shared_ptr<Value> lhs)
  {
    if (lhs->isInMemory())
      writef(WriteTarget::TEXT, "incq -%d(%%rbp)\n", lhs->sym->place);
    else
      writef(WriteTarget::TEXT, "incq %s\n", lhs->getRegister()->getName());
  }

  void writeDec(std::shared_ptr<Value> lhs)
  {
    if (lhs->isInMemory())
      writef(WriteTarget::TEXT, "decq -%d(%%rbp)\n", lhs->sym->place);
    else
      writef(WriteTarget::TEXT, "decq %s\n", lhs->getRegister()->getName());
  }

  void writeJump(const char* label)
  {
    writef(WriteTarget::TEXT, "jmp %s\n", label);
  }

  void writeJumpIfZero(std::shared_ptr<Value> lhs, const char* label)
  {
    std::shared_ptr<Value> r = moveToFreeRegister(lhs);
    writef(WriteTarget::TEXT,
           "testq %s, %s\n",
           r->getRegister()->getName(),
           r->getRegister()->getName());
    writef(WriteTarget::TEXT, "je %s\n", label);
  }

  void writeLabel(const char* label)
  {
    writef(WriteTarget::TEXT, "%s:\n", label);
  }

  void writeReturn()
  {
    writef(WriteTarget::TEXT, "leave\n");
    writef(WriteTarget::TEXT, "ret\n");
  }

  void writeReturn(std::shared_ptr<Value> lhs)
  {
    // mov lhs, %rax
    if (lhs->isImmediate())
      writef(WriteTarget::TEXT, "movq $%d, %%rax\n", lhs->getImm()->getInt());
    else if (lhs->isInMemory())
      writef(WriteTarget::TEXT, "movq -%d(%%rbp), %%rax\n", lhs->sym->place);
    else
      writef(WriteTarget::TEXT, "movq %s, %%rax\n", lhs->getRegister()->getName());
    writeReturn();
  }

  std::shared_ptr<Value> writeCall(std::shared_ptr<Value> fn,
                                   const std::vector<std::shared_ptr<Value>>& args)
  {
    // Save live caller-saved registers that are NOT held solely by `args`
    // (we push all currently-in-use registers so expression temps survive the call).
    std::vector<std::shared_ptr<Register>> savedRegs;
    for (auto& reg : registers) {
      if (reg.use_count() > 1)
        savedRegs.push_back(reg);
    }
    for (auto& reg : savedRegs)
      writef(WriteTarget::TEXT, "pushq %s\n", reg->getName());

    size_t stackArgCount = args.size() > 6 ? args.size() - 6 : 0;
    // Keep 16-byte stack alignment before `call`
    bool needAlignPad = ((savedRegs.size() + stackArgCount) % 2) != 0;
    if (needAlignPad)
      writef(WriteTarget::TEXT, "subq $8, %%rsp\n");

    // Push all arguments in reverse order to avoid register clobbering
    for (int i = static_cast<int>(args.size()) - 1; i >= 0; --i) {
      const auto& arg = args[i];
      if (arg->isImmediate()) {
        writef(WriteTarget::TEXT, "pushq $%d\n", arg->getImm()->getInt());
      } else if (arg->isInMemory()) {
        writef(WriteTarget::TEXT, "pushq -%d(%%rbp)\n", arg->sym->place);
      } else {
        writef(WriteTarget::TEXT, "pushq %s\n", arg->getRegister()->getName());
      }
    }

    // Pop first 6 arguments into System V AMD64 ABI registers
    static const char* argRegs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
    size_t regArgCount = args.size() < 6 ? args.size() : 6;
    for (size_t i = 0; i < regArgCount; ++i)
      writef(WriteTarget::TEXT, "popq %s\n", argRegs[i]);

    // SysV ABI requires %al = number of vector registers for variadic calls (e.g. printf)
    writef(WriteTarget::TEXT, "xorl %%eax, %%eax\n");
    writef(WriteTarget::TEXT, "call %s\n", fn->sym->getName());

    size_t cleanupBytes = (stackArgCount + (needAlignPad ? 1 : 0)) * 8;
    if (cleanupBytes > 0)
      writef(WriteTarget::TEXT, "addq $%zu, %%rsp\n", cleanupBytes);

    for (auto it = savedRegs.rbegin(); it != savedRegs.rend(); ++it)
      writef(WriteTarget::TEXT, "popq %s\n", (*it)->getName());

    std::shared_ptr<Register> resReg = allocateRegister();
    writef(WriteTarget::TEXT, "movq %%rax, %s\n", resReg->getName());
    return std::make_shared<Value>(resReg);
  }

  virtual std::shared_ptr<Value> allocateStack(int size = 8)
  {
    return nullptr;
  }

  virtual std::shared_ptr<Value> getAddress(std::shared_ptr<Value> val)
  {
    assert(val->isLValue() && val->isInMemory());
    // leaq -%d(%%rbp), %reg
    std::shared_ptr<Register> reg = allocateRegister();
    writef(WriteTarget::TEXT, "leaq -%d(%%rbp), %s\n", val->sym->place, reg->getName());
    return std::make_shared<Value>(reg);
  }

  void writeComment(const char* fmt, ...)
  {
    va_list args;
    va_start(args, fmt);
    writef(WriteTarget::TEXT, "# ");
    writevf(WriteTarget::TEXT, fmt, args);
    writef(WriteTarget::TEXT, "\n");
    va_end(args);
  }

private:
  int dataIndent = 0;
  int textIndent = 0;

  std::string dataSection;
  std::string textSection;

  std::vector<std::shared_ptr<Register>> registers;
};
