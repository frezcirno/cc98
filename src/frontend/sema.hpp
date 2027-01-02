#pragma once

#include <cstdint>
#include <cstring>
#include <algorithm>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast.hpp"
#include "type.hpp"

namespace cc98::frontend {

struct FieldLayout {
  std::string name;
  Type* type = nullptr;
  int offsetBytes = 0;
  int bitWidth = 0;   // > 0 for bit-fields
  int bitOffset = 0;  // bit offset inside the storage unit at offsetBytes
  int unionTail = 0;  // overlapping anonymous union fields to skip during initialization
};

struct StructLayout {
  std::string name;
  bool isUnion = false;
  bool complete = false;
  int size = 0;
  int align = 1;
  std::vector<FieldLayout> fields;

  const FieldLayout* findField(const std::string& fname) const {
    for (const auto& f : fields) {
      if (f.name == fname) return &f;
    }
    return nullptr;
  }
};

struct ParsedDecl {
  std::string name;
  Type* type = nullptr;
  bool isTypedef = false;
  std::vector<std::pair<std::string, Type*>> params;
  bool variadic = false;
};

// Function signature attached to a TY_FUNC Type object
struct FuncSig {
  Type* ret = nullptr;
  std::vector<Type*> params;
  bool variadic = false;
  bool hasProto = false;  // false for `int f()` (old-style / unspecified params)
};

// Semantic analysis helper: C type system (LP64 System V ABI sizes & layouts), struct/union
// layouts, typedef/enum tables, function signatures and integer constant evaluation.
class Sema {
 public:
  using TypeOfFn = std::function<Type*(Expression*)>;

  void reset() {
    structs_.clear();
    typedefs_.clear();
    enums_.clear();
    enumTags_.clear();
    funcSigs_.clear();
    anonStructCounter_ = 0;
  }

  void setTypeOfHook(TypeOfFn fn) { typeOfHook_ = std::move(fn); }

  void registerTypedef(const std::string& name, Type* type) { typedefs_[name] = type; }

  bool lookupEnum(const std::string& name, int64_t& val) const {
    auto it = enums_.find(name);
    if (it == enums_.end()) return false;
    val = it->second;
    return true;
  }

  // ---------------- Type predicates ----------------
  static bool isVoid(Type* t) { return t && t->getKind() == Type::TY_VOID; }
  static bool isFloat(Type* t) { return t && t->is_flonum(); }
  static bool isFloat32(Type* t) { return t && t->getKind() == Type::TY_FLOAT; }
  static bool isInteger(Type* t) { return t && t->is_integer(); }
  static bool isPointer(Type* t) { return t && t->is_pointer(); }
  static bool isArray(Type* t) { return t && t->is_array(); }
  static bool isFunction(Type* t) { return t && t->is_function(); }
  static bool isStructLike(Type* t) {
    return t && (t->getKind() == Type::TY_STRUCT || t->getKind() == Type::TY_UNION);
  }
  static bool isArith(Type* t) { return isInteger(t) || isFloat(t); }
  static bool isScalar(Type* t) { return isArith(t) || isPointer(t); }
  // NB: in type.cpp the `is_signed` flag actually marks *unsigned* types (ty_uchar/uint/ulong).
  static bool isUnsigned(Type* t) {
    if (!t) return false;
    if (t->is_pointer()) return true;
    if (t->getKind() == Type::TY_BOOL) return true;
    return t->is_integer() && t->is_signed;
  }

  // Legacy helpers kept for compatibility
  bool isUnsignedType(Type* ty) const { return isUnsigned(ty); }
  bool isUint32Type(Type* ty) const { return ty && ty->getKind() == Type::TY_INT && isUnsigned(ty); }
  bool isUint8Type(Type* ty) const { return ty && ty->getKind() == Type::TY_CHAR && isUnsigned(ty); }

  // ---------------- Sizes & layout (LP64) ----------------
  const StructLayout* findStruct(const std::string& name) const {
    auto it = structs_.find(name);
    return it != structs_.end() ? &it->second : nullptr;
  }

  const StructLayout* findStruct(Type* ty) const {
    if (!isStructLike(ty) || !ty->getName()) return nullptr;
    return findStruct(ty->getName());
  }

