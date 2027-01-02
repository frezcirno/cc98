#include "cc98.h"

/* =========================================================================
 * Scoped Symbol Tables & Parser State
 * ========================================================================= */
typedef struct VarEntry VarEntry;
struct VarEntry {
  AstObj *var;
  Type *type_def;
  Type *enum_ty;
  int64_t enum_val;
  bool is_enum;
};

typedef struct Scope Scope;
struct Scope {
  Scope *parent;
  StrMap vars; /* name -> VarEntry* */
  StrMap tags; /* tag_name -> Type* */
};

typedef struct AttrInfo AttrInfo;
struct AttrInfo {
  bool is_packed;
  int align;
};

typedef struct DeclSpecInfo DeclSpecInfo;
struct DeclSpecInfo {
  bool is_typedef;
  bool is_static;
  bool is_extern;
  bool is_inline;
  bool is_const;
  bool is_volatile;
  bool is_packed;
  int align;
};

static Scope *g_scope = NULL;
static AstObj *g_globals_head = NULL;
static AstObj *g_globals_tail = NULL;
static AstObj *g_cur_fn = NULL;
static AstNode *g_cur_switch = NULL;
static StrMap g_func_decls; /* name -> AstObj* */
static int g_anon_id = 0;

static void enter_scope(void) {
  Scope *sc = (Scope *)arena_alloc(sizeof(Scope));
  sc->parent = g_scope;
  strmap_init(&sc->vars);
  strmap_init(&sc->tags);
  g_scope = sc;
}

static void leave_scope(void) { g_scope = g_scope->parent; }

static VarEntry *push_scope_entry(const char *name) {
  VarEntry *ve = (VarEntry *)arena_alloc(sizeof(VarEntry));
  strmap_put(&g_scope->vars, name, ve);
  return ve;
}

static VarEntry *find_var(const char *name) {
  for (Scope *sc = g_scope; sc; sc = sc->parent) {
    VarEntry *ve = (VarEntry *)strmap_get(&sc->vars, name);
    if (ve) return ve;
  }
  return NULL;
}

static Type *find_typedef(const char *name) {
  VarEntry *ve = find_var(name);
  return ve ? ve->type_def : NULL;
}

static Type *find_tag(const char *name) {
  for (Scope *sc = g_scope; sc; sc = sc->parent) {
    Type *t = (Type *)strmap_get(&sc->tags, name);
    if (t) return t;
  }
  return NULL;
}

static void append_global(AstObj *obj) {
  if (!g_globals_head) {
    g_globals_head = g_globals_tail = obj;
  } else {
    g_globals_tail->next = obj;
    g_globals_tail = obj;
  }
}

static AstObj *new_local_var(const char *name, Type *ty) {
  AstObj *v = (AstObj *)arena_alloc(sizeof(AstObj));
  v->name = name;
  v->ty = ty;
  v->is_local = true;
  v->align = ty->align;
  if (ty->explicit_align > v->align) v->align = ty->explicit_align;
  v->ir_alloca_vreg = -1;
  v->ir_ptr_vreg = -1;
  if (g_cur_fn) {
    v->next = g_cur_fn->locals;
    g_cur_fn->locals = v;
  }
  if (name && name[0]) push_scope_entry(name)->var = v;
  return v;
}

static AstObj *new_global_var(const char *name, Type *ty, bool is_static, bool is_extern) {
  /* Reuse prior tentative/extern declaration if present at file scope */
  VarEntry *existing = (VarEntry *)strmap_get(&g_scope->vars, name);
  if (existing && existing->var && !existing->var->is_local && !existing->var->is_function) {
    AstObj *g = existing->var;
    if (!ty->is_incomplete && (g->ty->is_incomplete || ty->size > g->ty->size)) g->ty = ty;
    if (ty->align > g->align) g->align = ty->align;
    if (ty->explicit_align > g->align) g->align = ty->explicit_align;
    if (is_static) g->is_static = true;
    if (!is_extern) g->is_extern = false;
    return g;
  }
  AstObj *v = (AstObj *)arena_alloc(sizeof(AstObj));
  v->name = name;
  v->ty = ty;
  v->is_static = is_static;
  v->is_extern = is_extern;
  v->align = ty->align;
  if (ty->explicit_align > v->align) v->align = ty->explicit_align;
  append_global(v);
  if (name && name[0]) push_scope_entry(name)->var = v;
  return v;
}

static char *escape_for_gas_asciz(const char *bytes, int len_with_nul) {
  StrBuf sb;
  sb_init(&sb);
  sb_putc(&sb, '"');
  int content_len = len_with_nul > 0 ? len_with_nul - 1 : 0;
  for (int i = 0; i < content_len; ++i) {
    unsigned char c = (unsigned char)bytes[i];
    if (c == '\\') sb_puts(&sb, "\\\\");
    else if (c == '"') sb_puts(&sb, "\\\"");
    else if (c == '\n') sb_puts(&sb, "\\n");
    else if (c == '\r') sb_puts(&sb, "\\r");
    else if (c == '\t') sb_puts(&sb, "\\t");
    else if (c < 32 || c >= 127) sb_printf(&sb, "\\%03o", (unsigned int)c);
    else sb_putc(&sb, (char)c);
  }
  sb_putc(&sb, '"');
  char *res = arena_strndup(sb.data, sb.len);
  sb_free(&sb);
  return res;
}

static AstObj *new_string_literal_obj(const char *bytes, int len_with_nul) {
  const char *lbl = str_intern(arena_fmt(".Lstr.%d", g_anon_id++));
  Type *ty = array_of(ty_char, len_with_nul);
  AstObj *v = (AstObj *)arena_alloc(sizeof(AstObj));
  v->name = lbl;
  v->ty = ty;
  v->is_static = true;
  v->is_string_lit = true;
  v->has_init = true;
  v->align = 1;
  v->init_buf = (uint8_t *)arena_alloc((size_t)len_with_nul);
  memcpy(v->init_buf, bytes, (size_t)len_with_nul);
  v->raw_str_escaped = escape_for_gas_asciz(bytes, len_with_nul);
  append_global(v);
  return v;
}

/* =========================================================================
 * Token Consumption Helpers & Forward Declarations
 * ========================================================================= */
static bool consume(Token **rest, Token *tok, const char *op) {
  while (tok && tok->kind == TOK_IDENT && tok_eq(tok, "__extension__")) tok = tok->next;
  if (tok_eq(tok, op)) {
    *rest = tok->next;
    return true;
  }
  *rest = tok;
  return false;
}

static Token *skip(Token *tok, const char *op) {
  while (tok && tok->kind == TOK_IDENT && tok_eq(tok, "__extension__")) tok = tok->next;
  if (!tok_eq(tok, op)) diag_error_tok(tok, "expected '%s', got '%s'", op, tok ? tok->str : "EOF");
  return tok->next;
}

static Token *skip_ext(Token *tok) {
  while (tok && tok->kind == TOK_IDENT && tok_eq(tok, "__extension__")) tok = tok->next;
  return tok;
}

static AstNode *new_node(NodeKind kind, const Token *tok) {
  AstNode *n = (AstNode *)arena_alloc(sizeof(AstNode));
  n->kind = kind;
  n->tok = tok;
  return n;
}

static AstNode *new_unary(NodeKind kind, AstNode *expr, Type *ty, const Token *tok) {
  AstNode *n = new_node(kind, tok);
  n->lhs = expr;
  n->ty = ty;
  return n;
}

static AstNode *new_binary(NodeKind kind, AstNode *lhs, AstNode *rhs, Type *ty, const Token *tok) {
  AstNode *n = new_node(kind, tok);
  n->lhs = lhs;
  n->rhs = rhs;
  n->ty = ty;
  return n;
}

static AstNode *new_num_int(int64_t val, Type *ty, const Token *tok) {
  AstNode *n = new_node(ND_NUM, tok);
  n->ival = (uint64_t)val;
  n->ty = ty ? ty : ty_int;
  return n;
}

static AstNode *new_cast(AstNode *expr, Type *to_ty, const Token *tok) {
  if (!expr || !to_ty) return expr;
  if (to_ty->kind == TY_VOID) return new_unary(ND_CAST, expr, ty_void, tok);
  /* Decay arrays/functions before scalar cast */
  if (expr->ty->kind == TY_ARRAY) {
    expr = new_unary(ND_ADDR, expr, pointer_to(expr->ty->base), tok);
  } else if (expr->ty->kind == TY_FUNC) {
    expr = new_unary(ND_ADDR, expr, pointer_to(expr->ty), tok);
  }
  if (expr->ty == to_ty && !(expr->kind == ND_MEMBER && expr->bit_width > 0)) {
    return expr;
  }
  return new_unary(ND_CAST, expr, to_ty, tok);
}

static AstNode *decay_expr(AstNode *e) {
  if (!e || !e->ty) return e;
  if (e->ty->kind == TY_ARRAY) return new_unary(ND_ADDR, e, pointer_to(e->ty->base), e->tok);
  if (e->ty->kind == TY_FUNC) return new_unary(ND_ADDR, e, pointer_to(e->ty), e->tok);
  return e;
}

static bool is_typename_tok(Token *tok);
static Type *declspec(Token **rest, Token *tok, DeclSpecInfo *info);
static Type *declarator(Token **rest, Token *tok, Type *ty, const char **out_name,
                        AttrInfo *out_attr);
static Type *abstract_declarator(Token **rest, Token *tok, Type *ty);
static Type *typename_parse(Token **rest, Token *tok);
static AstNode *parse_expr(Token **rest, Token *tok);
static AstNode *parse_assign(Token **rest, Token *tok);
static AstNode *parse_cond(Token **rest, Token *tok);
static AstNode *parse_cast_expr(Token **rest, Token *tok);
static AstNode *parse_unary(Token **rest, Token *tok);
static AstNode *parse_stmt(Token **rest, Token *tok);
static AstNode *parse_compound_stmt(Token **rest, Token *tok);
static int64_t eval_const_int(const AstNode *n);
static double eval_const_float(const AstNode *n);
static int64_t parse_const_expr(Token **rest, Token *tok);
static void parse_local_initializer(Token **rest, Token *tok, AstObj *var, InitWrite **out_writes,
                                    bool *out_zero);
static void parse_global_initializer(Token **rest, Token *tok, AstObj *var);

/* =========================================================================
 * __attribute__((...)) & _Alignas Parsing
 * ========================================================================= */
static bool is_attr_kw(const Token *tok) {
  return tok && tok->kind == TOK_IDENT &&
         (tok_eq(tok, "__attribute__") || tok_eq(tok, "__attribute"));
}

static Token *parse_attributes(Token *tok, AttrInfo *attr) {
  for (;;) {
    tok = skip_ext(tok);
    if (is_attr_kw(tok)) {
      const Token *err_tok = tok;
      tok = skip(tok->next, "(");
      tok = skip(tok, "(");
      int depth = 2;
      while (tok && tok->kind != TOK_EOF && depth > 0) {
        if (tok_eq(tok, "(")) {
          depth++;
          tok = tok->next;
          continue;
        }
        if (tok_eq(tok, ")")) {
          depth--;
          tok = tok->next;
          continue;
        }
        if (depth == 2 && tok->kind == TOK_IDENT) {
          const char *nm = tok->str;
          static const char *const bad[] = {
              "vector_size",      "__vector_size__", "mode",     "__mode__",
              "alias",            "__alias__",       "regparm",  "__regparm__",
              "fastcall",         "__fastcall__",    "ms_abi",   "__ms_abi__",
              "naked",            "__naked__",       "weakref",  "__weakref__",
              "transparent_union","__transparent_union__"};
          for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            if (strcmp(nm, bad[k]) == 0) {
              diag_error_tok(err_tok, "unsupported __attribute__((%s))", nm);
            }
          }
          if (strcmp(nm, "packed") == 0 || strcmp(nm, "__packed__") == 0) {
            if (attr) attr->is_packed = true;
            tok = tok->next;
            continue;
          }
          if (strcmp(nm, "aligned") == 0 || strcmp(nm, "__aligned__") == 0) {
            tok = tok->next;
            int al = 16;
            if (tok_eq(tok, "(")) {
              tok = tok->next;
              if (!tok_eq(tok, ")")) al = (int)parse_const_expr(&tok, tok);
              tok = skip(tok, ")");
            }
            if (attr && al > attr->align) attr->align = al;
            continue;
          }
        }
        tok = tok->next;
      }
      continue;
    }
    if (tok && tok->kind == TOK_IDENT && (tok_eq(tok, "_Alignas") || tok_eq(tok, "alignas"))) {
      tok = skip(tok->next, "(");
      int al = 0;
      if (is_typename_tok(tok)) {
        Type *aty = typename_parse(&tok, tok);
        al = aty->align;
      } else {
        al = (int)parse_const_expr(&tok, tok);
      }
      tok = skip(tok, ")");
      if (attr && al > attr->align) attr->align = al;
      continue;
    }
    break;
  }
  return tok;
}

static bool is_asm_kw(const Token *tok) {
  return tok && tok->kind == TOK_IDENT &&
         (tok_eq(tok, "asm") || tok_eq(tok, "__asm__") || tok_eq(tok, "__asm"));
}

static Token *check_no_asm_label(Token *tok) {
  tok = skip_ext(tok);
  if (is_asm_kw(tok)) diag_error_tok(tok, "inline asm is not supported");
  return tok;
}

static bool is_typename_tok(Token *tok) {
  tok = parse_attributes(skip_ext(tok), NULL);
  if (!tok || tok->kind != TOK_IDENT) return false;
  static const char *const kws[] = {
      "void",          "_Bool",         "char",         "short",         "int",
      "long",          "float",         "double",       "signed",        "__signed",
      "__signed__",    "unsigned",      "struct",       "union",         "enum",
      "typedef",       "static",        "extern",       "auto",          "register",
      "inline",        "__inline",      "__inline__",   "const",         "__const",
      "__const__",     "volatile",      "__volatile",   "__volatile__",  "restrict",
      "__restrict",    "__restrict__",  "_Noreturn",    "_Static_assert","_Complex",
      "__complex__",   "_Imaginary"};
  for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); ++i) {
    if (tok_eq(tok, kws[i])) return true;
  }
  return find_typedef(tok->str) != NULL;
}

static void parse_static_assert(Token **rest, Token *tok) {
  const Token *err_tok = tok;
  tok = skip(tok->next, "(");
  int64_t cond = parse_const_expr(&tok, tok);
  if (consume(&tok, tok, ",")) {
    if (tok->kind == TOK_STR) tok = tok->next;
  }
  tok = skip(tok, ")");
  tok = skip(tok, ";");
  if (cond == 0) diag_error_tok(err_tok, "_Static_assert failed");
  *rest = tok;
}

