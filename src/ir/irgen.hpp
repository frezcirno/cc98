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
#include "sema.hpp"
#include "type.hpp"

namespace cc98::ir {

class IRGen {
 public:
  std::unique_ptr<Module> generate(TranslationUnit* root) {
    mod_ = std::make_unique<Module>();
    sema_.reset();
    scopes_.clear();
    strCounter_ = 0;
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

  struct SwitchContext {
    BasicBlock* endBB = nullptr;
    BasicBlock* defaultBB = nullptr;
    std::unordered_map<const CaseStatement*, BasicBlock*> caseBlocks;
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

  // ---- Top-level ----
  void genTopLevel(Node* n) {
    if (auto* fn = dyn_cast<FunctionDefinition>(n)) {
      genFunction(fn);
    } else if (auto* decl = dyn_cast<NormalDeclaration>(n)) {
      genGlobalDecl(decl);
    }
  }

  // Merge adjacent C99 string literals like `"foo"\n  "bar"` into `"foobar"`.
  static std::string normalizeStringLiteral(const std::string& raw) {
    std::string out = "\"";
    bool inQuotes = false;
    for (size_t i = 0; i < raw.size(); ++i) {
      char c = raw[i];
      if (!inQuotes) {
        if (c == '"') inQuotes = true;
      } else {
        if (c == '\\' && i + 1 < raw.size()) {
          out.push_back(c);
          out.push_back(raw[++i]);
        } else if (c == '"') {
          inQuotes = false;
        } else {
          out.push_back(c);
        }
      }
    }
    out.push_back('"');
    return out;
  }

  void genGlobalDecl(NormalDeclaration* n) {
    bool isTypedef = sema_.hasTypedefSpec(n->declSpecs);
    Type* base = sema_.parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      frontend::ParsedDecl pd = sema_.parseDeclarator(initDecl->decl, base);
      if (isTypedef) {
        sema_.registerTypedef(pd.name, pd.type);
        continue;
      }
      if (pd.type->is_function()) {
        if (!mod_->findFunction(pd.name)) {
          Type* actualRet = pd.type->getReturnType() ? pd.type->getReturnType() : base;
          IRType retTy = (actualRet->getKind() == Type::TY_VOID) ? IRType::Void : IRType::I64;
          Function* f = mod_->createFunction(pd.name, retTy, true);
          for (size_t i = 0; i < pd.params.size(); ++i) {
            f->params.push_back({pd.params[i].first, static_cast<int>(i), IRType::I64});
          }
        }
      } else {
        if (sema_.hasExternSpec(n->declSpecs) && !initDecl->initializer) {
          bindVar(pd.name, {Operand::makeGlobal(pd.name), pd.type, false});
          continue;
        }
        GlobalVar* existing = nullptr;
        for (auto& g : mod_->globals) {
          if (g.name == pd.name) {
            existing = &g;
            break;
          }
        }
        GlobalVar gv;
        gv.name = pd.name;
        gv.slots = sema_.typeSlots(pd.type);
        if (initDecl->initializer) {
          bool isCharArr = pd.type->is_array() && pd.type->getBaseTy() &&
                           pd.type->getBaseTy()->getKind() == Type::TY_CHAR;
          if (isCharArr && extractStringInit(initDecl->initializer)) {
            gv.initStr = normalizeStringLiteral(extractStringInit(initDecl->initializer)->val);
            gv.hasInit = true;
          } else if (auto* ei = dyn_cast<ExpressionInitializer>(initDecl->initializer)) {
            if (auto* sl = dyn_cast<StringLiteral>(ei->expr)) {
              std::string label = ".Lstr." + std::to_string(strCounter_++);
              mod_->strings.push_back({label, normalizeStringLiteral(sl->val)});
              gv.initSym = label;
              gv.hasInit = true;
            } else if (auto* u = dyn_cast<UnaryExpressionOnExpr>(ei->expr)) {
              if (u->op == UnaryExpressionOnExpr::U_ADDR_OP) {
                if (auto* id = dyn_cast<Identifier>(u->expr)) {
                  gv.initSym = id->name;
                  gv.hasInit = true;
                }
              }
            }
            if (!gv.hasInit) {
              gv.initVal = sema_.evalConstExpr(ei->expr);
              gv.hasInit = true;
            }
          } else if (auto* ni = dyn_cast<NestedInitializer>(initDecl->initializer)) {
            if (ni->initializers) {
              for (auto* elem : *ni->initializers) {
                if (auto* ei = dyn_cast<ExpressionInitializer>(elem)) {
                  gv.initList.push_back(sema_.evalConstExpr(ei->expr));
                }
              }
              if (static_cast<int>(gv.initList.size()) > gv.slots) {
                gv.slots = static_cast<int>(gv.initList.size());
              }
              gv.hasInit = !gv.initList.empty();
            }
          }
        }
        if (existing) {
          if (gv.slots > existing->slots) existing->slots = gv.slots;
          if (gv.hasInit) {
            existing->initVal = gv.initVal;
            existing->initSym = gv.initSym;
            existing->initStr = gv.initStr;
            existing->initList = gv.initList;
            existing->hasInit = true;
          }
        } else {
          mod_->globals.push_back(gv);
        }
        bindVar(pd.name, {Operand::makeGlobal(pd.name), pd.type, false});
      }
    }
  }

  void genFunction(FunctionDefinition* n) {
    Type* retBase = sema_.parseFullSpecs(n->declSpecs);
    frontend::ParsedDecl pd = sema_.parseDeclarator(n->decl, retBase);
    Type* actualRet = pd.type->getReturnType() ? pd.type->getReturnType() : retBase;
    IRType retTy = (actualRet->getKind() == Type::TY_VOID) ? IRType::Void : IRType::I64;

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
    breakTargets_.clear();
    continueTargets_.clear();
    switchStack_.clear();

    BasicBlock* entry = fn->createBlock("entry");
    builder_.setInsertPoint(fn, entry);

    pushScope();
    for (const auto& [pname, ptype] : pd.params) {
      int vreg = fn->allocVReg();
      IRType irTy = (ptype->is_pointer() || ptype->is_array()) ? IRType::Ptr : IRType::I64;
      fn->params.push_back({pname, vreg, irTy});
      if (!pname.empty()) {
        Operand slot = builder_.emitAlloca(1);
        builder_.emitStore(Operand::makeVReg(vreg), slot);
        bool isArrParam = ptype->is_array();
        bindVar(pname, {slot, ptype, isArrParam});
      }
    }

    genStmt(n->body);

    if (!builder_.currentBlock()->isTerminated()) {
      if (retTy == IRType::Void)
        builder_.emitRet();
      else
        builder_.emitRet(Operand::makeImm(0));
    }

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

  // Recursively collect CaseStatement / DefaultStatement belonging to the current switch
  void collectSwitchCases(Node* n, std::vector<const CaseStatement*>& cases,
                          const DefaultStatement*& defStmt) {
    if (!n || isa<SwitchStatement>(n)) return;  // don't descend into nested switches
    if (auto* cs = dyn_cast<CaseStatement>(n)) {
      cases.push_back(cs);
      collectSwitchCases(cs->stmt, cases, defStmt);
    } else if (auto* ds = dyn_cast<DefaultStatement>(n)) {
      defStmt = ds;
      collectSwitchCases(ds->stmt, cases, defStmt);
    } else if (auto* comp = dyn_cast<CompoundStatement>(n)) {
      for (auto* item : comp->blockItems) collectSwitchCases(item, cases, defStmt);
    } else if (auto* ifs = dyn_cast<IfStatement>(n)) {
      collectSwitchCases(ifs->then, cases, defStmt);
      collectSwitchCases(ifs->els, cases, defStmt);
    } else if (auto* ws = dyn_cast<WhileStatement>(n)) {
      collectSwitchCases(ws->body, cases, defStmt);
    } else if (auto* dws = dyn_cast<DoWhileStatement>(n)) {
      collectSwitchCases(dws->body, cases, defStmt);
    } else if (auto* fs = dyn_cast<ForStatement>(n)) {
      collectSwitchCases(fs->body, cases, defStmt);
    } else if (auto* ls = dyn_cast<LabeledStatement>(n)) {
      collectSwitchCases(ls->stmt, cases, defStmt);
    }
  }

  // ---- Statements ----
  void genStmt(Node* n) {
    if (!n) return;
    if (auto* cs = dyn_cast<CompoundStatement>(n)) {
      pushScope();
      for (auto* item : cs->blockItems) {
        if (builder_.currentBlock()->isTerminated() && !isa<CaseStatement>(item) &&
            !isa<DefaultStatement>(item) && !isa<LabeledStatement>(item)) {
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
    if (auto* sw = dyn_cast<SwitchStatement>(n)) {
      Operand condVal = genExpr(sw->cond);
      BasicBlock* endBB = curFn_->createBlock("sw.end");

      std::vector<const CaseStatement*> cases;
      const DefaultStatement* defStmt = nullptr;
      collectSwitchCases(sw->body, cases, defStmt);

      SwitchContext ctx;
      ctx.endBB = endBB;
      for (const auto* c : cases) {
        ctx.caseBlocks[c] = curFn_->createBlock("sw.case");
      }
      if (defStmt) {
        ctx.defaultBB = curFn_->createBlock("sw.default");
      }

      // Emit O(1) jump-table Switch if dense (4+ cases, range <= 256, density >= 50%), else chain
      bool emittedSwitch = false;
      if (cases.size() >= 4) {
        std::vector<std::pair<int64_t, BasicBlock*>> sc;
        sc.reserve(cases.size());
        int64_t minC = sema_.evalConstExpr(cases[0]->expr);
        int64_t maxC = minC;
        for (const auto* c : cases) {
          int64_t v = sema_.evalConstExpr(c->expr);
          if (v < minC) minC = v;
          if (v > maxC) maxC = v;
          sc.push_back({v, ctx.caseBlocks[c]});
        }
        int64_t range = maxC - minC + 1;
        if (range > 0 && range <= 256 && static_cast<size_t>(range) <= cases.size() * 2) {
          builder_.emitSwitch(condVal, ctx.defaultBB ? ctx.defaultBB : endBB, std::move(sc));
          emittedSwitch = true;
        }
      }
      if (!emittedSwitch) {
        for (size_t i = 0; i < cases.size(); ++i) {
          int64_t cval = sema_.evalConstExpr(cases[i]->expr);
          Operand eq = builder_.emitICmp(ICmpPred::EQ, condVal, Operand::makeImm(cval));
          BasicBlock* nextCheck =
              (i + 1 < cases.size()) ? curFn_->createBlock("sw.check")
                                     : (ctx.defaultBB ? ctx.defaultBB : endBB);
          builder_.emitCondBr(eq, ctx.caseBlocks[cases[i]], nextCheck);
          if (i + 1 < cases.size()) {
            builder_.setInsertPoint(curFn_, nextCheck);
          }
        }
        if (cases.empty()) {
          builder_.emitBr(ctx.defaultBB ? ctx.defaultBB : endBB);
        }
      }

      // Emit switch body starting in a dead pre-case block
      BasicBlock* preBody = curFn_->createBlock("sw.pre");
      builder_.setInsertPoint(curFn_, preBody);

      breakTargets_.push_back(endBB);
      switchStack_.push_back(std::move(ctx));
      genStmt(sw->body);
      builder_.emitBr(endBB);
      switchStack_.pop_back();
      breakTargets_.pop_back();

      builder_.setInsertPoint(curFn_, endBB);
      return;
    }
    if (auto* cs = dyn_cast<CaseStatement>(n)) {
      assert(!switchStack_.empty() && "case outside switch");
      BasicBlock* targetBB = switchStack_.back().caseBlocks.at(cs);
      builder_.emitBr(targetBB);
      builder_.setInsertPoint(curFn_, targetBB);
      genStmt(cs->stmt);
      return;
    }
    if (auto* ds = dyn_cast<DefaultStatement>(n)) {
      assert(!switchStack_.empty() && "default outside switch");
      BasicBlock* targetBB = switchStack_.back().defaultBB;
      builder_.emitBr(targetBB);
      builder_.setInsertPoint(curFn_, targetBB);
      genStmt(ds->stmt);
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

      continueTargets_.push_back(condBB);
      breakTargets_.push_back(endBB);
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(ws->body);
      builder_.emitBr(condBB);
      breakTargets_.pop_back();
      continueTargets_.pop_back();

      builder_.setInsertPoint(curFn_, endBB);
      return;
    }
    if (auto* dws = dyn_cast<DoWhileStatement>(n)) {
      BasicBlock* bodyBB = curFn_->createBlock("do.body");
      BasicBlock* condBB = curFn_->createBlock("do.cond");
      BasicBlock* endBB = curFn_->createBlock("do.end");
      builder_.emitBr(bodyBB);

      continueTargets_.push_back(condBB);
      breakTargets_.push_back(endBB);
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(dws->body);
      builder_.emitBr(condBB);
      breakTargets_.pop_back();
      continueTargets_.pop_back();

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

      continueTargets_.push_back(incBB);
      breakTargets_.push_back(endBB);
      builder_.setInsertPoint(curFn_, bodyBB);
      genStmt(fs->body);
      builder_.emitBr(incBB);
      breakTargets_.pop_back();
      continueTargets_.pop_back();

      builder_.setInsertPoint(curFn_, incBB);
      if (fs->inc) genExpr(fs->inc);
      builder_.emitBr(condBB);

      builder_.setInsertPoint(curFn_, endBB);
      popScope();
      return;
    }
    if (isa<BreakStatement>(n)) {
      assert(!breakTargets_.empty() && "break outside loop or switch");
      builder_.emitBr(breakTargets_.back());
      return;
    }
    if (isa<ContinueStatement>(n)) {
      assert(!continueTargets_.empty() && "continue outside loop");
      builder_.emitBr(continueTargets_.back());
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

  static std::vector<uint8_t> unescapeCString(const std::string& raw) {
    std::string norm = normalizeStringLiteral(raw);
    std::vector<uint8_t> bytes;
    for (size_t i = 1; i + 1 < norm.size(); ++i) {
      if (norm[i] == '\\' && i + 2 < norm.size()) {
        char esc = norm[++i];
        switch (esc) {
          case 'n': bytes.push_back('\n'); break;
          case 't': bytes.push_back('\t'); break;
          case 'r': bytes.push_back('\r'); break;
          case '0': bytes.push_back('\0'); break;
          case '\\': bytes.push_back('\\'); break;
          case '"': bytes.push_back('"'); break;
          default: bytes.push_back(static_cast<uint8_t>(esc)); break;
        }
      } else {
        bytes.push_back(static_cast<uint8_t>(norm[i]));
      }
    }
    bytes.push_back(0);
    return bytes;
  }

  Operand maskForType(Operand val, Type* ty) {
    if (sema_.isUint32Type(ty)) {
      return builder_.emitBinary(Opcode::And, val, Operand::makeImm(0xffffffffLL));
    }
    if (sema_.isUint8Type(ty)) {
      return builder_.emitBinary(Opcode::And, val, Operand::makeImm(0xff));
    }
    return val;
  }

  static StringLiteral* extractStringInit(Initializer* init) {
    if (!init) return nullptr;
    if (auto* ei = dyn_cast<ExpressionInitializer>(init)) {
      return dyn_cast<StringLiteral>(ei->expr);
    }
    if (auto* ni = dyn_cast<NestedInitializer>(init)) {
      if (ni->initializers && ni->initializers->size() == 1) {
        return extractStringInit((*ni->initializers)[0]);
      }
    }
    return nullptr;
  }

  void emitLocalInit(Operand addr, Type* ty, Initializer* init) {
    if (!init) return;
    bool isCharArr =
        ty && ty->is_array() && ty->getBaseTy() && ty->getBaseTy()->getKind() == Type::TY_CHAR;
    if (isCharArr) {
      if (auto* sl = extractStringInit(init)) {
        auto bytes = unescapeCString(sl->val);
        for (size_t i = 0; i < bytes.size(); ++i) {
          Operand dst = (i == 0) ? addr : builder_.emitGep(addr, Operand::makeImm(static_cast<int64_t>(i)), 1);
          builder_.emitStore(Operand::makeImm(bytes[i]), dst, 1);
        }
        return;
      }
    }
    if (auto* ei = dyn_cast<ExpressionInitializer>(init)) {
      Operand val = maskForType(genExpr(ei->expr), ty);
      builder_.emitStore(val, addr, sema_.memWidthBytes(ty));
      return;
    }
    if (auto* ni = dyn_cast<NestedInitializer>(init)) {
      if (!ni->initializers) return;
      int stride = (ty && ty->is_array()) ? sema_.elementStrideBytes(ty) : 8;
      const frontend::StructLayout* sl = sema_.findStruct(ty);
      int idx = 0;
      for (auto* elem : *ni->initializers) {
        Type* elemTy = &ty_int;
        Operand dst;
        if (ty && ty->is_array()) {
          elemTy = ty->getBaseTy() ? ty->getBaseTy() : &ty_int;
          dst = (idx == 0) ? addr : builder_.emitGep(addr, Operand::makeImm(idx), stride);
        } else if (sl && idx < static_cast<int>(sl->fields.size())) {
          elemTy = sl->fields[idx].type;
          int off = sl->fields[idx].offsetBytes;
          dst = (off == 0) ? addr : builder_.emitGep(addr, Operand::makeImm(off), 1);
        } else {
          dst = (idx == 0) ? addr : builder_.emitGep(addr, Operand::makeImm(idx), 8);
        }
        emitLocalInit(dst, elemTy, elem);
        ++idx;
      }
    }
  }

  void genLocalDecl(NormalDeclaration* n) {
    bool isTypedef = sema_.hasTypedefSpec(n->declSpecs);
    Type* base = sema_.parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      frontend::ParsedDecl pd = sema_.parseDeclarator(initDecl->decl, base);
      if (isTypedef) {
        sema_.registerTypedef(pd.name, pd.type);
        continue;
      }
      if (pd.type->is_function()) continue;
      int slots = sema_.typeSlots(pd.type);
      bool isCharArr = pd.type->is_array() && pd.type->getBaseTy() &&
                       pd.type->getBaseTy()->getKind() == Type::TY_CHAR;
      if (isCharArr) {
        if (auto* sl = extractStringInit(initDecl->initializer)) {
          int byteSlots = static_cast<int>((unescapeCString(sl->val).size() + 7) / 8);
          if (byteSlots > slots) slots = byteSlots;
        }
      }
      auto* ni = initDecl->initializer ? dyn_cast<NestedInitializer>(initDecl->initializer) : nullptr;
      if (ni && ni->initializers && static_cast<int>(ni->initializers->size()) > slots) {
        slots = static_cast<int>(ni->initializers->size());
      }
      Operand addr = builder_.emitAlloca(slots);
      bindVar(pd.name, {addr, pd.type, false});
      if (initDecl->initializer) {
        emitLocalInit(addr, pd.type, initDecl->initializer);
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
        Operand basePtr = builder_.emitLoad(vb->addr);
        return {basePtr, vb->type};
      }
      return {vb->addr, vb->type};
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_DEREF_OP) {
        Type* ptrTy = inferExprType(u->expr);
        Type* elemTy = (ptrTy && (ptrTy->is_pointer() || ptrTy->is_array()) && ptrTy->getBaseTy())
                           ? ptrTy->getBaseTy()
                           : &ty_int;
        Operand ptr = genExpr(u->expr);
        return {ptr, elemTy};
      }
    }
    if (auto* dot = dyn_cast<PostfixExpressionDotOp>(e)) {
      LValInfo base = genLValue(dot->expr);
      const frontend::StructLayout* sl = sema_.findStruct(base.type);
      if (!sl) throw std::runtime_error("member access '.' on non-struct type");
      const frontend::FieldLayout* fl = sl->findField(dot->field);
      if (!fl) throw std::runtime_error(std::string("unknown struct field: ") + dot->field);
      Operand fieldAddr = fl->offsetBytes == 0
                              ? base.addr
                              : builder_.emitGep(base.addr, Operand::makeImm(fl->offsetBytes), 1);
      return {fieldAddr, fl->type};
    }
    if (auto* ptrOp = dyn_cast<PostfixExpressionPtrOp>(e)) {
      LValInfo ptrLv = genLValue(ptrOp->expr);
      Operand basePtr = builder_.emitLoad(ptrLv.addr);
      Type* pointee = (ptrLv.type && ptrLv.type->is_pointer()) ? ptrLv.type->getBaseTy() : nullptr;
      const frontend::StructLayout* sl = sema_.findStruct(pointee);
      if (!sl) throw std::runtime_error("member access '->' on non-struct pointer");
      const frontend::FieldLayout* fl = sl->findField(ptrOp->field);
      if (!fl) throw std::runtime_error(std::string("unknown struct field: ") + ptrOp->field);
      Operand fieldAddr = fl->offsetBytes == 0
                              ? basePtr
                              : builder_.emitGep(basePtr, Operand::makeImm(fl->offsetBytes), 1);
      return {fieldAddr, fl->type};
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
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
      } else if (isa<PostfixExpressionIndexOp>(idx->expr) ||
                 isa<PostfixExpressionDotOp>(idx->expr) ||
                 isa<PostfixExpressionPtrOp>(idx->expr)) {
        LValInfo inner = genLValue(idx->expr);
        baseType = inner.type;
        basePtr = (baseType && baseType->is_array()) ? inner.addr : builder_.emitLoad(inner.addr);
      } else {
        basePtr = genExpr(idx->expr);
        baseType = ty_int.pointer_to();
      }
      Operand indexVal = genExpr(idx->index);
      int stride = sema_.elementStrideBytes(baseType);
      Operand elemAddr = builder_.emitGep(basePtr, indexVal, stride);
      Type* elemType = (baseType && baseType->getBaseTy()) ? baseType->getBaseTy() : &ty_int;
      return {elemAddr, elemType};
    }
    throw std::runtime_error("expression is not an lvalue");
  }

  Type* inferExprType(Expression* e) {
    if (!e) return &ty_int;
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) return inferExprType(p->expr);
    if (auto* id = dyn_cast<Identifier>(e)) {
      VarBinding* vb = lookupVar(id->name);
      return vb ? vb->type : &ty_int;
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_ADDR_OP) {
        Type* inner = inferExprType(u->expr);
        return inner ? inner->pointer_to() : ty_int.pointer_to();
      }
      if (u->op == UnaryExpressionOnExpr::U_DEREF_OP) {
        Type* inner = inferExprType(u->expr);
        if (inner && (inner->is_pointer() || inner->is_array()) && inner->getBaseTy()) {
          return inner->getBaseTy();
        }
      }
      if (u->op == UnaryExpressionOnExpr::U_INC_OP || u->op == UnaryExpressionOnExpr::U_DEC_OP ||
          u->op == UnaryExpressionOnExpr::U_REV_OP || u->op == UnaryExpressionOnExpr::U_POS_OP ||
          u->op == UnaryExpressionOnExpr::U_NEG_OP) {
        return inferExprType(u->expr);
      }
    }
    if (auto* inc = dyn_cast<PostfixExpressionIncOp>(e)) return inferExprType(inc->expr);
    if (auto* dec = dyn_cast<PostfixExpressionDecOp>(e)) return inferExprType(dec->expr);
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      Type* base = inferExprType(idx->expr);
      if (base && (base->is_pointer() || base->is_array()) && base->getBaseTy()) {
        return base->getBaseTy();
      }
    }
    if (auto* dot = dyn_cast<PostfixExpressionDotOp>(e)) {
      Type* base = inferExprType(dot->expr);
      const frontend::StructLayout* sl = sema_.findStruct(base);
      const frontend::FieldLayout* fl = sl ? sl->findField(dot->field) : nullptr;
      if (fl && fl->type) return fl->type;
    }
    if (auto* ptrOp = dyn_cast<PostfixExpressionPtrOp>(e)) {
      Type* base = inferExprType(ptrOp->expr);
      Type* pointee = (base && base->is_pointer()) ? base->getBaseTy() : nullptr;
      const frontend::StructLayout* sl = sema_.findStruct(pointee);
      const frontend::FieldLayout* fl = sl ? sl->findField(ptrOp->field) : nullptr;
      if (fl && fl->type) return fl->type;
    }
    if (auto* bin = dyn_cast<ArithmeticExpression>(e)) {
      Type* lt = inferExprType(bin->lhs);
      Type* rt = inferExprType(bin->rhs);
      if (bin->op == ArithmeticExpression::A_ADD_OP) {
        if (lt && (lt->is_pointer() || lt->is_array())) return lt;
        if (rt && (rt->is_pointer() || rt->is_array())) return rt;
      } else if (bin->op == ArithmeticExpression::A_SUB_OP) {
        bool lp = lt && (lt->is_pointer() || lt->is_array());
        bool rp = rt && (rt->is_pointer() || rt->is_array());
        if (lp && !rp) return lt;
      }
      if (bin->op == ArithmeticExpression::A_LEFT_OP || bin->op == ArithmeticExpression::A_RIGHT_OP ||
          bin->op == ArithmeticExpression::B_AND_OP || bin->op == ArithmeticExpression::B_OR_OP ||
          bin->op == ArithmeticExpression::B_XOR_OP || bin->op == ArithmeticExpression::A_ADD_OP ||
          bin->op == ArithmeticExpression::A_SUB_OP || bin->op == ArithmeticExpression::A_MUL_OP) {
        if (sema_.isUnsignedType(lt)) return lt;
        if (sema_.isUnsignedType(rt)) return rt;
      }
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      if (ce->typeName && ce->typeName->declSpecs) {
        Type* ty = sema_.parseSpecs(ce->typeName->declSpecs);
        if (ce->typeName->adecl && ce->typeName->adecl->pointer) ty = ty->pointer_to();
        return ty;
      }
      return inferExprType(ce->expr);
    }
    if (auto* assign = dyn_cast<AssignmentExpression>(e)) return inferExprType(assign->lhs);
    return &ty_int;
  }

  // ---- Expressions ----
  Operand genExpr(Expression* e) {
    if (auto* ci = dyn_cast<ConstantI>(e)) {
      return Operand::makeImm(ci->val);
    }
    if (auto* sl = dyn_cast<StringLiteral>(e)) {
      std::string label = ".Lstr." + std::to_string(strCounter_++);
      mod_->strings.push_back({label, normalizeStringLiteral(sl->val)});
      return Operand::makeGlobal(label);
    }
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) {
      return genExpr(p->expr);
    }
    if (auto* id = dyn_cast<Identifier>(e)) {
      int64_t enumVal = 0;
      if (sema_.lookupEnum(id->name, enumVal)) {
        return Operand::makeImm(enumVal);
      }
      VarBinding* vb = lookupVar(id->name);
      if (!vb) throw std::runtime_error(std::string("undefined variable: ") + id->name);
      if (vb->type->is_array() && !vb->isArrayParam) {
        return vb->addr;
      }
      return builder_.emitLoad(vb->addr, sema_.memWidthBytes(vb->type), sema_.isUnsignedType(vb->type));
    }
    if (auto* dot = dyn_cast<PostfixExpressionDotOp>(e)) {
      LValInfo lv = genLValue(dot);
      if (lv.type && (lv.type->is_array() || lv.type->getKind() == Type::TY_STRUCT)) return lv.addr;
      return builder_.emitLoad(lv.addr, sema_.memWidthBytes(lv.type), sema_.isUnsignedType(lv.type));
    }
    if (auto* ptrOp = dyn_cast<PostfixExpressionPtrOp>(e)) {
      LValInfo lv = genLValue(ptrOp);
      if (lv.type && (lv.type->is_array() || lv.type->getKind() == Type::TY_STRUCT)) return lv.addr;
      return builder_.emitLoad(lv.addr, sema_.memWidthBytes(lv.type), sema_.isUnsignedType(lv.type));
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      LValInfo lv = genLValue(idx);
      if (lv.type && (lv.type->is_array() || lv.type->getKind() == Type::TY_STRUCT)) return lv.addr;
      return builder_.emitLoad(lv.addr, sema_.memWidthBytes(lv.type), sema_.isUnsignedType(lv.type));
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      Operand v = genExpr(ce->expr);
      if (ce->typeName && ce->typeName->declSpecs) {
        Type* ty = sema_.parseSpecs(ce->typeName->declSpecs);
        if (ce->typeName->adecl && ce->typeName->adecl->pointer) ty = ty->pointer_to();
        return maskForType(v, ty);
      }
      return v;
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
      int w = sema_.memWidthBytes(lv.type);
      int step = (lv.type && lv.type->is_pointer()) ? sema_.elementStrideBytes(lv.type) : 1;
      Operand oldVal = builder_.emitLoad(lv.addr, w);
      Operand newVal = builder_.emitBinary(Opcode::Add, oldVal, Operand::makeImm(step));
      builder_.emitStore(newVal, lv.addr, w);
      return oldVal;
    }
    if (auto* dec = dyn_cast<PostfixExpressionDecOp>(e)) {
      LValInfo lv = genLValue(dec->expr);
      int w = sema_.memWidthBytes(lv.type);
      int step = (lv.type && lv.type->is_pointer()) ? sema_.elementStrideBytes(lv.type) : 1;
      Operand oldVal = builder_.emitLoad(lv.addr, w);
      Operand newVal = builder_.emitBinary(Opcode::Sub, oldVal, Operand::makeImm(step));
      builder_.emitStore(newVal, lv.addr, w);
      return oldVal;
    }
    if (auto* call = dyn_cast<PostfixExpressionCallOp>(e)) {
      auto* fnId = dyn_cast<Identifier>(call->expr);
      if (!fnId) throw std::runtime_error("indirect function calls not yet supported in IRGen");
      std::vector<Operand> args;
      if (call->args) {
        for (auto* a : *call->args) args.push_back(genExpr(a));
      }
      std::string callee = fnId->name;
      if (callee == "__builtin_expect" && !args.empty()) return args[0];
      if (callee == "__builtin_abort") callee = "abort";
      else if (callee == "__builtin_exit") callee = "exit";
      else if (callee == "__builtin_memset") callee = "memset";
      else if (callee == "__builtin_memcpy") callee = "memcpy";
      else if (callee == "__builtin_memmove") callee = "memmove";
      else if (callee == "__builtin_memcmp") callee = "memcmp";
      else if (callee == "__builtin_strlen") callee = "strlen";
      else if (callee == "__builtin_strcpy") callee = "strcpy";
      else if (callee == "__builtin_strcmp") callee = "strcmp";
      else if (callee == "__builtin_strncmp") callee = "strncmp";
      else if (callee == "__builtin_printf") callee = "printf";
      else if (callee == "__builtin_malloc") callee = "malloc";
      else if (callee == "__builtin_free") callee = "free";
      Function* target = mod_->findFunction(callee);
      IRType retTy = target ? target->retType : IRType::I64;
      return builder_.emitCall(callee, std::move(args), retTy);
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      switch (u->op) {
        case UnaryExpressionOnExpr::U_INC_OP: {
          LValInfo lv = genLValue(u->expr);
          int w = sema_.memWidthBytes(lv.type);
          int step = (lv.type && lv.type->is_pointer()) ? sema_.elementStrideBytes(lv.type) : 1;
          Operand v = builder_.emitBinary(Opcode::Add, builder_.emitLoad(lv.addr, w), Operand::makeImm(step));
          builder_.emitStore(v, lv.addr, w);
          return v;
        }
        case UnaryExpressionOnExpr::U_DEC_OP: {
          LValInfo lv = genLValue(u->expr);
          int w = sema_.memWidthBytes(lv.type);
          int step = (lv.type && lv.type->is_pointer()) ? sema_.elementStrideBytes(lv.type) : 1;
          Operand v = builder_.emitBinary(Opcode::Sub, builder_.emitLoad(lv.addr, w), Operand::makeImm(step));
          builder_.emitStore(v, lv.addr, w);
          return v;
        }
        case UnaryExpressionOnExpr::U_ADDR_OP:
          return genLValue(u->expr).addr;
        case UnaryExpressionOnExpr::U_DEREF_OP: {
          Type* ptrTy = inferExprType(u->expr);
          Type* elemTy = (ptrTy && (ptrTy->is_pointer() || ptrTy->is_array()) && ptrTy->getBaseTy())
                             ? ptrTy->getBaseTy()
                             : &ty_int;
          return builder_.emitLoad(genExpr(u->expr), sema_.memWidthBytes(elemTy),
                                   sema_.isUnsignedType(elemTy));
        }
        case UnaryExpressionOnExpr::U_POS_OP:
          return genExpr(u->expr);
        case UnaryExpressionOnExpr::U_NEG_OP:
          return builder_.emitUnary(Opcode::Neg, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_REV_OP:
          return builder_.emitUnary(Opcode::Not, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_NOT_OP:
          return builder_.emitUnary(Opcode::LNot, genExpr(u->expr));
        case UnaryExpressionOnExpr::U_SIZEOF_OP:
          return Operand::makeImm(sema_.sizeofType(inferExprType(u->expr)));
      }
    }
    if (auto* ut = dyn_cast<UnaryExpressionOnType>(e)) {
      if (ut->typeName && ut->typeName->declSpecs) {
        Type* ty = sema_.parseSpecs(ut->typeName->declSpecs);
        if (ut->typeName->adecl && ut->typeName->adecl->pointer) {
          ty = ty->pointer_to();
        }
        return Operand::makeImm(sema_.sizeofType(ty));
      }
      return Operand::makeImm(8);
    }
    if (auto* assign = dyn_cast<AssignmentExpression>(e)) {
      LValInfo lv = genLValue(assign->lhs);
      int w = sema_.memWidthBytes(lv.type);
      bool isUns = sema_.isUnsignedType(lv.type);
      Operand rhs = genExpr(assign->rhs);
      if (assign->op == AssignmentExpression::ASSIGN) {
        rhs = maskForType(rhs, lv.type);
        builder_.emitStore(rhs, lv.addr, w);
        return rhs;
      }
      Operand cur = builder_.emitLoad(lv.addr, w, isUns);
      Opcode op = Opcode::Add;
      switch (assign->op) {
        case AssignmentExpression::ADD_ASSIGN: op = Opcode::Add; break;
        case AssignmentExpression::SUB_ASSIGN: op = Opcode::Sub; break;
        case AssignmentExpression::MUL_ASSIGN: op = Opcode::Mul; break;
        case AssignmentExpression::DIV_ASSIGN: op = Opcode::SDiv; break;
        case AssignmentExpression::MOD_ASSIGN: op = Opcode::SRem; break;
        case AssignmentExpression::LEFT_ASSIGN: op = Opcode::Shl; break;
        case AssignmentExpression::RIGHT_ASSIGN: op = isUns ? Opcode::LShr : Opcode::AShr; break;
        case AssignmentExpression::AND_ASSIGN: op = Opcode::And; break;
        case AssignmentExpression::XOR_ASSIGN: op = Opcode::Xor; break;
        case AssignmentExpression::OR_ASSIGN: op = Opcode::Or; break;
        default: break;
      }
      if ((assign->op == AssignmentExpression::ADD_ASSIGN ||
           assign->op == AssignmentExpression::SUB_ASSIGN) &&
          lv.type && lv.type->is_pointer()) {
        int step = sema_.elementStrideBytes(lv.type);
        if (step != 1) rhs = builder_.emitBinary(Opcode::Mul, rhs, Operand::makeImm(step));
      }
      Operand res = maskForType(builder_.emitBinary(op, cur, rhs), lv.type);
      builder_.emitStore(res, lv.addr, w);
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
      if (bin->op == ArithmeticExpression::A_ADD_OP) {
        Type* lt = inferExprType(bin->lhs);
        Type* rt = inferExprType(bin->rhs);
        bool lp = lt && (lt->is_pointer() || lt->is_array());
        bool rp = rt && (rt->is_pointer() || rt->is_array());
        if (lp && !rp) {
          int step = sema_.elementStrideBytes(lt);
          if (step != 1) rhs = builder_.emitBinary(Opcode::Mul, rhs, Operand::makeImm(step));
        } else if (rp && !lp) {
          int step = sema_.elementStrideBytes(rt);
          if (step != 1) lhs = builder_.emitBinary(Opcode::Mul, lhs, Operand::makeImm(step));
        }
        return builder_.emitBinary(Opcode::Add, lhs, rhs);
      }
      if (bin->op == ArithmeticExpression::A_SUB_OP) {
        Type* lt = inferExprType(bin->lhs);
        Type* rt = inferExprType(bin->rhs);
        bool lp = lt && (lt->is_pointer() || lt->is_array());
        bool rp = rt && (rt->is_pointer() || rt->is_array());
        if (lp && rp) {
          Operand diff = builder_.emitBinary(Opcode::Sub, lhs, rhs);
          int step = sema_.elementStrideBytes(lt);
          return step != 1 ? builder_.emitBinary(Opcode::SDiv, diff, Operand::makeImm(step)) : diff;
        }
        if (lp && !rp) {
          int step = sema_.elementStrideBytes(lt);
          if (step != 1) rhs = builder_.emitBinary(Opcode::Mul, rhs, Operand::makeImm(step));
        }
        return builder_.emitBinary(Opcode::Sub, lhs, rhs);
      }
      switch (bin->op) {
        case ArithmeticExpression::A_ADD_OP: return builder_.emitBinary(Opcode::Add, lhs, rhs);
        case ArithmeticExpression::A_SUB_OP: return builder_.emitBinary(Opcode::Sub, lhs, rhs);
        case ArithmeticExpression::A_MUL_OP: return builder_.emitBinary(Opcode::Mul, lhs, rhs);
        case ArithmeticExpression::A_DIV_OP: return builder_.emitBinary(Opcode::SDiv, lhs, rhs);
        case ArithmeticExpression::A_MOD_OP: return builder_.emitBinary(Opcode::SRem, lhs, rhs);
        case ArithmeticExpression::A_LEFT_OP: return builder_.emitBinary(Opcode::Shl, lhs, rhs);
        case ArithmeticExpression::A_RIGHT_OP: {
          Type* lt = inferExprType(bin->lhs);
          if (sema_.isUnsignedType(lt)) {
            if (sema_.isUint32Type(lt)) {
              lhs = builder_.emitBinary(Opcode::And, lhs, Operand::makeImm(0xffffffffLL));
            }
            return builder_.emitBinary(Opcode::LShr, lhs, rhs);
          }
          return builder_.emitBinary(Opcode::AShr, lhs, rhs);
        }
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
  frontend::Sema sema_;
  IRBuilder builder_;
  Function* curFn_ = nullptr;
  int strCounter_ = 0;
  std::vector<std::unordered_map<std::string, VarBinding>> scopes_;
  std::vector<BasicBlock*> breakTargets_;
  std::vector<BasicBlock*> continueTargets_;
  std::vector<SwitchContext> switchStack_;
  std::unordered_map<std::string, BasicBlock*> userLabels_;
};

}  // namespace cc98::ir