  int64_t sizeOf(Type* ty) const {
    if (!ty) return 8;
    switch (ty->getKind()) {
      case Type::TY_VOID: return 1;
      case Type::TY_BOOL: return 1;
      case Type::TY_CHAR: return 1;
      case Type::TY_SHORT: return 2;
      case Type::TY_INT: return 4;
      case Type::TY_ENUM: return 4;
      case Type::TY_LONG: return 8;
      case Type::TY_FLOAT: return 4;
      case Type::TY_DOUBLE: return 8;
      case Type::TY_LDOUBLE: return 8;
      case Type::TY_PTR: return 8;
      case Type::TY_FUNC: return 1;
      case Type::TY_ARRAY: return static_cast<int64_t>(ty->getArrayLen()) * sizeOf(ty->getBaseTy());
      case Type::TY_STRUCT:
      case Type::TY_UNION: {
        const StructLayout* sl = findStruct(ty);
        int64_t sz = sl ? sl->size : 0;
        int al = alignOf(ty);
        return (al > 1 && sz > 0) ? (sz + al - 1) / al * al : sz;
      }
      default: return 8;
    }
  }

  int alignOf(Type* ty) const {
    if (!ty) return 8;
    int nat = 8;
    switch (ty->getKind()) {
      case Type::TY_ARRAY: nat = alignOf(ty->getBaseTy()); break;
      case Type::TY_STRUCT:
      case Type::TY_UNION: {
        const StructLayout* sl = findStruct(ty);
        nat = sl ? sl->align : 1;
        break;
      }
      case Type::TY_VOID:
      case Type::TY_FUNC: nat = 1; break;
      default: nat = static_cast<int>(sizeOf(ty)); break;
    }
    return std::max(nat, ty->explicit_align);
  }

  Type* withAlign(Type* t, int align) const {
    if (!t || align <= 0 || align <= alignOf(t)) return t;
    if (t->is_array()) return withAlign(t->getBaseTy(), align)->array_of(t->getArrayLen());
    Type* copy = new Type(*t);
    copy->explicit_align = align;
    return copy;
  }

  template <class List>
  static bool hasPackedSpec(const List* list) {
    if (!list) return false;
    for (auto* s : list->specs) {
      if (auto* q = dyn_cast<TypeQualifier>(s)) {
        if (q->typeQualifier == TypeQualifier::PACKED) return true;
      }
    }
    return false;
  }

  // Number of 8-byte stack slots needed to hold an object of this type
  int typeSlots(Type* ty) const {
    int64_t sz = sizeOf(ty);
    int slots = static_cast<int>((sz + 7) / 8);
    return slots > 0 ? slots : 1;
  }

  int elementStrideBytes(Type* ty) const {
    if (!ty) return 1;
    if (ty->is_array() || ty->is_pointer()) {
      Type* base = ty->getBaseTy();
      if (!base || base->getKind() == Type::TY_VOID || base->is_function()) return 1;
      int64_t sz = sizeOf(base);
      return sz > 0 ? static_cast<int>(sz) : 1;
    }
    return 1;
  }

  int memWidthBytes(Type* ty) const {
    if (!ty) return 8;
    if (isStructLike(ty) || ty->is_array()) return 8;
    int64_t sz = sizeOf(ty);
    if (sz == 1 || sz == 2 || sz == 4 || sz == 8) return static_cast<int>(sz);
    return 8;
  }

  int64_t sizeofType(Type* ty) const { return sizeOf(ty); }

  // ---------------- Integer promotions & usual arithmetic conversions ----------------
  static int intRank(Type* t) {
    switch (t->getKind()) {
      case Type::TY_BOOL: return 0;
      case Type::TY_CHAR: return 1;
      case Type::TY_SHORT: return 2;
      case Type::TY_INT:
      case Type::TY_ENUM: return 3;
      case Type::TY_LONG: return 4;
      default: return 3;
    }
  }

  Type* promote(Type* t) const {
    if (!isInteger(t)) return t;
    if (intRank(t) < 3) return &ty_int;
    if (t->getKind() == Type::TY_ENUM) return &ty_int;
    return t;
  }

  // C99 6.3.1.1p2: any bit-field narrower than 32 bits (even unsigned) fits in signed `int`.
  Type* promoteBitfield(Type* t, int bitWidth) const {
    if (bitWidth <= 0) return promote(t);
    if (bitWidth < 32) return &ty_int;
    if (bitWidth == 32) return isUnsigned(t) ? &ty_uint : &ty_int;
    return isUnsigned(t) ? &ty_ulong : &ty_long;
  }