/* =========================================================================
 * Struct / Union / Enum & Declaration Specifiers
 * ========================================================================= */
static Type *parse_enum_spec(Token **rest, Token *tok) {
  tok = tok->next; /* skip 'enum' */
  AttrInfo attr = {false, 0};
  tok = parse_attributes(tok, &attr);

  const char *tag = NULL;
  if (tok->kind == TOK_IDENT) {
    tag = tok->str;
    tok = tok->next;
  }

  if (tag && !tok_eq(tok, "{")) {
    Type *t = find_tag(tag);
    if (!t) {
      t = copy_type(ty_int);
      t->kind = TY_ENUM;
      strmap_put(&g_scope->tags, tag, t);
    }
    *rest = tok;
    return t;
  }

  tok = skip(tok, "{");
  Type *ety = NULL;
  if (tag) ety = (Type *)strmap_get(&g_scope->tags, tag);
  if (!ety) {
    ety = copy_type(ty_int);
    ety->kind = TY_ENUM;
    if (tag) strmap_put(&g_scope->tags, tag, ety);
  }

  int64_t val = 0;
  bool any_neg = false;
  while (!tok_eq(tok, "}")) {
    tok = parse_attributes(tok, NULL);
    if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected enumerator identifier");
    const char *ename = tok->str;
    tok = tok->next;
    tok = parse_attributes(tok, NULL);
    if (consume(&tok, tok, "=")) {
      val = parse_const_expr(&tok, tok);
    }
    if (val < 0) any_neg = true;
    VarEntry *ve = push_scope_entry(ename);
    ve->is_enum = true;
    ve->enum_ty = ety;
    ve->enum_val = val++;
    if (!consume(&tok, tok, ",")) break;
    if (tok_eq(tok, "}")) break;
  }
  tok = skip(tok, "}");
  tok = parse_attributes(tok, &attr);
  ety->is_unsigned = !any_neg;
  if (attr.align > 0) ety = with_align(ety, attr.align);
  *rest = tok;
  return ety;
}

static Type *parse_record_spec(Token **rest, Token *tok) {
  bool is_union = tok_eq(tok, "union");
  tok = tok->next;
  AttrInfo head_attr = {false, 0};
  tok = parse_attributes(tok, &head_attr);

  const char *tag = NULL;
  if (tok->kind == TOK_IDENT) {
    tag = tok->str;
    tok = tok->next;
  }

  if (tag && !tok_eq(tok, "{")) {
    Type *existing = find_tag(tag);
    if (!existing) {
      existing = (Type *)arena_alloc(sizeof(Type));
      existing->kind = is_union ? TY_UNION : TY_STRUCT;
      existing->align = 1;
      existing->is_incomplete = true;
      strmap_put(&g_scope->tags, tag, existing);
    }
    *rest = tok;
    return existing;
  }

  Type *rec = NULL;
  if (tag) rec = (Type *)strmap_get(&g_scope->tags, tag);
  if (!rec) {
    rec = (Type *)arena_alloc(sizeof(Type));
    rec->kind = is_union ? TY_UNION : TY_STRUCT;
    rec->align = 1;
    rec->is_incomplete = true;
    if (tag) strmap_put(&g_scope->tags, tag, rec);
  }
  rec->is_packed = rec->is_packed || head_attr.is_packed;
  if (head_attr.align > rec->explicit_align) rec->explicit_align = head_attr.align;

  tok = skip(tok, "{");
  Member mhead;
  memset(&mhead, 0, sizeof(mhead));
  Member *mtail = &mhead;

  while (!tok_eq(tok, "}")) {
    tok = skip_ext(tok);
    if (tok_eq(tok, "_Static_assert")) {
      parse_static_assert(&tok, tok);
      continue;
    }
    if (consume(&tok, tok, ";")) continue;

    DeclSpecInfo fspec;
    memset(&fspec, 0, sizeof(fspec));
    Type *fbase = declspec(&tok, tok, &fspec);

    /* Anonymous struct/union member: `struct { int x; };` */
    if (tok_eq(tok, ";") && ty_is_struct_like(fbase)) {
      Member *m = (Member *)arena_alloc(sizeof(Member));
      m->name = NULL;
      m->ty = fbase;
      m->bit_width = -1;
      m->explicit_align = fspec.align;
      mtail->next = m;
      mtail = m;
      tok = tok->next;
      continue;
    }

    bool first = true;
    while (!consume(&tok, tok, ";")) {
      if (!first) tok = skip(tok, ",");
      first = false;

      Member *m = (Member *)arena_alloc(sizeof(Member));
      m->bit_width = -1;
      m->explicit_align = fspec.align;

      if (consume(&tok, tok, ":")) {
        m->ty = fbase;
        m->name = NULL;
        m->bit_width = (int)parse_const_expr(&tok, tok);
      } else {
        const char *fname = NULL;
        AttrInfo dattr = {fspec.is_packed, fspec.align};
        Type *fty = declarator(&tok, tok, fbase, &fname, &dattr);
        if (consume(&tok, tok, ":")) {
          m->bit_width = (int)parse_const_expr(&tok, tok);
        }
        AttrInfo tail_fattr = {false, 0};
        tok = parse_attributes(tok, &tail_fattr);
        if (tail_fattr.is_packed) dattr.is_packed = true;
        if (tail_fattr.align > dattr.align) dattr.align = tail_fattr.align;
        if (dattr.is_packed) {
          fty = copy_type(fty);
          fty->is_packed = true;
        }
        if (dattr.align > m->explicit_align) m->explicit_align = dattr.align;
        m->name = fname;
        m->ty = fty;
      }
      mtail->next = m;
      mtail = m;
    }
  }
  tok = skip(tok, "}");

  AttrInfo tail_attr = {false, 0};
  tok = parse_attributes(tok, &tail_attr);
  if (tail_attr.is_packed) rec->is_packed = true;
  if (tail_attr.align > rec->explicit_align) rec->explicit_align = tail_attr.align;

  rec->members = mhead.next;
  layout_record(rec);
  *rest = tok;
  return rec;
}

static Type *declspec(Token **rest, Token *tok, DeclSpecInfo *info) {
  enum {
    VOID_B = 1 << 0,
    BOOL_B = 1 << 2,
    CHAR_B = 1 << 4,
    SHORT_B = 1 << 6,
    INT_B = 1 << 8,
    LONG_B = 1 << 10,
    FLOAT_B = 1 << 12,
    DOUBLE_B = 1 << 14,
    OTHER_B = 1 << 16,
    SIGNED_B = 1 << 17,
    UNSIGNED_B = 1 << 18
  };

  Type *ty = ty_int;
  int counter = 0;
  AttrInfo attr = {false, 0};

  for (;;) {
    tok = parse_attributes(tok, &attr);
    if (!is_typename_tok(tok)) break;

    if (tok_eq(tok, "typedef") || tok_eq(tok, "static") || tok_eq(tok, "extern") ||
        tok_eq(tok, "inline") || tok_eq(tok, "__inline") || tok_eq(tok, "__inline__") ||
        tok_eq(tok, "auto") || tok_eq(tok, "register") || tok_eq(tok, "_Noreturn")) {
      if (info) {
        if (tok_eq(tok, "typedef")) info->is_typedef = true;
        else if (tok_eq(tok, "static")) info->is_static = true;
        else if (tok_eq(tok, "extern")) info->is_extern = true;
        else if (tok_eq(tok, "inline") || tok_eq(tok, "__inline") || tok_eq(tok, "__inline__"))
          info->is_inline = true;
      }
      tok = tok->next;
      continue;
    }

    if (tok_eq(tok, "const") || tok_eq(tok, "__const") || tok_eq(tok, "__const__")) {
      if (info) info->is_const = true;
      tok = tok->next;
      continue;
    }
    if (tok_eq(tok, "volatile") || tok_eq(tok, "__volatile") || tok_eq(tok, "__volatile__")) {
      if (info) info->is_volatile = true;
      tok = tok->next;
      continue;
    }
    if (tok_eq(tok, "restrict") || tok_eq(tok, "__restrict") || tok_eq(tok, "__restrict__") ||
        tok_eq(tok, "_Complex") || tok_eq(tok, "__complex__") || tok_eq(tok, "_Imaginary")) {
      tok = tok->next;
      continue;
    }

    Type *tdef = find_typedef(tok->str);
    if (tok_eq(tok, "struct") || tok_eq(tok, "union") || tok_eq(tok, "enum") || tdef) {
      if (counter != 0) break; /* identifier is the declarator name, not a second typedef! */
      if (tok_eq(tok, "struct") || tok_eq(tok, "union")) {
        ty = parse_record_spec(&tok, tok);
      } else if (tok_eq(tok, "enum")) {
        ty = parse_enum_spec(&tok, tok);
      } else {
        ty = tdef;
        tok = tok->next;
      }
      counter += OTHER_B;
      continue;
    }

    if (tok_eq(tok, "void")) counter += VOID_B;
    else if (tok_eq(tok, "_Bool")) counter += BOOL_B;
    else if (tok_eq(tok, "char")) counter += CHAR_B;
    else if (tok_eq(tok, "short")) counter += SHORT_B;
    else if (tok_eq(tok, "int")) counter += INT_B;
    else if (tok_eq(tok, "long")) counter += LONG_B;
    else if (tok_eq(tok, "float")) counter += FLOAT_B;
    else if (tok_eq(tok, "double")) counter += DOUBLE_B;
    else if (tok_eq(tok, "signed") || tok_eq(tok, "__signed") || tok_eq(tok, "__signed__"))
      counter |= SIGNED_B;
    else if (tok_eq(tok, "unsigned")) counter |= UNSIGNED_B;
    else break;

    switch (counter) {
      case VOID_B: ty = ty_void; break;
      case BOOL_B: ty = ty_bool; break;
      case CHAR_B: ty = ty_char; break;
      case SIGNED_B + CHAR_B: ty = ty_schar; break;
      case UNSIGNED_B + CHAR_B: ty = ty_uchar; break;
      case SHORT_B:
      case SHORT_B + INT_B:
      case SIGNED_B + SHORT_B:
      case SIGNED_B + SHORT_B + INT_B: ty = ty_short; break;
      case UNSIGNED_B + SHORT_B:
      case UNSIGNED_B + SHORT_B + INT_B: ty = ty_ushort; break;
      case INT_B:
      case SIGNED_B:
      case SIGNED_B + INT_B: ty = ty_int; break;
      case UNSIGNED_B:
      case UNSIGNED_B + INT_B: ty = ty_uint; break;
      case LONG_B:
      case LONG_B + INT_B:
      case LONG_B + LONG_B:
      case LONG_B + LONG_B + INT_B:
      case SIGNED_B + LONG_B:
      case SIGNED_B + LONG_B + INT_B:
      case SIGNED_B + LONG_B + LONG_B:
      case SIGNED_B + LONG_B + LONG_B + INT_B: ty = ty_long; break;
      case UNSIGNED_B + LONG_B:
      case UNSIGNED_B + LONG_B + INT_B:
      case UNSIGNED_B + LONG_B + LONG_B:
      case UNSIGNED_B + LONG_B + LONG_B + INT_B: ty = ty_ulong; break;
      case FLOAT_B: ty = ty_float; break;
      case DOUBLE_B:
      case LONG_B + DOUBLE_B: ty = ty_double; break;
      default: diag_error_tok(tok, "invalid type specifier combination");
    }
    tok = tok->next;
  }

  tok = parse_attributes(tok, &attr);
  if (info) {
    if (attr.is_packed) info->is_packed = true;
    if (attr.align > info->align) info->align = attr.align;
    if (info->is_volatile) ty = with_volatile(ty, true);
  }
  if (attr.align > 0) ty = with_align(ty, attr.align);
  *rest = tok;
  return ty;
}

/* =========================================================================
 * Declarators & Function/Array Suffixes
 * ========================================================================= */
static Type *parse_pointers(Token **rest, Token *tok, Type *ty) {
  for (;;) {
    tok = parse_attributes(tok, NULL);
    if (!consume(&tok, tok, "*")) break;
    bool is_vol = false;
    for (;;) {
      tok = parse_attributes(tok, NULL);
      if (tok_eq(tok, "const") || tok_eq(tok, "__const") || tok_eq(tok, "__const__") ||
          tok_eq(tok, "restrict") || tok_eq(tok, "__restrict") || tok_eq(tok, "__restrict__")) {
        tok = tok->next;
      } else if (tok_eq(tok, "volatile") || tok_eq(tok, "__volatile") ||
                 tok_eq(tok, "__volatile__")) {
        is_vol = true;
        tok = tok->next;
      } else {
        break;
      }
    }
    ty = pointer_to(ty);
    if (is_vol) ty = with_volatile(ty, true);
  }
  *rest = tok;
  return ty;
}

static Type *func_params_suffix(Token **rest, Token *tok, Type *ret_ty) {
  if (tok_eq(tok, "void") && tok_eq(tok->next, ")")) {
    *rest = tok->next->next;
    return func_type(ret_ty, NULL, false, true);
  }
  if (consume(rest, tok, ")")) {
    return func_type(ret_ty, NULL, false, false);
  }

  /* K&R identifier list: `int f(a, b)` where `a` is NOT a typename */
  if (tok->kind == TOK_IDENT && !is_typename_tok(tok)) {
    ParamType phead;
    memset(&phead, 0, sizeof(phead));
    ParamType *pt = &phead;
    while (!consume(&tok, tok, ")")) {
      if (pt != &phead) tok = skip(tok, ",");
      if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected parameter name");
      ParamType *p = (ParamType *)arena_alloc(sizeof(ParamType));
      p->name = tok->str;
      p->ty = ty_int;
      pt->next = p;
      pt = p;
      tok = tok->next;
    }
    *rest = tok;
    return func_type(ret_ty, phead.next, false, false);
  }

  ParamType phead;
  memset(&phead, 0, sizeof(phead));
  ParamType *pt = &phead;
  bool variadic = false;

  while (!consume(&tok, tok, ")")) {
    if (pt != &phead) tok = skip(tok, ",");
    if (consume(&tok, tok, "...")) {
      variadic = true;
      tok = skip(tok, ")");
      break;
    }
    DeclSpecInfo pspec;
    memset(&pspec, 0, sizeof(pspec));
    Type *pty = declspec(&tok, tok, &pspec);
    const char *pname = NULL;
    pty = declarator(&tok, tok, pty, &pname, NULL);
    if (pty->kind == TY_ARRAY) {
      pty = pointer_to(pty->base);
      if (pspec.is_volatile) pty = with_volatile(pty, true);
    } else if (pty->kind == TY_FUNC) {
      pty = pointer_to(pty);
    }
    ParamType *p = (ParamType *)arena_alloc(sizeof(ParamType));
    p->name = pname;
    p->ty = pty;
    pt->next = p;
    pt = p;
  }
  *rest = tok;
  return func_type(ret_ty, phead.next, variadic, true);
}

