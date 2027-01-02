#pragma once

#include <limits>

#include <cassert>
#include <cstring>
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

using frontend::Sema;

// AST -> IR lowering with a full C type system:
//  * every rvalue carries its C type (TV), lvalues carry an address (+ bit-field info)
//  * integer values in registers are kept sign/zero-extended to 64 bits per their C type
//  * double values travel as raw IEEE-754 bit patterns in 64-bit virtual registers
class IRGen {
 public:
  explicit IRGen(bool rv64 = false) : rv64_(rv64) {}

  std::unique_ptr<Module> generate(TranslationUnit* root) {
    mod_ = std::make_unique<Module>();
    sema_.reset();
    sema_.setTypeOfHook([this](Expression* e) { return typeOf(e); });
    scopes_.clear();
    funcTypes_.clear();
    funcStatic_.clear();
    strCounter_ = 0;
    staticCounter_ = 0;
    pushScope();
    for (auto* decl : root->decls) genTopLevel(decl);
    popScope();
    for (auto& fn : mod_->functions) {
      if (!fn->isDecl) fn->rebuildCFG();
    }
    return std::move(mod_);
  }

 private:
  // ---------------------------------------------------------------------------------------
  // Typed values
  // ---------------------------------------------------------------------------------------
  struct TV {
    Operand op;
    Type* ty = nullptr;
  };
  struct LV {
    Operand addr;
    Type* ty = nullptr;
    int bitWidth = 0;
    int bitOffset = 0;
  };
  struct VarBinding {
    Operand addr;
    Type* type = nullptr;
  };
  struct SwitchContext {
    BasicBlock* endBB = nullptr;
    BasicBlock* defaultBB = nullptr;
    std::unordered_map<const CaseStatement*, BasicBlock*> caseBlocks;
  };

  void pushScope() { scopes_.emplace_back(); }
  void popScope() { scopes_.pop_back(); }
  void bindVar(const std::string& name, VarBinding binding) { scopes_.back()[name] = binding; }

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

  static Expression* strip(Expression* e) {
    while (auto* p = dyn_cast<ParenthesizedExpression>(e)) e = p->expr;
    return e;
  }

  static Operand imm(int64_t v) { return Operand::makeImm(v); }
  static Operand fimm(double d) {
    int64_t bits;
    std::memcpy(&bits, &d, sizeof(bits));
    return Operand::makeImm(bits);
  }

  Type* ptrTo(Type* t) { return t->pointer_to(); }

  // ---------------------------------------------------------------------------------------
  // String literals
  // ---------------------------------------------------------------------------------------
  // Merge adjacent C string literals and rewrite escapes GAS does not understand.
  static std::string normalizeStringLiteral(const std::string& raw) {
    std::string out = "\"";
    bool inQuotes = false;
    for (size_t i = 0; i < raw.size(); ++i) {
      char c = raw[i];
      if (!inQuotes) {
        if (c == '"') inQuotes = true;
        continue;
      }
      if (c == '\\' && i + 1 < raw.size()) {
        char n = raw[++i];
        switch (n) {
          case 'a': out += "\\007"; break;
          case 'v': out += "\\013"; break;
          case '?': out += "?"; break;
          case '\'': out += "'"; break;
          case 'e': out += "\\033"; break;
          default:
            out.push_back('\\');
            out.push_back(n);
            break;
        }
      } else if (c == '"') {
        inQuotes = false;
      } else {
        out.push_back(c);
      }
    }
    out.push_back('"');
    return out;
  }

  // Decode a C string literal token (possibly several adjacent pieces) into raw bytes (no NUL)
  static std::vector<uint8_t> decodeString(const std::string& raw) {
    std::vector<uint8_t> bytes;
    bool inQuotes = false;
    for (size_t i = 0; i < raw.size(); ++i) {
      char c = raw[i];
      if (!inQuotes) {
        if (c == '"') inQuotes = true;
        continue;
      }
      if (c == '"') {
        inQuotes = false;
        continue;
      }
      if (c != '\\' || i + 1 >= raw.size()) {
        bytes.push_back(static_cast<uint8_t>(c));
        continue;
      }
      char n = raw[++i];
      switch (n) {
        case 'n': bytes.push_back('\n'); break;
        case 't': bytes.push_back('\t'); break;
        case 'r': bytes.push_back('\r'); break;
        case 'a': bytes.push_back('\a'); break;
        case 'b': bytes.push_back('\b'); break;
        case 'f': bytes.push_back('\f'); break;
        case 'v': bytes.push_back('\v'); break;
        case 'e': bytes.push_back(27); break;
        case 'x': {
          int v = 0;
          while (i + 1 < raw.size() && isxdigit(static_cast<unsigned char>(raw[i + 1]))) {
            char h = raw[++i];
            v = v * 16 + (isdigit(static_cast<unsigned char>(h)) ? h - '0' : (tolower(h) - 'a' + 10));
          }
          bytes.push_back(static_cast<uint8_t>(v));
          break;
        }
        default:
          if (n >= '0' && n <= '7') {
            int v = n - '0';
            for (int k = 0; k < 2 && i + 1 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '7'; ++k) {
              v = v * 8 + (raw[++i] - '0');
            }
            bytes.push_back(static_cast<uint8_t>(v));
          } else {
            bytes.push_back(static_cast<uint8_t>(n));
          }
          break;
      }
    }
    return bytes;
  }

  std::string internString(const std::string& raw) {
    std::string label = ".Lstr." + std::to_string(strCounter_++);
    mod_->strings.push_back({label, normalizeStringLiteral(raw)});
    return label;
  }

  Type* stringType(StringLiteral* sl) {
    return ty_char.array_of(static_cast<int>(decodeString(sl->val).size() + 1));
  }

  // ---------------------------------------------------------------------------------------
  // Functions (symbols)
  // ---------------------------------------------------------------------------------------
  Function* ensureFunction(const std::string& name, Type* fty, bool isStatic) {
    Function* f = mod_->findFunction(name);
    if (!f) {
      f = mod_->createFunction(name, IRType::I64, true);
    }
    const frontend::FuncSig* sig = sema_.funcSigOf(fty);
    Type* ret = sig ? sig->ret : (fty ? fty->getReturnType() : &ty_int);
    if (!ret) ret = &ty_int;
    f->retType = Sema::isVoid(ret) ? IRType::Void : IRType::I64;
    f->retFloat = Sema::isFloat(ret);
    if (sig) f->isVariadic = sig->variadic;
    if (isStatic) f->isStatic = true;
    funcTypes_[name] = fty;
    if (isStatic) funcStatic_[name] = true;
    return f;
  }

  // ---------------------------------------------------------------------------------------
  // Top level
  // ---------------------------------------------------------------------------------------
  void genTopLevel(Node* n) {
    if (auto* fn = dyn_cast<FunctionDefinition>(n)) {
      genFunction(fn);
    } else if (auto* decl = dyn_cast<NormalDeclaration>(n)) {
      genGlobalDecl(decl);
    }
  }

  GlobalVar* findGlobal(const std::string& name) {
    for (auto& g : mod_->globals) {
      if (g.name == name) return &g;
    }
    return nullptr;
  }

  // Complete `T a[] = {...}` array types using the initializer
  Type* completeArrayType(Type* ty, Initializer* init) {
    if (!ty->is_array() || ty->getArrayLen() != 0 || !init) return ty;
    Type* elem = ty->getBaseTy();
    if (elem->getKind() == Type::TY_CHAR) {
      if (auto* sl = extractStringInit(init)) {
        return elem->array_of(static_cast<int>(decodeString(sl->val).size() + 1));
      }
    }
    auto* ni = dyn_cast<NestedInitializer>(init);
    if (!ni || !ni->initializers) return ty;
    // Dry run of the initializer walker to find the highest index used
    int64_t esz = sema_.sizeOf(elem);
    if (esz <= 0) esz = 1;
    InitSink dry;
    dry.dryRun = true;
    Type* bigTy = elem->array_of(1 << 28);
    size_t pos = 0;
    int64_t maxEnd = 0;
    walkAggregate(bigTy, *ni->initializers, pos, 0, dry, &maxEnd);
    int len = static_cast<int>((maxEnd + esz - 1) / esz);
    return elem->array_of(len);
  }

