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
  DynAlloca,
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
  // Unsigned integer division
  UDiv,
  URem,
  // IEEE-754 double arithmetic (values carried as raw 64-bit bit patterns in GPRs)
  FAdd,
  FSub,
  FMul,
  FDiv,
  FNeg,
  FCmp,
  SIToFP,
  FPToSI,
  UIToFP,
  FPToUI,
  F32Pack,    // double carrier -> ABI binary32 bits
  F32Unpack,  // ABI binary32 bits -> double carrier
  F32Round,   // explicit float rounding point
  // Variadic function support: args[0] = pointer to va_list
  VaStart,
  // Second eightbyte of a small struct returned in registers (must directly follow its Call)
  CallRet2,
};

enum class ICmpPred {
  LT,
  LE,
  GT,
  GE,
  EQ,
  NE,
  ULT,
  ULE,
  UGT,
  UGE,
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
  int allocAlign = 8;
  bool memVolatile = false;
  bool fp32 = false;  // round the operation itself to binary32
  int gepStride = 8;       // for Gep (bytes per index step)
  int memWidth = 8;        // for Load / Store (1 = i8, 4 = i32, 8 = i64)
  bool memUnsigned = false;  // for Load: zero-extend (movzbq/lbu) instead of sign-extend
  bool memFloat32 = false;   // for Load/Store: memory holds an IEEE single (converted to/from double)

  BasicBlock* targetTrue = nullptr;   // for Br / CondBr
  BasicBlock* targetFalse = nullptr;  // for CondBr
  BasicBlock* switchDefault = nullptr;  // for Switch
  // Call ABI metadata
  std::vector<bool> argFloat;  // per real argument: passed in XMM register
  bool retFloat = false;       // result returned in %xmm0
  int retExt = 0;              // 0 none, 1 sext8, 2 zext8, 3 sext16, 4 zext16, 5 sext32, 6 zext32
  bool indirect = false;       // indirect call: args[0] is the function pointer
  std::vector<bool> argStack;  // per real argument: forced onto the stack (memory-class struct chunk)
  int ret2 = 0;                // Call: second return eightbyte kind (0 none, 1 INTEGER, 2 SSE)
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
  bool isFloat = false;
  bool onStack = false;  // memory-class struct chunk passed on the stack
  int extWidth = 0;      // 1/2/4 if narrow integer param needs SysV sign/zero-ext in prologue
  bool extUnsigned = false;
};

struct Function {
  std::string name;
  IRType retType = IRType::I64;
  bool isDecl = false;
  bool isVariadic = false;
  bool retFloat = false;
  bool isStatic = false;
  int ret2 = 0;  // second return eightbyte kind for small struct returns (0 none, 1 INTEGER, 2 SSE)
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

// One piece of a global variable's static initializer image
struct DataItem {
  enum class Kind { Int, Sym, Zero };
  Kind kind = Kind::Int;
  int size = 8;        // bytes (Int: 1/2/4/8; Sym: 8; Zero: number of zero bytes)
  int64_t val = 0;     // Int value, or Sym addend
  std::string sym;     // Sym name
};

struct GlobalVar {
  std::string name;
  int size = 8;        // total size in bytes
  int align = 8;
  bool isStatic = false;
  bool hasInit = false;
  std::vector<DataItem> data;  // initializer image (must sum to `size` bytes when hasInit)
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

  Operand emitAlloca(int slots = 1, int align = 8) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Alloca;
    inst->type = IRType::Ptr;
    inst->result = fn_->allocVReg();
    inst->allocSlots = slots > 0 ? slots : 1;
    inst->allocAlign = align < 8 ? 8 : align;
    int id = inst->result;
    // Place allocas at the entry block (before non-alloca instructions) for mem2reg readiness
    BasicBlock* entry = fn_->blocks.front().get();
    auto it = entry->insts.begin();
    while (it != entry->insts.end() && (*it)->op == Opcode::Alloca) ++it;
    entry->insts.insert(it, std::move(inst));
    return Operand::makeVReg(id);
  }

  Operand emitLoad(Operand ptr, int width = 8, bool isUnsigned = false, bool vol = false) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Load;
    inst->type = IRType::I64;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(ptr)};
    inst->memWidth = width;
    inst->memVolatile = vol;
    inst->memUnsigned = isUnsigned;
    int id = inst->result;
    bb_->insts.push_back(std::move(inst));
    return Operand::makeVReg(id);
  }

  void emitStore(Operand val, Operand ptr, int width = 8, bool vol = false) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Store;
    inst->type = IRType::Void;
    inst->args = {std::move(val), std::move(ptr)};
    inst->memWidth = width;
    inst->memVolatile = vol;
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

  Operand emitSelect(Operand cond, Operand tVal, Operand fVal) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::Select;
    inst->type = IRType::I64;
    inst->result = fn_->allocVReg();
    inst->args = {std::move(cond), std::move(tVal), std::move(fVal)};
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

  Inst* lastInst() const { return bb_->insts.empty() ? nullptr : bb_->insts.back().get(); }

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