static Type *array_dimensions_suffix(Token **rest, Token *tok, Type *base_ty);

static Type *type_suffix(Token **rest, Token *tok, Type *ty, AttrInfo *out_attr) {
  tok = parse_attributes(tok, out_attr);
  if (consume(&tok, tok, "(")) {
    ty = func_params_suffix(&tok, tok, ty);
    tok = parse_attributes(tok, out_attr);
    *rest = tok;
    return ty;
  }
  if (consume(&tok, tok, "[")) {
    return array_dimensions_suffix(rest, tok, ty);
  }
  *rest = tok;
  return ty;
}

static Type *array_dimensions_suffix(Token **rest, Token *tok, Type *base_ty) {
  for (;;) {
    if (tok_eq(tok, "static") || tok_eq(tok, "const") || tok_eq(tok, "__const") ||
        tok_eq(tok, "volatile") || tok_eq(tok, "__volatile") || tok_eq(tok, "restrict") ||
        tok_eq(tok, "__restrict") || tok_eq(tok, "__restrict__")) {
      tok = tok->next;
    } else {
      break;
    }
  }
  if (consume(&tok, tok, "]")) {
    Type *elem = type_suffix(rest, tok, base_ty, NULL);
    return array_of(elem, -1);
  }
  if (consume(&tok, tok, "*")) {
    tok = skip(tok, "]");
    Type *elem = type_suffix(rest, tok, base_ty, NULL);
    return array_of(elem, -1);
  }
  int len = (int)parse_const_expr(&tok, tok);
  tok = skip(tok, "]");
  Type *elem = type_suffix(rest, tok, base_ty, NULL);
  return array_of(elem, len);
}

static Type *declarator(Token **rest, Token *tok, Type *ty, const char **out_name,
                        AttrInfo *out_attr) {
  ty = parse_pointers(&tok, tok, ty);
  tok = parse_attributes(tok, out_attr);

  if (consume(&tok, tok, "(")) {
    /* Could be `(declarator)` OR function suffix `(params)` of an abstract declarator */
    if (is_typename_tok(tok) || tok_eq(tok, ")")) {
      if (out_name) *out_name = NULL;
      return func_params_suffix(rest, tok, ty);
    }
    Token *inner_start = tok;
    Type dummy;
    memset(&dummy, 0, sizeof(dummy));
    declarator(&tok, inner_start, &dummy, NULL, NULL);
    tok = skip(tok, ")");
    ty = type_suffix(rest, tok, ty, out_attr);
    Token *unused = NULL;
    return declarator(&unused, inner_start, ty, out_name, out_attr);
  }

  if (tok->kind == TOK_IDENT) {
    if (out_name) *out_name = tok->str;
    tok = tok->next;
  } else {
    if (out_name) *out_name = NULL;
  }
  ty = type_suffix(&tok, tok, ty, out_attr);
  tok = check_no_asm_label(tok);
  tok = parse_attributes(tok, out_attr);
  *rest = tok;
  return ty;
}

static Type *abstract_declarator(Token **rest, Token *tok, Type *ty) {
  return declarator(rest, tok, ty, NULL, NULL);
}

static Type *typename_parse(Token **rest, Token *tok) {
  DeclSpecInfo info;
  memset(&info, 0, sizeof(info));
  Type *ty = declspec(&tok, tok, &info);
  return abstract_declarator(rest, tok, ty);
}

/* =========================================================================
 * Compile-Time Constant Expression & Relocation Address Evaluation
 * ========================================================================= */
static bool eval_addr_const(const AstNode *n, const char **out_sym, int64_t *out_addend);

static int64_t mask_to_type(uint64_t v, const Type *ty) {
  if (!ty) return (int64_t)v;
  if (ty->kind == TY_BOOL) return v != 0 ? 1 : 0;
  if (ty->size == 1) return ty->is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
  if (ty->size == 2) return ty->is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
  if (ty->size == 4) return ty->is_unsigned ? (int64_t)(uint32_t)v : (int64_t)(int32_t)v;
  return (int64_t)v;
}

static double eval_const_float(const AstNode *n) {
  if (!n) return 0.0;
  switch (n->kind) {
    case ND_NUM:
      if (ty_is_flonum(n->ty)) return n->fval;
      return n->ty->is_unsigned ? (double)n->ival : (double)(int64_t)n->ival;
    case ND_NEG: return -eval_const_float(n->lhs);
    case ND_CAST:
      if (ty_is_flonum(n->ty)) {
        double d = ty_is_flonum(n->lhs->ty)
                       ? eval_const_float(n->lhs)
                       : (n->lhs->ty->is_unsigned ? (double)(uint64_t)eval_const_int(n->lhs)
                                                  : (double)eval_const_int(n->lhs));
        return n->ty->kind == TY_FLOAT ? (double)(float)d : d;
      }
      return (double)eval_const_int(n);
    case ND_ADD: return eval_const_float(n->lhs) + eval_const_float(n->rhs);
    case ND_SUB: return eval_const_float(n->lhs) - eval_const_float(n->rhs);
    case ND_MUL: return eval_const_float(n->lhs) * eval_const_float(n->rhs);
    case ND_DIV: return eval_const_float(n->lhs) / eval_const_float(n->rhs);
    case ND_COND:
      return eval_const_int(n->cond) != 0 ? eval_const_float(n->then_br)
                                          : eval_const_float(n->else_br);
    case ND_COMMA: return eval_const_float(n->rhs);
    default:
      return n->ty && n->ty->is_unsigned ? (double)(uint64_t)eval_const_int(n)
                                         : (double)eval_const_int(n);
  }
}

static bool eval_lval_const(const AstNode *n, const char **out_sym, int64_t *out_addend) {
  if (!n) return false;
  if (n->kind == ND_VAR || n->kind == ND_STR) {
    if (n->obj && (!n->obj->is_local || n->obj->is_static)) {
      *out_sym = n->obj->name;
      *out_addend = 0;
      return true;
    }
    return false;
  }
  if (n->kind == ND_DEREF) return eval_addr_const(n->lhs, out_sym, out_addend);
  if (n->kind == ND_MEMBER) {
    if (!eval_lval_const(n->lhs, out_sym, out_addend)) return false;
    *out_addend += n->member_offset;
    return true;
  }
  if (n->kind == ND_COMMA && n->lhs && n->lhs->kind == ND_INIT_LOCAL && n->rhs &&
      n->rhs->kind == ND_VAR && n->rhs->obj && !n->rhs->obj->is_local) {
    *out_sym = n->rhs->obj->name;
    *out_addend = 0;
    return true;
  }
  return false;
}

static bool eval_addr_const(const AstNode *n, const char **out_sym, int64_t *out_addend) {
  if (!n) return false;
  if (n->kind == ND_CAST) {
    if (ty_is_ptr_like(n->ty) || n->ty->size == 8) return eval_addr_const(n->lhs, out_sym, out_addend);
    return false;
  }
  if (n->kind == ND_ADDR) return eval_lval_const(n->lhs, out_sym, out_addend);
  if (n->kind == ND_VAR || n->kind == ND_STR) {
    if (n->obj && (n->obj->ty->kind == TY_ARRAY || n->obj->ty->kind == TY_FUNC) &&
        (!n->obj->is_local || n->obj->is_static)) {
      *out_sym = n->obj->name;
      *out_addend = 0;
      return true;
    }
    return false;
  }
  if (n->kind == ND_ADD) {
    if (eval_addr_const(n->lhs, out_sym, out_addend)) {
      int stride = (n->ty && n->ty->base && n->ty->base->size > 0) ? n->ty->base->size : 1;
      *out_addend += eval_const_int(n->rhs) * stride;
      return true;
    }
    if (eval_addr_const(n->rhs, out_sym, out_addend)) {
      int stride = (n->ty && n->ty->base && n->ty->base->size > 0) ? n->ty->base->size : 1;
      *out_addend += eval_const_int(n->lhs) * stride;
      return true;
    }
  }
  if (n->kind == ND_SUB) {
    if (eval_addr_const(n->lhs, out_sym, out_addend)) {
      int stride = (n->ty && n->ty->base && n->ty->base->size > 0) ? n->ty->base->size : 1;
      *out_addend -= eval_const_int(n->rhs) * stride;
      return true;
    }
  }
  return false;
}

static int64_t eval_const_int(const AstNode *n) {
  if (!n) return 0;
  if (ty_is_flonum(n->ty) && n->kind != ND_EQ && n->kind != ND_NE && n->kind != ND_LT &&
      n->kind != ND_LE && n->kind != ND_LOGNOT && n->kind != ND_LOGAND && n->kind != ND_LOGOR) {
    return (int64_t)eval_const_float(n);
  }
  switch (n->kind) {
    case ND_NUM: return (int64_t)n->ival;
    case ND_NEG: return mask_to_type((uint64_t)(-eval_const_int(n->lhs)), n->ty);
    case ND_BITNOT: return mask_to_type(~(uint64_t)eval_const_int(n->lhs), n->ty);
    case ND_LOGNOT:
      if (ty_is_flonum(n->lhs->ty)) return eval_const_float(n->lhs) == 0.0 ? 1 : 0;
      return eval_const_int(n->lhs) == 0 ? 1 : 0;
    case ND_CAST:
      if (ty_is_flonum(n->lhs->ty)) {
        double d = eval_const_float(n->lhs);
        if (n->ty->is_unsigned && n->ty->size == 8) return (int64_t)(uint64_t)d;
        return mask_to_type((uint64_t)(int64_t)d, n->ty);
      }
      return mask_to_type((uint64_t)eval_const_int(n->lhs), n->ty);
    case ND_ADD:
      return mask_to_type((uint64_t)eval_const_int(n->lhs) + (uint64_t)eval_const_int(n->rhs),
                          n->ty);
    case ND_SUB: {
      const char *s1 = NULL, *s2 = NULL;
      int64_t a1 = 0, a2 = 0;
      if (eval_addr_const(n->lhs, &s1, &a1) && eval_addr_const(n->rhs, &s2, &a2) &&
          strcmp(s1, s2) == 0) {
        return a1 - a2;
      }
      return mask_to_type((uint64_t)eval_const_int(n->lhs) - (uint64_t)eval_const_int(n->rhs),
                          n->ty);
    }
    case ND_PTR_DIFF: {
      const char *s1 = NULL, *s2 = NULL;
      int64_t a1 = 0, a2 = 0;
      int elem_sz = (n->lhs->ty && n->lhs->ty->base && n->lhs->ty->base->size > 0)
                        ? n->lhs->ty->base->size
                        : 1;
      if (eval_addr_const(n->lhs, &s1, &a1) && eval_addr_const(n->rhs, &s2, &a2) &&
          strcmp(s1, s2) == 0) {
        return (a1 - a2) / elem_sz;
      }
      return (eval_const_int(n->lhs) - eval_const_int(n->rhs)) / elem_sz;
    }
    case ND_MUL:
      return mask_to_type((uint64_t)eval_const_int(n->lhs) * (uint64_t)eval_const_int(n->rhs),
                          n->ty);
    case ND_DIV: {
      int64_t b = eval_const_int(n->rhs);
      if (b == 0) return 0;
      int64_t a = eval_const_int(n->lhs);
      if (n->ty->is_unsigned) {
        if (n->ty->size == 4) return (int64_t)((uint32_t)a / (uint32_t)b);
        return (int64_t)((uint64_t)a / (uint64_t)b);
      }
      return mask_to_type((uint64_t)(a / b), n->ty);
    }
    case ND_MOD: {
      int64_t b = eval_const_int(n->rhs);
      if (b == 0) return 0;
      int64_t a = eval_const_int(n->lhs);
      if (n->ty->is_unsigned) {
        if (n->ty->size == 4) return (int64_t)((uint32_t)a % (uint32_t)b);
        return (int64_t)((uint64_t)a % (uint64_t)b);
      }
      return mask_to_type((uint64_t)(a % b), n->ty);
    }
    case ND_BITAND: return eval_const_int(n->lhs) & eval_const_int(n->rhs);
    case ND_BITOR: return eval_const_int(n->lhs) | eval_const_int(n->rhs);
    case ND_BITXOR: return eval_const_int(n->lhs) ^ eval_const_int(n->rhs);
    case ND_SHL:
      return mask_to_type((uint64_t)eval_const_int(n->lhs) << (eval_const_int(n->rhs) & 63), n->ty);
    case ND_SHR: {
      int sh = (int)(eval_const_int(n->rhs) & 63);
      int64_t a = eval_const_int(n->lhs);
      if (n->ty->is_unsigned) {
        uint64_t ua = n->ty->size == 4 ? (uint64_t)(uint32_t)a : (uint64_t)a;
        return (int64_t)(ua >> sh);
      }
      return a >> sh;
    }
    case ND_EQ:
      if (ty_is_flonum(n->lhs->ty)) return eval_const_float(n->lhs) == eval_const_float(n->rhs);
      return eval_const_int(n->lhs) == eval_const_int(n->rhs);
    case ND_NE:
      if (ty_is_flonum(n->lhs->ty)) return eval_const_float(n->lhs) != eval_const_float(n->rhs);
      return eval_const_int(n->lhs) != eval_const_int(n->rhs);
    case ND_LT:
      if (ty_is_flonum(n->lhs->ty)) return eval_const_float(n->lhs) < eval_const_float(n->rhs);
      if (n->lhs->ty->is_unsigned)
        return (uint64_t)eval_const_int(n->lhs) < (uint64_t)eval_const_int(n->rhs);
      return eval_const_int(n->lhs) < eval_const_int(n->rhs);
    case ND_LE:
      if (ty_is_flonum(n->lhs->ty)) return eval_const_float(n->lhs) <= eval_const_float(n->rhs);
      if (n->lhs->ty->is_unsigned)
        return (uint64_t)eval_const_int(n->lhs) <= (uint64_t)eval_const_int(n->rhs);
      return eval_const_int(n->lhs) <= eval_const_int(n->rhs);
    case ND_LOGAND:
      return eval_const_int(n->lhs) != 0 && eval_const_int(n->rhs) != 0;
    case ND_LOGOR:
      return eval_const_int(n->lhs) != 0 || eval_const_int(n->rhs) != 0;
    case ND_COND:
      return eval_const_int(n->cond) != 0 ? eval_const_int(n->then_br) : eval_const_int(n->else_br);
    case ND_COMMA: return eval_const_int(n->rhs);
    case ND_DEREF: {
      /* Support `"abc"[1]` in constant expressions */
      const char *sym = NULL;
      int64_t off = 0;
      if (eval_addr_const(n->lhs, &sym, &off)) {
        for (AstObj *g = g_globals_head; g; g = g->next) {
          if (g->is_string_lit && strcmp(g->name, sym) == 0 && off >= 0 && off < g->ty->size) {
            return (int8_t)g->init_buf[off];
          }
        }
      }
      return 0;
    }
    default: return 0;
  }
}

