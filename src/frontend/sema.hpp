#pragma once

#include <cstdint>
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
};

struct StructLayout {
  std::string name;
  int totalSlots = 1;  // in 8-byte slots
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
};

// Semantic analysis helper: type resolution, struct layout, typedef table, and constant evaluation
class Sema {
 public:
  void reset() {
    structs_.clear();
    typedefs_.clear();
    enums_.clear();
    anonStructCounter_ = 0;
  }

  void registerTypedef(const std::string& name, Type* type) {
    typedefs_[name] = type;
  }

  bool lookupEnum(const std::string& name, int64_t& val) const {
    auto it = enums_.find(name);
    if (it == enums_.end()) return false;
    val = it->second;
    return true;
  }

  const StructLayout* findStruct(const std::string& name) const {
    auto it = structs_.find(name);
    return it != structs_.end() ? &it->second : nullptr;
  }

  const StructLayout* findStruct(Type* ty) const {
    if (!ty) return nullptr;
    if (ty->getKind() == Type::TY_STRUCT && ty->getName()) {
      return findStruct(ty->getName());
    }
    return nullptr;
  }

  int typeSlots(Type* ty) const {
    if (!ty) return 1;
    if (ty->is_array()) {
      int elemSlots = typeSlots(ty->getBaseTy());
      int baseBytes = ty->getBaseTy() ? ty->getBaseTy()->getSize() : 8;
      int len = baseBytes > 0 ? (ty->getSize() / baseBytes) : 1;
      if (len <= 0) len = 1;
      return len * elemSlots;
    }
    if (ty->getKind() == Type::TY_STRUCT) {
      const StructLayout* sl = findStruct(ty);
      return sl ? sl->totalSlots : 1;
    }
    return 1;
  }

  int elementStrideBytes(Type* ty) const {
    if (!ty) return 8;
    if (ty->is_array() || ty->is_pointer()) {
      Type* base = ty->getBaseTy();
      if (base && (base->getKind() == Type::TY_CHAR || base->getKind() == Type::TY_BOOL)) return 1;
      return typeSlots(base) * 8;
    }
    return 8;
  }

  // Note: in type.cpp, the 4th constructor arg (`is_signed`) marks unsigned types (ty_uchar/ty_uint/ty_ulong).
  bool isUnsignedType(Type* ty) const {
    return ty && ty->is_signed;
  }

  bool isUint32Type(Type* ty) const {
    return ty && ty->getKind() == Type::TY_INT && isUnsignedType(ty);
  }

  bool isUint8Type(Type* ty) const {
    return ty && ty->getKind() == Type::TY_CHAR && isUnsignedType(ty);
  }

  int memWidthBytes(Type* ty) const {
    if (!ty) return 8;
    if (ty->getKind() == Type::TY_CHAR || ty->getKind() == Type::TY_BOOL) return 1;
    return 8;
  }

  int64_t sizeofType(Type* ty) const {
    if (!ty) return 8;
    if (ty->getKind() == Type::TY_CHAR || ty->getKind() == Type::TY_BOOL) return 1;
    if (ty->is_array()) {
      Type* base = ty->getBaseTy();
      int baseBytes = base ? base->getSize() : 8;
      int len = baseBytes > 0 ? (ty->getSize() / baseBytes) : 1;
      if (len <= 0) len = 1;
      return static_cast<int64_t>(len) * sizeofType(base);
    }
    return static_cast<int64_t>(typeSlots(ty)) * 8;
  }

  bool hasExternSpec(DeclarationSpecifierList* specs) const {
    if (!specs) return false;
    for (auto* s : specs->specs) {
      if (auto* scs = dyn_cast<StorageClassSpecifier>(s)) {
        if (scs->storageClass == StorageClassSpecifier::EXTERN) return true;
      }
    }
    return false;
  }

  int64_t evalConstExpr(Expression* e) const {
    if (auto* ci = dyn_cast<ConstantI>(e)) return ci->val;
    if (auto* id = dyn_cast<Identifier>(e)) {
      int64_t ev = 0;
      if (lookupEnum(id->name, ev)) return ev;
      return 0;
    }
    if (auto* p = dyn_cast<ParenthesizedExpression>(e)) return evalConstExpr(p->expr);
    if (auto* u = dyn_cast<UnaryExpressionOnExpr>(e)) {
      int64_t v = evalConstExpr(u->expr);
      if (u->op == UnaryExpressionOnExpr::U_NEG_OP) return -v;
      if (u->op == UnaryExpressionOnExpr::U_POS_OP) return v;
      if (u->op == UnaryExpressionOnExpr::U_REV_OP) return ~v;
      if (u->op == UnaryExpressionOnExpr::U_NOT_OP) return !v;
    }
    if (auto* a = dyn_cast<ArithmeticExpression>(e)) {
      int64_t l = evalConstExpr(a->lhs);
      int64_t r = evalConstExpr(a->rhs);
      switch (a->op) {
        case ArithmeticExpression::A_ADD_OP: return l + r;
        case ArithmeticExpression::A_SUB_OP: return l - r;
        case ArithmeticExpression::A_MUL_OP: return l * r;
        case ArithmeticExpression::A_DIV_OP: return r ? l / r : 0;
        case ArithmeticExpression::A_MOD_OP: return r ? l % r : 0;
        case ArithmeticExpression::A_LEFT_OP: return l << (r & 63);
        case ArithmeticExpression::A_RIGHT_OP: return l >> (r & 63);
        default: break;
      }
    }
    return 0;
  }