  Type* commonArithType(Type* a, Type* b) const {
    if (isFloat(a) || isFloat(b)) {
      if ((isFloat(a) && !isFloat32(a)) || (isFloat(b) && !isFloat32(b))) return &ty_double;
      return &ty_float;
    }
    a = promote(a);
    b = promote(b);
    int ra = intRank(a), rb = intRank(b);
    bool ua = isUnsigned(a), ub = isUnsigned(b);
    if (ra == rb) return (ua || ub) ? (ra == 4 ? &ty_ulong : &ty_uint) : a;
    Type* hi = ra > rb ? a : b;
    Type* lo = ra > rb ? b : a;
    if (isUnsigned(hi)) return hi;
    // hi is signed with higher rank: long can represent all unsigned int values
    (void)lo;
    return hi;
  }

  // ---------------- Function signatures ----------------
  const FuncSig* funcSigOf(Type* fty) const {
    if (!fty) return nullptr;
    auto it = funcSigs_.find(fty);
    return it != funcSigs_.end() ? &it->second : nullptr;
  }

  Type* makeFuncType(Type* ret, std::vector<Type*> params, bool variadic, bool hasProto) {
    Type* fty = ret->func_type();
    FuncSig sig;
    sig.ret = ret;
    sig.params = std::move(params);
    sig.variadic = variadic;
    sig.hasProto = hasProto;
    funcSigs_[fty] = sig;
    return fty;
  }

  // ---------------- Declaration specifiers ----------------
  bool hasStorageSpec(DeclarationSpecifierList* specs, StorageClassSpecifier::StorageClass sc) const {
    if (!specs) return false;
    for (auto* s : specs->specs) {
      if (auto* scs = dyn_cast<StorageClassSpecifier>(s)) {
        if (scs->storageClass == sc) return true;
      }
    }
    return false;
  }
  bool hasTypedefSpec(DeclarationSpecifierList* specs) const {
    return hasStorageSpec(specs, StorageClassSpecifier::TYPEDEF);
  }
  bool hasExternSpec(DeclarationSpecifierList* specs) const {
    return hasStorageSpec(specs, StorageClassSpecifier::EXTERN);
  }
  bool hasStaticSpec(DeclarationSpecifierList* specs) const {
    return hasStorageSpec(specs, StorageClassSpecifier::STATIC);
  }

  Type* parseSpecs(SpecifierQualifierList* n) {
    return parseFullSpecs(std::vector<DeclarationSpecifier*>{n->specs.begin(), n->specs.end()});
  }

  Type* parseFullSpecs(DeclarationSpecifierList* n) { return parseFullSpecs(n->specs); }

  static Type* withVolatile(Type* t) {
    if (t->is_volatile) return t;
    if (t->is_array()) return withVolatile(t->getBaseTy())->array_of(t->getArrayLen());
    Type* copy = new Type(*t);
    copy->is_volatile = true;
    return copy;
  }

  template <class List>
  int requestedAlignment(const List* list) {
    int result = 0;
    for (auto* s : list->specs) {
      if (auto* a = dyn_cast<AlignmentSpecifier>(s)) {
        int64_t n = a->typeName ? alignOf(parseTypeName(a->typeName)) : evalConstExpr(a->expr);
        if (n < 0 || n > (1 << 20) || (n & (n - 1))) throw std::runtime_error("invalid alignment");
        result = std::max(result, static_cast<int>(n));
      }
    }
    return result;
  }

  Type* parseFullSpecs(const std::vector<DeclarationSpecifier*>& specs) {
    bool packed = false;
    for (auto* s : specs) {
      auto* q = dyn_cast<TypeQualifier>(s);
      if (q && q->typeQualifier == TypeQualifier::PACKED) packed = true;
    }
    if (packed) {
      for (auto* s : specs) {
        if (auto* su = dyn_cast<StructUnionTypeSpecifier>(s)) {
          if (su->declarations) su->isPacked = true;
        }
      }
    }
    Type* base = parseUnqualifiedSpecs(specs);
    for (auto* s : specs) {
      auto* q = dyn_cast<TypeQualifier>(s);
      if (q && q->typeQualifier == TypeQualifier::VOLATILE) return withVolatile(base);
    }
    return base;
  }