static int64_t parse_const_expr(Token **rest, Token *tok) {
  AstNode *n = parse_cond(rest, tok);
  return eval_const_int(n);
}

/* =========================================================================
 * Expression Parser (with On-the-Fly C99 Type Checking & Conversions)
 * ========================================================================= */
static AstNode *build_add(AstNode *lhs, AstNode *rhs, const Token *tok) {
  lhs = decay_expr(lhs);
  rhs = decay_expr(rhs);
  if (ty_is_numeric(lhs->ty) && ty_is_numeric(rhs->ty)) {
    Type *ct = usual_arith_conv(lhs->ty, rhs->ty);
    return new_binary(ND_ADD, new_cast(lhs, ct, tok), new_cast(rhs, ct, tok), ct, tok);
  }
  if (ty_is_ptr_like(lhs->ty) && ty_is_integer(rhs->ty)) {
    return new_binary(ND_ADD, lhs, new_cast(rhs, ty_long, tok), lhs->ty, tok);
  }
  if (ty_is_integer(lhs->ty) && ty_is_ptr_like(rhs->ty)) {
    return new_binary(ND_ADD, rhs, new_cast(lhs, ty_long, tok), rhs->ty, tok);
  }
  diag_error_tok(tok, "invalid operands to '+'");
  return NULL;
}

static AstNode *build_sub(AstNode *lhs, AstNode *rhs, const Token *tok) {
  lhs = decay_expr(lhs);
  rhs = decay_expr(rhs);
  if (ty_is_numeric(lhs->ty) && ty_is_numeric(rhs->ty)) {
    Type *ct = usual_arith_conv(lhs->ty, rhs->ty);
    return new_binary(ND_SUB, new_cast(lhs, ct, tok), new_cast(rhs, ct, tok), ct, tok);
  }
  if (ty_is_ptr_like(lhs->ty) && ty_is_integer(rhs->ty)) {
    return new_binary(ND_SUB, lhs, new_cast(rhs, ty_long, tok), lhs->ty, tok);
  }
  if (ty_is_ptr_like(lhs->ty) && ty_is_ptr_like(rhs->ty)) {
    return new_binary(ND_PTR_DIFF, lhs, rhs, ty_long, tok);
  }
  diag_error_tok(tok, "invalid operands to '-'");
  return NULL;
}

static const char *lookup_builtin_libc_alias(const char *name) {
  static const char *const tab[][2] = {
      {"__builtin_abort", "abort"},     {"__builtin_exit", "exit"},
      {"__builtin_memset", "memset"},   {"__builtin_memcpy", "memcpy"},
      {"__builtin_memmove", "memmove"}, {"__builtin_memcmp", "memcmp"},
      {"__builtin_strlen", "strlen"},   {"__builtin_strcpy", "strcpy"},
      {"__builtin_strcmp", "strcmp"},   {"__builtin_strncmp", "strncmp"},
      {"__builtin_printf", "printf"},   {"__builtin_malloc", "malloc"},
      {"__builtin_free", "free"},       {"__builtin_puts", "puts"},
      {"__builtin_putchar", "putchar"}, {"__builtin_abs", "abs"},
      {"__builtin_labs", "labs"},       {"__builtin_sprintf", "sprintf"},
      {"__builtin_snprintf", "snprintf"},{"__builtin_trap", "abort"},
      {"__builtin_strchr", "strchr"},   {"__builtin_fabs", "fabs"},
      {"__builtin_fabsf", "fabsf"}};
  for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); ++i) {
    if (strcmp(name, tab[i][0]) == 0) return str_intern(tab[i][1]);
  }
  return NULL;
}

static bool match_pure_builtin(const char *name, BuiltinId *out_id, Type **out_ret) {
  if (strcmp(name, "__builtin_ctz") == 0) { *out_id = BI_CTZ32; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_ctzl") == 0 || strcmp(name, "__builtin_ctzll") == 0) {
    *out_id = BI_CTZ64; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_clz") == 0) { *out_id = BI_CLZ32; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_clzl") == 0 || strcmp(name, "__builtin_clzll") == 0) {
    *out_id = BI_CLZ64; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_popcount") == 0) {
    *out_id = BI_POPCNT32; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_popcountl") == 0 || strcmp(name, "__builtin_popcountll") == 0) {
    *out_id = BI_POPCNT64; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_parity") == 0) {
    *out_id = BI_PARITY32; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_parityl") == 0 || strcmp(name, "__builtin_parityll") == 0) {
    *out_id = BI_PARITY64; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_ffs") == 0) { *out_id = BI_FFS32; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_ffsl") == 0 || strcmp(name, "__builtin_ffsll") == 0) {
    *out_id = BI_FFS64; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_bswap16") == 0) {
    *out_id = BI_BSWAP16; *out_ret = ty_ushort; return true;
  }
  if (strcmp(name, "__builtin_bswap32") == 0) {
    *out_id = BI_BSWAP32; *out_ret = ty_uint; return true;
  }
  if (strcmp(name, "__builtin_bswap64") == 0) {
    *out_id = BI_BSWAP64; *out_ret = ty_ulong; return true;
  }
  if (strcmp(name, "__builtin_copysign") == 0 || strcmp(name, "__builtin_copysignl") == 0) {
    *out_id = BI_COPYSIGN64; *out_ret = ty_double; return true;
  }
  if (strcmp(name, "__builtin_copysignf") == 0) {
    *out_id = BI_COPYSIGN32; *out_ret = ty_float; return true;
  }
  if (strcmp(name, "__builtin_isinf") == 0) { *out_id = BI_ISINF; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_isinf_sign") == 0) {
    *out_id = BI_ISINF_SIGN; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_isfinite") == 0) {
    *out_id = BI_ISFINITE; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_isnan") == 0) { *out_id = BI_ISNAN; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_prefetch") == 0) { *out_id = BI_PREFETCH; *out_ret = ty_void; return true; }
  if (strcmp(name, "__builtin_isunordered") == 0) {
    *out_id = BI_ISUNORDERED; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_isless") == 0) { *out_id = BI_ISLESS; *out_ret = ty_int; return true; }
  if (strcmp(name, "__builtin_islessequal") == 0) {
    *out_id = BI_ISLESSEQUAL; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_isgreater") == 0) {
    *out_id = BI_ISGREATER; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_isgreaterequal") == 0) {
    *out_id = BI_ISGREATEREQUAL; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_islessgreater") == 0) {
    *out_id = BI_ISLESSGREATER; *out_ret = ty_int; return true;
  }
  if (strcmp(name, "__builtin_signbit") == 0 || strcmp(name, "__builtin_signbitf") == 0 ||
      strcmp(name, "__builtin_signbitl") == 0) {
    *out_id = BI_SIGNBIT; *out_ret = ty_int; return true;
  }
  return false;
}

static AstNode *parse_arg_list(Token **rest, Token *tok, const ParamType *proto_params,
                               bool has_proto, bool is_variadic) {
  AstNode head;
  head.next = NULL;
  AstNode *cur = &head;
  const ParamType *pp = proto_params;

  while (!consume(&tok, tok, ")")) {
    if (cur != &head) tok = skip(tok, ",");
    AstNode *arg = parse_assign(&tok, tok);
    if (ty_is_struct_like(arg->ty)) {
      /* Struct passed by value: keep undecayed */
    } else {
      arg = decay_expr(arg);
      if (has_proto && pp) {
        arg = new_cast(arg, pp->ty, arg->tok);
      } else if (!has_proto || (is_variadic && !pp)) {
        /* Default argument promotions */
        if (arg->ty->kind == TY_FLOAT) arg = new_cast(arg, ty_double, arg->tok);
        else if (ty_is_integer(arg->ty)) arg = new_cast(arg, int_promote(arg->ty), arg->tok);
      }
    }
    if (pp) pp = pp->next;
    cur->next = arg;
    cur = arg;
  }
  *rest = tok;
  return head.next;
}

static AstNode *parse_funcall(Token **rest, Token *tok, AstNode *callee) {
  const Token *call_tok = tok;

  /* Direct identifier call (including compiler builtins!) */
  if (callee->kind == ND_VAR && callee->obj && callee->obj->is_function) {
    const char *fn_name = callee->obj->name;
    Type *fty = callee->obj->ty;
    AstNode *n = new_node(ND_CALL, call_tok);
    n->callee_name = fn_name;
    n->func_ty = fty;
    n->ty = fty->return_ty;
    n->args = parse_arg_list(rest, tok, fty->params, fty->has_proto, fty->is_variadic);
    return n;
  }

  /* Indirect call through function pointer or function expression */
  AstNode *fp = decay_expr(callee);
  Type *fty = (fp->ty->kind == TY_PTR && fp->ty->base && fp->ty->base->kind == TY_FUNC)
                  ? fp->ty->base
                  : (fp->ty->kind == TY_FUNC ? fp->ty : func_type(ty_int, NULL, false, false));
  AstNode *n = new_node(ND_CALL, call_tok);
  n->lhs = fp;
  n->func_ty = fty;
  n->ty = fty->return_ty;
  n->args = parse_arg_list(rest, tok, fty->params, fty->has_proto, fty->is_variadic);
  return n;
}

static AstNode *struct_member_node(AstNode *lhs, const Token *mem_tok) {
  if (!lhs || !ty_is_struct_like(lhs->ty)) {
    diag_error_tok(mem_tok, "member access '%s' on non-struct/union type", mem_tok->str);
  }
  int extra_off = 0;
  Member *m = find_member(lhs->ty, mem_tok->str, &extra_off);
  if (!m) diag_error_tok(mem_tok, "no such member '%s'", mem_tok->str);
  AstNode *n = new_node(ND_MEMBER, mem_tok);
  n->lhs = lhs;
  n->ty = lhs->ty->is_volatile ? with_volatile(m->ty, true) : m->ty;
  n->member_offset = extra_off + m->offset;
  n->bit_width = m->bit_width > 0 ? m->bit_width : 0;
  n->bit_offset = m->bit_offset;
  return n;
}