  bool hasTypedefSpec(DeclarationSpecifierList* specs) const {
    if (!specs) return false;
    for (auto* s : specs->specs) {
      if (auto* scs = dyn_cast<StorageClassSpecifier>(s)) {
        if (scs->storageClass == StorageClassSpecifier::TYPEDEF) return true;
      }
    }
    return false;
  }

  Type* parseSpecs(SpecifierQualifierList* n) {
    return parseFullSpecs(std::vector<DeclarationSpecifier*>{n->specs.begin(), n->specs.end()});
  }

  Type* parseFullSpecs(DeclarationSpecifierList* n) {
    return parseFullSpecs(n->specs);
  }

  Type* parseFullSpecs(const std::vector<DeclarationSpecifier*>& specs) {
    Type* typ = &ty_int;
    bool isUnsigned = false;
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
            case BuiltinTypeSpecifier::UNSIGNED: isUnsigned = true; break;
            default: break;
          }
        } else if (auto* suts = dyn_cast<StructUnionTypeSpecifier>(ts)) {
          typ = parseStructUnion(suts);
        } else if (auto* ets = dyn_cast<EnumTypeSpecifier>(ts)) {
          if (ets->enumerators) {
            int64_t nextVal = 0;
            for (auto* en : *ets->enumerators) {
              if (!en || !en->identifier) continue;
              if (en->expr) nextVal = evalConstExpr(en->expr);
              enums_[en->identifier->name] = nextVal;
              ++nextVal;
            }
          }
          typ = &ty_int;
        } else if (auto* tts = dyn_cast<TypedefTypeSpecifier>(ts)) {
          auto it = typedefs_.find(tts->name);
          if (it == typedefs_.end()) {
            throw std::runtime_error(std::string("unknown typedef name: ") + tts->name);
          }
          typ = it->second;
        }
      }
    }
    if (isUnsigned) {
      if (typ == &ty_char) typ = &ty_uchar;
      else if (typ == &ty_short) typ = &ty_ushort;
      else if (typ == &ty_int) typ = &ty_uint;
      else if (typ == &ty_long) typ = &ty_ulong;
    }
    return typ;
  }

  Type* parsePointer(Pointer* n, Type* base) {
    Type* typ = base->pointer_to();
    if (n->pointer) return parsePointer(n->pointer, typ);
    return typ;
  }

  ParsedDecl parseDeclarator(Declarator* n, Type* base) {
    Type* typ = base;
    if (n->pointer) typ = parsePointer(n->pointer, typ);
    return parseDirectDeclarator(n->decl, typ);
  }

  ParsedDecl parseDirectDeclarator(DirectDeclarator* n, Type* base) {
    if (auto* id = dyn_cast<IdentifierDeclarator>(n)) {
      return {id->name(), base, false, {}};
    }
    if (auto* p = dyn_cast<ParenthesizedDeclarator>(n)) {
      return parseDeclarator(p->decl, base);
    }
    if (auto* arr = dyn_cast<ArrayDeclarator>(n)) {
      int len = arr->expr ? static_cast<int>(evalConstExpr(arr->expr)) : 1;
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
    throw std::runtime_error("unsupported declarator in Sema");
  }

 private:
  Type* parseStructUnion(StructUnionTypeSpecifier* n) {
    std::string sname = n->name ? std::string(n->name)
                                : ("__anon_struct_" + std::to_string(anonStructCounter_++));
    if (n->declarations) {
      StructLayout layout;
      layout.name = sname;
      bool isUnion = (n->kind == StructUnionTypeSpecifier::S_UNION);
      int offsetSlots = 0;
      int maxSlots = 0;
      for (auto* decl : *n->declarations) {
        auto* nsd = dyn_cast<NormalStructDeclaration>(decl);
        if (!nsd || !nsd->declarators) continue;
        Type* fieldBase = parseSpecs(nsd->declSpecs);
        for (auto* sd : *nsd->declarators) {
          if (!sd->decl) continue;
          ParsedDecl pd = parseDeclarator(sd->decl, fieldBase);
          int slots = typeSlots(pd.type);
          if (isUnion) {
            layout.fields.push_back({pd.name, pd.type, 0});
            if (slots > maxSlots) maxSlots = slots;
          } else {
            layout.fields.push_back({pd.name, pd.type, offsetSlots * 8});
            offsetSlots += slots;
          }
        }
      }
      int total = isUnion ? maxSlots : offsetSlots;
      layout.totalSlots = total > 0 ? total : 1;
      structs_[sname] = layout;
    }

    int totalBytes = structs_.count(sname) ? structs_[sname].totalSlots * 8 : 8;
    Type* ty = new Type(Type::TY_STRUCT, totalBytes, 8);
    ty->setName(strdup(sname.c_str()));
    return ty;
  }

  std::unordered_map<std::string, StructLayout> structs_;
  std::unordered_map<std::string, Type*> typedefs_;
  std::unordered_map<std::string, int64_t> enums_;
  int anonStructCounter_ = 0;
};

}  // namespace cc98::frontend