  void genGlobalDecl(NormalDeclaration* n) {
    bool isTypedef = sema_.hasTypedefSpec(n->declSpecs);
    bool isExtern = sema_.hasExternSpec(n->declSpecs);
    bool isStatic = sema_.hasStaticSpec(n->declSpecs);
    Type* base = sema_.parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      frontend::ParsedDecl pd = sema_.parseDeclarator(initDecl->decl, base);
      if (isTypedef) {
        int reqAl = std::max(sema_.requestedAlignment(n->declSpecs), initDecl->explicitAlign);
        sema_.registerTypedef(pd.name, sema_.withAlign(pd.type, reqAl));
        continue;
      }
      if (pd.type->is_function()) {
        ensureFunction(pd.name, pd.type, isStatic);
        continue;
      }
      Type* ty = completeArrayType(pd.type, initDecl->initializer);
      int reqAl = std::max(sema_.requestedAlignment(n->declSpecs), initDecl->explicitAlign);
      ty = sema_.withAlign(ty, reqAl);
      bindVar(pd.name, {Operand::makeGlobal(pd.name), ty});
      if (isExtern && !initDecl->initializer) continue;
      defineGlobal(pd.name, ty, initDecl->initializer, isStatic, reqAl);
    }
  }

  void defineGlobal(const std::string& name, Type* ty, Initializer* init, bool isStatic, int align = 0) {
    GlobalVar* g = findGlobal(name);
    if (!g) {
      mod_->globals.push_back(GlobalVar{});
      g = &mod_->globals.back();
      g->name = name;
    }
    int64_t sz = sema_.sizeOf(ty);
    if (sz <= 0) sz = 1;
    if (sz > g->size || !g->hasInit) g->size = static_cast<int>(std::max<int64_t>(sz, g->hasInit ? g->size : 0));
    g->size = static_cast<int>(std::max<int64_t>(sz, 1));
    g->align = std::max({sema_.alignOf(ty), align, 1});
    if (g->align < 8 && g->size >= 8) g->align = 8;
    if (isStatic) g->isStatic = true;
    if (init) {
      std::vector<uint8_t> buf(static_cast<size_t>(g->size), 0);
      std::vector<Reloc> relocs;
      StaticSink sink(this, buf, relocs);
      walkTop(ty, init, 0, sink);
      g = findGlobal(name);  // A nested compound literal may have grown the globals vector.
      g->data = buildDataItems(buf, relocs);
      g->hasInit = true;
    }
  }

  struct Reloc {
    int64_t offset;
    std::string sym;
    int64_t addend;
  };

  static std::vector<DataItem> buildDataItems(const std::vector<uint8_t>& buf,
                                              const std::vector<Reloc>& relocs) {
    std::vector<DataItem> items;
    std::unordered_map<int64_t, const Reloc*> relAt;
    for (const auto& r : relocs) relAt[r.offset] = &r;
    int64_t n = static_cast<int64_t>(buf.size());
    int64_t i = 0;
    while (i < n) {
      auto rit = relAt.find(i);
      if (rit != relAt.end()) {
        DataItem d;
        d.kind = DataItem::Kind::Sym;
        d.size = 8;
        d.sym = rit->second->sym;
        d.val = rit->second->addend;
        items.push_back(d);
        i += 8;
        continue;
      }
      // zero run (not crossing a relocation)
      int64_t j = i;
      while (j < n && buf[j] == 0 && !relAt.count(j)) ++j;
      if (j - i >= 8) {
        DataItem d;
        d.kind = DataItem::Kind::Zero;
        d.size = static_cast<int>(j - i);
        items.push_back(d);
        i = j;
        continue;
      }
      DataItem d;
      d.kind = DataItem::Kind::Int;
      d.size = 1;
      d.val = buf[i];
      items.push_back(d);
      ++i;
    }
    return items;
  }

  // ---------------------------------------------------------------------------------------
  // Initializer walking (shared by static and automatic initializers)
  // ---------------------------------------------------------------------------------------
  struct InitSink {
    bool dryRun = false;
    virtual ~InitSink() = default;
    virtual void scalar(Type* ty, int64_t off, Expression* e, int bitWidth, int bitOffset) {}
    virtual void string(Type* arrTy, int64_t off, StringLiteral* sl) {}
    virtual void aggregateExpr(Type* ty, int64_t off, Expression* e) {}
  };

  struct StaticSink : InitSink {
    IRGen* g;
    std::vector<uint8_t>& buf;
    std::vector<Reloc>& relocs;
    StaticSink(IRGen* gen, std::vector<uint8_t>& b, std::vector<Reloc>& r) : g(gen), buf(b), relocs(r) {}

    void put(int64_t off, int64_t size, uint64_t v) {
      for (int64_t k = 0; k < size && off + k < static_cast<int64_t>(buf.size()); ++k) {
        buf[static_cast<size_t>(off + k)] = static_cast<uint8_t>(v >> (8 * k));
      }
    }
    void scalar(Type* ty, int64_t off, Expression* e, int bitWidth, int bitOffset) override {
      if (off < 0 || off >= static_cast<int64_t>(buf.size())) return;
      int64_t sz = g->sema_.sizeOf(ty);
      if (Sema::isFloat(ty)) {
        double d = g->evalConstFloat(e);
        if (Sema::isFloat32(ty)) {
          float f = static_cast<float>(d);
          uint32_t bits;
          std::memcpy(&bits, &f, 4);
          put(off, 4, bits);
        } else {
          uint64_t bits;
          std::memcpy(&bits, &d, 8);
          put(off, 8, bits);
        }
        return;
      }
      std::string sym;
      int64_t addend = 0;
      if ((Sema::isPointer(ty) || sz == 8) && g->evalAddrConst(e, sym, addend)) {
        relocs.push_back({off, sym, addend});
        return;
      }
      int64_t v = g->sema_.evalConstExpr(e);
      if (Sema::isFloat(g->typeOf(e))) {
        double d = g->evalConstFloat(e);
        v = Sema::isUnsigned(ty) && sz == 8 ? static_cast<int64_t>(static_cast<uint64_t>(d))
                                             : static_cast<int64_t>(d);
      }
      if (bitWidth > 0) {
        uint64_t unit = 0;
        for (int64_t k = 0; k < sz; ++k) unit |= static_cast<uint64_t>(buf[static_cast<size_t>(off + k)]) << (8 * k);
        uint64_t mask = (bitWidth >= 64) ? ~0ULL : ((1ULL << bitWidth) - 1);
        unit &= ~(mask << bitOffset);
        unit |= (static_cast<uint64_t>(v) & mask) << bitOffset;
        put(off, sz, unit);
        return;
      }
      put(off, sz, static_cast<uint64_t>(v));
    }
    void string(Type* arrTy, int64_t off, StringLiteral* sl) override {
      auto bytes = decodeString(sl->val);
      int64_t len = arrTy->getArrayLen();
      for (int64_t k = 0; k < len && k < static_cast<int64_t>(bytes.size()); ++k) {
        if (off + k < static_cast<int64_t>(buf.size())) buf[static_cast<size_t>(off + k)] = bytes[k];
      }
    }
    void aggregateExpr(Type* ty, int64_t off, Expression* e) override {
      if (auto* cl = dyn_cast<PostfixExpressionCastOp>(strip(e))) {
        NestedInitializer ni(cl->initializerList);
        g->walkTop(ty, &ni, off, *this);
        return;
      }
      throw std::runtime_error("non-constant aggregate in static initializer");
    }
  };

  struct AutoSink : InitSink {
    IRGen* g;
    Operand base;
    AutoSink(IRGen* gen, Operand b) : g(gen), base(b) {}
    Operand addrAt(int64_t off) {
      return off == 0 ? base : g->builder_.emitGep(base, imm(off), 1);
    }
    void scalar(Type* ty, int64_t off, Expression* e, int bitWidth, int bitOffset) override {
      TV v = g->genExpr(e);
      LV lv{addrAt(off), ty, bitWidth, bitOffset};
      g->storeLV(lv, v);
    }
    void string(Type* arrTy, int64_t off, StringLiteral* sl) override {
      auto bytes = decodeString(sl->val);
      int64_t len = arrTy->getArrayLen();
      for (int64_t k = 0; k < len && k < static_cast<int64_t>(bytes.size()); ++k) {
        g->builder_.emitStore(imm(static_cast<int8_t>(bytes[k])), addrAt(off + k), 1);
      }
    }
    void aggregateExpr(Type* ty, int64_t off, Expression* e) override {
      TV v = g->genExpr(e);
      g->emitMemcpy(addrAt(off), v.op, g->sema_.sizeOf(ty));
    }
  };

  static StringLiteral* extractStringInit(Initializer* init) {
    if (!init) return nullptr;
    if (auto* ei = dyn_cast<ExpressionInitializer>(init)) {
      return dyn_cast<StringLiteral>(strip(ei->expr));
    }
    if (auto* ni = dyn_cast<NestedInitializer>(init)) {
      if (ni->initializers && ni->initializers->size() == 1) {
        return extractStringInit((*ni->initializers)[0]);
      }
    }
    return nullptr;
  }

  bool isCharArray(Type* t) {
    return t && t->is_array() && t->getBaseTy() &&
           (t->getBaseTy()->getKind() == Type::TY_CHAR);
  }

  // Top-level entry: an object of type `ty` at `off` initialized by `init`
  void walkTop(Type* ty, Initializer* init, int64_t off, InitSink& sink) {
    if (isCharArray(ty)) {
      if (auto* sl = extractStringInit(init)) {
        sink.string(ty, off, sl);
        return;
      }
    }
    if (auto* ni = dyn_cast<NestedInitializer>(init)) {
      if (!ni->initializers) return;
      if (ty->is_array() || Sema::isStructLike(ty)) {
        size_t pos = 0;
        walkAggregate(ty, *ni->initializers, pos, off, sink, nullptr);
      } else if (!ni->initializers->empty()) {
        walkTop(ty, (*ni->initializers)[0], off, sink);  // scalar in braces
      }
      return;
    }
    auto* ei = dyn_cast<ExpressionInitializer>(init);
    if (!ei) return;
    if (ty->is_array() || Sema::isStructLike(ty)) {
      sink.aggregateExpr(ty, off, ei->expr);
    } else {
      sink.scalar(ty, off, ei->expr, 0, 0);
    }
  }

  // Initialize one sub-object of type `ty` at `off`, consuming from list[pos...] (brace elision)
  void walkElement(Type* ty, std::vector<Initializer*>& list, size_t& pos, int64_t off, InitSink& sink,
                   int bitWidth = 0, int bitOffset = 0) {
    Initializer* it = list[pos];
    if (auto* ni = dyn_cast<NestedInitializer>(it)) {
      ++pos;
      walkTop(ty, ni, off, sink);
      return;
    }
    auto* ei = dyn_cast<ExpressionInitializer>(it);
    if (!ei) {
      ++pos;
      return;
    }
    if (isCharArray(ty) && isa<StringLiteral>(strip(ei->expr))) {
      ++pos;
      sink.string(ty, off, dyn_cast<StringLiteral>(strip(ei->expr)));
      return;
    }
    if (ty->is_array() || Sema::isStructLike(ty)) {
      // A struct-typed expression initializes the whole sub-object; otherwise brace elision
      if (Sema::isStructLike(ty) && !sink.dryRun) {
        Type* et = typeOf(ei->expr);
        if (Sema::isStructLike(et)) {
          ++pos;
          sink.aggregateExpr(ty, off, ei->expr);
          return;
        }
      }
      walkAggregate(ty, list, pos, off, sink, nullptr);
      return;
    }
    ++pos;
    sink.scalar(ty, off, ei->expr, bitWidth, bitOffset);
  }

  void walkAggregate(Type* ty, std::vector<Initializer*>& list, size_t& pos, int64_t off, InitSink& sink,
                     int64_t* maxEnd) {
    if (ty->is_array()) {
      Type* elem = ty->getBaseTy();
      int64_t esz = sema_.sizeOf(elem);
      int64_t len = ty->getArrayLen();
      int64_t idx = 0;
      bool first = true;
      while (pos < list.size()) {
        Initializer* it = list[pos];
        if (it->designation && it->designation->designators && !it->designation->designators->empty()) {
          auto* d0 = (*it->designation->designators)[0];
          if (auto* id = dyn_cast<IndexDesignator>(d0)) {
            if (!first && !maxEnd && pos > 0 && isOuterDesignation(it)) break;
            idx = sema_.evalConstExpr(id->index);
            if (it->designation->designators->size() > 1) {
              // nested designator: [i].f = v  -> handle by descending with a synthetic list
              walkDesignatedTail(elem, it, 1, off + idx * esz, sink);
              ++pos;
              if (maxEnd) *maxEnd = std::max(*maxEnd, (idx + 1) * esz);
              ++idx;
              first = false;
              continue;
            }
          } else if (!first || true) {
            if (isa<FieldDesignator>(d0)) break;  // belongs to an enclosing struct
          }
        }
        if (len > 0 && idx >= len) break;
        {
          Designation* saved = it->designation;
          it->designation = nullptr;
          size_t before = pos;
          walkElement(elem, list, pos, off + idx * esz, sink);
          it->designation = saved;
          if (pos == before) ++pos;
        }
        if (maxEnd) *maxEnd = std::max(*maxEnd, (idx + 1) * esz);
        ++idx;
        first = false;
      }
      return;
    }
    const frontend::StructLayout* sl = sema_.findStruct(ty);
    if (!sl) {
      if (pos < list.size()) ++pos;
      return;
    }
    size_t fi = 0;
    bool first = true;
    while (pos < list.size()) {
      Initializer* it = list[pos];
      if (it->designation && it->designation->designators && !it->designation->designators->empty()) {
        auto* d0 = (*it->designation->designators)[0];
        if (auto* fd = dyn_cast<FieldDesignator>(d0)) {
          size_t k = 0;
          for (; k < sl->fields.size(); ++k) {
            if (sl->fields[k].name == fd->field) break;
          }
          if (k == sl->fields.size()) break;  // not our field: enclosing aggregate
          fi = k;
          if (it->designation->designators->size() > 1) {
            const auto& f = sl->fields[fi];
            walkDesignatedTail(f.type, it, 1, off + f.offsetBytes, sink);
            ++pos;
            fi += 1 + f.unionTail;
            first = false;
            if (sl->isUnion) break;
            continue;
          }
        } else if (isa<IndexDesignator>(d0)) {
          break;
        }
      }
      if (fi >= sl->fields.size()) break;
      if (sl->isUnion && !first) break;
      const auto& f = sl->fields[fi];
      {
        Designation* saved = it->designation;
        it->designation = nullptr;
        size_t before = pos;
        walkElement(f.type, list, pos, off + f.offsetBytes, sink, f.bitWidth, f.bitOffset);
        it->designation = saved;
        if (pos == before) ++pos;
      }
      fi += 1 + f.unionTail;
      first = false;
      if (sl->isUnion) break;
    }
  }

  static bool isOuterDesignation(Initializer*) { return false; }

  // Apply designators[k...] of `it` to sub-object `ty` at `off`
  void walkDesignatedTail(Type* ty, Initializer* it, size_t k, int64_t off, InitSink& sink) {
    auto& ds = *it->designation->designators;
    if (k >= ds.size()) {
      std::vector<Initializer*> one{it};
      Designation* saved = it->designation;
      it->designation = nullptr;
      size_t p = 0;
      walkElement(ty, one, p, off, sink);
      it->designation = saved;
      return;
    }
    if (auto* fd = dyn_cast<FieldDesignator>(ds[k])) {
      const frontend::StructLayout* sl = sema_.findStruct(ty);
      if (!sl) return;
      const frontend::FieldLayout* f = sl->findField(fd->field);
      if (!f) return;
      walkDesignatedTail(f->type, it, k + 1, off + f->offsetBytes, sink);
    } else if (auto* id = dyn_cast<IndexDesignator>(ds[k])) {
      if (!ty->is_array()) return;
      int64_t idx = sema_.evalConstExpr(id->index);
      walkDesignatedTail(ty->getBaseTy(), it, k + 1, off + idx * sema_.sizeOf(ty->getBaseTy()), sink);
    }
  }

  // ---------------------------------------------------------------------------------------
  // Static constant evaluation helpers
  // ---------------------------------------------------------------------------------------
  double evalConstFloat(Expression* e) {
    e = strip(e);
    if (auto* cf = dyn_cast<ConstantF>(e)) return cf->val;
    if (auto* ci = dyn_cast<ConstantI>(e)) {
      if (Sema::isUnsigned(sema_.constIntType(ci))) return static_cast<double>(static_cast<uint64_t>(ci->val));
      return static_cast<double>(ci->val);
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_NEG_OP) return -evalConstFloat(u->expr);
      if (u->op == UnaryExpressionOnExpr::U_POS_OP) return evalConstFloat(u->expr);
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      Type* t = sema_.parseTypeName(ce->typeName);
      double v = evalConstFloat(ce->expr);
      if (Sema::isFloat32(t)) return static_cast<float>(v);
      if (Sema::isInteger(t)) return static_cast<double>(sema_.truncTo(static_cast<int64_t>(v), t));
      return v;
    }
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      double l = evalConstFloat(a->lhs), r = evalConstFloat(a->rhs);
      switch (a->op) {
        case ArithmeticExpression::A_ADD_OP: return l + r;
        case ArithmeticExpression::A_SUB_OP: return l - r;
        case ArithmeticExpression::A_MUL_OP: return l * r;
        case ArithmeticExpression::A_DIV_OP: return l / r;
        default: break;
      }
    }
    return static_cast<double>(sema_.evalConstExpr(e));
  }

  // Address constants: &obj, array/function designators, string literals, +/- integer offsets
  bool evalAddrConst(Expression* e, std::string& sym, int64_t& addend) {
    e = strip(e);
    if (auto* sl = dyn_cast<StringLiteral>(e)) {
      sym = internString(sl->val);
      addend = 0;
      return true;
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) return evalAddrConst(ce->expr, sym, addend);
    if (auto* id = dyn_cast<Identifier>(e)) {
      VarBinding* vb = lookupVar(id->name);
      if (vb && vb->addr.isGlobal() && (vb->type->is_array() || vb->type->is_function())) {
        sym = vb->addr.globalName;
        addend = 0;
        return true;
      }
      if (!vb && funcTypes_.count(id->name)) {
        sym = id->name;
        addend = 0;
        return true;
      }
      return false;
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_ADDR_OP) return evalLValueConst(u->expr, sym, addend);
      return false;
    }
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      if (a->op == ArithmeticExpression::A_ADD_OP || a->op == ArithmeticExpression::A_SUB_OP) {
        if (evalAddrConst(a->lhs, sym, addend)) {
          Type* pt = typeOf(a->lhs);
          int64_t scale = (pt && (pt->is_pointer() || pt->is_array())) ? sema_.elementStrideBytes(pt) : 1;
          int64_t k = sema_.evalConstExpr(a->rhs) * scale;
          addend += (a->op == ArithmeticExpression::A_ADD_OP) ? k : -k;
          return true;
        }
      }
    }
    return false;
  }

  bool evalLValueConst(Expression* e, std::string& sym, int64_t& addend) {
    e = strip(e);
    if (auto* cl = dyn_cast<PostfixExpressionCastOp>(e)) {
      NestedInitializer ni(cl->initializerList);
      Type* ty = completeArrayType(sema_.parseTypeName(cl->typeName), &ni);
      sym = ".Lcompound." + std::to_string(staticCounter_++);
      addend = 0;
      defineGlobal(sym, ty, &ni, true);
      return true;
    }
    if (auto* id = dyn_cast<Identifier>(e)) {
      VarBinding* vb = lookupVar(id->name);
      if (vb && vb->addr.isGlobal()) {
        sym = vb->addr.globalName;
        addend = 0;
        return true;
      }
      if (!vb && funcTypes_.count(id->name)) {
        sym = id->name;
        addend = 0;
        return true;
      }
      return false;
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      if (evalLValueConst(idx->expr, sym, addend) || evalAddrConst(idx->expr, sym, addend)) {
        Type* bt = typeOf(idx->expr);
        addend += sema_.evalConstExpr(idx->index) * sema_.elementStrideBytes(bt);
        return true;
      }
      return false;
    }
    if (auto* dot = dyn_cast<PostfixExpressionDotOp>(e)) {
      if (!evalLValueConst(dot->expr, sym, addend)) return false;
      const frontend::StructLayout* sl = sema_.findStruct(typeOf(dot->expr));
      const frontend::FieldLayout* f = sl ? sl->findField(dot->field) : nullptr;
      if (!f) return false;
      addend += f->offsetBytes;
      return true;
    }
    if (auto* pop = dyn_cast<PostfixExpressionPtrOp>(e)) {
      if (!evalAddrConst(pop->expr, sym, addend)) return false;
      Type* pt = typeOf(pop->expr);
      const frontend::StructLayout* sl = sema_.findStruct(pt ? pt->getBaseTy() : nullptr);
      const frontend::FieldLayout* f = sl ? sl->findField(pop->field) : nullptr;
      if (!f) return false;
      addend += f->offsetBytes;
      return true;
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_DEREF_OP) return evalAddrConst(u->expr, sym, addend);
    }
    if (auto* sl = dyn_cast<StringLiteral>(e)) {
      sym = internString(sl->val);
      addend = 0;
      return true;
    }
    return false;
  }

  // ---------------------------------------------------------------------------------------
  // typeOf: compute the (undecayed) C type of an expression without emitting code
  // ---------------------------------------------------------------------------------------
  Type* typeOf(Expression* e) {
    e = strip(e);
    if (auto* id = dyn_cast<Identifier>(e)) {
      if (VarBinding* vb = lookupVar(id->name)) return vb->type;
      auto fit = funcTypes_.find(id->name);
      if (fit != funcTypes_.end()) return fit->second;
      int64_t ev;
      if (sema_.lookupEnum(id->name, ev)) return &ty_int;
      return &ty_int;
    }
    if (auto* sl = dyn_cast<StringLiteral>(e)) return stringType(sl);
    // Generate into a throw-away function
    Function tmpFn("__cc98_typeof_tmp");
    BasicBlock* bb = tmpFn.createBlock("entry");
    Function* savedFn = curFn_;
    BasicBlock* savedBB = builder_.currentBlock();
    Function* savedBuilderFn = builder_.currentFunction();
    size_t savedStrings = mod_->strings.size();
    int savedStrCounter = strCounter_;
    curFn_ = &tmpFn;
    builder_.setInsertPoint(&tmpFn, bb);
    Type* t = nullptr;
    try {
      if (isLValueExpr(e)) {
        t = genLValue(e).ty;
      } else {
        t = genExpr(e).ty;
      }
    } catch (...) {
      curFn_ = savedFn;
      builder_.setInsertPoint(savedBuilderFn, savedBB);
      throw;
    }
    curFn_ = savedFn;
    builder_.setInsertPoint(savedBuilderFn, savedBB);
    mod_->strings.resize(savedStrings);
    strCounter_ = savedStrCounter;
    return t ? t : &ty_int;
  }

  bool isLValueExpr(Expression* e) {
    e = strip(e);
    if (isa<Identifier>(e) || isa<StringLiteral>(e) || isa<PostfixExpressionIndexOp>(e) ||
        isa<PostfixExpressionDotOp>(e) || isa<PostfixExpressionPtrOp>(e) ||
        isa<PostfixExpressionCastOp>(e)) {
      return true;
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) return u->op == UnaryExpressionOnExpr::U_DEREF_OP;
    return false;
  }

  // ---------------------------------------------------------------------------------------
  // Functions
  // ---------------------------------------------------------------------------------------
  static FunctionDeclarator* findNamingFuncDecl(DirectDeclarator* d) {
    if (auto* fd = dyn_cast<FunctionDeclarator>(d)) {
      DirectDeclarator* inner = fd->decl;
      if (isa<IdentifierDeclarator>(inner)) return fd;
      if (auto* p = dyn_cast<ParenthesizedDeclarator>(inner)) {
        if (!p->decl->pointer) {
          if (auto* r = findNamingFuncDecl(p->decl->decl)) return r;
          if (isa<IdentifierDeclarator>(p->decl->decl)) return fd;
        }
      }
      return findNamingFuncDecl(inner);
    }
    if (auto* p = dyn_cast<ParenthesizedDeclarator>(d)) return findNamingFuncDecl(p->decl->decl);
    if (auto* a = dyn_cast<ArrayDeclarator>(d)) return findNamingFuncDecl(a->decl);
    return nullptr;
  }

  void genFunction(FunctionDefinition* n) {
    bool isStatic = sema_.hasStaticSpec(n->declSpecs);
    Type* retBase = sema_.parseFullSpecs(n->declSpecs);
    frontend::ParsedDecl pd = sema_.parseDeclarator(n->decl, retBase);
    Type* fty = pd.type;
    const frontend::FuncSig* sig = sema_.funcSigOf(fty);
    Type* retTy = sig ? sig->ret : &ty_int;

    // K&R-style parameter lists: int f(a, b) int a; char *b; { ... }
    std::vector<std::pair<std::string, Type*>> params = pd.params;
    FunctionDeclarator* fdecl = findNamingFuncDecl(n->decl->decl);
    if (fdecl && fdecl->oldStyleParams) {
      params.clear();
      std::unordered_map<std::string, Type*> declared;
      if (n->oldStyleParams) {
        for (auto* nd : *n->oldStyleParams) {
          Type* b = sema_.parseFullSpecs(nd->declSpecs);
          if (!nd->initDecls) continue;
          for (auto* id : *nd->initDecls) {
            frontend::ParsedDecl p = sema_.parseDeclarator(id->decl, b);
            Type* t = p.type;
            if (t->is_array()) t = t->getBaseTy()->pointer_to();
            if (Sema::isFloat32(t)) t = &ty_double;
            declared[p.name] = t;
          }
        }
      }
      std::vector<Type*> ptys;
      for (const char* nm : *fdecl->oldStyleParams) {
        auto it = declared.find(nm);
        Type* t = it != declared.end() ? it->second : &ty_int;
        params.push_back({nm, t});
      }
    }
    if (funcStatic_.count(pd.name)) isStatic = true;
    if (!funcTypes_.count(pd.name) || (sig && sig->hasProto)) funcTypes_[pd.name] = fty;

    Function* fn = mod_->findFunction(pd.name);
    if (fn && fn->isDecl) {
      fn->isDecl = false;
      fn->params.clear();
      fn->blocks.clear();
      fn->nextVReg = 0;
      fn->nextBlockId = 0;
    } else if (!fn) {
      fn = mod_->createFunction(pd.name, IRType::I64, false);
    }
    fn->retType = Sema::isVoid(retTy) ? IRType::Void : IRType::I64;
    fn->retFloat = Sema::isFloat(retTy);
    fn->ret2 = 0;
    fn->isVariadic = pd.variadic;
    fn->isStatic = isStatic;
    bool structRet = Sema::isStructLike(retTy);
    StructClass rc = structRet ? classify(retTy) : StructClass{};
    if (structRet && !rc.memory) {
      fn->retFloat = rc.sse[0];
      fn->ret2 = rc.n == 2 ? (rc.sse[1] ? 2 : 1) : 0;
    }

    curFn_ = fn;
    curRetTy_ = retTy;
    userLabels_.clear();
    breakTargets_.clear();
    continueTargets_.clear();
    switchStack_.clear();

    BasicBlock* entry = fn->createBlock("entry");
    builder_.setInsertPoint(fn, entry);

    pushScope();
    int gpUsed = 0, fpUsed = 0;
    curSret_ = Operand::makeNone();
    if (structRet && rc.memory) {
      int vreg = fn->allocVReg();
      Param p;
      p.name = ".sret";
      p.vreg = vreg;
      p.type = IRType::Ptr;
      fn->params.push_back(p);
      curSret_ = Operand::makeVReg(vreg);
      gpUsed = 1;
    }
    for (const auto& [pname, ptype] : params) {
      if (Sema::isStructLike(ptype)) {
        int64_t stSz = sema_.sizeOf(ptype);
        if (rv64_ && stSz > 16) {
          // The caller supplies a private copy of large aggregate arguments.
          Param p{pname, fn->allocVReg(), IRType::Ptr};
          fn->params.push_back(p);
          if (!pname.empty()) bindVar(pname, {Operand::makeVReg(p.vreg), ptype});
          ++gpUsed;
          continue;
        }
        StructClass c = classify(ptype);
        int needG = 0, needF = 0;
        for (int k = 0; k < c.n; ++k) (c.sse[k] ? needF : needG)++;
        bool inRegs = !c.memory && gpUsed + needG <= (rv64_ ? 8 : 6) && fpUsed + needF <= 8;
        Operand slot = objectSlot(ptype);
        if (inRegs) {
          for (int k = 0; k < c.n; ++k) {
            Param p;
            p.name = pname + "." + std::to_string(k);
            p.vreg = fn->allocVReg();
            p.isFloat = c.sse[k];
            p.onStack = false;
            fn->params.push_back(p);
            storeChunk(slot, c.off[k], Operand::makeVReg(p.vreg), c.sz[k]);
          }
          gpUsed += needG;
          fpUsed += needF;
        } else {
          int nChunks = static_cast<int>((stSz + 7) / 8);
          for (int k = 0; k < nChunks; ++k) {
            Param p;
            p.name = pname + "." + std::to_string(k);
            p.vreg = fn->allocVReg();
            p.isFloat = false;
            p.onStack = !rv64_;
            fn->params.push_back(p);
            storeChunk(slot, k * 8, Operand::makeVReg(p.vreg), std::min<int64_t>(8, stSz - k * 8));
          }
          if (rv64_) gpUsed += nChunks;
        }
        if (!pname.empty()) bindVar(pname, {slot, ptype});
        continue;
      }
      int vreg = fn->allocVReg();
      IRType irTy = ptype->is_pointer() ? IRType::Ptr : IRType::I64;
      Param p;
      p.name = pname;
      p.vreg = vreg;
      p.type = irTy;
      p.isFloat = Sema::isFloat(ptype) && (!rv64_ || fpUsed < 8);
      if (!p.isFloat && !ptype->is_pointer()) {
        int64_t sz = sema_.sizeOf(ptype);
        if (sz == 1 || sz == 2 || sz == 4) {
          p.extWidth = static_cast<int>(sz);
          p.extUnsigned = Sema::isUnsigned(ptype);
        }
      }
      fn->params.push_back(p);
      if (p.isFloat) ++fpUsed;
      else ++gpUsed;
      if (!pname.empty()) {
        Operand slot = objectSlot(ptype);
        LV lv{slot, ptype};
        Operand value = Operand::makeVReg(vreg);
        if (Sema::isFloat32(ptype)) value = builder_.emitUnary(Opcode::F32Unpack, value);
        if (rv64_ && Sema::isInteger(ptype) && p.extUnsigned && p.extWidth == 4)
          value = normalizeInt(value, ptype);
        storeLV(lv, TV{value, ptype});
        bindVar(pname, {slot, ptype});
      }
    }

    funcNameLabel_.clear();
    curFnName_ = pd.name;
    genStmt(n->body);

    auto finish = [&]() {
      if (fn->retType == IRType::Void) {
        builder_.emitRet();
      } else {
        builder_.emitRet(Sema::isFloat(retTy) ? fimm(0.0) : imm(0));
      }
    };
    if (!builder_.currentBlock()->isTerminated()) finish();
    for (auto& bb : fn->blocks) {
      if (!bb->isTerminated()) {
        builder_.setInsertPoint(fn, bb.get());
        finish();
      }
    }
    popScope();
    curFn_ = nullptr;
  }

  // ---------------------------------------------------------------------------------------
  // Statements
  // ---------------------------------------------------------------------------------------
  void collectSwitchCases(Node* n, std::vector<const CaseStatement*>& cases, const DefaultStatement*& defStmt) {
    if (!n || isa<SwitchStatement>(n)) return;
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

  void ensureInsertable() {
    if (builder_.currentBlock()->isTerminated()) {
      BasicBlock* dead = curFn_->createBlock("unreachable");
      builder_.setInsertPoint(curFn_, dead);
    }
  }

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
      Operand cond = genCond(ifs->cond);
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
      TV cv = genExpr(sw->cond);
      Type* ct = sema_.promote(cv.ty);
      Operand condVal = convert(cv, ct);
      BasicBlock* endBB = curFn_->createBlock("sw.end");
      std::vector<const CaseStatement*> cases;
      const DefaultStatement* defStmt = nullptr;
      collectSwitchCases(sw->body, cases, defStmt);
      SwitchContext ctx;
      ctx.endBB = endBB;
      for (const auto* c : cases) ctx.caseBlocks[c] = curFn_->createBlock("sw.case");
      if (defStmt) ctx.defaultBB = curFn_->createBlock("sw.default");

      std::vector<int64_t> vals;
      for (const auto* c : cases) vals.push_back(sema_.truncTo(sema_.evalConstExpr(c->expr), ct));
      bool emittedSwitch = false;
      if (cases.size() >= 4) {
        std::vector<std::pair<int64_t, BasicBlock*>> sc;
        int64_t minC = vals[0], maxC = vals[0];
        for (size_t i = 0; i < cases.size(); ++i) {
          minC = std::min(minC, vals[i]);
          maxC = std::max(maxC, vals[i]);
          sc.push_back({vals[i], ctx.caseBlocks[cases[i]]});
        }
        int64_t range = maxC - minC + 1;
        if (range > 0 && range <= 256 && static_cast<size_t>(range) <= cases.size() * 2) {
          builder_.emitSwitch(condVal, ctx.defaultBB ? ctx.defaultBB : endBB, std::move(sc));
          emittedSwitch = true;
        }
      }
      if (!emittedSwitch) {
        for (size_t i = 0; i < cases.size(); ++i) {
          Operand eq = builder_.emitICmp(ICmpPred::EQ, condVal, imm(vals[i]));
          BasicBlock* nextCheck = (i + 1 < cases.size()) ? curFn_->createBlock("sw.check")
                                                         : (ctx.defaultBB ? ctx.defaultBB : endBB);
          builder_.emitCondBr(eq, ctx.caseBlocks[cases[i]], nextCheck);
          if (i + 1 < cases.size()) builder_.setInsertPoint(curFn_, nextCheck);
        }
        if (cases.empty()) builder_.emitBr(ctx.defaultBB ? ctx.defaultBB : endBB);
      }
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
      if (switchStack_.empty()) throw std::runtime_error("case label outside switch");
      BasicBlock* targetBB = switchStack_.back().caseBlocks.at(cs);
      builder_.emitBr(targetBB);
      builder_.setInsertPoint(curFn_, targetBB);
      genStmt(cs->stmt);
      return;
    }
    if (auto* ds = dyn_cast<DefaultStatement>(n)) {
      if (switchStack_.empty()) throw std::runtime_error("default label outside switch");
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
      Operand cond = genCond(ws->cond);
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
      Operand cond = genCond(dws->cond);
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
        Operand cond = genCond(fs->cond);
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
      if (breakTargets_.empty()) throw std::runtime_error("break outside loop or switch");
      builder_.emitBr(breakTargets_.back());
      return;
    }
    if (isa<ContinueStatement>(n)) {
      if (continueTargets_.empty()) throw std::runtime_error("continue outside loop");
      builder_.emitBr(continueTargets_.back());
      return;
    }
    if (auto* rs = dyn_cast<ReturnStatement>(n)) {
      if (rs->expr) {
        TV v = genExpr(rs->expr);
        if (Sema::isVoid(curRetTy_)) {
          builder_.emitRet();
        } else {
          if (Sema::isStructLike(curRetTy_)) {
            int64_t sz = sema_.sizeOf(curRetTy_);
            if (!curSret_.isNone()) {
              emitMemcpy(curSret_, v.op, sz);
              builder_.emitRet(curSret_);
            } else {
              StructClass c = classify(curRetTy_);
              Operand v0 = packStructChunk(v.op, c, 0, true);
              if (c.n == 2) {
                Operand v1 = packStructChunk(v.op, c, 1, true);
                builder_.emitRet(v0);
                builder_.lastInst()->args.push_back(v1);
              } else {
                builder_.emitRet(v0);
              }
            }
            return;
          }
          Operand result = convert(v, curRetTy_);
          if (Sema::isFloat32(curRetTy_)) result = builder_.emitUnary(Opcode::F32Pack, result);
          if (rv64_ && Sema::isInteger(curRetTy_) && sema_.sizeOf(curRetTy_) == 4)
            result = normalizeInt(result, &ty_int);
          builder_.emitRet(result);
        }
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

  // ---------------------------------------------------------------------------------------
  // Local declarations
  // ---------------------------------------------------------------------------------------
  Operand objectSlot(Type* ty, int requested = 0) {
    int align = std::max(requested, sema_.alignOf(ty));
    int slots = sema_.typeSlots(ty);
    if (align <= 16) return builder_.emitAlloca(slots, align);
    // Both ABIs guarantee 16-byte stack alignment. Align an interior pointer
    // when an object requests a larger boundary.
    Operand raw = builder_.emitAlloca(slots + align / 8);
    Operand end = builder_.emitBinary(Opcode::Add, raw, imm(align - 1));
    return builder_.emitBinary(Opcode::And, end, imm(-align));
  }

  void genLocalDecl(NormalDeclaration* n) {
    bool isTypedef = sema_.hasTypedefSpec(n->declSpecs);
    bool isStatic = sema_.hasStaticSpec(n->declSpecs);
    bool isExtern = sema_.hasExternSpec(n->declSpecs);
    Type* base = sema_.parseFullSpecs(n->declSpecs);
    if (!n->initDecls) return;
    for (auto* initDecl : *n->initDecls) {
      frontend::ParsedDecl pd = sema_.parseDeclarator(initDecl->decl, base);
      if (isTypedef) {
        int reqAl = std::max(sema_.requestedAlignment(n->declSpecs), initDecl->explicitAlign);
        sema_.registerTypedef(pd.name, sema_.withAlign(pd.type, reqAl));
        continue;
      }
      if (pd.type->is_function()) {
        ensureFunction(pd.name, pd.type, false);
        continue;
      }
      Type* ty = completeArrayType(pd.type, initDecl->initializer);
      int reqAl = std::max(sema_.requestedAlignment(n->declSpecs), initDecl->explicitAlign);
      ty = sema_.withAlign(ty, reqAl);
      if (isExtern) {
        bindVar(pd.name, {Operand::makeGlobal(pd.name), ty});
        continue;
      }
      if (isStatic) {
        std::string gname = curFnName_ + "." + pd.name + "." + std::to_string(staticCounter_++);
        bindVar(pd.name, {Operand::makeGlobal(gname), ty});
        defineGlobal(gname, ty, initDecl->initializer, true, reqAl);
        continue;
      }
      Operand addr = objectSlot(ty, reqAl);
      bindVar(pd.name, {addr, ty});
      if (initDecl->initializer) {
        Initializer* init = initDecl->initializer;
        bool aggregate = ty->is_array() || Sema::isStructLike(ty);
        if (aggregate && (isa<NestedInitializer>(init) || extractStringInit(init))) {
          emitMemset0(addr, sema_.sizeOf(ty));
        }
        AutoSink sink(this, addr);
        walkTop(ty, init, 0, sink);
      }
    }
  }

  void emitMemset0(Operand addr, int64_t size) {
    if (size <= 128) {
      int64_t off = 0;
      for (int w : {8, 4, 2, 1}) {
        while (size - off >= w) {
          Operand a = off == 0 ? addr : builder_.emitGep(addr, imm(off), 1);
          builder_.emitStore(imm(0), a, w);
          off += w;
        }
      }
      return;
    }
    emitLibCall("memset", {addr, imm(0), imm(size)});
  }

  void emitMemcpy(Operand dst, Operand src, int64_t size, bool vol = false) {
    if (vol || size <= 128) {
      int64_t off = 0;
      for (int w : {8, 4, 2, 1}) {
        while (size - off >= w) {
          Operand s = off == 0 ? src : builder_.emitGep(src, imm(off), 1);
          Operand v = builder_.emitLoad(s, w, false, vol);
          Operand d = off == 0 ? dst : builder_.emitGep(dst, imm(off), 1);
          builder_.emitStore(v, d, w, vol);
          off += w;
        }
      }
      return;
    }
    emitLibCall("memcpy", {dst, src, imm(size)});
  }

  void emitLibCall(const std::string& name, std::vector<Operand> args) {
    size_t n = args.size();
    builder_.emitCall(name, std::move(args), IRType::Void);
    if (Inst* call = builder_.lastInst()) call->argFloat.assign(n, false);
  }

  // ---------------------------------------------------------------------------------------
  // Conversions
  // ---------------------------------------------------------------------------------------
  // Re-establish the register invariant for an integer of type `to` (size < 8)
  Operand normalizeInt(Operand v, Type* to) {
    int64_t sz = sema_.sizeOf(to);
    if (to->getKind() == Type::TY_BOOL) {
      return builder_.emitICmp(ICmpPred::NE, v, imm(0));
    }
    if (sz >= 8) return v;
    if (v.isImm()) return imm(sema_.truncTo(v.imm, to));
    int bits = static_cast<int>(sz * 8);
    if (Sema::isUnsigned(to)) {
      return builder_.emitBinary(Opcode::And, v, imm(static_cast<int64_t>((1ULL << bits) - 1)));
    }
    Operand s = builder_.emitBinary(Opcode::Shl, v, imm(64 - bits));
    return builder_.emitBinary(Opcode::AShr, s, imm(64 - bits));
  }

  Operand convert(const TV& v, Type* to) {
    Type* from = v.ty ? v.ty : &ty_int;
    if (!to || Sema::isVoid(to)) return v.op;
    if (Sema::isStructLike(to) || to->is_array()) return v.op;
    if (to->getKind() == Type::TY_BOOL) {
      if (from->getKind() == Type::TY_BOOL) return v.op;
      if (Sema::isFloat(from)) return emitFCmp(ICmpPred::NE, v.op, fimm(0.0));
      if (v.op.isImm()) return imm(v.op.imm != 0);
      return builder_.emitICmp(ICmpPred::NE, v.op, imm(0));
    }
    bool ff = Sema::isFloat(from), tf = Sema::isFloat(to);
    if (ff && tf) {
      if (Sema::isFloat32(to) && !Sema::isFloat32(from))
        return builder_.emitUnary(Opcode::F32Round, v.op);
      return v.op;
    }
    if (tf) {
      bool u64 = Sema::isUnsigned(from) && sema_.sizeOf(from) == 8;
      if (v.op.isImm()) {
        if (Sema::isFloat32(to))
          return fimm(u64 ? static_cast<float>(static_cast<uint64_t>(v.op.imm)) : static_cast<float>(v.op.imm));
        return fimm(u64 ? static_cast<double>(static_cast<uint64_t>(v.op.imm)) : static_cast<double>(v.op.imm));
      }
      Operand result = builder_.emitUnary(u64 ? Opcode::UIToFP : Opcode::SIToFP, v.op);
      builder_.lastInst()->fp32 = Sema::isFloat32(to);
      return result;
    }
    if (ff) {
      bool u64 = Sema::isUnsigned(to) && sema_.sizeOf(to) == 8;
      Operand iv = builder_.emitUnary(u64 ? Opcode::FPToUI : Opcode::FPToSI, v.op);
      return Sema::isInteger(to) ? normalizeInt(iv, to) : iv;
    }
    // integer/pointer -> integer/pointer
    if (!Sema::isInteger(to)) return v.op;  // to pointer: no-op
    int64_t tsz = sema_.sizeOf(to);
    if (tsz >= 8) return v.op;
    int64_t fsz = Sema::isInteger(from) ? sema_.sizeOf(from) : 8;
    bool needs = fsz > tsz || (fsz == tsz && Sema::isUnsigned(from) != Sema::isUnsigned(to)) ||
                 (fsz < tsz && Sema::isUnsigned(to) && !Sema::isUnsigned(from));
    if (!needs) return v.op;
    return normalizeInt(v.op, to);
  }

  Operand emitFCmp(ICmpPred pred, Operand a, Operand b) {
    Operand r = builder_.emitICmp(pred, a, b);
    if (Inst* in = builder_.lastInst()) in->op = Opcode::FCmp;
    return r;
  }

  Operand genCond(Expression* e) {
    TV v = genExpr(e);
    if (Sema::isFloat(v.ty)) return emitFCmp(ICmpPred::NE, v.op, fimm(0.0));
    return v.op;
  }

  // Array/function decay for rvalues
  TV decay(const LV& lv) {
    if (lv.ty->is_array()) return {lv.addr, lv.ty->getBaseTy()->pointer_to()};
    if (lv.ty->is_function()) return {lv.addr, lv.ty->pointer_to()};
    return loadLV(lv);
  }

  TV loadLV(const LV& lv) {
    Type* t = lv.ty;
    if (t->is_array()) return {lv.addr, t->getBaseTy()->pointer_to()};
    if (t->is_function()) return {lv.addr, t->pointer_to()};
    if (Sema::isStructLike(t)) return {lv.addr, t};
    int w = sema_.memWidthBytes(t);
    if (lv.bitWidth > 0) {
      int needBytes = (lv.bitOffset + lv.bitWidth + 7) / 8;
      if (needBytes > w) w = needBytes <= 2 ? 2 : (needBytes <= 4 ? 4 : 8);
      Operand unit = builder_.emitLoad(lv.addr, w, true, t->is_volatile);
      Operand sh = lv.bitOffset ? builder_.emitBinary(Opcode::LShr, unit, imm(lv.bitOffset)) : unit;
      Type* promTy = sema_.promoteBitfield(t, lv.bitWidth);
      if (Sema::isUnsigned(t)) {
        uint64_t mask = lv.bitWidth >= 64 ? ~0ULL : ((1ULL << lv.bitWidth) - 1);
        return {builder_.emitBinary(Opcode::And, sh, imm(static_cast<int64_t>(mask))), promTy};
      }
      Operand l = builder_.emitBinary(Opcode::Shl, sh, imm(64 - lv.bitWidth));
      return {builder_.emitBinary(Opcode::AShr, l, imm(64 - lv.bitWidth)), promTy};
    }
    Operand v = builder_.emitLoad(lv.addr, w, Sema::isUnsigned(t), t->is_volatile);
    if (Sema::isFloat32(t)) {
      if (Inst* in = builder_.lastInst()) in->memFloat32 = true;
    }
    return {v, t};
  }

  void storeLV(const LV& lv, const TV& v) {
    Type* t = lv.ty;
    if (Sema::isStructLike(t)) {
      emitMemcpy(lv.addr, v.op, sema_.sizeOf(t), t->is_volatile || v.ty->is_volatile);
      return;
    }
    Operand val = convert(v, t);
    int w = sema_.memWidthBytes(t);
    if (lv.bitWidth > 0) {
      int needBytes = (lv.bitOffset + lv.bitWidth + 7) / 8;
      if (needBytes > w) w = needBytes <= 2 ? 2 : (needBytes <= 4 ? 4 : 8);
      uint64_t mask = lv.bitWidth >= 64 ? ~0ULL : ((1ULL << lv.bitWidth) - 1);
      Operand unit = builder_.emitLoad(lv.addr, w, true, t->is_volatile);
      Operand cleared = builder_.emitBinary(Opcode::And, unit, imm(static_cast<int64_t>(~(mask << lv.bitOffset))));
      Operand nv = builder_.emitBinary(Opcode::And, val, imm(static_cast<int64_t>(mask)));
      if (lv.bitOffset) nv = builder_.emitBinary(Opcode::Shl, nv, imm(lv.bitOffset));
      Operand merged = builder_.emitBinary(Opcode::Or, cleared, nv);
      builder_.emitStore(merged, lv.addr, w, t->is_volatile);
      return;
    }
    builder_.emitStore(val, lv.addr, w, t->is_volatile);
    if (Sema::isFloat32(t)) {
      if (Inst* in = builder_.lastInst()) in->memFloat32 = true;
    }
  }

  // Value of a bit-field/narrow store as seen by the expression result
  TV assignedValue(const LV& lv, const TV& v) {
    if (Sema::isStructLike(lv.ty)) return {lv.addr, lv.ty};
    if (lv.bitWidth > 0) {
      TV t{convert(v, lv.ty), lv.ty};
      Operand m;
      if (Sema::isUnsigned(lv.ty)) {
        uint64_t mask = lv.bitWidth >= 64 ? ~0ULL : ((1ULL << lv.bitWidth) - 1);
        m = builder_.emitBinary(Opcode::And, t.op, imm(static_cast<int64_t>(mask)));
      } else {
        Operand l = builder_.emitBinary(Opcode::Shl, t.op, imm(64 - lv.bitWidth));
        m = builder_.emitBinary(Opcode::AShr, l, imm(64 - lv.bitWidth));
      }
      return {m, sema_.promoteBitfield(lv.ty, lv.bitWidth)};
    }
    return {convert(v, lv.ty), lv.ty};
  }

  // ---------------------------------------------------------------------------------------
  // LValues
  // ---------------------------------------------------------------------------------------
  LV fieldLV(Operand baseAddr, Type* sty, const char* field) {
    const frontend::StructLayout* sl = sema_.findStruct(sty);
    if (!sl) throw std::runtime_error(std::string("member access on non-struct type (field ") + field + ")");
    const frontend::FieldLayout* fl = sl->findField(field);
    if (!fl) throw std::runtime_error(std::string("unknown struct field: ") + field);
    Operand a = fl->offsetBytes == 0 ? baseAddr : builder_.emitGep(baseAddr, imm(fl->offsetBytes), 1);
    return {a, sty->is_volatile ? Sema::withVolatile(fl->type) : fl->type, fl->bitWidth, fl->bitOffset};
  }

  LV genLValue(Expression* e) {
    e = strip(e);
    if (auto* id = dyn_cast<Identifier>(e)) {
      if (VarBinding* vb = lookupVar(id->name)) return {vb->addr, vb->type};
      auto fit = funcTypes_.find(id->name);
      if (fit != funcTypes_.end()) return {Operand::makeGlobal(id->name), fit->second};
      throw std::runtime_error(std::string("undefined variable: ") + id->name);
    }
    if (auto* sl = dyn_cast<StringLiteral>(e)) {
      return {Operand::makeGlobal(internString(sl->val)), stringType(sl)};
    }
    if (isa<FuncName>(e)) {
      std::string raw = "\"" + curFnName_ + "\"";
      return {Operand::makeGlobal(internString(raw)),
              ty_char.array_of(static_cast<int>(curFnName_.size() + 1))};
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_DEREF_OP) {
        TV p = genExpr(u->expr);
        Type* pt = p.ty;
        Type* elem = (pt && (pt->is_pointer() || pt->is_array()) && pt->getBaseTy()) ? pt->getBaseTy() : &ty_int;
        if (pt && pt->is_function()) elem = pt;
        return {p.op, elem};
      }
    }
    if (auto* dot = dyn_cast<PostfixExpressionDotOp>(e)) {
      Operand baseAddr;
      Type* sty;
      if (isLValueExpr(dot->expr)) {
        LV b = genLValue(dot->expr);
        baseAddr = b.addr;
        sty = b.ty;
      } else {
        TV b = genExpr(dot->expr);
        baseAddr = b.op;
        sty = b.ty;
      }
      return fieldLV(baseAddr, sty, dot->field);
    }
    if (auto* ptrOp = dyn_cast<PostfixExpressionPtrOp>(e)) {
      TV p = genExpr(ptrOp->expr);
      Type* pointee = (p.ty && p.ty->is_pointer()) ? p.ty->getBaseTy() : nullptr;
      return fieldLV(p.op, pointee, ptrOp->field);
    }
    if (auto* idx = dyn_cast<PostfixExpressionIndexOp>(e)) {
      TV b = genExpr(idx->expr);
      TV i = genExpr(idx->index);
      if (!(b.ty && b.ty->is_pointer()) && i.ty && i.ty->is_pointer()) std::swap(b, i);
      Type* elem = (b.ty && b.ty->is_pointer() && b.ty->getBaseTy()) ? b.ty->getBaseTy() : &ty_int;
      Operand io = convert(i, &ty_long);
      int64_t stride = sema_.sizeOf(elem);
      if (stride <= 0) stride = 1;
      Operand a;
      if (io.isImm()) {
        a = io.imm == 0 ? b.op : builder_.emitGep(b.op, imm(io.imm * stride), 1);
      } else {
        a = builder_.emitGep(b.op, io, static_cast<int>(stride));
      }
      return {a, elem};
    }
    if (auto* cl = dyn_cast<PostfixExpressionCastOp>(e)) {
      Type* ty = sema_.parseTypeName(cl->typeName);
      NestedInitializer ni(cl->initializerList);
      ty = completeArrayType(ty, &ni);
      Operand addr = objectSlot(ty);
      emitMemset0(addr, sema_.sizeOf(ty));
      AutoSink sink(this, addr);
      walkTop(ty, &ni, 0, sink);
      return {addr, ty};
    }
    // Non-lvalue struct expressions (calls, ternaries, assignments) evaluate to an address
    TV v = genExpr(e);
    if (Sema::isStructLike(v.ty)) return {v.op, v.ty};
    throw std::runtime_error("expression is not an lvalue");
  }

  // ---------------------------------------------------------------------------------------
  // Expressions
  // ---------------------------------------------------------------------------------------
  TV genExpr(Expression* e) {
    e = strip(e);
    if (auto* ci = dyn_cast<ConstantI>(e)) {
      Type* t = sema_.constIntType(ci);
      return {imm(sema_.truncTo(ci->val, t)), t};
    }
    if (auto* cf = dyn_cast<ConstantF>(e)) {
      return {fimm(cf->val), cf->isFloat ? &ty_float : &ty_double};
    }
    if (auto* ec = dyn_cast<EnumerationConstantUse>(e)) {
      int64_t v = 0;
      sema_.lookupEnum(ec->_enum, v);
      return {imm(v), &ty_int};
    }
    if (auto* id = dyn_cast<Identifier>(e)) {
      if (!lookupVar(id->name)) {
        int64_t ev = 0;
        if (sema_.lookupEnum(id->name, ev)) return {imm(ev), &ty_int};
      }
      return decay(genLValue(id));
    }
    if (isa<StringLiteral>(e) || isa<FuncName>(e) || isa<PostfixExpressionDotOp>(e) ||
        isa<PostfixExpressionPtrOp>(e) || isa<PostfixExpressionIndexOp>(e) ||
        isa<PostfixExpressionCastOp>(e)) {
      return decay(genLValue(e));
    }
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      Type* to = sema_.parseTypeName(ce->typeName);
      TV v = genExpr(ce->expr);
      if (Sema::isVoid(to)) return {Operand::makeNone(), &ty_void};
      return {convert(v, to), to};
    }
    if (auto* comma = dyn_cast<CommaExpression>(e)) {
      TV res{imm(0), &ty_int};
      for (auto* sub : comma->exprs) res = genExpr(sub);
      return res;
    }
    if (auto* condE = dyn_cast<ConditionalExpression>(e)) return genConditional(condE);
    if (auto* inc = dyn_cast<PostfixExpressionIncOp>(e)) return genIncDec(inc->expr, true, true);
    if (auto* dec = dyn_cast<PostfixExpressionDecOp>(e)) return genIncDec(dec->expr, false, true);
    if (auto* call = dyn_cast<PostfixExpressionCallOp>(e)) return genCall(call);
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      switch (u->op) {
        case UnaryExpressionOnExpr::U_INC_OP: return genIncDec(u->expr, true, false);
        case UnaryExpressionOnExpr::U_DEC_OP: return genIncDec(u->expr, false, false);
        case UnaryExpressionOnExpr::U_ADDR_OP: {
          LV lv = genLValue(u->expr);
          return {lv.addr, lv.ty->pointer_to()};
        }
        case UnaryExpressionOnExpr::U_DEREF_OP: return decay(genLValue(e));
        case UnaryExpressionOnExpr::U_POS_OP: {
          TV v = genExpr(u->expr);
          Type* t = sema_.promote(v.ty);
          return {convert(v, t), t};
        }
        case UnaryExpressionOnExpr::U_NEG_OP: {
          TV v = genExpr(u->expr);
          if (Sema::isFloat(v.ty)) {
            return {builder_.emitBinary(Opcode::Xor, v.op, imm(INT64_MIN)), v.ty};
          }
          Type* t = sema_.promote(v.ty);
          Operand o = convert(v, t);
          Operand r = o.isImm() ? imm(-o.imm) : builder_.emitUnary(Opcode::Neg, o);
          return {normalizeIfUnsigned32(r, t), t};
        }
        case UnaryExpressionOnExpr::U_REV_OP: {
          TV v = genExpr(u->expr);
          Type* t = sema_.promote(v.ty);
          Operand o = convert(v, t);
          Operand r = o.isImm() ? imm(~o.imm) : builder_.emitUnary(Opcode::Not, o);
          return {normalizeIfUnsigned32(r, t), t};
        }
        case UnaryExpressionOnExpr::U_NOT_OP: {
          TV v = genExpr(u->expr);
          if (Sema::isFloat(v.ty)) return {emitFCmp(ICmpPred::EQ, v.op, fimm(0.0)), &ty_int};
          return {builder_.emitUnary(Opcode::LNot, v.op), &ty_int};
        }
        case UnaryExpressionOnExpr::U_SIZEOF_OP: {
          return {imm(sema_.sizeOf(typeOf(u->expr))), &ty_ulong};
        }
      }
    }
    if (auto* ut = dyn_cast<UnaryExpressionOnType>(e)) {
      Type* ty = sema_.parseTypeName(ut->typeName);
      int64_t v = ut->op == UnaryExpressionOnType::U_SIZEOF_OP ? sema_.sizeOf(ty) : sema_.alignOf(ty);
      return {imm(v), &ty_ulong};
    }
    if (auto* assign = dyn_cast<AssignmentExpression>(e)) return genAssign(assign);
    if (auto* bin = dyn_cast<ArithmeticExpression>(e)) return genBinary(bin);
    throw std::runtime_error("unsupported expression in IRGen");
  }

  Operand normalizeIfUnsigned32(Operand v, Type* t) {
    if (Sema::isUnsigned(t) && sema_.sizeOf(t) < 8) return normalizeInt(v, t);
    return v;
  }

  TV genConditional(ConditionalExpression* condE) {
    Type* tt = typeOf(condE->then);
    Type* et = typeOf(condE->els);
    // decay types
    auto dec = [&](Type* t) -> Type* {
      if (t->is_array()) return t->getBaseTy()->pointer_to();
      if (t->is_function()) return t->pointer_to();
      return t;
    };
    tt = dec(tt);
    et = dec(et);
    Type* rt;
    if (Sema::isVoid(tt) || Sema::isVoid(et)) rt = &ty_void;
    else if (Sema::isArith(tt) && Sema::isArith(et)) rt = sema_.commonArithType(tt, et);
    else if (Sema::isStructLike(tt)) rt = tt;
    else if (tt->is_pointer()) rt = tt;
    else if (et->is_pointer()) rt = et;
    else rt = tt;

    Operand c = genCond(condE->cond);
    BasicBlock* thenBB = curFn_->createBlock("tern.then");
    BasicBlock* elseBB = curFn_->createBlock("tern.else");
    BasicBlock* endBB = curFn_->createBlock("tern.end");
    bool hasVal = !Sema::isVoid(rt);
    Operand tmpSlot = hasVal ? builder_.emitAlloca(1) : Operand::makeNone();
    builder_.emitCondBr(c, thenBB, elseBB);

    builder_.setInsertPoint(curFn_, thenBB);
    TV tv = condE->then ? genExpr(condE->then) : TV{c, &ty_int};
    if (hasVal) builder_.emitStore(Sema::isStructLike(rt) ? tv.op : convert(tv, rt), tmpSlot);
    builder_.emitBr(endBB);

    builder_.setInsertPoint(curFn_, elseBB);
    TV ev = genExpr(condE->els);
    if (hasVal) builder_.emitStore(Sema::isStructLike(rt) ? ev.op : convert(ev, rt), tmpSlot);
    builder_.emitBr(endBB);

    builder_.setInsertPoint(curFn_, endBB);
    if (!hasVal) return {Operand::makeNone(), &ty_void};
    return {builder_.emitLoad(tmpSlot), rt};
  }

  TV genIncDec(Expression* target, bool inc, bool postfix) {
    LV lv = genLValue(target);
    TV old = loadLV(lv);
    TV nv;
    if (lv.ty->is_pointer()) {
      int64_t step = sema_.elementStrideBytes(lv.ty);
      nv = {builder_.emitBinary(inc ? Opcode::Add : Opcode::Sub, old.op, imm(step)), lv.ty};
    } else if (Sema::isFloat(lv.ty)) {
      Operand r = builder_.emitBinary(inc ? Opcode::FAdd : Opcode::FSub, old.op, fimm(1.0));
      builder_.lastInst()->fp32 = Sema::isFloat32(lv.ty);
      nv = {r, lv.ty};
    } else {
      Type* pt = sema_.promote(old.ty);
      nv = {builder_.emitBinary(inc ? Opcode::Add : Opcode::Sub, old.op, imm(1)), pt};
    }
    storeLV(lv, nv);
    TV stored = assignedValue(lv, nv);
    return postfix ? old : stored;
  }

  TV genAssign(AssignmentExpression* assign) {
    LV lv = genLValue(assign->lhs);
    if (assign->op == AssignmentExpression::ASSIGN) {
      TV rhs = genExpr(assign->rhs);
      storeLV(lv, rhs);
      return assignedValue(lv, rhs);
    }
    TV rhs = genExpr(assign->rhs);
    TV cur = loadLV(lv);
    ArithmeticExpression::ArithmeticOperator op = ArithmeticExpression::A_ADD_OP;
    switch (assign->op) {
      case AssignmentExpression::ADD_ASSIGN: op = ArithmeticExpression::A_ADD_OP; break;
      case AssignmentExpression::SUB_ASSIGN: op = ArithmeticExpression::A_SUB_OP; break;
      case AssignmentExpression::MUL_ASSIGN: op = ArithmeticExpression::A_MUL_OP; break;
      case AssignmentExpression::DIV_ASSIGN: op = ArithmeticExpression::A_DIV_OP; break;
      case AssignmentExpression::MOD_ASSIGN: op = ArithmeticExpression::A_MOD_OP; break;
      case AssignmentExpression::LEFT_ASSIGN: op = ArithmeticExpression::A_LEFT_OP; break;
      case AssignmentExpression::RIGHT_ASSIGN: op = ArithmeticExpression::A_RIGHT_OP; break;
      case AssignmentExpression::AND_ASSIGN: op = ArithmeticExpression::B_AND_OP; break;
      case AssignmentExpression::XOR_ASSIGN: op = ArithmeticExpression::B_XOR_OP; break;
      case AssignmentExpression::OR_ASSIGN: op = ArithmeticExpression::B_OR_OP; break;
      default: break;
    }
    TV res = binaryOp(op, cur, rhs);
    storeLV(lv, res);
    return assignedValue(lv, res);
  }

  TV genBinary(ArithmeticExpression* bin) {
    if (bin->op == ArithmeticExpression::L_AND_OP || bin->op == ArithmeticExpression::L_OR_OP) {
      bool isAnd = bin->op == ArithmeticExpression::L_AND_OP;
      Operand slot = builder_.emitAlloca(1);
      Operand lhs = genCond(bin->lhs);
      BasicBlock* rhsBB = curFn_->createBlock(isAnd ? "land.rhs" : "lor.rhs");
      BasicBlock* shortBB = curFn_->createBlock(isAnd ? "land.false" : "lor.true");
      BasicBlock* endBB = curFn_->createBlock(isAnd ? "land.end" : "lor.end");
      if (isAnd)
        builder_.emitCondBr(lhs, rhsBB, shortBB);
      else
        builder_.emitCondBr(lhs, shortBB, rhsBB);
      builder_.setInsertPoint(curFn_, rhsBB);
      Operand rhs = genCond(bin->rhs);
      Operand rhsBool = rhs.isImm() ? imm(rhs.imm != 0) : builder_.emitICmp(ICmpPred::NE, rhs, imm(0));
      builder_.emitStore(rhsBool, slot);
      builder_.emitBr(endBB);
      builder_.setInsertPoint(curFn_, shortBB);
      builder_.emitStore(imm(isAnd ? 0 : 1), slot);
      builder_.emitBr(endBB);
      builder_.setInsertPoint(curFn_, endBB);
      return {builder_.emitLoad(slot), &ty_int};
    }
    TV l = genExpr(bin->lhs);
    TV r = genExpr(bin->rhs);
    return binaryOp(bin->op, l, r);
  }

  static bool isPtrLike(Type* t) { return t && (t->is_pointer() || t->is_array()); }

  TV binaryOp(ArithmeticExpression::ArithmeticOperator op, TV l, TV r) {
    using AE = ArithmeticExpression;
    // ---- pointer arithmetic ----
    if (op == AE::A_ADD_OP || op == AE::A_SUB_OP) {
      bool lp = isPtrLike(l.ty), rp = isPtrLike(r.ty);
      if (lp && rp && op == AE::A_SUB_OP) {
        Operand diff = builder_.emitBinary(Opcode::Sub, l.op, r.op);
        int64_t step = sema_.elementStrideBytes(l.ty);
        if (step != 1) diff = builder_.emitBinary(Opcode::SDiv, diff, imm(step));
        return {diff, &ty_long};
      }
      if (lp || (rp && op == AE::A_ADD_OP)) {
        TV p = lp ? l : r;
        TV i = lp ? r : l;
        int64_t step = sema_.elementStrideBytes(p.ty);
        Operand io = convert(i, &ty_long);
        if (op == AE::A_SUB_OP) io = io.isImm() ? imm(-io.imm) : builder_.emitUnary(Opcode::Neg, io);
        Operand res;
        if (io.isImm()) {
          res = io.imm == 0 ? p.op : builder_.emitGep(p.op, imm(io.imm * step), 1);
        } else {
          res = builder_.emitGep(p.op, io, static_cast<int>(step));
        }
        return {res, p.ty};
      }
    }
    // ---- comparisons ----
    bool isCmp = op == AE::R_LT_OP || op == AE::R_GT_OP || op == AE::R_LE_OP || op == AE::R_GE_OP ||
                 op == AE::E_EQ_OP || op == AE::E_NE_OP;
    if (isCmp) {
      ICmpPred pred = ICmpPred::EQ;
      switch (op) {
        case AE::R_LT_OP: pred = ICmpPred::LT; break;
        case AE::R_GT_OP: pred = ICmpPred::GT; break;
        case AE::R_LE_OP: pred = ICmpPred::LE; break;
        case AE::R_GE_OP: pred = ICmpPred::GE; break;
        case AE::E_EQ_OP: pred = ICmpPred::EQ; break;
        default: pred = ICmpPred::NE; break;
      }
      if (isPtrLike(l.ty) || isPtrLike(r.ty)) {
        return {builder_.emitICmp(toUnsignedPred(pred), l.op, r.op), &ty_int};
      }
      Type* ct = sema_.commonArithType(l.ty, r.ty);
      Operand a = convert(l, ct), b = convert(r, ct);
      if (Sema::isFloat(ct)) return {emitFCmp(pred, a, b), &ty_int};
      if (Sema::isUnsigned(ct)) pred = toUnsignedPred(pred);
      return {builder_.emitICmp(pred, a, b), &ty_int};
    }
    // ---- shifts ----
    if (op == AE::A_LEFT_OP || op == AE::A_RIGHT_OP) {
      Type* lt = sema_.promote(l.ty);
      Operand a = convert(l, lt);
      Operand b = convert(r, sema_.promote(r.ty));
      Operand res;
      if (op == AE::A_LEFT_OP) {
        res = builder_.emitBinary(Opcode::Shl, a, b);
      } else {
        res = builder_.emitBinary(Sema::isUnsigned(lt) ? Opcode::LShr : Opcode::AShr, a, b);
      }
      if (sema_.sizeOf(lt) < 8 && op == AE::A_LEFT_OP) res = normalizeInt(res, lt);
      return {res, lt};
    }
    // ---- arithmetic & bitwise ----
    Type* ct = sema_.commonArithType(l.ty ? l.ty : &ty_int, r.ty ? r.ty : &ty_int);
    Operand a = convert(l, ct), b = convert(r, ct);
    if (Sema::isFloat(ct)) {
      Opcode fop = Opcode::FAdd;
      switch (op) {
        case AE::A_ADD_OP: fop = Opcode::FAdd; break;
        case AE::A_SUB_OP: fop = Opcode::FSub; break;
        case AE::A_MUL_OP: fop = Opcode::FMul; break;
        case AE::A_DIV_OP: fop = Opcode::FDiv; break;
        default: throw std::runtime_error("invalid operands to floating-point binary operator");
      }
      Operand value = builder_.emitBinary(fop, a, b);
      builder_.lastInst()->fp32 = Sema::isFloat32(ct);
      return {value, ct};
    }
    bool uns = Sema::isUnsigned(ct);
    Opcode iop = Opcode::Add;
    switch (op) {
      case AE::A_ADD_OP: iop = Opcode::Add; break;
      case AE::A_SUB_OP: iop = Opcode::Sub; break;
      case AE::A_MUL_OP: iop = Opcode::Mul; break;
      case AE::A_DIV_OP: iop = uns ? Opcode::UDiv : Opcode::SDiv; break;
      case AE::A_MOD_OP: iop = uns ? Opcode::URem : Opcode::SRem; break;
      case AE::B_AND_OP: iop = Opcode::And; break;
      case AE::B_XOR_OP: iop = Opcode::Xor; break;
      case AE::B_OR_OP: iop = Opcode::Or; break;
      default: break;
    }
    Operand res = builder_.emitBinary(iop, a, b);
    if (uns && sema_.sizeOf(ct) < 8 && (iop == Opcode::Add || iop == Opcode::Sub || iop == Opcode::Mul)) {
      res = normalizeInt(res, ct);
    }
    return {res, ct};
  }

  static ICmpPred toUnsignedPred(ICmpPred p) {
    switch (p) {
      case ICmpPred::LT: return ICmpPred::ULT;
      case ICmpPred::LE: return ICmpPred::ULE;
      case ICmpPred::GT: return ICmpPred::UGT;
      case ICmpPred::GE: return ICmpPred::UGE;
      default: return p;
    }
  }

  // ---------------------------------------------------------------------------------------
  // Target-aware struct-by-value classification (System V AMD64 & RISC-V LP64D)
  // ---------------------------------------------------------------------------------------
  struct StructClass {
    bool memory = true;
    int n = 0;                       // 1 or 2 register/stack chunks
    bool sse[2] = {false, false};    // whether chunk k uses FP register
    bool fp32[2] = {false, false};   // RV64 LP64D: chunk k is 32-bit float in fa reg (NaN-box)
    bool sext32[2] = {false, false}; // RV64 LP64D: chunk k is signed <=32-bit int leaf
    int64_t off[2] = {0, 8};
    int64_t sz[2] = {8, 8};
  };

  struct FlatLeaf {
    int64_t off = 0;
    int64_t sz = 0;
    bool isF = false;
    bool isF32 = false;
    bool isSignedInt = false;
  };

  void flattenLeaves(Type* t, int64_t off, std::vector<FlatLeaf>& leaves, bool& hasUnionOrBitfield) {
    if (Sema::isStructLike(t)) {
      if (t->getKind() == Type::TY_UNION) hasUnionOrBitfield = true;
      const frontend::StructLayout* sl = sema_.findStruct(t);
      if (!sl) return;
      for (const auto& f : sl->fields) {
        if (f.bitWidth > 0) {
          hasUnionOrBitfield = true;
          leaves.push_back({off + f.offsetBytes, sema_.sizeOf(f.type), false, false, false});
        } else {
          flattenLeaves(f.type, off + f.offsetBytes, leaves, hasUnionOrBitfield);
        }
      }
      return;
    }
    if (t->is_array()) {
      int64_t esz = sema_.sizeOf(t->getBaseTy());
      for (int64_t i = 0; i < t->getArrayLen() && i * esz < 16; ++i)
        flattenLeaves(t->getBaseTy(), off + i * esz, leaves, hasUnionOrBitfield);
      return;
    }
    leaves.push_back({off, sema_.sizeOf(t), Sema::isFloat(t), Sema::isFloat32(t),
                      Sema::isInteger(t) && !Sema::isUnsigned(t)});
  }

  StructClass classifyIntChunks(Type* t) {
    StructClass c;
    int64_t sz = sema_.sizeOf(t);
    if (sz <= 0 || sz > 16) return c;
    c.memory = false;
    c.n = static_cast<int>((sz + 7) / 8);
    c.off[0] = 0;
    c.sz[0] = std::min<int64_t>(8, sz);
    c.off[1] = 8;
    c.sz[1] = sz > 8 ? sz - 8 : 0;
    return c;
  }

  StructClass classify(Type* t) {
    StructClass c;
    int64_t sz = sema_.sizeOf(t);
    if (sz <= 0 || sz > 16) return c;
    std::vector<FlatLeaf> leaves;
    bool hasUnionOrBf = false;
    flattenLeaves(t, 0, leaves, hasUnionOrBf);
    if (rv64_) {
      // RISC-V LP64D Hardware Floating-Point Calling Convention:
      // 1) Single float/double leaf -> fa0
      // 2) Two float/double leaves -> fa0, fa1 (even for 8-byte {float, float})
      // 3) One float/double leaf + one integer/pointer leaf -> fa0 + a0 (even for 8-byte {float, int})
      if (!hasUnionOrBf && leaves.size() == 1 && leaves[0].isF) {
        c.memory = false;
        c.n = 1;
        c.sse[0] = true;
        c.fp32[0] = leaves[0].isF32;
        c.off[0] = leaves[0].off;
        c.sz[0] = leaves[0].sz;
        return c;
      }
      if (!hasUnionOrBf && leaves.size() == 2 && (leaves[0].isF || leaves[1].isF)) {
        c.memory = false;
        c.n = 2;
        for (int k = 0; k < 2; ++k) {
          c.sse[k] = leaves[k].isF;
          c.fp32[k] = leaves[k].isF32;
          c.sext32[k] = !leaves[k].isF && leaves[k].isSignedInt && leaves[k].sz < 8;
          c.off[k] = leaves[k].off;
          c.sz[k] = leaves[k].sz;
        }
        return c;
      }
      return classifyIntChunks(t);
    }
    c = classifyIntChunks(t);
    bool hasInt[2] = {false, false}, any[2] = {false, false};
    for (const auto& lf : leaves) {
      int idx = static_cast<int>(lf.off / 8);
      if (idx > 1) return StructClass{};
      any[idx] = true;
      if (!lf.isF) hasInt[idx] = true;
    }
    for (int i = 0; i < c.n; ++i) c.sse[i] = any[i] && !hasInt[i];
    return c;
  }

  Operand packStructChunk(Operand base, const StructClass& c, int k, bool inRegs) {
    Operand v = loadChunk(base, c.off[k], c.sz[k]);
    if (rv64_ && inRegs) {
      if (c.fp32[k]) {
        v = builder_.emitBinary(Opcode::Or, v, imm(static_cast<int64_t>(0xffffffff00000000ULL)));
      } else if (c.sext32[k]) {
        int bits = static_cast<int>(c.sz[k] * 8);
        v = builder_.emitBinary(Opcode::AShr, builder_.emitBinary(Opcode::Shl, v, imm(64 - bits)),
                                imm(64 - bits));
      }
    }
    return v;
  }

  // Load `n` (1..8) bytes at base+off as a zero-extended 64-bit value without over-reading
  Operand loadChunk(Operand base, int64_t off, int64_t n) {
    auto addrAt = [&](int64_t o) { return o == 0 ? base : builder_.emitGep(base, imm(o), 1); };
    if (n >= 8) return builder_.emitLoad(addrAt(off), 8);
    Operand acc;
    bool have = false;
    int64_t pos = 0;
    for (int w : {4, 2, 1}) {
      while (n - pos >= w) {
        Operand v = builder_.emitLoad(addrAt(off + pos), w, true);
        if (pos) v = builder_.emitBinary(Opcode::Shl, v, imm(pos * 8));
        acc = have ? builder_.emitBinary(Opcode::Or, acc, v) : v;
        have = true;
        pos += w;
      }
    }
    return acc;
  }

  void storeChunk(Operand base, int64_t off, Operand v, int64_t n) {
    auto addrAt = [&](int64_t o) { return o == 0 ? base : builder_.emitGep(base, imm(o), 1); };
    if (n >= 8) {
      builder_.emitStore(v, addrAt(off), 8);
      return;
    }
    int64_t pos = 0;
    for (int w : {4, 2, 1}) {
      while (n - pos >= w) {
        Operand part = pos ? builder_.emitBinary(Opcode::LShr, v, imm(pos * 8)) : v;
        builder_.emitStore(part, addrAt(off + pos), w);
        pos += w;
      }
    }
  }

  Operand emitCallRet2(bool firstFloat, bool secondFloat) {
    auto inst = std::make_unique<Inst>();
    inst->op = Opcode::CallRet2;
    inst->type = IRType::I64;
    inst->result = curFn_->allocVReg();
    inst->retFloat = secondFloat;
    inst->argFloat = {firstFloat};
    int r = inst->result;
    builder_.currentBlock()->insts.push_back(std::move(inst));
    return Operand::makeVReg(r);
  }

  // ---------------------------------------------------------------------------------------
  // Calls
  // ---------------------------------------------------------------------------------------
  static int retExtFor(Type* t) {
    if (!t) return 0;
    switch (t->getKind()) {
      case Type::TY_BOOL: return 2;
      case Type::TY_CHAR: return Sema::isUnsigned(t) ? 2 : 1;
      case Type::TY_SHORT: return Sema::isUnsigned(t) ? 4 : 3;
      case Type::TY_INT:
      case Type::TY_ENUM: return Sema::isUnsigned(t) ? 6 : 5;
      default: return 0;
    }
  }

  static const char* builtinAlias(const std::string& n) {
    static const char* const table[][2] = {
        {"__builtin_abort", "abort"},     {"__builtin_exit", "exit"},       {"__builtin_memset", "memset"},
        {"__builtin_memcpy", "memcpy"},   {"__builtin_memmove", "memmove"}, {"__builtin_memcmp", "memcmp"},
        {"__builtin_strlen", "strlen"},   {"__builtin_strcpy", "strcpy"},   {"__builtin_strcmp", "strcmp"},
        {"__builtin_strncmp", "strncmp"}, {"__builtin_printf", "printf"},   {"__builtin_malloc", "malloc"},
        {"__builtin_free", "free"},       {"__builtin_puts", "puts"},       {"__builtin_putchar", "putchar"},
        {"__builtin_abs", "abs"},         {"__builtin_labs", "labs"},       {"__builtin_sprintf", "sprintf"},
        {"__builtin_trap", "abort"},      {"__builtin_strchr", "strchr"},   {"__builtin_fabs", "fabs"},
        {"__builtin_fabsf", "fabsf"},     {"__builtin_alloca", "alloca"},   {"__builtin_ffs", "ffs"},
        {"__builtin_ffsl", "ffsl"},       {"__builtin_ffsll", "ffsll"},
    };
    for (const auto& row : table) {
      if (n == row[0]) return row[1];
    }
    return nullptr;
  }

  TV genCall(PostfixExpressionCallOp* call) {
    Expression* calleeExpr = strip(call->expr);
    std::vector<Expression*> argExprs;
    if (call->args) argExprs.assign(call->args->begin(), call->args->end());

    std::string name;
    Operand fnPtr;
    Type* fty = nullptr;
    bool indirect = false;
    if (auto* id = dyn_cast<Identifier>(calleeExpr)) {
      VarBinding* vb = lookupVar(id->name);
      if (vb && !vb->type->is_function()) {
        TV f = genExpr(calleeExpr);
        fnPtr = f.op;
        fty = f.ty && f.ty->is_pointer() ? f.ty->getBaseTy() : nullptr;
        indirect = true;
      } else {
        name = id->name;
        // ---- builtins ----
        if (name == "__builtin_expect" && !argExprs.empty()) {
          TV v = genExpr(argExprs[0]);
          if (argExprs.size() > 1) genExpr(argExprs[1]);
          return v;
        }
        if (name == "__builtin_va_start" && !argExprs.empty()) {
          TV ap = genExpr(argExprs[0]);
          builder_.emitCall("__cc98_va_start_dummy", {}, IRType::Void);
          Inst* in = builder_.lastInst();
          in->op = Opcode::VaStart;
          in->callee.clear();
          in->args = {ap.op};
          return {Operand::makeNone(), &ty_void};
        }
        if (name == "__builtin_va_end") return {Operand::makeNone(), &ty_void};
        if (name == "__builtin_bswap16" && argExprs.size() == 1) {
          Operand x = genExpr(argExprs[0]).op;
          Operand lo = builder_.emitBinary(Opcode::Shl, builder_.emitBinary(Opcode::And, x, imm(0xff)), imm(8));
          Operand hi = builder_.emitBinary(Opcode::And, builder_.emitBinary(Opcode::LShr, x, imm(8)), imm(0xff));
          return {builder_.emitBinary(Opcode::Or, lo, hi), &ty_ushort};
        }
        if (name == "__builtin_bswap32" && argExprs.size() == 1) {
          Operand x = genExpr(argExprs[0]).op;
          Operand b0 = builder_.emitBinary(Opcode::Shl, builder_.emitBinary(Opcode::And, x, imm(0xff)), imm(24));
          Operand b1 = builder_.emitBinary(Opcode::Shl, builder_.emitBinary(Opcode::And, x, imm(0xff00)), imm(8));
          Operand b2 = builder_.emitBinary(Opcode::And, builder_.emitBinary(Opcode::LShr, x, imm(8)), imm(0xff00));
          Operand b3 = builder_.emitBinary(Opcode::And, builder_.emitBinary(Opcode::LShr, x, imm(24)), imm(0xff));
          Operand t1 = builder_.emitBinary(Opcode::Or, b0, b1);
          Operand t2 = builder_.emitBinary(Opcode::Or, b2, b3);
          return {builder_.emitBinary(Opcode::Or, t1, t2), &ty_uint};
        }
        if (name == "__builtin_bswap64" && argExprs.size() == 1) {
          Operand x = genExpr(argExprs[0]).op;
          Operand acc = imm(0);
          for (int k = 0; k < 8; ++k) {
            int sh = k * 8;
            int dst = (7 - k) * 8;
            Operand byte = sh == 0 ? x : builder_.emitBinary(Opcode::LShr, x, imm(sh));
            byte = builder_.emitBinary(Opcode::And, byte, imm(0xff));
            if (dst > 0) byte = builder_.emitBinary(Opcode::Shl, byte, imm(dst));
            acc = k == 0 ? byte : builder_.emitBinary(Opcode::Or, acc, byte);
          }
          return {acc, &ty_ulong};
        }
        if (name == "__cc98_is_float" && argExprs.size() == 1) {
          return {imm(Sema::isFloat(typeOf(argExprs[0])) ? 1 : 0), &ty_int};
        }
        if (name == "__cc98_va_arg" && argExprs.size() == 3) return genVaArg(argExprs);
        if (name == "__builtin_constant_p") return {imm(0), &ty_int};
        if (name == "__builtin_unreachable") return {Operand::makeNone(), &ty_void};
        if (name == "__builtin_prefetch") {
          for (auto* ae : argExprs) genExpr(ae);
          return {Operand::makeNone(), &ty_void};
        }
        if (name == "__builtin_isnan" && argExprs.size() == 1) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          return {emitFCmp(ICmpPred::NE, x, x), &ty_int};
        }
        if (name == "__builtin_isunordered" && argExprs.size() == 2) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand y = convert(genExpr(argExprs[1]), &ty_double);
          Operand u1 = emitFCmp(ICmpPred::NE, x, x);
          Operand u2 = emitFCmp(ICmpPred::NE, y, y);
          return {builder_.emitBinary(Opcode::Or, u1, u2), &ty_int};
        }
        if ((name == "__builtin_isless" || name == "__builtin_islessequal" ||
             name == "__builtin_isgreater" || name == "__builtin_isgreaterequal" ||
             name == "__builtin_islessgreater") &&
            argExprs.size() == 2) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand y = convert(genExpr(argExprs[1]), &ty_double);
          Operand un = builder_.emitBinary(Opcode::Or, emitFCmp(ICmpPred::NE, x, x),
                                           emitFCmp(ICmpPred::NE, y, y));
          Operand ord = builder_.emitICmp(ICmpPred::EQ, un, imm(0));
          Operand cmp;
          if (name == "__builtin_isless") cmp = emitFCmp(ICmpPred::LT, x, y);
          else if (name == "__builtin_islessequal") cmp = emitFCmp(ICmpPred::LE, x, y);
          else if (name == "__builtin_isgreater") cmp = emitFCmp(ICmpPred::GT, x, y);
          else if (name == "__builtin_isgreaterequal") cmp = emitFCmp(ICmpPred::GE, x, y);
          else cmp = emitFCmp(ICmpPred::NE, x, y);
          return {builder_.emitBinary(Opcode::And, ord, cmp), &ty_int};
        }
        if (name == "__builtin_inf" || name == "__builtin_infl" || name == "__builtin_huge_val" ||
            name == "__builtin_huge_vall") {
          return {fimm(std::numeric_limits<double>::infinity()), &ty_double};
        }
        if (name == "__builtin_inff" || name == "__builtin_huge_valf") {
          return {fimm(static_cast<double>(std::numeric_limits<float>::infinity())), &ty_float};
        }
        if (name == "__builtin_nan" || name == "__builtin_nanl") {
          return {fimm(std::numeric_limits<double>::quiet_NaN()), &ty_double};
        }
        if (name == "__builtin_nanf") {
          return {fimm(static_cast<double>(std::numeric_limits<float>::quiet_NaN())), &ty_float};
        }
        if ((name == "__builtin_signbit" || name == "__builtin_signbitf" ||
             name == "__builtin_signbitl") &&
            argExprs.size() == 1) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand bits = x;
          return {builder_.emitBinary(Opcode::LShr, bits, imm(63)), &ty_int};
        }
        if ((name == "__builtin_copysign" || name == "__builtin_copysignf" ||
             name == "__builtin_copysignl") &&
            argExprs.size() == 2) {
          bool isF32 = (name == "__builtin_copysignf");
          Type* rty = isF32 ? &ty_float : &ty_double;
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand y = convert(genExpr(argExprs[1]), &ty_double);
          Operand mag = builder_.emitBinary(Opcode::And, x, imm(0x7fffffffffffffffLL));
          Operand sgn = builder_.emitBinary(Opcode::And, y, imm(static_cast<int64_t>(0x8000000000000000ULL)));
          Operand res = builder_.emitBinary(Opcode::Or, mag, sgn);
          if (isF32) res = builder_.emitUnary(Opcode::F32Round, res);
          return {res, rty};
        }
        if ((name == "__builtin_isinf" || name == "__builtin_isinf_sign") && argExprs.size() == 1) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand mag = builder_.emitBinary(Opcode::And, x, imm(0x7fffffffffffffffLL));
          Operand infBits = fimm(std::numeric_limits<double>::infinity());
          Operand isInf = builder_.emitICmp(ICmpPred::EQ, mag, infBits);
          if (name == "__builtin_isinf") return {isInf, &ty_int};
          Operand neg = builder_.emitBinary(Opcode::LShr, x, imm(63));
          Operand dir = builder_.emitSelect(neg, imm(-1), imm(1));
          return {builder_.emitSelect(isInf, dir, imm(0)), &ty_int};
        }
        if (name == "__builtin_isfinite" && argExprs.size() == 1) {
          Operand x = convert(genExpr(argExprs[0]), &ty_double);
          Operand mag = builder_.emitBinary(Opcode::And, x, imm(0x7fffffffffffffffLL));
          Operand infBits = fimm(std::numeric_limits<double>::infinity());
          return {builder_.emitICmp(ICmpPred::ULT, mag, infBits), &ty_int};
        }
        if ((name == "alloca" || name == "__builtin_alloca") && argExprs.size() == 1) {
          Operand bytes = convert(genExpr(argExprs[0]), &ty_ulong);
          auto inst = std::make_unique<Inst>();
          inst->op = Opcode::DynAlloca;
          inst->type = IRType::Ptr;
          inst->result = curFn_->allocVReg();
          inst->args = {bytes};
          int r = inst->result;
          builder_.currentBlock()->insts.push_back(std::move(inst));
          return {Operand::makeVReg(r), ty_void.pointer_to()};
        }
        if ((name == "__builtin_ctz" || name == "__builtin_ctzl" || name == "__builtin_ctzll" ||
             name == "__builtin_ffs" || name == "__builtin_ffsl" || name == "__builtin_ffsll") &&
            argExprs.size() == 1) {
          bool is32 = (name == "__builtin_ctz" || name == "__builtin_ffs");
          bool isFfs = (name.find("ffs") != std::string::npos);
          Operand x = convert(genExpr(argExprs[0]), is32 ? &ty_uint : &ty_ulong);
          Operand orig = x;
          Operand n = imm(0);
          const int steps[6] = {32, 16, 8, 4, 2, 1};
          const uint64_t masks[6] = {0xffffffffULL, 0xffffULL, 0xffULL, 0xfULL, 0x3ULL, 0x1ULL};
          for (int s = is32 ? 1 : 0; s < 6; ++s) {
            Operand low = builder_.emitBinary(Opcode::And, x, imm(static_cast<int64_t>(masks[s])));
            Operand zero = builder_.emitICmp(ICmpPred::EQ, low, imm(0));
            n = builder_.emitSelect(zero, builder_.emitBinary(Opcode::Add, n, imm(steps[s])), n);
            x = builder_.emitSelect(zero, builder_.emitBinary(Opcode::LShr, x, imm(steps[s])), x);
          }
          if (isFfs) {
            Operand nz = builder_.emitICmp(ICmpPred::NE, orig, imm(0));
            n = builder_.emitSelect(nz, builder_.emitBinary(Opcode::Add, n, imm(1)), imm(0));
          }
          return {n, &ty_int};
        }
        if ((name == "__builtin_clz" || name == "__builtin_clzl" || name == "__builtin_clzll") &&
            argExprs.size() == 1) {
          bool is32 = (name == "__builtin_clz");
          Operand x = convert(genExpr(argExprs[0]), is32 ? &ty_uint : &ty_ulong);
          Operand n = imm(0);
          int width = is32 ? 32 : 64;
          for (int step = width / 2; step >= 1; step /= 2) {
            Operand hi = builder_.emitBinary(Opcode::LShr, x, imm(step));
            Operand zero = builder_.emitICmp(ICmpPred::EQ, hi, imm(0));
            n = builder_.emitSelect(zero, builder_.emitBinary(Opcode::Add, n, imm(step)), n);
            x = builder_.emitSelect(zero, x, hi);
          }
          return {n, &ty_int};
        }
        if ((name == "__builtin_popcount" || name == "__builtin_popcountl" ||
             name == "__builtin_popcountll" || name == "__builtin_parity" ||
             name == "__builtin_parityl" || name == "__builtin_parityll") &&
            argExprs.size() == 1) {
          bool is32 = (name == "__builtin_popcount" || name == "__builtin_parity");
          bool isPar = (name.find("parity") != std::string::npos);
          Operand x = convert(genExpr(argExprs[0]), is32 ? &ty_uint : &ty_ulong);
          Operand m1 = imm(0x5555555555555555LL);
          Operand m2 = imm(0x3333333333333333LL);
          Operand m4 = imm(0x0f0f0f0f0f0f0f0fLL);
          Operand h01 = imm(0x0101010101010101LL);
          x = builder_.emitBinary(Opcode::Sub, x,
                                  builder_.emitBinary(Opcode::And, builder_.emitBinary(Opcode::LShr, x, imm(1)), m1));
          x = builder_.emitBinary(
              Opcode::Add, builder_.emitBinary(Opcode::And, x, m2),
              builder_.emitBinary(Opcode::And, builder_.emitBinary(Opcode::LShr, x, imm(2)), m2));
          x = builder_.emitBinary(Opcode::And,
                                  builder_.emitBinary(Opcode::Add, x, builder_.emitBinary(Opcode::LShr, x, imm(4))),
                                  m4);
          Operand cnt = builder_.emitBinary(Opcode::LShr, builder_.emitBinary(Opcode::Mul, x, h01), imm(56));
          if (isPar) cnt = builder_.emitBinary(Opcode::And, cnt, imm(1));
          return {cnt, &ty_int};
        }
        if (const char* alias = builtinAlias(name)) name = alias;
        auto fit = funcTypes_.find(name);
        if (fit != funcTypes_.end()) fty = fit->second;
      }
    } else {
      TV f = genExpr(calleeExpr);
      fnPtr = f.op;
      if (f.ty && f.ty->is_pointer()) fty = f.ty->getBaseTy();
      else if (f.ty && f.ty->is_function()) fty = f.ty;
      indirect = true;
    }

    const frontend::FuncSig* sig = fty ? sema_.funcSigOf(fty) : nullptr;
    Type* retTy = sig ? sig->ret : (fty && fty->getReturnType() ? fty->getReturnType() : &ty_int);
    bool structRet = Sema::isStructLike(retTy);
    StructClass rc = structRet ? classify(retTy) : StructClass{};
    bool sret = structRet && rc.memory;

    std::vector<Operand> args;
    std::vector<bool> argFloat, argStack;
    int gpUsed = 0, fpUsed = 0;
    if (indirect) args.push_back(fnPtr);
    Operand sretTmp;
    if (sret) {
      sretTmp = objectSlot(retTy);
      args.push_back(sretTmp);
      argFloat.push_back(false);
      argStack.push_back(false);
      gpUsed = 1;
    }
    for (size_t i = 0; i < argExprs.size(); ++i) {
      TV a = genExpr(argExprs[i]);
      Type* pt = nullptr;
      if (sig && sig->hasProto && i < sig->params.size()) pt = sig->params[i];
      if (!pt) {
        pt = Sema::isFloat(a.ty) ? &ty_double : (Sema::isInteger(a.ty) ? sema_.promote(a.ty) : a.ty);
      }
      if (Sema::isStructLike(pt) || Sema::isStructLike(a.ty)) {
        Type* st = Sema::isStructLike(pt) ? pt : a.ty;
        int64_t stSz = sema_.sizeOf(st);
        if (rv64_ && stSz > 16) {
          Operand copy = objectSlot(st);
          emitMemcpy(copy, a.op, stSz);
          args.push_back(copy);
          argFloat.push_back(false);
          argStack.push_back(false);
          ++gpUsed;
          continue;
        }
        StructClass c = classify(st);
        bool unnamedAggregate = sig && sig->variadic && i >= sig->params.size();
        int needG = 0, needF = 0;
        for (int k = 0; k < c.n; ++k) (c.sse[k] ? needF : needG)++;
        bool inRegs = !c.memory && !(rv64_ && unnamedAggregate) &&
                      gpUsed + needG <= (rv64_ ? 8 : 6) && fpUsed + needF <= 8;
        if (inRegs) {
          for (int k = 0; k < c.n; ++k) {
            args.push_back(packStructChunk(a.op, c, k, true));
            argFloat.push_back(c.sse[k]);
            argStack.push_back(false);
          }
          gpUsed += needG;
          fpUsed += needF;
        } else {
          int nChunks = static_cast<int>((stSz + 7) / 8);
          for (int k = 0; k < nChunks; ++k) {
            args.push_back(loadChunk(a.op, k * 8, std::min<int64_t>(8, stSz - k * 8)));
            argFloat.push_back(false);
            argStack.push_back(!rv64_);
          }
          if (rv64_) gpUsed += nChunks;
        }
        continue;
      }
      // Variadic floats are promoted to double and use the integer ABI on RV64.
      bool unnamed = sig && sig->variadic && i >= sig->params.size();
      bool fp = Sema::isFloat(pt) && (!rv64_ || (!unnamed && fpUsed < 8));
      Operand value = convert(a, pt);
      if (Sema::isFloat32(pt)) value = builder_.emitUnary(Opcode::F32Pack, value);
      if (rv64_ && Sema::isInteger(pt) && sema_.sizeOf(pt) == 4 && Sema::isUnsigned(pt))
        value = normalizeInt(value, &ty_int);  // RV64 sign-extends 32-bit ABI arguments
      args.push_back(value);
      argFloat.push_back(fp);
      argStack.push_back(false);
      if (fp) ++fpUsed;
      else ++gpUsed;
    }

    IRType irRet = Sema::isVoid(retTy) ? IRType::Void : IRType::I64;
    Operand res = builder_.emitCall(indirect ? std::string() : name, std::move(args), irRet);
    Inst* in = builder_.lastInst();
    in->indirect = indirect;
    in->argFloat = std::move(argFloat);
    in->argStack = std::move(argStack);
    if (structRet) {
      if (sret) return {sretTmp, retTy};
      in->retFloat = rc.sse[0];
      in->ret2 = rc.n == 2 ? (rc.sse[1] ? 2 : 1) : 0;
      in->retExt = 0;
      Operand r2;
      if (rc.n == 2) r2 = emitCallRet2(rc.sse[0], rc.sse[1]);
      Operand tmp = objectSlot(retTy);
      storeChunk(tmp, rc.off[0], res, rc.sz[0]);
      if (rc.n == 2) storeChunk(tmp, rc.off[1], r2, rc.sz[1]);
      return {tmp, retTy};
    }
    in->retFloat = Sema::isFloat(retTy);
    in->retExt = retExtFor(retTy);
    if (Sema::isFloat32(retTy)) res = builder_.emitUnary(Opcode::F32Unpack, res);
    if (irRet == IRType::Void) return {Operand::makeNone(), &ty_void};
    return {res, retTy};
  }

  // __cc98_va_arg(ap, size, isFloat) -> void* pointing at the next variadic argument
  TV genVaArg(const std::vector<Expression*>& a) {
    TV ap = genExpr(a[0]);
    if (rv64_) {
      // LP64D va_list is a pointer into consecutive XLEN-sized argument slots.
      int64_t bytes = sema_.evalConstExpr(a[1]);
      Operand cursor = builder_.emitLoad(ap.op);
      int64_t slots = bytes > 16 ? 1 : (bytes + 7) / 8;
      builder_.emitStore(builder_.emitGep(cursor, imm(slots * 8), 1), ap.op);
      if (bytes > 16) cursor = builder_.emitLoad(cursor);
      return {cursor, ty_void.pointer_to()};
    }
    TV fv = genExpr(a[2]);
    bool isFloat = fv.op.isImm() && fv.op.imm != 0;
    int64_t size = sema_.evalConstExpr(a[1]);
    if (size <= 0) size = 8;
    Operand slot = builder_.emitAlloca(1);
    Operand offAddr = isFloat ? builder_.emitGep(ap.op, imm(4), 1) : ap.op;
    Operand off = builder_.emitLoad(offAddr, 4, true);
    Operand limit = imm(isFloat ? 176 : 48);
    Operand inRegs = builder_.emitICmp(ICmpPred::ULT, off, limit);
    BasicBlock* regBB = curFn_->createBlock("va.reg");
    BasicBlock* memBB = curFn_->createBlock("va.mem");
    BasicBlock* endBB = curFn_->createBlock("va.end");
    builder_.emitCondBr(inRegs, regBB, memBB);

    builder_.setInsertPoint(curFn_, regBB);
    Operand saveArea = builder_.emitLoad(builder_.emitGep(ap.op, imm(16), 1), 8);
    Operand p = builder_.emitGep(saveArea, off, 1);
    builder_.emitStore(p, slot);
    Operand noff = builder_.emitBinary(Opcode::Add, off, imm(isFloat ? 16 : 8));
    builder_.emitStore(noff, offAddr, 4);
    builder_.emitBr(endBB);

    builder_.setInsertPoint(curFn_, memBB);
    Operand ovAddr = builder_.emitGep(ap.op, imm(8), 1);
    Operand ov = builder_.emitLoad(ovAddr, 8);
    builder_.emitStore(ov, slot);
    int64_t adv = (size + 7) / 8 * 8;
    builder_.emitStore(builder_.emitGep(ov, imm(adv), 1), ovAddr, 8);
    builder_.emitBr(endBB);

    builder_.setInsertPoint(curFn_, endBB);
    return {builder_.emitLoad(slot), ty_void.pointer_to()};
  }

  // ---------------------------------------------------------------------------------------
  // State
  // ---------------------------------------------------------------------------------------
  bool rv64_;
  std::unique_ptr<Module> mod_;
  Sema sema_;
  IRBuilder builder_;
  Function* curFn_ = nullptr;
  Type* curRetTy_ = &ty_int;
  Operand curSret_;
  std::string curFnName_;
  std::string funcNameLabel_;
  int strCounter_ = 0;
  int staticCounter_ = 0;
  std::vector<std::unordered_map<std::string, VarBinding>> scopes_;
  std::unordered_map<std::string, Type*> funcTypes_;
  std::unordered_map<std::string, bool> funcStatic_;
  std::vector<BasicBlock*> breakTargets_;
  std::vector<BasicBlock*> continueTargets_;
  std::vector<SwitchContext> switchStack_;
  std::unordered_map<std::string, BasicBlock*> userLabels_;
};

}  // namespace cc98::ir