static AstNode *parse_primary(Token **rest, Token *tok) {
  tok = skip_ext(tok);

  if (consume(&tok, tok, "(")) {
    AstNode *n = parse_expr(&tok, tok);
    *rest = skip(tok, ")");
    return n;
  }

  if (tok->kind == TOK_IDENT &&
      (tok_eq(tok, "sizeof") || tok_eq(tok, "_Alignof") || tok_eq(tok, "__alignof__") ||
       tok_eq(tok, "__alignof"))) {
    bool is_align = !tok_eq(tok, "sizeof");
    const Token *op_tok = tok;
    tok = tok->next;
    if (tok_eq(tok, "(") && is_typename_tok(tok->next)) {
      tok = tok->next;
      Type *ty = typename_parse(&tok, tok);
      tok = skip(tok, ")");
      /* Note: `(Type){ ... }` compound literal right after `sizeof`! */
      if (!is_align && tok_eq(tok, "{")) {
        /* Handle `sizeof((Type){...})`: complete array length if incomplete! */
        const char *tmp_nm = str_intern(arena_fmt(".Lszcl.%d", g_anon_id++));
        if (g_cur_fn) {
          AstObj *lv = new_local_var(NULL, ty);
          InitWrite *ws = NULL;
          bool z = false;
          parse_local_initializer(&tok, tok, lv, &ws, &z);
          ty = lv->ty;
        } else {
          AstObj *gv = new_global_var(tmp_nm, ty, true, false);
          parse_global_initializer(&tok, tok, gv);
          ty = gv->ty;
        }
      }
      *rest = tok;
      return new_num_int(is_align ? ty->align : ty->size, ty_ulong, op_tok);
    }
    if (is_align) diag_error_tok(op_tok, "expected '(type)' after _Alignof");
    AstNode *sub = parse_unary(rest, tok);
    return new_num_int(sub->ty->size, ty_ulong, op_tok);
  }

  if (tok->kind == TOK_IDENT && tok_eq(tok, "__builtin_offsetof")) {
    const Token *op_tok = tok;
    tok = skip(tok->next, "(");
    Type *ty = typename_parse(&tok, tok);
    tok = skip(tok, ",");
    int total_off = 0;
    for (;;) {
      if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected field name in offsetof");
      int extra = 0;
      Member *m = find_member(ty, tok->str, &extra);
      if (!m) diag_error_tok(tok, "no member '%s' in offsetof", tok->str);
      total_off += extra + m->offset;
      ty = m->ty;
      tok = tok->next;
      while (consume(&tok, tok, "[")) {
        int64_t idx = parse_const_expr(&tok, tok);
        tok = skip(tok, "]");
        if (ty->kind == TY_ARRAY) {
          total_off += (int)(idx * ty->base->size);
          ty = ty->base;
        }
      }
      if (!consume(&tok, tok, ".")) break;
    }
    *rest = skip(tok, ")");
    return new_num_int(total_off, ty_ulong, op_tok);
  }

  if (tok->kind == TOK_IDENT) {
    /* Special builtins that take special syntax or compile-time evaluation */
    if (tok_eq(tok->next, "(")) {
      const char *nm = tok->str;
      const Token *btok = tok;
      if (strcmp(nm, "__cc98_is_float") == 0) {
        tok = skip(tok->next, "(");
        AstNode *e = parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        return new_num_int(ty_is_flonum(e->ty) ? 1 : 0, ty_int, btok);
      }
      if (strcmp(nm, "__builtin_constant_p") == 0) {
        tok = skip(tok->next, "(");
        parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        return new_num_int(0, ty_int, btok);
      }
      if (strcmp(nm, "__builtin_expect") == 0) {
        tok = skip(tok->next, "(");
        AstNode *val = parse_assign(&tok, tok);
        tok = skip(tok, ",");
        AstNode *exp_e = parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        /* Evaluate side effects of second arg if needed, then yield val */
        return new_binary(ND_COMMA, exp_e, val, val->ty, btok);
      }
      if (strcmp(nm, "__builtin_unreachable") == 0) {
        tok = skip(tok->next, "(");
        *rest = skip(tok, ")");
        return new_num_int(0, ty_void, btok);
      }
      if (strcmp(nm, "__builtin_inf") == 0 || strcmp(nm, "__builtin_infl") == 0 ||
          strcmp(nm, "__builtin_huge_val") == 0 || strcmp(nm, "__builtin_huge_vall") == 0 ||
          strcmp(nm, "__builtin_inff") == 0 || strcmp(nm, "__builtin_huge_valf") == 0) {
        bool is_f32 = (strcmp(nm, "__builtin_inff") == 0 || strcmp(nm, "__builtin_huge_valf") == 0);
        tok = skip(tok->next, "(");
        *rest = skip(tok, ")");
        AstNode *n = new_node(ND_NUM, btok);
        uint64_t u = 0x7ff0000000000000ULL;
        memcpy(&n->fval, &u, 8);
        n->ty = is_f32 ? ty_float : ty_double;
        return n;
      }
      if (strcmp(nm, "__builtin_nan") == 0 || strcmp(nm, "__builtin_nanl") == 0 ||
          strcmp(nm, "__builtin_nanf") == 0) {
        bool is_f32 = (strcmp(nm, "__builtin_nanf") == 0);
        tok = skip(tok->next, "(");
        if (!tok_eq(tok, ")")) parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        AstNode *n = new_node(ND_NUM, btok);
        uint64_t u = 0x7ff8000000000000ULL;
        memcpy(&n->fval, &u, 8);
        n->ty = is_f32 ? ty_float : ty_double;
        return n;
      }
      if (strcmp(nm, "__builtin_va_start") == 0) {
        tok = skip(tok->next, "(");
        AstNode *ap = decay_expr(parse_assign(&tok, tok));
        if (consume(&tok, tok, ",")) parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        return new_unary(ND_VA_START, ap, ty_void, btok);
      }
      if (strcmp(nm, "__cc98_va_arg") == 0) {
        tok = skip(tok->next, "(");
        AstNode *ap = decay_expr(parse_assign(&tok, tok));
        tok = skip(tok, ",");
        AstNode *sz = parse_assign(&tok, tok);
        tok = skip(tok, ",");
        AstNode *isf = parse_assign(&tok, tok);
        *rest = skip(tok, ")");
        AstNode *n = new_node(ND_VA_ARG, btok);
        n->lhs = ap;
        n->rhs = sz;
        n->cond = isf;
        n->ty = pointer_to(ty_void);
        return n;
      }
      if (strcmp(nm, "alloca") == 0 || strcmp(nm, "__builtin_alloca") == 0) {
        tok = skip(tok->next, "(");
        AstNode *sz = new_cast(parse_assign(&tok, tok), ty_ulong, btok);
        *rest = skip(tok, ")");
        return new_unary(ND_ALLOCA, sz, pointer_to(ty_void), btok);
      }
      BuiltinId bid = (BuiltinId)0;
      Type *bret = NULL;
      if (match_pure_builtin(nm, &bid, &bret)) {
        tok = skip(tok->next, "(");
        AstNode *n = new_node(ND_BUILTIN, btok);
        n->builtin_id = bid;
        n->ty = bret;
        n->args = parse_arg_list(rest, tok, NULL, false, false);
        return n;
      }
      const char *alias = lookup_builtin_libc_alias(nm);
      if (alias) {
        tok = skip(tok->next, "(");
        VarEntry *ave = find_var(alias);
        Type *fty = (ave && ave->var && ave->var->ty->kind == TY_FUNC)
                        ? ave->var->ty
                        : func_type((strcmp(alias, "malloc") == 0 || strcmp(alias, "memcpy") == 0 ||
                                     strcmp(alias, "memmove") == 0 || strcmp(alias, "memset") == 0 ||
                                     strcmp(alias, "strcpy") == 0 || strcmp(alias, "strchr") == 0)
                                        ? pointer_to(ty_void)
                                        : ((strcmp(alias, "strlen") == 0 || strcmp(alias, "labs") == 0)
                                               ? ty_long
                                               : (strcmp(alias, "fabs") == 0
                                                      ? ty_double
                                                      : (strcmp(alias, "fabsf") == 0 ? ty_float
                                                                                     : ty_int))),
                                    NULL, false, false);
        AstNode *n = new_node(ND_CALL, btok);
        n->callee_name = alias;
        n->func_ty = fty;
        n->ty = fty->return_ty;
        n->args = parse_arg_list(rest, tok, fty->params, fty->has_proto, fty->is_variadic);
        return n;
      }
    }

    /* __func__ / __FUNCTION__ / __PRETTY_FUNCTION__ */
    if (tok_eq(tok, "__func__") || tok_eq(tok, "__FUNCTION__") ||
        tok_eq(tok, "__PRETTY_FUNCTION__")) {
      const char *fnm = g_cur_fn ? g_cur_fn->name : "";
      AstObj *so = new_string_literal_obj(fnm, (int)strlen(fnm) + 1);
      AstNode *n = new_node(ND_STR, tok);
      n->obj = so;
      n->ty = so->ty;
      *rest = tok->next;
      return n;
    }

    VarEntry *ve = find_var(tok->str);
    if (ve && ve->is_enum) {
      *rest = tok->next;
      return new_num_int(ve->enum_val, ty_int, tok);
    }
    if (!ve || !ve->var) {
      if (tok_eq(tok, "__CHAR_BIT__")) {
        *rest = tok->next;
        return new_num_int(8, ty_int, tok);
      }
      /* Implicit C89 function declaration if immediately called: `foo(...)` */
      if (tok_eq(tok->next, "(")) {
        AstObj *fn = (AstObj *)strmap_get(&g_func_decls, tok->str);
        if (!fn) {
          fn = (AstObj *)arena_alloc(sizeof(AstObj));
          fn->name = tok->str;
          fn->ty = func_type(ty_int, NULL, false, false);
          fn->is_function = true;
          strmap_put(&g_func_decls, tok->str, fn);
        }
        AstNode *vn = new_node(ND_VAR, tok);
        vn->obj = fn;
        vn->ty = fn->ty;
        *rest = tok->next;
        return vn;
      }
      diag_error_tok(tok, "undefined identifier '%s'", tok->str);
    }
    AstNode *vn = new_node(ND_VAR, tok);
    vn->obj = ve->var;
    vn->ty = ve->var->ty;
    *rest = tok->next;
    return vn;
  }

  if (tok->kind == TOK_STR) {
    AstObj *so = new_string_literal_obj(tok->str_bytes, tok->str_len);
    AstNode *n = new_node(ND_STR, tok);
    n->obj = so;
    n->ty = so->ty;
    *rest = tok->next;
    return n;
  }

  if (tok->kind == TOK_NUM || tok->kind == TOK_CHAR) {
    AstNode *n = new_node(ND_NUM, tok);
    if (tok->is_float) {
      n->fval = tok->fval;
      n->ty = tok->is_float32 ? ty_float : ty_double;
    } else {
      n->ival = tok->ival;
      if (tok->int_rank >= 1) n->ty = tok->is_unsigned ? ty_ulong : ty_long;
      else n->ty = tok->is_unsigned ? ty_uint : ty_int;
    }
    *rest = tok->next;
    return n;
  }

  diag_error_tok(tok, "expected expression, got '%s'", tok ? tok->str : "EOF");
  return NULL;
}

static AstNode *parse_postfix_tail(Token **rest, Token *tok, AstNode *node) {
  for (;;) {
    if (consume(&tok, tok, "(")) {
      node = parse_funcall(&tok, tok, node);
      continue;
    }
    if (consume(&tok, tok, "[")) {
      const Token *btok = tok;
      AstNode *idx = parse_expr(&tok, tok);
      tok = skip(tok, "]");
      AstNode *addr = build_add(node, idx, btok);
      node = new_unary(ND_DEREF, addr, addr->ty->base, btok);
      continue;
    }
    if (consume(&tok, tok, ".")) {
      if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected member name after '.'");
      node = struct_member_node(node, tok);
      tok = tok->next;
      continue;
    }
    if (consume(&tok, tok, "->")) {
      if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected member name after '->'");
      AstNode *p = decay_expr(node);
      if (!ty_is_ptr_like(p->ty)) diag_error_tok(tok, "'->' on non-pointer");
      AstNode *deref = new_unary(ND_DEREF, p, p->ty->base, tok);
      node = struct_member_node(deref, tok);
      tok = tok->next;
      continue;
    }
    if (tok_eq(tok, "++") || tok_eq(tok, "--")) {
      int delta = tok_eq(tok, "++") ? 1 : -1;
      AstNode *n = new_unary(ND_POST_INCDEC, node, node->ty, tok);
      n->ival = (uint64_t)(int64_t)delta;
      node = n;
      tok = tok->next;
      continue;
    }
    break;
  }
  *rest = tok;
  return node;
}

static AstNode *parse_postfix(Token **rest, Token *tok) {
  tok = skip_ext(tok);
  /* C99 Compound Literal: `(Type){ init... }` */
  if (tok_eq(tok, "(") && is_typename_tok(tok->next)) {
    Token *start = tok;
    Type *ty = typename_parse(&tok, tok->next);
    tok = skip(tok, ")");
    if (tok_eq(tok, "{")) {
      const char *cl_name = str_intern(arena_fmt(".Lcl.%d", g_anon_id++));
      AstNode *res = NULL;
      if (!g_cur_fn) {
        AstObj *gv = new_global_var(cl_name, ty, true, false);
        parse_global_initializer(&tok, tok, gv);
        res = new_node(ND_VAR, start);
        res->obj = gv;
        res->ty = gv->ty;
      } else {
        AstObj *lv = new_local_var(NULL, ty);
        InitWrite *ws = NULL;
        bool z = false;
        parse_local_initializer(&tok, tok, lv, &ws, &z);
        AstNode *init_n = new_node(ND_INIT_LOCAL, start);
        init_n->obj = lv;
        init_n->init_writes = ws;
        init_n->zero_first = z;
        init_n->ty = ty_void;
        AstNode *var_n = new_node(ND_VAR, start);
        var_n->obj = lv;
        var_n->ty = lv->ty;
        res = new_binary(ND_COMMA, init_n, var_n, lv->ty, start);
      }
      return parse_postfix_tail(rest, tok, res);
    }
    /* Not a compound literal -> rollback and let parse_cast_expr handle `(Type)expr` */
    tok = start;
  }

  AstNode *node = parse_primary(&tok, tok);
  return parse_postfix_tail(rest, tok, node);
}

static AstNode *parse_unary(Token **rest, Token *tok) {
  tok = skip_ext(tok);
  if (consume(&tok, tok, "+")) {
    AstNode *e = decay_expr(parse_cast_expr(rest, tok));
    if (ty_is_integer(e->ty)) e = new_cast(e, int_promote(e->ty), e->tok);
    return e;
  }
  if (consume(&tok, tok, "-")) {
    const Token *ot = tok;
    AstNode *e = decay_expr(parse_cast_expr(rest, tok));
    if (e->kind == ND_MEMBER && e->bit_width > 0)
      e = new_cast(e, promote_bitfield(e->ty, e->bit_width), ot);
    else if (ty_is_integer(e->ty))
      e = new_cast(e, int_promote(e->ty), ot);
    return new_unary(ND_NEG, e, e->ty, ot);
  }
  if (consume(&tok, tok, "~")) {
    const Token *ot = tok;
    AstNode *e = decay_expr(parse_cast_expr(rest, tok));
    Type *pt = (e->kind == ND_MEMBER && e->bit_width > 0) ? promote_bitfield(e->ty, e->bit_width)
                                                          : int_promote(e->ty);
    e = new_cast(e, pt, ot);
    return new_unary(ND_BITNOT, e, pt, ot);
  }
  if (consume(&tok, tok, "!")) {
    const Token *ot = tok;
    AstNode *e = decay_expr(parse_cast_expr(rest, tok));
    return new_unary(ND_LOGNOT, e, ty_int, ot);
  }
  if (consume(&tok, tok, "&")) {
    const Token *ot = tok;
    AstNode *e = parse_cast_expr(rest, tok);
    if (e->kind == ND_DEREF) return e->lhs;
    if (e->ty->kind == TY_FUNC) return new_unary(ND_ADDR, e, pointer_to(e->ty), ot);
    return new_unary(ND_ADDR, e, pointer_to(e->ty), ot);
  }
  if (consume(&tok, tok, "*")) {
    const Token *ot = tok;
    AstNode *e = decay_expr(parse_cast_expr(rest, tok));
    if (!ty_is_ptr_like(e->ty)) diag_error_tok(ot, "dereference of non-pointer");
    if (e->ty->base->kind == TY_FUNC) return e;
    return new_unary(ND_DEREF, e, e->ty->base, ot);
  }
  if (tok_eq(tok, "++") || tok_eq(tok, "--")) {
    const Token *ot = tok;
    NodeKind ok = tok_eq(tok, "++") ? ND_ADD : ND_SUB;
    AstNode *lhs = parse_unary(rest, tok->next);
    AstNode *n = new_node(ND_OP_ASSIGN, ot);
    n->op_kind = ok;
    n->lhs = lhs;
    n->rhs = new_num_int(1, ty_int, ot);
    n->ty = lhs->ty;
    return n;
  }
  return parse_postfix(rest, tok);
}

static AstNode *parse_cast_expr(Token **rest, Token *tok) {
  tok = skip_ext(tok);
  if (tok_eq(tok, "(") && is_typename_tok(tok->next)) {
    Token *start = tok;
    Type *ty = typename_parse(&tok, tok->next);
    tok = skip(tok, ")");
    if (tok_eq(tok, "{")) {
      /* Compound literal! Delegate to parse_postfix */
      return parse_unary(rest, start);
    }
    AstNode *sub = parse_cast_expr(rest, tok);
    return new_cast(sub, ty, start);
  }
  return parse_unary(rest, tok);
}

static AstNode *promote_val(AstNode *e) {
  e = decay_expr(e);
  if (e->kind == ND_MEMBER && e->bit_width > 0) {
    return new_cast(e, promote_bitfield(e->ty, e->bit_width), e->tok);
  }
  return e;
}

static AstNode *parse_mul(Token **rest, Token *tok) {
  AstNode *node = parse_cast_expr(&tok, tok);
  for (;;) {
    const Token *ot = tok;
    if (consume(&tok, tok, "*") || consume(&tok, tok, "/") || consume(&tok, tok, "%")) {
      NodeKind k = tok_eq(ot, "*") ? ND_MUL : (tok_eq(ot, "/") ? ND_DIV : ND_MOD);
      AstNode *l = promote_val(node);
      AstNode *r = promote_val(parse_cast_expr(&tok, tok));
      Type *ct = usual_arith_conv(l->ty, r->ty);
      node = new_binary(k, new_cast(l, ct, ot), new_cast(r, ct, ot), ct, ot);
    } else {
      break;
    }
  }
  *rest = tok;
  return node;
}

