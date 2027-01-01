#pragma once

#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace cc98::ir {

enum class IRType {
  Void,
  I64,
  Ptr,
};

enum class Opcode {
  // Memory
  Alloca,
  Load,
  Store,
  Gep,
  // Binary arithmetic & bitwise
  Add,
  Sub,
  Mul,
  SDiv,
  SRem,
  And,
  Or,
  Xor,
  Shl,
  AShr,
  LShr,
  // Unary
  Neg,
  Not,
  LNot,
  // Comparison
  ICmp,
  Select,
  // Control flow (terminators)
  Br,
  CondBr,
  Switch,
  Ret,
  // Calls & SSA
  Call,
  Phi,
  Copy,
};

enum class ICmpPred {
  LT,
  LE,
  GT,
  GE,
  EQ,
  NE,
};

struct Operand {
  enum class Kind {
    None,
    Imm,
    VReg,
    Global,
  };

  Kind kind = Kind::None;
  int64_t imm = 0;
  int vreg = -1;
  std::string globalName;

  static Operand makeNone() { return Operand{}; }
  static Operand makeImm(int64_t v) {
    Operand o;
    o.kind = Kind::Imm;
    o.imm = v;
    return o;
  }
  static Operand makeVReg(int id) {
    Operand o;
    o.kind = Kind::VReg;
    o.vreg = id;
    return o;
  }
  static Operand makeGlobal(std::string name) {
    Operand o;
    o.kind = Kind::Global;
    o.globalName = std::move(name);
    return o;
  }

  bool isNone() const { return kind == Kind::None; }
  bool isImm() const { return kind == Kind::Imm; }
  bool isVReg() const { return kind == Kind::VReg; }
  bool isGlobal() const { return kind == Kind::Global; }
};

struct BasicBlock;

struct Inst {
  Opcode op;
  IRType type = IRType::Void;
  int result = -1;  // virtual register id, -1 if void
  ICmpPred pred = ICmpPred::EQ;

  std::vector<Operand> args;
  std::string callee;      // for Call
  int allocSlots = 1;      // for Alloca (number of 8-byte slots)
  int gepStride = 8;       // for Gep (bytes per index step)
  int memWidth = 8;        // for Load / Store (1 = i8, 4 = i32, 8 = i64)
  bool memUnsigned = false;  // for Load: zero-extend (movzbq/lbu) instead of sign-extend

  BasicBlock* targetTrue = nullptr;   // for Br / CondBr
  BasicBlock* targetFalse = nullptr;  // for CondBr
  BasicBlock* switchDefault = nullptr;  // for Switch
  std::vector<std::pair<int64_t, BasicBlock*>> switchCases;  // for Switch

  // For Phi: (incoming value, predecessor block)
  std::vector<std::pair<Operand, BasicBlock*>> phiIncoming;

  bool isTerminator() const {
    return op == Opcode::Br || op == Opcode::CondBr || op == Opcode::Switch || op == Opcode::Ret;
  }
};

struct BasicBlock {
  std::string name;
  std::vector<std::unique_ptr<Inst>> insts;
  std::vector<BasicBlock*> preds;
  std::vector<BasicBlock*> succs;

  explicit BasicBlock(std::string n) : name(std::move(n)) {}

  bool isTerminated() const {
    return !insts.empty() && insts.back()->isTerminator();
  }
};

struct Param {
  std::string name;
  int vreg = -1;
  IRType type = IRType::I64;
};

struct Function {
  std::string name;
  IRType retType = IRType::I64;
  bool isDecl = false;
  std::vector<Param> params;
  std::vector<std::unique_ptr<BasicBlock>> blocks;
  int nextVReg = 0;
  int nextBlockId = 0;
  int newVReg() { return nextVReg++; }

  explicit Function(std::string n, IRType ret = IRType::I64, bool decl = false)
      : name(std::move(n)), retType(ret), isDecl(decl) {}

  int allocVReg() { return nextVReg++; }

  BasicBlock* createBlock(const std::string& prefix) {
    std::string label =
        (blocks.empty() && prefix == "entry")
            ? "entry"
            : (prefix + "." + std::to_string(nextBlockId++));
    blocks.push_back(std::make_unique<BasicBlock>(std::move(label)));
    return blocks.back().get();
  }

  void rebuildCFG();
};

struct GlobalVar {
  std::string name;
  int slots = 1;  // number of 8-byte slots
  int64_t initVal = 0;
  bool hasInit = false;
  std::string initSym;
  std::string initStr;
  std::vector<int64_t> initList;
};

struct StringConst {
  std::string label;
  std::string raw;  // quoted C string literal, e.g. "\"hello\\n\""
};