  Type* parseUnqualifiedSpecs(const std::vector<DeclarationSpecifier*>& specs) {
    Type* explicitTy = nullptr;
    int nLong = 0;
    bool isUnsignedSpec = false, isSigned = false, isShort = false, isChar = false, isInt = false;
    bool isDouble = false, isFloatSpec = false, isVoidSpec = false, isBool = false;
    // Specifiers are stored in reverse order by the parser; order does not matter here.
    for (auto* s : specs) {
      auto* ts = dyn_cast<TypeSpecifier>(s);
      if (!ts) continue;
      if (auto* bts = dyn_cast<BuiltinTypeSpecifier>(ts)) {
        switch (bts->type) {
          case BuiltinTypeSpecifier::VOID: isVoidSpec = true; break;
          case BuiltinTypeSpecifier::BOOL: isBool = true; break;
          case BuiltinTypeSpecifier::CHAR: isChar = true; break;
          case BuiltinTypeSpecifier::SHORT: isShort = true; break;
          case BuiltinTypeSpecifier::INT: isInt = true; break;
          case BuiltinTypeSpecifier::LONG: ++nLong; break;
          case BuiltinTypeSpecifier::FLOAT: isFloatSpec = true; break;
          case BuiltinTypeSpecifier::DOUBLE: isDouble = true; break;
          case BuiltinTypeSpecifier::UNSIGNED: isUnsignedSpec = true; break;
          case BuiltinTypeSpecifier::SIGNED: isSigned = true; break;
          default: break;
        }
      } else if (auto* suts = dyn_cast<StructUnionTypeSpecifier>(ts)) {
        explicitTy = parseStructUnion(suts);
      } else if (auto* ets = dyn_cast<EnumTypeSpecifier>(ts)) {
        Type* ety = &ty_int;
        if (ets->enumerators) {
          int64_t nextVal = 0;
          int64_t minVal = 0;
          for (auto* en : *ets->enumerators) {
            if (!en || !en->identifier) continue;
            if (en->expr) nextVal = evalConstExpr(en->expr);
            enums_[en->identifier->name] = nextVal;
            minVal = std::min(minVal, nextVal);
            ++nextVal;
          }
          // GCC: an enum without negative enumerators has type `unsigned int`
          ety = minVal >= 0 ? &ty_uint : &ty_int;
          if (ets->name) enumTags_[ets->name] = ety;
        } else if (ets->name && enumTags_.count(ets->name)) {
          ety = enumTags_[ets->name];
        }
        explicitTy = ety;
      } else if (auto* tts = dyn_cast<TypedefTypeSpecifier>(ts)) {
        auto it = typedefs_.find(tts->name);
        if (it == typedefs_.end()) {
          throw std::runtime_error(std::string("unknown typedef name: ") + tts->name);
        }
        explicitTy = it->second;
      }
    }
    (void)isSigned;
    (void)isInt;
    if (explicitTy) return explicitTy;
    if (isVoidSpec) return &ty_void;
    if (isBool) return &ty_bool;
    if (isFloatSpec) return &ty_float;
    if (isDouble) return nLong ? &ty_ldouble : &ty_double;
    if (isChar) return isUnsignedSpec ? &ty_uchar : &ty_char;
    if (isShort) return isUnsignedSpec ? &ty_ushort : &ty_short;
    if (nLong) return isUnsignedSpec ? &ty_ulong : &ty_long;
    return isUnsignedSpec ? &ty_uint : &ty_int;
  }

  // ---------------- Declarators ----------------
  Type* parsePointer(Pointer* n, Type* base) {
    Type* typ = base->pointer_to();
    if (n->typeQuals) {
      for (auto* q : *n->typeQuals)
        if (q->typeQualifier == TypeQualifier::VOLATILE) typ->is_volatile = true;
    }
    if (n->pointer) return parsePointer(n->pointer, typ);
    return typ;
  }

  ParsedDecl parseDeclarator(Declarator* n, Type* base) {
    Type* typ = base;
    if (n->pointer) typ = parsePointer(n->pointer, typ);
    return parseDirectDeclarator(n->decl, typ);
  }