static AstNode *parse_add(Token **rest, Token *tok) {
  AstNode *node = parse_mul(&tok, tok);
  for (;;) {
    const Token *ot = tok;
    if (consume(&tok, tok, "+")) {
      AstNode *r = parse_mul(&tok, tok);
      if (node->kind == ND_MEMBER && node->bit_width > 0) node = promote_val(node);
      if (r->kind == ND_MEMBER && r->bit_width > 0) r = promote_val(r);
      node = build_add(node, r, ot);
    } else if (consume(&tok, tok, "-")) {
      AstNode *r = parse_mul(&tok, tok);
      if (node->kind == ND_MEMBER && node->bit_width > 0) node = promote_val(node);
      if (r->kind == ND_MEMBER && r->bit_width > 0) r = promote_val(r);
      node = build_sub(node, r, ot);
    } else {
      break;
    }
  }
  *rest = tok;
  return node;
}

static AstNode *parse_shift(Token **rest, Token *tok) {
  AstNode *node = parse_add(&tok, tok);
  for (;;) {
    const Token *ot = tok;
    if (consume(&tok, tok, "<<") || consume(&tok, tok, ">>")) {
      NodeKind k = tok_eq(ot, "<<") ? ND_SHL : ND_SHR;
      AstNode *l = promote_val(node);
      Type *lt = int_promote(l->ty);
      AstNode *r = promote_val(parse_add(&tok, tok));
      node = new_binary(k, new_cast(l, lt, ot), new_cast(r, ty_int, ot), lt, ot);
    } else {
      break;
    }
  }
  *rest = tok;
  return node;
}

static AstNode *build_cmp(NodeKind k, AstNode *l, AstNode *r, const Token *ot) {
  l = promote_val(l);
  r = promote_val(r);
  if (ty_is_numeric(l->ty) && ty_is_numeric(r->ty)) {
    Type *ct = usual_arith_conv(l->ty, r->ty);
    l = new_cast(l, ct, ot);
    r = new_cast(r, ct, ot);
  } else {
    l = new_cast(l, ty_ulong, ot);
    r = new_cast(r, ty_ulong, ot);
  }
  return new_binary(k, l, r, ty_int, ot);
}

static AstNode *parse_relational(Token **rest, Token *tok) {
  AstNode *node = parse_shift(&tok, tok);
  for (;;) {
    const Token *ot = tok;
    if (consume(&tok, tok, "<")) node = build_cmp(ND_LT, node, parse_shift(&tok, tok), ot);
    else if (consume(&tok, tok, "<=")) node = build_cmp(ND_LE, node, parse_shift(&tok, tok), ot);
    else if (consume(&tok, tok, ">")) node = build_cmp(ND_LT, parse_shift(&tok, tok), node, ot);
    else if (consume(&tok, tok, ">=")) node = build_cmp(ND_LE, parse_shift(&tok, tok), node, ot);
    else break;
  }
  *rest = tok;
  return node;
}

static AstNode *parse_equality(Token **rest, Token *tok) {
  AstNode *node = parse_relational(&tok, tok);
  for (;;) {
    const Token *ot = tok;
    if (consume(&tok, tok, "==")) node = build_cmp(ND_EQ, node, parse_relational(&tok, tok), ot);
    else if (consume(&tok, tok, "!=")) node = build_cmp(ND_NE, node, parse_relational(&tok, tok), ot);
    else break;
  }
  *rest = tok;
  return node;
}

static AstNode *parse_bitand(Token **rest, Token *tok) {
  AstNode *node = parse_equality(&tok, tok);
  while (tok_eq(tok, "&")) {
    const Token *ot = tok;
    tok = tok->next;
    AstNode *l = promote_val(node);
    AstNode *r = promote_val(parse_equality(&tok, tok));
    Type *ct = usual_arith_conv(l->ty, r->ty);
    node = new_binary(ND_BITAND, new_cast(l, ct, ot), new_cast(r, ct, ot), ct, ot);
  }
  *rest = tok;
  return node;
}

static AstNode *parse_bitxor(Token **rest, Token *tok) {
  AstNode *node = parse_bitand(&tok, tok);
  while (tok_eq(tok, "^")) {
    const Token *ot = tok;
    tok = tok->next;
    AstNode *l = promote_val(node);
    AstNode *r = promote_val(parse_bitand(&tok, tok));
    Type *ct = usual_arith_conv(l->ty, r->ty);
    node = new_binary(ND_BITXOR, new_cast(l, ct, ot), new_cast(r, ct, ot), ct, ot);
  }
  *rest = tok;
  return node;
}

static AstNode *parse_bitor(Token **rest, Token *tok) {
  AstNode *node = parse_bitxor(&tok, tok);
  while (tok_eq(tok, "|")) {
    const Token *ot = tok;
    tok = tok->next;
    AstNode *l = promote_val(node);
    AstNode *r = promote_val(parse_bitxor(&tok, tok));
    Type *ct = usual_arith_conv(l->ty, r->ty);
    node = new_binary(ND_BITOR, new_cast(l, ct, ot), new_cast(r, ct, ot), ct, ot);
  }
  *rest = tok;
  return node;
}

static AstNode *parse_logand(Token **rest, Token *tok) {
  AstNode *node = parse_bitor(&tok, tok);
  while (tok_eq(tok, "&&")) {
    const Token *ot = tok;
    tok = tok->next;
    AstNode *r = parse_bitor(&tok, tok);
    node = new_binary(ND_LOGAND, decay_expr(node), decay_expr(r), ty_int, ot);
  }
  *rest = tok;
  return node;
}

static AstNode *parse_logor(Token **rest, Token *tok) {
  AstNode *node = parse_logand(&tok, tok);
  while (tok_eq(tok, "||")) {
    const Token *ot = tok;
    tok = tok->next;
    AstNode *r = parse_logand(&tok, tok);
    node = new_binary(ND_LOGOR, decay_expr(node), decay_expr(r), ty_int, ot);
  }
  *rest = tok;
  return node;
}

static AstNode *parse_cond(Token **rest, Token *tok) {
  AstNode *cond = parse_logor(&tok, tok);
  if (!consume(&tok, tok, "?")) {
    *rest = tok;
    return cond;
  }
  const Token *ot = tok;
  AstNode *t_br = parse_expr(&tok, tok);
  tok = skip(tok, ":");
  AstNode *e_br = parse_cond(&tok, tok);
  *rest = tok;

  AstNode *n = new_node(ND_COND, ot);
  n->cond = decay_expr(cond);

  if (t_br->ty->kind == TY_VOID || e_br->ty->kind == TY_VOID) {
    n->then_br = t_br;
    n->else_br = e_br;
    n->ty = ty_void;
    return n;
  }
  if (ty_is_struct_like(t_br->ty)) {
    n->then_br = t_br;
    n->else_br = e_br;
    n->ty = t_br->ty;
    return n;
  }
  t_br = promote_val(t_br);
  e_br = promote_val(e_br);
  if (ty_is_numeric(t_br->ty) && ty_is_numeric(e_br->ty)) {
    Type *ct = usual_arith_conv(t_br->ty, e_br->ty);
    n->then_br = new_cast(t_br, ct, ot);
    n->else_br = new_cast(e_br, ct, ot);
    n->ty = ct;
    return n;
  }
  Type *pt = ty_is_ptr_like(t_br->ty) ? t_br->ty : e_br->ty;
  if (ty_is_ptr_like(t_br->ty) && ty_is_ptr_like(e_br->ty) && t_br->ty->base && e_br->ty->base) {
    if (t_br->ty->base->kind == TY_VOID && e_br->ty->base->kind != TY_VOID) pt = e_br->ty;
  }
  n->then_br = new_cast(t_br, pt, ot);
  n->else_br = new_cast(e_br, pt, ot);
  n->ty = pt;
  return n;
}

static AstNode *parse_assign(Token **rest, Token *tok) {
  AstNode *node = parse_cond(&tok, tok);
  const Token *ot = tok;

  if (consume(&tok, tok, "=")) {
    AstNode *rhs = parse_assign(&tok, tok);
    if (!ty_is_struct_like(node->ty)) rhs = new_cast(decay_expr(rhs), node->ty, ot);
    *rest = tok;
    return new_binary(ND_ASSIGN, node, rhs, node->ty, ot);
  }

  NodeKind ok = ND_NULL_EXPR;
  if (consume(&tok, tok, "+=")) ok = ND_ADD;
  else if (consume(&tok, tok, "-=")) ok = ND_SUB;
  else if (consume(&tok, tok, "*=")) ok = ND_MUL;
  else if (consume(&tok, tok, "/=")) ok = ND_DIV;
  else if (consume(&tok, tok, "%=")) ok = ND_MOD;
  else if (consume(&tok, tok, "&=")) ok = ND_BITAND;
  else if (consume(&tok, tok, "|=")) ok = ND_BITOR;
  else if (consume(&tok, tok, "^=")) ok = ND_BITXOR;
  else if (consume(&tok, tok, "<<=")) ok = ND_SHL;
  else if (consume(&tok, tok, ">>=")) ok = ND_SHR;

  if (ok != ND_NULL_EXPR) {
    AstNode *rhs = decay_expr(parse_assign(&tok, tok));
    AstNode *n = new_node(ND_OP_ASSIGN, ot);
    n->op_kind = ok;
    n->lhs = node;
    n->rhs = rhs;
    n->ty = node->ty;
    *rest = tok;
    return n;
  }

  *rest = tok;
  return node;
}

static AstNode *parse_expr(Token **rest, Token *tok) {
  AstNode *node = parse_assign(&tok, tok);
  while (consume(&tok, tok, ",")) {
    const Token *ot = tok;
    AstNode *rhs = parse_assign(&tok, tok);
    rhs = decay_expr(rhs);
    node = new_binary(ND_COMMA, node, rhs, rhs->ty, ot);
  }
  *rest = tok;
  return node;
}

/* =========================================================================
 * Unified C99 Initializer Engine (Brace Elision + Designators .f / [i])
 * ========================================================================= */
typedef struct InitSink InitSink;
struct InitSink {
  bool is_static;
  bool dry_run;
  int max_end;
  /* Static buffer + relocs */
  uint8_t *buf;
  int buf_sz;
  RelocItem **reloc_tail;
  /* Automatic writes list */
  InitWrite **write_tail;
  int write_count;
};

static void sink_put_bytes(InitSink *s, int off, int sz, uint64_t val) {
  for (int k = 0; k < sz && off + k < s->buf_sz; ++k) {
    s->buf[off + k] = (uint8_t)(val >> (8 * k));
  }
}

static void sink_emit_scalar(InitSink *s, Type *ty, int off, int bit_w, int bit_off, AstNode *e) {
  if (off + ty->size > s->max_end) s->max_end = off + ty->size;
  if (s->dry_run) return;

  if (s->is_static) {
    if (off < 0 || off >= s->buf_sz) return;
    if (ty_is_flonum(ty)) {
      double d = eval_const_float(e);
      if (ty->kind == TY_FLOAT) {
        float f = (float)d;
        uint32_t b = 0;
        memcpy(&b, &f, 4);
        sink_put_bytes(s, off, 4, b);
      } else {
        uint64_t b = 0;
        memcpy(&b, &d, 8);
        sink_put_bytes(s, off, 8, b);
      }
      return;
    }
    const char *sym = NULL;
    int64_t addend = 0;
    if ((ty_is_ptr_like(ty) || ty->size == 8) && eval_addr_const(e, &sym, &addend)) {
      RelocItem *r = (RelocItem *)arena_alloc(sizeof(RelocItem));
      r->offset = off;
      r->sym = sym;
      r->addend = addend;
      *(s->reloc_tail) = r;
      s->reloc_tail = &r->next;
      return;
    }
    int64_t v = eval_const_int(e);
    if (bit_w > 0) {
      int span = (bit_off + bit_w + 7) / 8;
      if (span > 8) span = 8;
      uint64_t unit = 0;
      for (int k = 0; k < span && off + k < s->buf_sz; ++k) {
        unit |= (uint64_t)s->buf[off + k] << (8 * k);
      }
      uint64_t mask = (bit_w >= 64) ? ~0ULL : ((1ULL << bit_w) - 1ULL);
      unit &= ~(mask << bit_off);
      unit |= ((uint64_t)v & mask) << bit_off;
      sink_put_bytes(s, off, span, unit);
      return;
    }
    sink_put_bytes(s, off, ty->size, (uint64_t)v);
    return;
  }

  InitWrite *w = (InitWrite *)arena_alloc(sizeof(InitWrite));
  w->offset = off;
  w->ty = ty;
  w->bit_width = bit_w;
  w->bit_offset = bit_off;
  w->expr = ty_is_struct_like(ty) ? e : new_cast(decay_expr(e), ty, e->tok);
  *(s->write_tail) = w;
  s->write_tail = &w->next;
  s->write_count++;
}

static void sink_emit_string(InitSink *s, Type *arr_ty, int off, const Token *str_tok) {
  int arr_len = arr_ty->array_len > 0 ? arr_ty->array_len : str_tok->str_len;
  int copy_n = str_tok->str_len < arr_len ? str_tok->str_len : arr_len;
  if (off + arr_len > s->max_end) s->max_end = off + arr_len;
  if (s->dry_run) return;

  if (s->is_static) {
    /* Zero target span first in case of designated re-override */
    for (int k = 0; k < arr_len && off + k < s->buf_sz; ++k) s->buf[off + k] = 0;
    for (int k = 0; k < copy_n && off + k < s->buf_sz; ++k) {
      s->buf[off + k] = (uint8_t)str_tok->str_bytes[k];
    }
    return;
  }

  for (int k = 0; k < copy_n; ++k) {
    /* Skip writing NUL bytes when zero_first will zero the object, except if array is small */
    if (str_tok->str_bytes[k] == 0 && arr_len > 16) continue;
    sink_emit_scalar(s, ty_char, off + k, 0, 0,
                     new_num_int((int8_t)str_tok->str_bytes[k], ty_char, str_tok));
  }
}

static bool is_char_array(const Type *ty) {
  return ty && ty->kind == TY_ARRAY && ty->base && ty->base->kind == TY_CHAR;
}

static void read_init_elem(Token **rest, Token *tok, Type *ty, int off, int bit_w, int bit_off,
                           bool braced_outer, InitSink *s);

static bool is_designator_start(const Token *tok) {
  return tok_eq(tok, ".") || tok_eq(tok, "[");
}

