#pragma once

#include <cassert>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast.hpp"
#include "ir.hpp"
#include "type.hpp"

namespace cc98::ir {

class IRGen {
 public:
  std::unique_ptr<Module> generate(TranslationUnit* root) {
    mod_ = std::make_unique<Module>();
    scopes_.clear();
    pushScope();
    for (auto* decl : root->decls) {
      genTopLevel(decl);
    }
    popScope();
    for (auto& fn : mod_->functions) {
      if (!fn->isDecl) fn->rebuildCFG();
    }
    return std::move(mod_);
  }

 private:
  struct VarBinding {
    Operand addr;   // Ptr operand (alloca VReg or Global)
    Type* type;     // C Type
    bool isArrayParam = false;
  };

  struct LoopTargets {
    BasicBlock* continueBB;
    BasicBlock* breakBB;
  };

  void pushScope() { scopes_.emplace_back(); }
  void popScope() { scopes_.pop_back(); }

  void bindVar(const std::string& name, VarBinding binding) {
    scopes_.back()[name] = std::move(binding);
  }

  VarBinding* lookupVar(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      auto found = it->find(name);
      if (found != it->end()) return &found->second;
    }
    return nullptr;
  }

  BasicBlock* getOrCreateUserLabel(const std::string& name) {
    auto it = userLabels_.find(name);
    if (it != userLabels_.end()) return it->second;
    BasicBlock* bb = curFn_->createBlock("label." + name);
    userLabels_[name] = bb;
    return bb;
  }

  // ---- Type parsing helpers (mirroring frontend Type) ----
  static int arrayTotalSlots(Type* ty) {
    if (!ty->is_array()) return 1;
    int total = 1;
    Type* cur = ty;
    while (cur && cur->is_array()) {
      int len = cur->getSize() / (cur->getBaseTy() ? cur->getBaseTy()->getSize() : 8);
      if (len <= 0) len = 1;
      total *= len;
      cur = cur->getBaseTy();
    }
    return total;
  }

  static int elementStrideBytes(Type* ty) {
    if (!ty) return 8;
    if (ty->is_array() || ty->is_pointer()) {
      Type* base = ty->getBaseTy();
      if (!base) return 8;
      if (base->is_array()) return arrayTotalSlots(base) * 8;
      return 8;
    }
    return 8;
  }

  Type* parseFullSpecs(DeclarationSpecifierList* n) {
    return parseFullSpecs(n->specs);
  }

  Type* parseFullSpecs(const std::vector<DeclarationSpecifier*>& specs) {
    Type* typ = &ty_int;
    for (auto* s : specs) {
      if (auto* ts = dyn_cast<TypeSpecifier>(s)) {
        if (auto* bts = dyn_cast<BuiltinTypeSpecifier>(ts)) {
          switch (bts->type) {
            case BuiltinTypeSpecifier::VOID: typ = &ty_void; break;
            case BuiltinTypeSpecifier::BOOL: typ = &ty_bool; break;
            case BuiltinTypeSpecifier::CHAR: typ = &ty_char; break;
            case BuiltinTypeSpecifier::SHORT: typ = &ty_short; break;
            case BuiltinTypeSpecifier::INT: typ = &ty_int; break;
            case BuiltinTypeSpecifier::LONG: typ = &ty_long; break;
            case BuiltinTypeSpecifier::FLOAT: typ = &ty_float; break;
            case BuiltinTypeSpecifier::DOUBLE: typ = &ty_double; break;
            default: break;
          }
        }
      }
    }
    return typ;
  }

  Type* parsePointer(Pointer* n, Type* base) {
    Type* typ = base->pointer_to();
    if (n->pointer) return parsePointer(n->pointer, typ);
    return typ;
  }

  struct ParsedDecl {
    std::string name;
    Type* type = nullptr;
    std::vector<std::pair<std::string, Type*>> params;
  };

  ParsedDecl parseDeclarator(Declarator* n, Type* base) {
    Type* typ = base;
    if (n->pointer) typ = parsePointer(n->pointer, typ);
    return parseDirectDeclarator(n->decl, typ);
  }