  // Parses a parameter list into (name, type) pairs, applying array/function parameter decay.
  std::vector<std::pair<std::string, Type*>> parseParams(ParameterList* pl, bool& variadic,
                                                         bool& hasProto) {
    std::vector<std::pair<std::string, Type*>> params;
    variadic = false;
    hasProto = false;
    if (!pl) return params;
    hasProto = true;
    variadic = pl->hasEllipsis;
    for (auto* p : pl->params) {
      Type* pbase = parseFullSpecs(p->declSpecs);
      std::string pname;
      Type* pty = pbase;
      if (p->decl) {
        ParsedDecl pd = parseDeclarator(p->decl, pbase);
        pname = pd.name;
        pty = pd.type;
      } else if (p->adecl) {
        pty = parseAbstractDeclarator(p->adecl, pbase);
      }
      if (pty->is_array()) pty = pty->getBaseTy()->pointer_to();
      else if (pty->is_function()) pty = pty->pointer_to();
      params.push_back({pname, pty});
    }
    // `f(void)` means no parameters
    if (params.size() == 1 && params[0].first.empty() && isVoid(params[0].second)) params.clear();
    return params;
  }

  ParsedDecl parseDirectDeclarator(DirectDeclarator* n, Type* base) {
    if (auto* id = dyn_cast<IdentifierDeclarator>(n)) {
      return {id->name(), base, false, {}, false};
    }
    if (auto* p = dyn_cast<ParenthesizedDeclarator>(n)) {
      return parseDeclarator(p->decl, base);
    }
    if (auto* arr = dyn_cast<ArrayDeclarator>(n)) {
      int len = arr->expr ? static_cast<int>(evalConstExpr(arr->expr)) : 0;
      return parseDirectDeclarator(arr->decl, base->array_of(len));
    }
    if (auto* fn = dyn_cast<FunctionDeclarator>(n)) {
      bool variadic = false, hasProto = false;
      auto params = parseParams(fn->params, variadic, hasProto);
      std::vector<Type*> ptys;
      for (auto& pr : params) ptys.push_back(pr.second);
      Type* fty = makeFuncType(base, ptys, variadic, hasProto);
      ParsedDecl res = parseDirectDeclarator(fn->decl, fty);
      // Only record params for the innermost function declarator (the one naming the function)
      if (res.params.empty() && !res.variadic) {
        res.params = std::move(params);
        res.variadic = variadic;
      }
      return res;
    }
    throw std::runtime_error("unsupported declarator in Sema");
  }

  Type* parseAbstractDeclarator(AbstractDeclarator* ad, Type* base) {
    if (!ad) return base;
    Type* typ = base;
    if (ad->pointer) typ = parsePointer(ad->pointer, typ);
    return parseAbstractDirect(ad->decl, typ);
  }

  Type* parseAbstractDirect(AbstractDirectDeclarator* d, Type* base) {
    if (!d) return base;
    if (auto* p = dyn_cast<AbstractParenthesizedDeclarator>(d)) {
      return parseAbstractDeclarator(p->decl, base);
    }
    if (auto* a = dyn_cast<AbstractArrayDeclarator>(d)) {
      int len = a->expr ? static_cast<int>(evalConstExpr(a->expr)) : 0;
      return parseAbstractDirect(a->decl, base->array_of(len));
    }
    if (auto* f = dyn_cast<AbstractFunctionDeclarator>(d)) {
      bool variadic = false, hasProto = false;
      auto params = parseParams(f->params, variadic, hasProto);
      std::vector<Type*> ptys;
      for (auto& pr : params) ptys.push_back(pr.second);
      return parseAbstractDirect(f->decl, makeFuncType(base, ptys, variadic, hasProto));
    }
    return base;
  }

  Type* parseTypeName(TypeName* tn) {
    if (!tn) return &ty_int;
    Type* base = parseSpecs(tn->declSpecs);
    return parseAbstractDeclarator(tn->adecl, base);
  }

  // ---------------- Integer constant expressions ----------------
  int64_t truncTo(int64_t v, Type* ty) const {
    if (!isInteger(ty)) return v;
    int64_t sz = sizeOf(ty);
    if (sz >= 8) return v;
    int bits = static_cast<int>(sz * 8);
    uint64_t mask = (1ULL << bits) - 1;
    uint64_t u = static_cast<uint64_t>(v) & mask;
    if (ty->getKind() == Type::TY_BOOL) return v != 0;
    if (isUnsigned(ty)) return static_cast<int64_t>(u);
    if (u & (1ULL << (bits - 1))) u |= ~mask;
    return static_cast<int64_t>(u);
  }