/* Descend nested designators `.a[2].b` and initialize that sub-object (plus any elided siblings!) */
static void read_designated_chain(Token **rest, Token *tok, Type *ty, int off, InitSink *s) {
  if (ty->kind == TY_ARRAY && consume(&tok, tok, "[")) {
    int idx = (int)parse_const_expr(&tok, tok);
    tok = skip(tok, "]");
    int sub_off = off + idx * ty->base->size;
    if (is_designator_start(tok)) {
      read_designated_chain(&tok, tok, ty->base, sub_off, s);
    } else {
      consume(&tok, tok, "=");
      read_init_elem(&tok, tok, ty->base, sub_off, 0, 0, false, s);
    }
    *rest = tok;
    return;
  }
  if (ty_is_struct_like(ty) && consume(&tok, tok, ".")) {
    if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected field name after '.'");
    int extra = 0;
    Member *m = find_member(ty, tok->str, &extra);
    if (!m) diag_error_tok(tok, "unknown field '%s' in designator", tok->str);
    tok = tok->next;
    int sub_off = off + extra + m->offset;
    if (is_designator_start(tok)) {
      read_designated_chain(&tok, tok, m->ty, sub_off, s);
    } else {
      consume(&tok, tok, "=");
      /* Zero union span before writing designated active member in static init */
      if (s->is_static && !s->dry_run && ty->kind == TY_UNION) {
        for (int k = 0; k < ty->size && off + k < s->buf_sz; ++k) s->buf[off + k] = 0;
      }
      read_init_elem(&tok, tok, m->ty, sub_off, m->bit_width > 0 ? m->bit_width : 0, m->bit_offset,
                     false, s);
    }
    *rest = tok;
    return;
  }
  diag_error_tok(tok, "invalid designator for type");
}

static Member *find_direct_or_anon_member(Type *rec, const char *name, Member **out_top_member,
                                          int *out_extra_off) {
  for (Member *m = rec->members; m; m = m->next) {
    if (m->name && (m->name == name || strcmp(m->name, name) == 0)) {
      *out_top_member = m;
      *out_extra_off = 0;
      return m;
    }
    if (!m->name && ty_is_struct_like(m->ty)) {
      int sub = 0;
      Member *found = find_member(m->ty, name, &sub);
      if (found) {
        *out_top_member = m;
        *out_extra_off = m->offset + sub;
        return found;
      }
    }
  }
  return NULL;
}

static void read_aggregate_list(Token **rest, Token *tok, Type *ty, int off, bool has_braces,
                                InitSink *s) {
  if (ty->kind == TY_ARRAY) {
    int limit = ty->array_len >= 0 ? ty->array_len : (1 << 26);
    int idx = 0;
    while (!tok_eq(tok, "}")) {
      if (!has_braces && is_designator_start(tok)) break;
      if (has_braces && tok_eq(tok, "[")) {
        Token *t2 = tok->next;
        idx = (int)parse_const_expr(&t2, t2);
        t2 = skip(t2, "]");
        int sub_off = off + idx * ty->base->size;
        if (is_designator_start(t2)) {
          read_designated_chain(&tok, t2, ty->base, sub_off, s);
        } else {
          consume(&t2, t2, "=");
          read_init_elem(&tok, t2, ty->base, sub_off, 0, 0, false, s);
        }
        idx++;
      } else {
        if (idx >= limit) {
          if (!has_braces) break;
          /* Excess element inside braces: parse and discard */
          parse_assign(&tok, tok);
        } else {
          read_init_elem(&tok, tok, ty->base, off + idx * ty->base->size, 0, 0, false, s);
          idx++;
        }
      }
      if (!has_braces && idx >= limit) break;
      if (!consume(&tok, tok, ",")) break;
      if (tok_eq(tok, "}")) break;
      if (!has_braces && is_designator_start(tok)) break;
    }
    if (has_braces) tok = skip(tok, "}");
    *rest = tok;
    return;
  }

  /* Struct or Union */
  bool is_union = (ty->kind == TY_UNION);
  Member *cur_m = ty->members;
  while (cur_m && !cur_m->name && !ty_is_struct_like(cur_m->ty)) cur_m = cur_m->next;
  bool union_done = false;

  while (!tok_eq(tok, "}")) {
    if (!has_braces && is_designator_start(tok)) break;
    if (has_braces && tok_eq(tok, ".")) {
      Token *t2 = tok->next;
      if (t2->kind != TOK_IDENT) diag_error_tok(t2, "expected field name after '.'");
      Member *top_m = NULL;
      int extra = 0;
      Member *leaf_m = find_direct_or_anon_member(ty, t2->str, &top_m, &extra);
      if (!leaf_m) diag_error_tok(t2, "unknown field '%s' in struct initializer", t2->str);
      t2 = t2->next;
      int sub_off = off + extra + leaf_m->offset;
      if (is_union && s->is_static && !s->dry_run) {
        for (int k = 0; k < ty->size && off + k < s->buf_sz; ++k) s->buf[off + k] = 0;
      }
      if (is_designator_start(t2)) {
        read_designated_chain(&tok, t2, leaf_m->ty, sub_off, s);
      } else {
        consume(&t2, t2, "=");
        read_init_elem(&tok, t2, leaf_m->ty, sub_off, leaf_m->bit_width > 0 ? leaf_m->bit_width : 0,
                       leaf_m->bit_offset, false, s);
      }
      cur_m = top_m ? top_m->next : NULL;
      while (cur_m && !cur_m->name && !ty_is_struct_like(cur_m->ty)) cur_m = cur_m->next;
      union_done = is_union;
    } else {
      if ((is_union && union_done) || !cur_m) {
        if (!has_braces) break;
        parse_assign(&tok, tok);
      } else {
        read_init_elem(&tok, tok, cur_m->ty, off + cur_m->offset,
                       cur_m->bit_width > 0 ? cur_m->bit_width : 0, cur_m->bit_offset, false, s);
        union_done = is_union;
        cur_m = cur_m->next;
        while (cur_m && !cur_m->name && !ty_is_struct_like(cur_m->ty)) cur_m = cur_m->next;
      }
    }
    if (!has_braces && ((is_union && union_done) || !cur_m)) break;
    if (!consume(&tok, tok, ",")) break;
    if (tok_eq(tok, "}")) break;
    if (!has_braces && is_designator_start(tok)) break;
  }
  if (has_braces) tok = skip(tok, "}");
  *rest = tok;
}

static void read_init_elem(Token **rest, Token *tok, Type *ty, int off, int bit_w, int bit_off,
                           bool braced_outer, InitSink *s) {
  (void)braced_outer;
  /* `char s[] = "hello"` or `char s[] = { "hello" }` */
  if (is_char_array(ty)) {
    if (tok->kind == TOK_STR) {
      sink_emit_string(s, ty, off, tok);
      *rest = tok->next;
      return;
    }
    if (tok_eq(tok, "{") && tok->next && tok->next->kind == TOK_STR &&
        (tok_eq(tok->next->next, "}") ||
         (tok_eq(tok->next->next, ",") && tok_eq(tok->next->next->next, "}")))) {
      Token *st = tok->next;
      sink_emit_string(s, ty, off, st);
      tok = st->next;
      consume(&tok, tok, ",");
      *rest = skip(tok, "}");
      return;
    }
  }

  if (consume(&tok, tok, "{")) {
    if (tok_eq(tok, "}")) {
      /* Empty `{}` zero-initializer */
      if (off + ty->size > s->max_end) s->max_end = off + ty->size;
      *rest = tok->next;
      return;
    }
    if (ty->kind == TY_ARRAY || ty_is_struct_like(ty)) {
      read_aggregate_list(rest, tok, ty, off, true, s);
      return;
    }
    /* Scalar enclosed in braces `{ expr }` */
    read_init_elem(&tok, tok, ty, off, bit_w, bit_off, true, s);
    consume(&tok, tok, ",");
    *rest = skip(tok, "}");
    return;
  }

  if (ty_is_struct_like(ty)) {
    /* Try parsing a single assignment expression: if its type matches `ty`, it initializes the
     * whole struct (e.g. `struct Pair p = make_pair();` or compound literal); otherwise rollback
     * and perform C99 brace elision! */
    Token *saved = tok;
    if (!is_designator_start(tok)) {
      AstNode *e = parse_assign(&tok, tok);
      if (e && e->ty && ty_is_struct_like(e->ty) && e->ty->size == ty->size) {
        if (s->is_static && !s->dry_run && e->kind == ND_COMMA && e->lhs &&
            e->lhs->kind == ND_INIT_LOCAL) {
          /* Local compound literal wouldn't appear in static, global compound literal is ND_VAR */
        }
        if (s->is_static && !s->dry_run && e->kind == ND_VAR && e->obj && e->obj->has_init) {
          for (int k = 0; k < ty->size && off + k < s->buf_sz; ++k) {
            s->buf[off + k] = e->obj->init_buf[k];
          }
          for (RelocItem *ri = e->obj->relocs; ri; ri = ri->next) {
            RelocItem *nr = (RelocItem *)arena_alloc(sizeof(RelocItem));
            nr->offset = off + ri->offset;
            nr->sym = ri->sym;
            nr->addend = ri->addend;
            *(s->reloc_tail) = nr;
            s->reloc_tail = &nr->next;
          }
          if (off + ty->size > s->max_end) s->max_end = off + ty->size;
        } else {
          sink_emit_scalar(s, ty, off, 0, 0, e);
        }
        *rest = tok;
        return;
      }
    }
    read_aggregate_list(rest, saved, ty, off, false, s);
    return;
  }

  if (ty->kind == TY_ARRAY) {
    read_aggregate_list(rest, tok, ty, off, false, s);
    return;
  }

  AstNode *e = parse_assign(rest, tok);
  sink_emit_scalar(s, ty, off, bit_w, bit_off, e);
}

static void complete_array_from_init(Token *tok, Type **pty) {
  Type *ty = *pty;
  if (ty->kind != TY_ARRAY || ty->array_len >= 0) return;
  InitSink dry;
  memset(&dry, 0, sizeof(dry));
  dry.dry_run = true;
  Token *unused = NULL;
  read_init_elem(&unused, tok, ty, 0, 0, 0, false, &dry);
  int esz = ty->base->size > 0 ? ty->base->size : 1;
  int len = (dry.max_end + esz - 1) / esz;
  *pty = array_of(ty->base, len);
}

static void parse_global_initializer(Token **rest, Token *tok, AstObj *var) {
  complete_array_from_init(tok, &var->ty);
  int sz = var->ty->size > 0 ? var->ty->size : 1;
  var->init_buf = (uint8_t *)arena_alloc((size_t)sz);
  var->relocs = NULL;
  var->has_init = true;

  InitSink s;
  memset(&s, 0, sizeof(s));
  s.is_static = true;
  s.buf = var->init_buf;
  s.buf_sz = sz;
  s.reloc_tail = &var->relocs;
  read_init_elem(rest, tok, var->ty, 0, 0, 0, false, &s);
}

static void parse_local_initializer(Token **rest, Token *tok, AstObj *var, InitWrite **out_writes,
                                    bool *out_zero) {
  complete_array_from_init(tok, &var->ty);
  InitWrite head;
  head.next = NULL;
  InitSink s;
  memset(&s, 0, sizeof(s));
  s.is_static = false;
  s.write_tail = &head.next;
  read_init_elem(rest, tok, var->ty, 0, 0, 0, false, &s);
  *out_writes = head.next;
  /* Zero aggregate first unless it's a single full-width scalar/struct assignment */
  if (var->ty->kind == TY_ARRAY || ty_is_struct_like(var->ty)) {
    if (s.write_count == 1 && head.next && head.next->offset == 0 && head.next->bit_width == 0 &&
        head.next->ty->size == var->ty->size) {
      *out_zero = false;
    } else {
      *out_zero = true;
    }
  } else {
    *out_zero = (s.write_count == 0);
  }
}

/* =========================================================================
 * Declarations & Statements
 * ========================================================================= */
static AstNode *parse_local_declaration(Token **rest, Token *tok) {
  tok = skip_ext(tok);
  if (tok_eq(tok, "_Static_assert")) {
    parse_static_assert(rest, tok);
    return new_node(ND_BLOCK, tok);
  }

  DeclSpecInfo spec;
  memset(&spec, 0, sizeof(spec));
  Type *base_ty = declspec(&tok, tok, &spec);

  AstNode head;
  head.next = NULL;
  AstNode *cur = &head;
  int cnt = 0;

  while (!consume(&tok, tok, ";")) {
    if (cnt++ > 0) tok = skip(tok, ",");
    const Token *dtok = tok;
    const char *name = NULL;
    AttrInfo dattr = {spec.is_packed, spec.align};
    Type *ty = declarator(&tok, tok, base_ty, &name, &dattr);
    if (dattr.align > 0) ty = with_align(ty, dattr.align);

    if (spec.is_typedef) {
      if (name) push_scope_entry(name)->type_def = ty;
      continue;
    }
    if (ty->kind == TY_FUNC) {
      if (name) {
        AstObj *fn = (AstObj *)strmap_get(&g_func_decls, name);
        if (!fn) {
          fn = (AstObj *)arena_alloc(sizeof(AstObj));
          fn->name = name;
          fn->ty = ty;
          fn->is_function = true;
          fn->is_static = spec.is_static;
          strmap_put(&g_func_decls, name, fn);
        } else if (ty->has_proto) {
          fn->ty = ty;
        }
        push_scope_entry(name)->var = fn;
      }
      continue;
    }
    if (spec.is_extern) {
      if (name) {
        /* Look for existing file-scope object first */
        AstObj *found_g = NULL;
        for (AstObj *g = g_globals_head; g; g = g->next) {
          if (!g->is_function && g->name && strcmp(g->name, name) == 0) {
            found_g = g;
            break;
          }
        }
        if (!found_g) {
          found_g = (AstObj *)arena_alloc(sizeof(AstObj));
          found_g->name = name;
          found_g->ty = ty;
          found_g->is_extern = true;
          found_g->align = ty->align;
          append_global(found_g);
        }
        push_scope_entry(name)->var = found_g;
      }
      continue;
    }
    if (spec.is_static) {
      const char *sname =
          str_intern(arena_fmt("%s.%s.%d", g_cur_fn ? g_cur_fn->name : "fn", name ? name : "s",
                               g_anon_id++));
      AstObj *sv = (AstObj *)arena_alloc(sizeof(AstObj));
      sv->name = sname;
      sv->ty = ty;
      sv->is_static = true;
      sv->align = dattr.align > ty->align ? dattr.align : ty->align;
      if (consume(&tok, tok, "=")) {
        parse_global_initializer(&tok, tok, sv);
      }
      append_global(sv);
      if (name) push_scope_entry(name)->var = sv;
      continue;
    }

    AstObj *var = new_local_var(name, ty);
    if (dattr.align > var->align) var->align = dattr.align;
    if (consume(&tok, tok, "=")) {
      InitWrite *ws = NULL;
      bool z = false;
      parse_local_initializer(&tok, tok, var, &ws, &z);
      AstNode *in = new_node(ND_INIT_LOCAL, dtok);
      in->obj = var;
      in->init_writes = ws;
      in->zero_first = z;
      in->ty = ty_void;
      cur->next = in;
      cur = in;
    }
  }

  AstNode *blk = new_node(ND_BLOCK, tok);
  blk->body = head.next;
  *rest = tok;
  return blk;
}