struct Module {
  std::vector<GlobalVar> globals;
  std::vector<StringConst> strings;
  std::vector<std::unique_ptr<Function>> functions;

  Function* createFunction(const std::string& name, IRType ret = IRType::I64,
                           bool isDecl = false) {
    functions.push_back(std::make_unique<Function>(name, ret, isDecl));
    return functions.back().get();
  }

  Function* findFunction(const std::string& name) const {
    for (const auto& f : functions) {
      if (f->name == name) return f.get();
    }
    return nullptr;
  }
};

class IRBuilder {
 public:
  void setInsertPoint(Function* fn, BasicBlock* bb) {
    fn_ = fn;
    bb_ = bb;
  }

  Function* currentFunction() const { return fn_; }
  BasicBlock* currentBlock() const { return bb_; }

  Operand emitAlloca(int slots = 1) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Alloca;
    inst->type = IRType::Ptr;
    inst->result = fn_->allocVReg();
    inst->allocSlots = slots > 0 ? slots : 1;
    int id = inst->result;
    // Place allocas at the entry block (before non-alloca instructions) for mem2reg readiness
    BasicBlock* entry = fn_->blocks.front().get();
    auto it = entry->insts.begin();
    while (it != entry->insts.end() && (*it)->op == Opcode::Alloca) ++it;
    entry->insts.insert(it, std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitLoad(Operand ptr, int width = 8, bool isUnsigned = false) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Load;
    inst->type = IRType::I64;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(ptr)};
    inst->memWidth = width;
    inst->memUnsigned = isUnsigned;
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  void emitStore(Operand val, Operand ptr, int width = 8) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Store;
    inst->type = IRType::Void;
    inst->args = {std::move(val), std::move(ptr)};
    inst->memWidth = width;
    bb_->insts.push_back(std::move(inst));
  }

  Operand emitGep(Operand base, Operand idx, int stride = 8) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Gep;
    inst->type = IRType::Ptr;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(base), std::move(idx)};
    inst->gepStride = stride;
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitBinary(Opcode op, Operand lhs, Operand rhs) {
    auto inst = std::make_unique<Inst>();
    inst->op = op;
    inst->type = IRType::I64;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(lhs), std::move(rhs)};
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitUnary(Opcode op, Operand val) {
    auto inst = std::make_unique<Inst>();
    inst->op = op;
    inst->type = IRType::I64;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(val)};
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitICmp(ICmpPred pred, Operand lhs, Operand rhs) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::ICmp;
    inst->type = IRType::I64;
    inst->pred = pred;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(lhs), std::move(rhs)};
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitCall(const std::string& callee, std::vector<Operand> args,
                   IRType retType = IRType::I64) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Call;
    inst->type = retType;
    inst->callee = callee;
    inst->args = std::move(args);
    int id = -1;
    if (retType != IRType::Void) {
      id = fn_->allocVReg();
      inst->result = id;
    }
    bb_->insts.push_back(std::move(inst));
    return id >= 0 ? Operand::makeVReg(id) : Operand::makeNone();
  }

  void emitBr(BasicBlock* target) {
    if (bb_->isTerminated()) return;
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Br;
    inst->targetTrue = target;
    bb_->insts.push_back(std::move(inst));
  }

  void emitCondBr(Operand cond, BasicBlock* trueBB, BasicBlock* falseBB) {
    if (bb_->isTerminated()) return;
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::CondBr;
    inst->args = {std::move(cond)};
    inst->targetTrue = trueBB;
    inst->targetFalse = falseBB;
    bb_->insts.push_back(std::move(inst));
  }

  void emitSwitch(Operand cond, BasicBlock* defBB,
                  std::vector<std::pair<int64_t, BasicBlock*>> cases) {
    if (bb_->isTerminated()) return;
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Switch;
    inst->args = {std::move(cond)};
    inst->switchDefault = defBB;
    inst->switchCases = std::move(cases);
    bb_->insts.push_back(std::move(inst));
  }

  void emitRet(Operand val = Operand::makeNone()) {
    if (bb_->isTerminated()) return;
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Ret;
    if (!val.isNone()) inst->args = {std::move(val)};
    bb_->insts.push_back(std::move(inst));
  }

 private:
  Function* fn_ = nullptr;
  BasicBlock* bb_ = nullptr;
};

const char* opcodeName(Opcode op);
const char* icmpPredName(ICmpPred pred);
const char* typeName(IRType ty);
std::string formatOperand(const Operand& op);
std::string formatInst(const Inst& inst);

void printModule(const Module& mod, std::ostream& os);
void exportCFG(const Module& mod, std::ostream& os);
bool verifyModule(const Module& mod, std::ostream& err);

}  // namespace cc98::ir