  Type* constIntType(ConstantI* ci) const {
    if (ci->isChar) return &ty_int;
    uint64_t u = static_cast<uint64_t>(ci->val);
    bool uns = ci->isUnsigned;
    if (ci->longness == 0) {
      if (!uns && u <= 0x7fffffffULL) return &ty_int;
      if ((uns || ci->isHexOct) && u <= 0xffffffffULL) return &ty_uint;
    }
    if (!uns && u <= 0x7fffffffffffffffULL) return &ty_long;
    return &ty_ulong;
  }

  int64_t evalConstExpr(Expression* e) const {
    if (!e) return 0;
    if (auto* ci = dyn_cast<ConstantI>(e)) return truncTo(ci->val, constIntType(ci));
    if (auto* cf = dyn_cast<ConstantF>(e)) return static_cast<int64_t>(cf->val);
    if (auto* id = dyn_cast<Identifier>(e)) {
      int64_t ev = 0;
      if (lookupEnum(id->name, ev)) return ev;
      return 0;
    }
    if (auto* ec = dyn_cast<EnumerationConstantUse>(e)) {
      int64_t ev = 0;
      if (lookupEnum(ec->_enum, ev)) return ev;
      return 0;
    }
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) return evalConstExpr(p->expr);
    if (auto* c = dyn_cast<CommaExpression>(e)) return c->exprs.empty() ? 0 : evalConstExpr(c->exprs.back());
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      Type* ty = const_cast<Sema*>(this)->parseTypeName(ce->typeName);
      if (auto* cf = dyn_cast<ConstantF>(stripParens(ce->expr))) return truncTo(static_cast<int64_t>(cf->val), ty);
      return truncTo(evalConstExpr(ce->expr), ty);
    }
    if (auto* ut = dyn_cast<UnaryExpressionOnType>(e)) {
      Type* ty = const_cast<Sema*>(this)->parseTypeName(ut->typeName);
      return ut->op == UnaryExpressionOnType::U_SIZEOF_OP ? sizeOf(ty) : alignOf(ty);
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_SIZEOF_OP) {
        Type* ty = typeOfHook_ ? typeOfHook_(u->expr) : nullptr;
        return ty ? sizeOf(ty) : 8;
      }
      int64_t v = evalConstExpr(u->expr);
      if (u->op == UnaryExpressionOnExpr::U_NEG_OP) return -v;
      if (u->op == UnaryExpressionOnExpr::U_POS_OP) return v;
      if (u->op == UnaryExpressionOnExpr::U_REV_OP) return ~v;
      if (u->op == UnaryExpressionOnExpr::U_NOT_OP) return !v;
      return 0;
    }
    if (auto* cd = dyn_cast<ConditionalExpression>(e)) {
      return evalConstExpr(cd->cond) ? evalConstExpr(cd->then) : evalConstExpr(cd->els);
    }
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      if (a->op == ArithmeticExpression::L_AND_OP) return evalConstExpr(a->lhs) && evalConstExpr(a->rhs);
      if (a->op == ArithmeticExpression::L_OR_OP) return evalConstExpr(a->lhs) || evalConstExpr(a->rhs);
      int64_t l = evalConstExpr(a->lhs);
      int64_t r = evalConstExpr(a->rhs);
      bool uns = isUnsignedConst(a->lhs) || isUnsignedConst(a->rhs);
      uint64_t ul = static_cast<uint64_t>(l), ur = static_cast<uint64_t>(r);
      switch (a->op) {
        case ArithmeticExpression::A_ADD_OP: return l + r;
        case ArithmeticExpression::A_SUB_OP: return l - r;
        case ArithmeticExpression::A_MUL_OP: return l * r;
        case ArithmeticExpression::A_DIV_OP: return r ? (uns ? static_cast<int64_t>(ul / ur) : l / r) : 0;
        case ArithmeticExpression::A_MOD_OP: return r ? (uns ? static_cast<int64_t>(ul % ur) : l % r) : 0;
        case ArithmeticExpression::A_LEFT_OP: return static_cast<int64_t>(ul << (r & 63));
        case ArithmeticExpression::A_RIGHT_OP:
          return uns ? static_cast<int64_t>(ul >> (r & 63)) : (l >> (r & 63));
        case ArithmeticExpression::B_AND_OP: return l & r;
        case ArithmeticExpression::B_OR_OP: return l | r;
        case ArithmeticExpression::B_XOR_OP: return l ^ r;
        case ArithmeticExpression::R_LT_OP: return uns ? ul < ur : l < r;
        case ArithmeticExpression::R_GT_OP: return uns ? ul > ur : l > r;
        case ArithmeticExpression::R_LE_OP: return uns ? ul <= ur : l <= r;
        case ArithmeticExpression::R_GE_OP: return uns ? ul >= ur : l >= r;
        case ArithmeticExpression::E_EQ_OP: return l == r;
        case ArithmeticExpression::E_NE_OP: return l != r;
        default: break;
      }
    }
    return 0;
  }

  static Expression* stripParens(Expression* e) {
    while (auto* p = dyn_cast<ParenthesizedExpression>(e)) e = p->expr;
    return e;
  }

  bool isUnsignedConst(Expression* e) const {
    e = stripParens(e);
    if (auto* ci = dyn_cast<ConstantI>(e)) return isUnsigned(constIntType(ci));
    if (auto* ce = dyn_cast<CastExpression>(e)) {
      return isUnsigned(const_cast<Sema*>(this)->parseTypeName(ce->typeName));
    }
    if (isa<UnaryExpressionOnType>(e)) return true;  // size_t
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      switch (a->op) {
        case ArithmeticExpression::A_ADD_OP:
        case ArithmeticExpression::A_SUB_OP:
        case ArithmeticExpression::A_MUL_OP:
        case ArithmeticExpression::A_DIV_OP:
        case ArithmeticExpression::A_MOD_OP:
        case ArithmeticExpression::B_AND_OP:
        case ArithmeticExpression::B_OR_OP:
        case ArithmeticExpression::B_XOR_OP:
          return isUnsignedConst(a->lhs) || isUnsignedConst(a->rhs);
        case ArithmeticExpression::A_LEFT_OP:
        case ArithmeticExpression::A_RIGHT_OP:
          return isUnsignedConst(a->lhs);
        default:
          return false;
      }
    }
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      if (u->op == UnaryExpressionOnExpr::U_SIZEOF_OP) return true;
      if (u->op == UnaryExpressionOnExpr::U_NOT_OP) return false;
      return isUnsignedConst(u->expr);
    }
    return false;
  }

 private:
  Type* parseStructUnion(StructUnionTypeSpecifier* n) {
    bool isUnion = (n->kind == StructUnionTypeSpecifier::S_UNION);
    std::string sname = n->name ? std::string(isUnion ? "union." : "struct.") + n->name
                                : ("__anon." + std::to_string(anonStructCounter_++));
    if (n->declarations) {
      StructLayout layout;
      layout.name = sname;
      layout.isUnion = isUnion;
      // Register an incomplete entry first so self-referential pointers resolve
      if (!structs_.count(sname)) structs_[sname] = layout;
      bool structPacked = n->isPacked;
      int64_t offset = 0;
      int maxAlign = std::max(1, n->explicitAlign);
      int64_t maxSize = 0;
      int bitUnitOff = -1;   // byte offset of current bit-field storage unit
      int bitUsed = 0;       // bits used in current unit
      int bitUnitSize = 0;   // bytes of current unit
      int packedBitCursor = -1;
      for (auto* decl : *n->declarations) {
        auto* nsd = dyn_cast<NormalStructDeclaration>(decl);
        if (!nsd) continue;
        Type* fieldBase = parseSpecs(nsd->declSpecs);
        int requested = requestedAlignment(nsd->declSpecs);
        bool declPacked = structPacked || hasPackedSpec(nsd->declSpecs);
        if (!nsd->declarators || nsd->declarators->empty()) {
          // Anonymous struct/union member (C11): flatten its fields
          if (isStructLike(fieldBase)) {
            if (packedBitCursor >= 0) {
              offset = (packedBitCursor + 7) / 8;
              packedBitCursor = -1;
            }
            const StructLayout* inner = findStruct(fieldBase);
            int al = declPacked ? std::max(1, requested) : std::max(requested, alignOf(fieldBase));
            int64_t sz = sizeOf(fieldBase);
            int64_t off = isUnion ? 0 : (offset + al - 1) / al * al;
            if (inner) {
              for (const auto& f : inner->fields) {
                FieldLayout fl = f;
                fl.offsetBytes += static_cast<int>(off);
                if (inner->isUnion) fl.unionTail = static_cast<int>(&inner->fields.back() - &f);
                layout.fields.push_back(fl);
              }
            }
            if (al > maxAlign) maxAlign = al;
            if (isUnion) maxSize = std::max(maxSize, sz);
            else offset = off + sz;
            bitUnitOff = -1;
          }
          continue;
        }
        for (auto* sd : *nsd->declarators) {
          Type* fty = fieldBase;
          std::string fname;
          if (sd->decl) {
            ParsedDecl pd = parseDeclarator(sd->decl, fieldBase);
            fty = pd.type;
            fname = pd.name;
          }
          bool fPacked = declPacked || sd->isPacked;
          int reqAl = std::max(requested, sd->explicitAlign);
          int al = fPacked ? std::max(1, reqAl) : std::max(reqAl, alignOf(fty));
          int64_t sz = sizeOf(fty);
          if (sd->bitWidth) {
            int width = static_cast<int>(evalConstExpr(sd->bitWidth));
            int unitBytes = static_cast<int>(sz);
            if (width == 0) {
              if (packedBitCursor >= 0) {
                offset = (packedBitCursor + 7) / 8;
                packedBitCursor = -1;
              }
              bitUnitOff = -1;
              int zAl = std::max(1, alignOf(fty));
              offset = (offset + zAl - 1) / zAl * zAl;
              continue;
            }
            if (isUnion) {
              FieldLayout fl{fname, fty, 0, width, 0};
              layout.fields.push_back(fl);
              if (al > maxAlign) maxAlign = al;
              maxSize = std::max(maxSize, sz);
              continue;
            }
            if (fPacked) {
              if (packedBitCursor < 0) packedBitCursor = static_cast<int>(offset) * 8;
              FieldLayout fl{fname, fty, packedBitCursor / 8, width, packedBitCursor % 8};
              packedBitCursor += width;
              offset = (packedBitCursor + 7) / 8;
              if (!fname.empty()) layout.fields.push_back(fl);
              if (al > maxAlign) maxAlign = al;
              continue;
            }
            if (packedBitCursor >= 0) {
              offset = (packedBitCursor + 7) / 8;
              packedBitCursor = -1;
            }
            if (bitUnitOff < 0 || bitUnitSize != unitBytes || bitUsed + width > unitBytes * 8) {
              // start a new storage unit (simplified: each unit aligned to its own size)
              int64_t unitOff = (offset + al - 1) / al * al;
              bitUnitOff = static_cast<int>(unitOff);
              bitUnitSize = unitBytes;
              bitUsed = 0;
              offset = unitOff + unitBytes;
            }
            FieldLayout fl{fname, fty, bitUnitOff, width, bitUsed};
            bitUsed += width;
            if (!fname.empty()) layout.fields.push_back(fl);
            if (al > maxAlign) maxAlign = al;
            continue;
          }
          if (packedBitCursor >= 0) {
            offset = (packedBitCursor + 7) / 8;
            packedBitCursor = -1;
          }
          bitUnitOff = -1;
          if (al > maxAlign) maxAlign = al;
          if (isUnion) {
            layout.fields.push_back({fname, fty, 0, 0, 0});
            maxSize = std::max(maxSize, sz);
          } else {
            offset = (offset + al - 1) / al * al;
            layout.fields.push_back({fname, fty, static_cast<int>(offset), 0, 0});
            offset += sz;
          }
        }
      }
      if (packedBitCursor >= 0) offset = (packedBitCursor + 7) / 8;
      int64_t total = isUnion ? maxSize : offset;
      total = (total + maxAlign - 1) / maxAlign * maxAlign;
      layout.size = static_cast<int>(total);
      layout.align = maxAlign;
      layout.complete = true;
      structs_[sname] = layout;
    }

    Type* ty = new Type(isUnion ? Type::TY_UNION : Type::TY_STRUCT, 0, 1);
    ty->setName(strdup(sname.c_str()));
    return ty;
  }

  std::unordered_map<std::string, StructLayout> structs_;
  std::unordered_map<std::string, Type*> typedefs_;
  std::unordered_map<std::string, int64_t> enums_;
  std::unordered_map<std::string, Type*> enumTags_;
  std::unordered_map<const Type*, FuncSig> funcSigs_;
  TypeOfFn typeOfHook_;
  int anonStructCounter_ = 0;
};

}  // namespace cc98::frontend