static AstNode *parse_stmt(Token **rest, Token *tok) {
  tok = skip_ext(tok);

  if (is_asm_kw(tok)) diag_error_tok(tok, "inline asm is not supported");

  if (tok_eq(tok, "return")) {
    AstNode *n = new_node(ND_RETURN, tok);
    tok = tok->next;
    if (!consume(&tok, tok, ";")) {
      AstNode *e = parse_expr(&tok, tok);
      tok = skip(tok, ";");
      Type *rty = g_cur_fn ? g_cur_fn->ty->return_ty : ty_int;
      if (rty->kind != TY_VOID && !ty_is_struct_like(rty)) {
        e = new_cast(decay_expr(e), rty, n->tok);
      }
      n->lhs = e;
    }
    *rest = tok;
    return n;
  }

  if (tok_eq(tok, "if")) {
    AstNode *n = new_node(ND_IF, tok);
    tok = skip(tok->next, "(");
    n->cond = decay_expr(parse_expr(&tok, tok));
    tok = skip(tok, ")");
    n->then_br = parse_stmt(&tok, tok);
    if (consume(&tok, tok, "else")) n->else_br = parse_stmt(&tok, tok);
    *rest = tok;
    return n;
  }

  if (tok_eq(tok, "switch")) {
    AstNode *n = new_node(ND_SWITCH, tok);
    tok = skip(tok->next, "(");
    n->cond = promote_val(parse_expr(&tok, tok));
    tok = skip(tok, ")");
    AstNode *saved_sw = g_cur_switch;
    g_cur_switch = n;
    n->body = parse_stmt(&tok, tok);
    g_cur_switch = saved_sw;
    *rest = tok;
    return n;
  }

  if (tok_eq(tok, "case")) {
    if (!g_cur_switch) diag_error_tok(tok, "'case' outside switch");
    AstNode *n = new_node(ND_CASE, tok);
    int64_t val = parse_const_expr(&tok, tok->next);
    tok = skip(tok, ":");
    SwitchCase *sc = (SwitchCase *)arena_alloc(sizeof(SwitchCase));
    sc->val = val;
    sc->bb_label_id = g_anon_id++;
    /* Append in source order */
    if (!g_cur_switch->cases) {
      g_cur_switch->cases = sc;
    } else {
      SwitchCase *p = g_cur_switch->cases;
      while (p->next) p = p->next;
      p->next = sc;
    }
    n->case_ref = sc;
    n->lhs = parse_stmt(rest, tok);
    return n;
  }

  if (tok_eq(tok, "default")) {
    if (!g_cur_switch) diag_error_tok(tok, "'default' outside switch");
    AstNode *n = new_node(ND_DEFAULT, tok);
    tok = skip(tok->next, ":");
    SwitchCase *sc = (SwitchCase *)arena_alloc(sizeof(SwitchCase));
    sc->bb_label_id = g_anon_id++;
    g_cur_switch->default_case = sc;
    n->case_ref = sc;
    n->lhs = parse_stmt(rest, tok);
    return n;
  }

  if (tok_eq(tok, "while")) {
    AstNode *n = new_node(ND_WHILE, tok);
    tok = skip(tok->next, "(");
    n->cond = decay_expr(parse_expr(&tok, tok));
    tok = skip(tok, ")");
    n->body = parse_stmt(rest, tok);
    return n;
  }

  if (tok_eq(tok, "do")) {
    AstNode *n = new_node(ND_DO_WHILE, tok);
    n->body = parse_stmt(&tok, tok->next);
    tok = skip(tok, "while");
    tok = skip(tok, "(");
    n->cond = decay_expr(parse_expr(&tok, tok));
    tok = skip(tok, ")");
    *rest = skip(tok, ";");
    return n;
  }

  if (tok_eq(tok, "for")) {
    AstNode *n = new_node(ND_FOR, tok);
    tok = skip(tok->next, "(");
    enter_scope();
    if (is_typename_tok(tok)) {
      n->init = parse_local_declaration(&tok, tok);
    } else {
      if (!tok_eq(tok, ";")) n->init = new_unary(ND_EXPR_STMT, parse_expr(&tok, tok), ty_void, tok);
      tok = skip(tok, ";");
    }
    if (!tok_eq(tok, ";")) n->cond = decay_expr(parse_expr(&tok, tok));
    tok = skip(tok, ";");
    if (!tok_eq(tok, ")")) n->inc = parse_expr(&tok, tok);
    tok = skip(tok, ")");
    n->body = parse_stmt(&tok, tok);
    leave_scope();
    *rest = tok;
    return n;
  }

  if (tok_eq(tok, "goto")) {
    AstNode *n = new_node(ND_GOTO, tok);
    tok = tok->next;
    if (tok->kind != TOK_IDENT) diag_error_tok(tok, "expected label identifier after 'goto'");
    n->label_name = tok->str;
    *rest = skip(tok->next, ";");
    return n;
  }

  if (tok_eq(tok, "break")) {
    *rest = skip(tok->next, ";");
    return new_node(ND_BREAK, tok);
  }

  if (tok_eq(tok, "continue")) {
    *rest = skip(tok->next, ";");
    return new_node(ND_CONTINUE, tok);
  }

  if (tok->kind == TOK_IDENT && tok_eq(tok->next, ":")) {
    AstNode *n = new_node(ND_LABEL, tok);
    n->label_name = tok->str;
    tok = tok->next->next;
    if (tok_eq(tok, "}")) {
      n->lhs = new_node(ND_BLOCK, tok);
      *rest = tok;
    } else {
      n->lhs = parse_stmt(rest, tok);
    }
    return n;
  }

  if (consume(&tok, tok, "{")) {
    return parse_compound_stmt(rest, tok);
  }

  if (consume(&tok, tok, ";")) {
    *rest = tok;
    return new_node(ND_BLOCK, tok);
  }

  AstNode *e = parse_expr(&tok, tok);
  *rest = skip(tok, ";");
  return new_unary(ND_EXPR_STMT, e, ty_void, tok);
}

static AstNode *parse_compound_stmt(Token **rest, Token *tok) {
  AstNode head;
  head.next = NULL;
  AstNode *cur = &head;

  enter_scope();
  while (!tok_eq(tok, "}")) {
    tok = skip_ext(tok);
    if (tok->kind == TOK_EOF) diag_error_tok(tok, "unexpected EOF inside '{'");
    /* Note: `label:` when `label` happens to shadow a typedef name is a label, NOT a declaration! */
    if (is_typename_tok(tok) && !tok_eq(tok->next, ":")) {
      cur->next = parse_local_declaration(&tok, tok);
    } else {
      cur->next = parse_stmt(&tok, tok);
    }
    cur = cur->next;
  }
  leave_scope();

  AstNode *blk = new_node(ND_BLOCK, tok);
  blk->body = head.next;
  *rest = tok->next;
  return blk;
}

/* =========================================================================
 * Top-Level Functions & Global Declarations
 * ========================================================================= */
static Token *parse_function_or_globals(Token *tok) {
  tok = skip_ext(tok);
  if (tok_eq(tok, "_Static_assert")) {
    parse_static_assert(&tok, tok);
    return tok;
  }
  if (is_asm_kw(tok)) diag_error_tok(tok, "top-level inline asm is not supported");
  if (consume(&tok, tok, ";")) return tok;

  DeclSpecInfo spec;
  memset(&spec, 0, sizeof(spec));
  Type *base_ty = declspec(&tok, tok, &spec);

  /* Tag-only declaration like `struct Foo { ... };` */
  if (consume(&tok, tok, ";")) return tok;

  int cnt = 0;
  for (;;) {
    if (cnt++ > 0) tok = skip(tok, ",");
    const char *name = NULL;
    AttrInfo dattr = {spec.is_packed, spec.align};
    Type *ty = declarator(&tok, tok, base_ty, &name, &dattr);
    if (dattr.align > 0) ty = with_align(ty, dattr.align);

    if (spec.is_typedef) {
      if (name) push_scope_entry(name)->type_def = ty;
      if (consume(&tok, tok, ";")) break;
      continue;
    }

    /* Check for function definition (`{` or K&R old-style parameter declarations before `{`) */
    if (ty->kind == TY_FUNC && !tok_eq(tok, ";") && !tok_eq(tok, ",")) {
      /* Parse optional K&R parameter type declarations before `{` */
      while (!tok_eq(tok, "{") && tok->kind != TOK_EOF) {
        DeclSpecInfo kspec;
        memset(&kspec, 0, sizeof(kspec));
        Type *kbase = declspec(&tok, tok, &kspec);
        int kcnt = 0;
        while (!consume(&tok, tok, ";")) {
          if (kcnt++ > 0) tok = skip(tok, ",");
          const char *kname = NULL;
          Type *kty = declarator(&tok, tok, kbase, &kname, NULL);
          if (kty->kind == TY_ARRAY) kty = pointer_to(kty->base);
          else if (kty->kind == TY_FLOAT) kty = ty_double;
          for (ParamType *pp = ty->params; pp; pp = pp->next) {
            if (pp->name && kname && strcmp(pp->name, kname) == 0) pp->ty = kty;
          }
        }
      }

      AstObj *fn = (AstObj *)strmap_get(&g_func_decls, name);
      bool prior_static = fn ? fn->is_static : false;
      bool prior_inline = fn ? fn->is_inline : false;
      if (!fn) {
        fn = (AstObj *)arena_alloc(sizeof(AstObj));
        fn->name = name;
        fn->is_function = true;
        strmap_put(&g_func_decls, name, fn);
        append_global(fn);
      } else if (!fn->is_definition) {
        /* Make sure `fn` is in `g_globals` list */
        bool in_list = false;
        for (AstObj *g = g_globals_head; g; g = g->next) {
          if (g == fn) {
            in_list = true;
            break;
          }
        }
        if (!in_list) append_global(fn);
      }
      fn->ty = ty;
      fn->is_definition = true;
      fn->is_static = spec.is_static || prior_static || (spec.is_inline && !spec.is_extern);
      fn->is_inline = spec.is_inline || prior_inline;
      push_scope_entry(name)->var = fn;

      g_cur_fn = fn;
      enter_scope();
      AstObj phead;
      phead.next = NULL;
      AstObj *ptail = &phead;
      int anon_p = 0;
      for (ParamType *pp = ty->params; pp; pp = pp->next) {
        const char *pnm = pp->name ? pp->name : str_intern(arena_fmt(".p%d", anon_p++));
        AstObj *pv = (AstObj *)arena_alloc(sizeof(AstObj));
        pv->name = pnm;
        pv->ty = pp->ty;
        pv->is_local = true;
        pv->is_param = true;
        pv->align = pp->ty->align;
        pv->ir_alloca_vreg = -1;
        pv->ir_ptr_vreg = -1;
        ptail->next = pv;
        ptail = pv;
        if (pp->name) push_scope_entry(pp->name)->var = pv;
      }
      fn->params = phead.next;

      tok = skip(tok, "{");
      fn->body = parse_compound_stmt(&tok, tok);
      leave_scope();
      g_cur_fn = NULL;
      return tok;
    }

    if (ty->kind == TY_FUNC) {
      if (name) {
        AstObj *fn = (AstObj *)strmap_get(&g_func_decls, name);
        if (!fn) {
          fn = (AstObj *)arena_alloc(sizeof(AstObj));
          fn->name = name;
          fn->ty = ty;
          fn->is_function = true;
          fn->is_static = spec.is_static;
          fn->is_inline = spec.is_inline;
          strmap_put(&g_func_decls, name, fn);
          append_global(fn);
        } else {
          if (ty->has_proto) fn->ty = ty;
          if (spec.is_static) fn->is_static = true;
          if (spec.is_inline) fn->is_inline = true;
        }
        push_scope_entry(name)->var = fn;
      }
    } else if (name) {
      bool has_eq = tok_eq(tok, "=");
      AstObj *gv = new_global_var(name, ty, spec.is_static, spec.is_extern && !has_eq);
      if (dattr.align > gv->align) gv->align = dattr.align;
      if (consume(&tok, tok, "=")) {
        gv->is_extern = false;
        parse_global_initializer(&tok, tok, gv);
      }
    }

    if (consume(&tok, tok, ";")) break;
  }
  return tok;
}

AstObj *parse_translation_unit(Token *tok) {
  g_scope = NULL;
  g_globals_head = NULL;
  g_globals_tail = NULL;
  g_cur_fn = NULL;
  g_cur_switch = NULL;
  g_anon_id = 0;
  strmap_init(&g_func_decls);

  enter_scope();
  /* Built-in va_list typedefs in case user code refers to __builtin_va_list without <stdarg.h> */
  Type *va_tag = (Type *)arena_alloc(sizeof(Type));
  va_tag->kind = TY_STRUCT;
  Member *m1 = (Member *)arena_alloc(sizeof(Member));
  m1->name = str_intern("gp_offset"); m1->ty = ty_uint; m1->bit_width = -1;
  Member *m2 = (Member *)arena_alloc(sizeof(Member));
  m2->name = str_intern("fp_offset"); m2->ty = ty_uint; m2->bit_width = -1;
  Member *m3 = (Member *)arena_alloc(sizeof(Member));
  m3->name = str_intern("overflow_arg_area"); m3->ty = pointer_to(ty_void); m3->bit_width = -1;
  Member *m4 = (Member *)arena_alloc(sizeof(Member));
  m4->name = str_intern("reg_save_area"); m4->ty = pointer_to(ty_void); m4->bit_width = -1;
  m1->next = m2; m2->next = m3; m3->next = m4;
  va_tag->members = m1;
  layout_record(va_tag);
  push_scope_entry(str_intern("__builtin_va_list"))->type_def = array_of(va_tag, 1);

  while (tok && tok->kind != TOK_EOF) {
    tok = parse_function_or_globals(tok);
  }
  return g_globals_head;
}