  int evalConstExpr(Expression* e) {
    if (auto* ci = dyn_cast<ConstantI>(e)) return ci->val;
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) return evalConstExpr(p->expr);
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      int v = evalConstExpr(u->expr);
      if (u->op == UnaryExpressionOnExpr::U_NEG_OP) return -v;
      if (u->op == UnaryExpressionOnExpr::U_POS_OP) return v;
      if (u->op == UnaryExpressionOnExpr::U_REV_OP) return ~v;
      if (u->op == UnaryExpressionOnExpr::U_NOT_OP) return !v;
    }
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      int l = evalConstExpr(a->lhs);
      int r = evalConstExpr(a->rhs);
      switch (a->op) {
        case ArithmeticExpression::A_ADD_OP: return l + r;
        case ArithmeticExpression::A_SUB_OP: return l - r;
        case ArithmeticExpression::A_MUL_OP: return l * r;
        case ArithmeticExpression::A_DIV_OP: return r ? l / r : 0;
        case ArithmeticExpression::A_MOD_OP: return r ? l % r : 0;
        default: break;
      }
    }
    return 0;
  }

  ParsedDecl parseDirectDeclarator(DirectDeclarator* n, Type* base) {
    if (auto* id = dyn_cast<IdentifierDeclarator>(n)) {
      return {id->name(), base, {}};
    }
    if (auto* p = dyn_cast<ParenthesizedDeclarator>(n)) {
      return parseDeclarator(p->decl, base);
    }
    if (auto* arr = dyn_cast<ArrayDeclarator>(n)) {
      int len = arr->expr ? evalConstExpr(arr->expr) : 1;
      return parseDirectDeclarator(arr->decl, base->array_of(len));
    }
    if (auto* fn = dyn_cast<FunctionDeclarator>(n)) {
      Type* fty = base->func_type();
      std::vector<std::pair<std::string, Type*>> params;
      if (fn->params) {
        for (auto* p : fn->params->params) {
          Type* pbase = parseFullSpecs(p->declSpecs);
          if (p->decl) {
            ParsedDecl pd = parseDeclarator(p->decl, pbase);
            params.push_back({pd.name, pd.type});
          } else {
            params.push_back({"", pbase});
          }
        }
      }
      ParsedDecl res = parseDirectDeclarator(fn->decl, fty);
      res.params = std::move(params);
      return res;
    }
    throw std::runtime_error("unsupported declarator in IRGen");
  }

  // ---- Top-level ----
  void genTopLevel(Node* n) {
    if (auto* fn = dyn_cast<FunctionDefinition>(n)) {
      genFunction(fn);
    } else if (auto* decl = dyn_cast<NormalDeclaration>(n)) {
      genGlobalDecl(decl);
    }
  }

  void genGlobalDecl(NormalDeclaration* n) {
    Type* base = parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      ParsedDecl pd = parseDeclarator(initDecl->decl, base);
      if (pd.type->is_function()) {
        if (!mod_->findFunction(pd.name)) {
          IRType retTy = (base->getKind() == Type::TY_VOID) ? IRType::Void : IRType::I64;
          Function* f = mod_->createFunction(pd.name, retTy, true);
          for (size_t i = 0; i < pd.params.size(); ++i) {
            f->params.push_back({pd.params[i].first, static_cast<int>(i), IRType::I64});
          }
        }
      } else {
        GlobalVar gv;
        gv.name = pd.name;
        gv.slots = pd.type->is_array() ? arrayTotalSlots(pd.type) : 1;
        if (initDecl->initializer) {
          if (auto* ei = dyn_cast<ExpressionInitializer>(initDecl->initializer)) {
            gv.initVal = evalConstExpr(ei->expr);
            gv.hasInit = true;
          }
        }
        mod_->globals.push_back(gv);
        bindVar(pd.name, {Operand::makeGlobal(pd.name), pd.type, false});
      }
    }
  }

  void genFunction(FunctionDefinition* n) {
    Type* retBase = parseFullSpecs(n->declSpecs);
    ParsedDecl pd = parseDeclarator(n->decl, retBase);
    IRType retTy = (retBase->getKind() == Type::TY_VOID) ? IRType::Void : IRType::I64;

    Function* fn = mod_->findFunction(pd.name);
    if (fn && fn->isDecl) {
      fn->isDecl = false;
      fn->retType = retTy;
      fn->params.clear();
      fn->blocks.clear();
      fn->nextVReg = 0;
      fn->nextBlockId = 0;
    } else {
      fn = mod_->createFunction(pd.name, retTy, false);
    }

    curFn_ = fn;
    userLabels_.clear();
    loopStack_.clear();

    BasicBlock* entry = fn->createBlock("entry");
    builder_.setInsertPoint(fn, entry);

    pushScope();
    // Allocate param vregs and spill them to allocas so mem2reg can uniformly promote them
    for (const auto& [pname, ptype] : pd.params) {
      int vreg = fn->allocVReg();
      IRType irTy = (ptype->is_pointer() || ptype->is_array()) ? IRType::Ptr : IRType::I64;
      fn->params.push_back({pname, vreg, irTy});
      if (!pname.empty()) {
        Operand slot = builder_.emitAlloca(1);
        builder_.emitStore(Operand::makeVReg(vreg), slot);
        // Array parameter in C decays to pointer to first element
        bool isArrParam = ptype->is_array();
        bindVar(pname, {slot, ptype, isArrParam});
      }
    }

    genStmt(n->body);

    // Ensure current block is terminated
    if (!builder_.currentBlock()->isTerminated()) {
      if (retTy == IRType::Void)
        builder_.emitRet();
      else
        builder_.emitRet(Operand::makeImm(0));
    }

    // Ensure any user-defined blocks that ended up empty/unterminated are valid
    for (auto& bb : fn->blocks) {
      if (!bb->isTerminated()) {
        builder_.setInsertPoint(fn, bb.get());
        if (retTy == IRType::Void)
          builder_.emitRet();
        else
          builder_.emitRet(Operand::makeImm(0));
      }
    }

    popScope();
    curFn_ = nullptr;
  }

  // ---- Statements ----
  void genStmt(Node* n) {
    if (!n) return;
    if (auto* cs = dyn_cast<CompoundStatement>(n)) {
      pushScope();
      for (auto* item : cs->blockItems) {
        if (builder_.currentBlock()->isTerminated()) {
          // Only continue emitting if there's a label inside; create an unreachable block
          BasicBlock* dead = curFn_->createBlock("unreachable");
          builder_.setInsertPoint(curFn_, dead);
        }
        genStmt(item);
      }
      popScope();
      return;
    }
    if (auto* decl = dyn_cast<NormalDeclaration>(n)) {
      genLocalDecl(decl);
      return;
    }
    if (auto* es = dyn_cast<ExpressionStatement>(n)) {
      if (es->expr) genExpr(es->expr);
      return;
    }
    if (auto* ifs = dyn_cast<IfStatement>(n)) {
      Operand cond = genExpr(ifs->cond);
      BasicBlock* thenBB = curFn_->createBlock("if.then");
      BasicBlock* elseBB = ifs->els ? curFn_->createBlock("if.else") : nullptr;
      BasicBlock* endBB = curFn_->createBlock("if.end");
      builder_.emitCondBr(cond, thenBB, elseBB ? elseBB : endBB);

      builder_.setInsertPoint(curFn_, thenBB);
      genStmt(ifs->then);
      builder_.emitBr(endBB);

      if (ifs->els) {
        builder_.setInsertPoint(curFn_, elseBB);
        genStmt(ifs->els);
        builder_.emitBr(endBB);
      }
      builder_.setInsertPoint(curFn_, endBB);
      return;
    }
    if (auto* ws = dyn_cast<WhileStatement>(n)) {
      BasicBlock* condBB = curFn_->createBlock("while.cond");
      BasicBlock* bodyBB = curFn_->createBlock("while.body");
      BasicBlock* endBB = curFn_->createBlock("while.end");
      builder_.emitBr(condBB);

      builder_.setInsertPoint(curFn_, condBB);
      Operand cond = genExpr(ws->cond);
      builder_.emitCondBr(cond, bodyBB, endBB);

      loopStack_.push_back({condBB, endBB});
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(ws->body);
      builder_.emitBr(condBB);
      loopStack_.pop_back();

      builder_.setInsertPoint(curFn_, endBB);
      return;
    }
    if (auto* dws = dyn_cast<DoWhileStatement>(n)) {
      BasicBlock* bodyBB = curFn_->createBlock("do.body");
      BasicBlock* condBB = curFn_->createBlock("do.cond");
      BasicBlock* endBB = curFn_->createBlock("do.end");
      builder_.emitBr(bodyBB);

      loopStack_.push_back({condBB, endBB});
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(dws->body);
      builder_.emitBr(condBB);
      loopStack_.pop_back();

      builder_.setInsertPoint(curFn_, condBB);
      Operand cond = genExpr(dws->cond);
      builder_.emitCondBr(cond, bodyBB, endBB);

      builder_.setInsertPoint(curFn_, endBB);
      return;
    }
    if (auto* fs = dyn_cast<ForStatement>(n)) {
      pushScope();
      if (fs->decl)
        genStmt(fs->decl);
      else if (fs->init)
        genExpr(fs->init);

      BasicBlock* condBB = curFn_->createBlock("for.cond");
      BasicBlock* bodyBB = curFn_->createBlock("for.body");
      BasicBlock* incBB = curFn_->createBlock("for.inc");
      BasicBlock* endBB = curFn_->createBlock("for.end");
      builder_.emitBr(condBB);

      builder_.setInsertPoint(curFn_, condBB);
      if (fs->cond) {
        Operand cond = genExpr(fs->cond);
        builder_.emitCondBr(cond, bodyBB, endBB);
      } else {
        builder_.emitBr(bodyBB);
      }

      loopStack_.push_back({incBB, endBB});
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(fs->body);
      builder_.emitBr(incBB);
      loopStack_.pop_back();

      builder_.setInsertPoint(curFn_, incBB);
      if (fs->inc) genExpr(fs->inc);
      builder_.emitBr(condBB);

      builder_.setInsertPoint(curFn_, endBB);
      popScope();
      return;
    }
    if (isa<BreakStatement>(n)) {
      assert(!loopStack_.empty() && "break outside loop");
      builder_.emitBr(loopStack_.back().breakBB);
      return;
    }
    if (isa<ContinueStatement>(n)) {
      assert(!loopStack_.empty() && "continue outside loop");
      builder_.emitBr(loopStack_.back().continueBB);
      return;
    }
    if (auto* rs = dyn_cast<ReturnStatement>(n)) {
      if (rs->expr) {
        Operand val = genExpr(rs->expr);
        builder_.emitRet(val);
      } else {
        builder_.emitRet();
      }
      return;
    }
    if (auto* gs = dyn_cast<GotoStatement>(n)) {
      builder_.emitBr(getOrCreateUserLabel(gs->label));
      return;
    }
    if (auto* ls = dyn_cast<LabeledStatement>(n)) {
      BasicBlock* lblBB = getOrCreateUserLabel(ls->label);
      builder_.emitBr(lblBB);
      builder_.setInsertPoint(curFn_, lblBB);
      genStmt(ls->stmt);
      return;
    }
  }

  void genLocalDecl(NormalDeclaration* n) {
    Type* base = parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      ParsedDecl pd = parseDeclarator(initDecl->decl, base);
      if (pd.type->is_function()) continue;
      int slots = pd.type->is_array() ? arrayTotalSlots(pd.type) : 1;
      Operand addr = builder_.emitAlloca(slots);
      bindVar(pd.name, {addr, pd.type, false});
      if (initDecl->initializer) {
        if (auto* ei = dyn_cast<ExpressionInitializer>(initDecl->initializer)) {
          Operand val = genExpr(ei->expr);
          builder_.emitStore(val, addr);
        }
      }
    }
  }

  // ---- LValue address computation ----
  struct LValInfo {
    Operand addr;
    Type* type = nullptr;
  };

  LValInfo genLValue(Expression* e) {
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) {
      return genLValue(p->expr);
    }
    if (auto* id = dyn_cast<Identifier>(e)) {
      VarBinding* vb = lookupVar(id->name);
      if (!vb) throw std::runtime_error(std::string("undefined variable: ") + id->name);
      if (vb->isArrayParam) {
        // Array parameter holds the base pointer in its alloca slot
        Operand basePtr = builder_.emitLoad(vb->addr);
        return {basePtr, vb->type};
      }
      return {vb->addr, vb->type};
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_DEREF_OP) {
        Operand ptr = genExpr(u->expr);
        return {ptr, &ty_int};
      }
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      // Base can be an array (address directly) or pointer (load pointer value)
      Type* baseType = nullptr;
      Operand basePtr;
      if (auto* id = dyn_cast<Identifier>(idx->expr)) {
        VarBinding* vb = lookupVar(id->name);
        if (!vb) throw std::runtime_error(std::string("undefined variable: ") + id->name);
        baseType = vb->type;
        if (vb->type->is_array() && !vb->isArrayParam) {
          basePtr = vb->addr;
        } else {
          basePtr = builder_.emitLoad(vb->addr);
        }
      } else if (isa<PostfixExpressionIndexOp>(idx->expr)) {
        LValInfo inner = genLValue(idx->expr);
        baseType = inner.type;
        basePtr = (baseType && baseType->is_array()) ? inner.addr : builder_.emitLoad(inner.addr);
      } else {
        basePtr = genExpr(idx->expr);
        baseType = ty_int.pointer_to();
      }
      Operand indexVal = genExpr(idx->index);
      int stride = elementStrideBytes(baseType);
      Operand elemAddr = builder_.emitGep(basePtr, indexVal, stride);
      Type* elemType = (baseType && baseType->getBaseTy()) ? baseType->getBaseTy() : &ty_int;
      return {elemAddr, elemType};
    }
    throw std::runtime_error("expression is not an lvalue");
  }

  // ---- Expressions ----
  Operand genExpr(Expression* e) {
    if (auto* ci = dyn_cast<ConstantI>(e)) {
      return Operand::makeImm(ci->val);
    }
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) {
      return genExpr(p->expr);
    }
    if (auto* id = dyn_cast<Identifier>(e)) {
      VarBinding* vb = lookupVar(id->name);
      if (!vb) throw std::runtime_error(std::string("undefined variable: ") + id->name);
      if (vb->type->is_array() && !vb->isArrayParam) {
        return vb->addr;  // array decays to pointer
      }
      return builder_.emitLoad(vb->addr);
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      LValInfo lv = genLValue(idx);
      if (lv.type && lv.type->is_array()) return lv.addr;
      return builder_.emitLoad(lv.addr);
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      return genExpr(ce->expr);
    }
    if (auto* comma = dyn_cast<CommaExpression>(e)) {
      Operand res = Operand::makeImm(0);
      for (auto* sub : comma->exprs) res = genExpr(sub);
      return res;
    }
    if (auto* condE = dyn_cast<ConditionalExpression>(e)) {
      Operand tmpSlot = builder_.emitAlloca(1);
      Operand c = genExpr(condE->cond);
      BasicBlock* thenBB = curFn_->createBlock("tern.then");
      BasicBlock* elseBB = curFn_->createBlock("tern.else");
      BasicBlock* endBB = curFn_->createBlock("tern.end");
      builder_.emitCondBr(c, thenBB, elseBB);

      builder_.setInsertPoint(curFn_, thenBB);
      builder_.emitStore(genExpr(condE->then), tmpSlot);
      builder_.emitBr(endBB);

      builder_.setInsertPoint(curFn_, elseBB);
      builder_.emitStore(genExpr(condE->els), tmpSlot);
      builder_.emitBr(endBB);

      builder_.setInsertPoint(curFn_, endBB);
      return builder_.emitLoad(tmpSlot);
    }
    if (auto* inc = dyn_cast<PostfixExpressionIncOp>(e)) {
      LValInfo lv = genLValue(inc->expr);
      Operand oldVal = builder_.emitLoad(lv.addr);
      Operand newVal = builder_.emitBinary(Opcode::Add, oldVal, Operand::makeImm(1));
      builder_.emitStore(newVal, lv.addr);
      return oldVal;
    }
    if (auto* dec = dyn_cast<PostfixExpressionDecOp>(e)) {
      LValInfo lv = genLValue(dec->expr);
      Operand oldVal = builder_.emitLoad(lv.addr);
      Operand newVal = builder_.emitBinary(Opcode::Sub, oldVal, Operand::makeImm(1));
      builder_.emitStore(newVal, lv.addr);
      return oldVal;
    }
    if (auto* call = dyn_cast<PostfixExpressionCallOp>(e)) {
      auto* fnId = dyn_cast<Identifier>(call->expr);
      if (!fnId) throw std::runtime_error("indirect function calls not yet supported in IRGen");
      std::vector<Operand> args;
      if (call->args) {
        for (auto* a : *call->args) args.push_back(genExpr(a));
      }
      Function* target = mod_->findFunction(fnId->name);
      IRType retTy = target ? target->retType : IRType::I64;
      return builder_.emitCall(fnId->name, std::move(args), retTy);
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      switch (u->op) {
        case UnaryExpressionOnExpr::U_INC_OP: {
          LValInfo lv = genLValue(u->expr);
          Operand v = builder_.emitBinary(Opcode::Add, builder_.emitLoad(lv.addr), Operand::makeImm(1));
          builder_.emitStore(v, lv.addr);
          return v;
        }
        case UnaryExpressionOnExpr::U_DEC_OP: {
          LValInfo lv = genLValue(u->expr);
          Operand v = builder_.emitBinary(Opcode::Sub, builder_.emitLoad(lv.addr), Operand::makeImm(1));
          builder_.emitStore(v, lv.addr);
          return v;
        }
        case UnaryExpressionOnExpr::U_ADDR_OP:
          return genLValue(u->expr).addr;
        case UnaryExpressionOnExpr::U_DEREF_OP:
          return builder_.emitLoad(genExpr(u->expr));
        case UnaryExpressionOnExpr::U_POS_OP:
          return genExpr(u->expr);
        case UnaryExpressionOnExpr::U_NEG_OP:
          return builder_.emitUnary(Opcode::Neg, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_REV_OP:
          return builder_.emitUnary(Opcode::Not, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_NOT_OP:
          return builder_.emitUnary(Opcode::LNot, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_SIZEOF_OP:
          return Operand::makeImm(8);
      }
    }
    if (isa<UnaryExpressionOnType>(e)) {
      return Operand::makeImm(8);
    }
    if (auto* assign = dyn_cast<AssignmentExpression>(e)) {
      LValInfo lv = genLValue(assign->lhs);
      Operand rhs = genExpr(assign->rhs);
      if (assign->op == AssignmentExpression::ASSIGN) {
        builder_.emitStore(rhs, lv.addr);
        return rhs;
      }
      Operand cur = builder_.emitLoad(lv.addr);
      Opcode op = Opcode::Add;
      switch (assign->op) {
        case AssignmentExpression::ADD_ASSIGN: op = Opcode::Add; break;
        case AssignmentExpression::SUB_ASSIGN: op = Opcode::Sub; break;
        case AssignmentExpression::MUL_ASSIGN: op = Opcode::Mul; break;
        case AssignmentExpression::DIV_ASSIGN: op = Opcode::SDiv; break;
        case AssignmentExpression::MOD_ASSIGN: op = Opcode::SRem; break;
        case AssignmentExpression::LEFT_ASSIGN: op = Opcode::Shl; break;
        case AssignmentExpression::RIGHT_ASSIGN: op = Opcode::AShr; break;
        case AssignmentExpression::AND_ASSIGN: op = Opcode::And; break;
        case AssignmentExpression::XOR_ASSIGN: op = Opcode::Xor; break;
        case AssignmentExpression::OR_ASSIGN: op = Opcode::Or; break;
        default: break;
      }
      Operand res = builder_.emitBinary(op, cur, rhs);
      builder_.emitStore(res, lv.addr);
      return res;
    }
    if (auto* bin = dyn_cast<ArithmeticExpression>(e)) {
      if (bin->op == ArithmeticExpression::L_AND_OP) {
        Operand slot = builder_.emitAlloca(1);
        Operand lhs = genExpr(bin->lhs);
        BasicBlock* rhsBB = curFn_->createBlock("land.rhs");
        BasicBlock* falseBB = curFn_->createBlock("land.false");
        BasicBlock* endBB = curFn_->createBlock("land.end");
        builder_.emitCondBr(lhs, rhsBB, falseBB);

        builder_.setInsertPoint(curFn_, rhsBB);
        Operand rhs = genExpr(bin->rhs);
        Operand rhsBool = builder_.emitICmp(ICmpPred::NE, rhs, Operand::makeImm(0));
        builder_.emitStore(rhsBool, slot);
        builder_.emitBr(endBB);

        builder_.setInsertPoint(curFn_, falseBB);
        builder_.emitStore(Operand::makeImm(0), slot);
        builder_.emitBr(endBB);

        builder_.setInsertPoint(curFn_, endBB);
        return builder_.emitLoad(slot);
      }
      if (bin->op == ArithmeticExpression::L_OR_OP) {
        Operand slot = builder_.emitAlloca(1);
        Operand lhs = genExpr(bin->lhs);
        BasicBlock* trueBB = curFn_->createBlock("lor.true");
        BasicBlock* rhsBB = curFn_->createBlock("lor.rhs");
        BasicBlock* endBB = curFn_->createBlock("lor.end");
        builder_.emitCondBr(lhs, trueBB, rhsBB);

        builder_.setInsertPoint(curFn_, trueBB);
        builder_.emitStore(Operand::makeImm(1), slot);
        builder_.emitBr(endBB);

        builder_.setInsertPoint(curFn_, rhsBB);
        Operand rhs = genExpr(bin->rhs);
        Operand rhsBool = builder_.emitICmp(ICmpPred::NE, rhs, Operand::makeImm(0));
        builder_.emitStore(rhsBool, slot);
        builder_.emitBr(endBB);

        builder_.setInsertPoint(curFn_, endBB);
        return builder_.emitLoad(slot);
      }

      Operand lhs = genExpr(bin->lhs);
      Operand rhs = genExpr(bin->rhs);
      switch (bin->op) {
        case ArithmeticExpression::A_ADD_OP: return builder_.emitBinary(Opcode::Add, lhs, rhs);
        case ArithmeticExpression::A_SUB_OP: return builder_.emitBinary(Opcode::Sub, lhs, rhs);
        case ArithmeticExpression::A_MUL_OP: return builder_.emitBinary(Opcode::Mul, lhs, rhs);
        case ArithmeticExpression::A_DIV_OP: return builder_.emitBinary(Opcode::SDiv, lhs, rhs);
        case ArithmeticExpression::A_MOD_OP: return builder_.emitBinary(Opcode::SRem, lhs, rhs);
        case ArithmeticExpression::A_LEFT_OP: return builder_.emitBinary(Opcode::Shl, lhs, rhs);
        case ArithmeticExpression::A_RIGHT_OP: return builder_.emitBinary(Opcode::AShr, lhs, rhs);
        case ArithmeticExpression::B_AND_OP: return builder_.emitBinary(Opcode::And, lhs, rhs);
        case ArithmeticExpression::B_XOR_OP: return builder_.emitBinary(Opcode::Xor, lhs, rhs);
        case ArithmeticExpression::B_OR_OP: return builder_.emitBinary(Opcode::Or, lhs, rhs);
        case ArithmeticExpression::R_LT_OP: return builder_.emitICmp(ICmpPred::LT, lhs, rhs);
        case ArithmeticExpression::R_GT_OP: return builder_.emitICmp(ICmpPred::GT, lhs, rhs);
        case ArithmeticExpression::R_LE_OP: return builder_.emitICmp(ICmpPred::LE, lhs, rhs);
        case ArithmeticExpression::R_GE_OP: return builder_.emitICmp(ICmpPred::GE, lhs, rhs);
        case ArithmeticExpression::E_EQ_OP: return builder_.emitICmp(ICmpPred::EQ, lhs, rhs);
        case ArithmeticExpression::E_NE_OP: return builder_.emitICmp(ICmpPred::NE, lhs, rhs);
        default: break;
      }
    }
    throw std::runtime_error("unsupported expression in IRGen");
  }

  std::unique_ptr<Module> mod_;
  IRBuilder builder_;
  Function* curFn_ = nullptr;
  std::vector<std::unordered_map<std::string, VarBinding>> scopes_;
  std::vector<LoopTargets> loopStack_;
  std::unordered_map<std::string, BasicBlock*> userLabels_;
};

}  // namespace cc98::ir
