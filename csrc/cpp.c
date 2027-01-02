#include "cc98.h"
#include <sys/stat.h>

typedef struct MacroParam MacroParam;
struct MacroParam {
  MacroParam *next;
  const char *name;
};

typedef struct Macro Macro;
struct Macro {
  const char *name;
  bool is_func;
  bool is_variadic;
  const char *va_name;
  MacroParam *params;
  int nparams;
  Token *body; /* NULL-terminated list (no TOK_EOF) */
};

typedef struct MacroSave MacroSave;
struct MacroSave {
  MacroSave *prev;
  Macro *saved; /* NULL if macro was undefined when pushed */
};

typedef struct CondIf CondIf;
struct CondIf {
  CondIf *prev;
  bool parent_active;
  bool branch_taken;
  bool active;
};

typedef struct CppCtx CppCtx;
struct CppCtx {
  const CppOpts *opts;
  StrMap macros;      /* name -> Macro* */
  StrMap macro_stack; /* name -> MacroSave* */
  StrMap pragma_once; /* path -> (void*)1 */
  int counter;
};

static Token *clone_tok(const Token *src) {
  Token *t = (Token *)arena_alloc(sizeof(Token));
  *t = *src;
  t->next = NULL;
  return t;
}

static bool hideset_contains(const HideNode *hs, const char *name) {
  for (const HideNode *h = hs; h; h = h->next) {
    if (h->name == name || strcmp(h->name, name) == 0) return true;
  }
  return false;
}

static HideNode *hideset_add(HideNode *hs, const char *name) {
  if (hideset_contains(hs, name)) return hs;
  HideNode *n = (HideNode *)arena_alloc(sizeof(HideNode));
  n->name = name;
  n->next = hs;
  return n;
}

static HideNode *hideset_intersect(const HideNode *a, const HideNode *b) {
  HideNode *res = NULL;
  for (const HideNode *p = a; p; p = p->next) {
    if (hideset_contains(b, p->name)) res = hideset_add(res, p->name);
  }
  return res;
}

static void add_hideset_list(Token *head, const HideNode *extra) {
  for (Token *t = head; t; t = t->next) {
    for (const HideNode *h = extra; h; h = h->next) {
      t->hideset = hideset_add(t->hideset, h->name);
    }
  }
}

static Token *append_list(Token *a, Token *b) {
  if (!a) return b;
  Token *p = a;
  while (p->next) p = p->next;
  p->next = b;
  return a;
}

static void define_simple(CppCtx *ctx, const char *name, const char *val) {
  const char *iname = str_intern(name);
  Macro *m = (Macro *)arena_alloc(sizeof(Macro));
  m->name = iname;
  m->is_func = false;
  if (val && val[0]) {
    Token *lexed = lex_string(val, "<builtin>", 1);
    Token head;
    head.next = NULL;
    Token *cur = &head;
    for (Token *t = lexed; t && t->kind != TOK_EOF; t = t->next) {
      if (t->kind == TOK_NL) continue;
      cur->next = clone_tok(t);
      cur = cur->next;
    }
    m->body = head.next;
  }
  strmap_put(&ctx->macros, iname, m);
}

static void init_predefined(CppCtx *ctx) {
  define_simple(ctx, "__STDC__", "1");
  define_simple(ctx, "__STDC_HOSTED__", "1");
  define_simple(ctx, "__STDC_VERSION__", "199901L");
  define_simple(ctx, "__STDC_NO_ATOMICS__", "1");
  define_simple(ctx, "__STDC_NO_COMPLEX__", "1");
  define_simple(ctx, "__STDC_NO_VLA__", "1");
  define_simple(ctx, "__cc98__", "1");
  define_simple(ctx, "__LP64__", "1");
  define_simple(ctx, "_LP64", "1");
  define_simple(ctx, "__linux__", "1");
  define_simple(ctx, "__linux", "1");
  define_simple(ctx, "__unix__", "1");
  define_simple(ctx, "__ELF__", "1");
  define_simple(ctx, "__CHAR_BIT__", "8");
  define_simple(ctx, "__SIZEOF_SHORT__", "2");
  define_simple(ctx, "__SIZEOF_INT__", "4");
  define_simple(ctx, "__SIZEOF_LONG__", "8");
  define_simple(ctx, "__SIZEOF_LONG_LONG__", "8");
  define_simple(ctx, "__SIZEOF_POINTER__", "8");
  define_simple(ctx, "__SIZEOF_SIZE_T__", "8");
  define_simple(ctx, "__SIZEOF_PTRDIFF_T__", "8");
  define_simple(ctx, "__SIZEOF_FLOAT__", "4");
  define_simple(ctx, "__SIZEOF_DOUBLE__", "8");
  define_simple(ctx, "__SIZEOF_LONG_DOUBLE__", "8");
  define_simple(ctx, "__SIZE_TYPE__", "unsigned long");
  define_simple(ctx, "__PTRDIFF_TYPE__", "long");
  define_simple(ctx, "__INTPTR_TYPE__", "long");
  define_simple(ctx, "__UINTPTR_TYPE__", "unsigned long");
  define_simple(ctx, "__INTMAX_TYPE__", "long");
  define_simple(ctx, "__UINTMAX_TYPE__", "unsigned long");
  define_simple(ctx, "__WCHAR_TYPE__", "int");
  define_simple(ctx, "__WINT_TYPE__", "unsigned int");
  define_simple(ctx, "__INT8_TYPE__", "signed char");
  define_simple(ctx, "__UINT8_TYPE__", "unsigned char");
  define_simple(ctx, "__INT16_TYPE__", "short");
  define_simple(ctx, "__UINT16_TYPE__", "unsigned short");
  define_simple(ctx, "__INT32_TYPE__", "int");
  define_simple(ctx, "__UINT32_TYPE__", "unsigned int");
  define_simple(ctx, "__INT64_TYPE__", "long");
  define_simple(ctx, "__UINT64_TYPE__", "unsigned long");
  define_simple(ctx, "__ORDER_LITTLE_ENDIAN__", "1234");
  define_simple(ctx, "__ORDER_BIG_ENDIAN__", "4321");
  define_simple(ctx, "__ORDER_PDP_ENDIAN__", "3412");
  define_simple(ctx, "__BYTE_ORDER__", "1234");
  define_simple(ctx, "__SCHAR_MAX__", "127");
  define_simple(ctx, "__SHRT_MAX__", "32767");
  define_simple(ctx, "__INT_MAX__", "2147483647");
  define_simple(ctx, "__LONG_MAX__", "9223372036854775807L");
  define_simple(ctx, "__LONG_LONG_MAX__", "9223372036854775807LL");
  define_simple(ctx, "__UINT8_MAX__", "255");
  define_simple(ctx, "__UINT16_MAX__", "65535");
  define_simple(ctx, "__UINT32_MAX__", "4294967295U");
  define_simple(ctx, "__UINT64_MAX__", "18446744073709551615UL");
  define_simple(ctx, "__FLT_RADIX__", "2");
  define_simple(ctx, "__FLT_MANT_DIG__", "24");
  define_simple(ctx, "__DBL_MANT_DIG__", "53");
  define_simple(ctx, "__LDBL_MANT_DIG__", "53");
  define_simple(ctx, "__FLT_DIG__", "6");
  define_simple(ctx, "__DBL_DIG__", "15");
  define_simple(ctx, "__LDBL_DIG__", "15");

  if (ctx->opts->target && strcmp(ctx->opts->target, "rv64") == 0) {
    define_simple(ctx, "__riscv", "1");
    define_simple(ctx, "__riscv_xlen", "64");
    define_simple(ctx, "__riscv_flen", "64");
    define_simple(ctx, "__riscv_float_abi_double", "1");
  } else {
    define_simple(ctx, "__x86_64__", "1");
    define_simple(ctx, "__x86_64", "1");
    define_simple(ctx, "__amd64__", "1");
    define_simple(ctx, "__amd64", "1");
  }

  for (int i = 0; i < ctx->opts->defines.len; ++i) {
    const char *d = (const char *)ctx->opts->defines.items[i];
    const char *eq = strchr(d, '=');
    if (!eq) {
      define_simple(ctx, d, "1");
    } else {
      char *nm = arena_strndup(d, (size_t)(eq - d));
      define_simple(ctx, nm, eq + 1);
    }
  }
  for (int i = 0; i < ctx->opts->undefs.len; ++i) {
    const char *u = str_intern((const char *)ctx->opts->undefs.items[i]);
    strmap_del(&ctx->macros, u);
  }
}

static bool is_macro_defined(const CppCtx *ctx, const char *name) {
  if (!name) return false;
  if (strcmp(name, "__FILE__") == 0 || strcmp(name, "__LINE__") == 0 ||
      strcmp(name, "__DATE__") == 0 || strcmp(name, "__TIME__") == 0 ||
      strcmp(name, "__COUNTER__") == 0) {
    return true;
  }
  return strmap_has(&ctx->macros, name);
}

static bool file_exists_reg(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return false;
  return !S_ISDIR(st.st_mode);
}

static char *dirname_of(const char *path) {
  const char *slash = strrchr(path, '/');
  if (!slash) return arena_strdup(".");
  if (slash == path) return arena_strdup("/");
  return arena_strndup(path, (size_t)(slash - path));
}

static const char *resolve_include_path(const CppCtx *ctx, const char *hdr, bool angled,
                                        const char *cur_file, int line) {
  if (hdr[0] == '/' && file_exists_reg(hdr)) return str_intern(hdr);
  if (!angled && cur_file && cur_file[0] != '<') {
    char *dir = dirname_of(cur_file);
    char *cand = arena_fmt("%s/%s", dir, hdr);
    if (file_exists_reg(cand)) return str_intern(cand);
  }
  for (int i = 0; i < ctx->opts->include_dirs.len; ++i) {
    const char *d = (const char *)ctx->opts->include_dirs.items[i];
    char *cand = arena_fmt("%s/%s", d, hdr);
    if (file_exists_reg(cand)) return str_intern(cand);
  }
  if (!ctx->opts->nostdinc) {
    for (int i = 0; i < ctx->opts->system_include_dirs.len; ++i) {
      const char *d = (const char *)ctx->opts->system_include_dirs.items[i];
      char *cand = arena_fmt("%s/%s", d, hdr);
      if (file_exists_reg(cand)) return str_intern(cand);
    }
  }
  diag_error_at(cur_file, line, "'%s' file not found", hdr);
  return NULL;
}

static char *unquote_str_tok(const char *s) {
  const char *a = strchr(s, '"');
  const char *b = strrchr(s, '"');
  if (a && b && b > a) return arena_strndup(a + 1, (size_t)(b - a - 1));
  return arena_strdup(s);
}

static char *quote_str_val(const char *s) {
  StrBuf sb;
  sb_init(&sb);
  sb_putc(&sb, '"');
  for (size_t i = 0; s[i]; ++i) {
    if (s[i] == '\\' || s[i] == '"') sb_putc(&sb, '\\');
    sb_putc(&sb, s[i]);
  }
  sb_putc(&sb, '"');
  char *r = arena_strndup(sb.data, sb.len);
  sb_free(&sb);
  return r;
}

static Token *make_synth_tok(TokenKind kind, const char *text, const Token *site) {
  Token *t = (Token *)arena_alloc(sizeof(Token));
  t->kind = kind;
  t->str = str_intern(text);
  t->len = (int)strlen(t->str);
  t->file = site->file;
  t->line = site->line;
  t->leading_space = site->leading_space;
  t->at_bol = site->at_bol;
  return t;
}

static Token *expand_list(CppCtx *ctx, Token *head, bool in_if_expr);

static Token *stringify_arg(const Token *arg, const Token *site, bool leading_space) {
  StrBuf sb;
  sb_init(&sb);
  sb_putc(&sb, '"');
  bool first = true;
  for (const Token *t = arg; t; t = t->next) {
    if (t->kind == TOK_NL) {
      if (!first && sb.data[sb.len - 1] != ' ') sb_putc(&sb, ' ');
      continue;
    }
    if (!first && t->leading_space && sb.data[sb.len - 1] != ' ') sb_putc(&sb, ' ');
    first = false;
    if (t->kind == TOK_STR || t->kind == TOK_CHAR) {
      for (int i = 0; i < t->len; ++i) {
        char c = t->str[i];
        if (c == '\\' || c == '"') sb_putc(&sb, '\\');
        sb_putc(&sb, c);
      }
    } else {
      sb_append(&sb, t->str, (size_t)t->len);
    }
  }
  while (sb.len > 1 && sb.data[sb.len - 1] == ' ') {
    sb.len--;
    sb.data[sb.len] = '\0';
  }
  sb_putc(&sb, '"');
  Token *res = make_synth_tok(TOK_STR, sb.data, site);
  res->leading_space = leading_space;
  res->at_bol = false;
  sb_free(&sb);
  return res;
}

static Token *apply_token_paste(Token *seq, const Token *site) {
  Token head;
  head.next = NULL;
  Token *cur = &head;

  for (Token *p = seq; p;) {
    if (p->next && p->next->kind == TOK_PUNCT && tok_eq(p->next, "##") && p->next->next) {
      StrBuf sb;
      sb_init(&sb);
      sb_puts(&sb, p->str);
      bool sp = p->leading_space;
      bool bol = p->at_bol;
      p = p->next->next;
      sb_puts(&sb, p->str);
      while (p->next && p->next->kind == TOK_PUNCT && tok_eq(p->next, "##") && p->next->next) {
        p = p->next->next;
        sb_puts(&sb, p->str);
      }
      p = p->next;
      if (sb.len > 0) {
        Token *pasted = lex_string(sb.data, site->file, site->line);
        bool first = true;
        for (Token *pt = pasted; pt && pt->kind != TOK_EOF; pt = pt->next) {
          if (pt->kind == TOK_NL) continue;
          Token *c = clone_tok(pt);
          if (first) {
            c->leading_space = sp;
            c->at_bol = bol;
            first = false;
          }
          cur->next = c;
          cur = c;
        }
      }
      sb_free(&sb);
    } else {
      Token *nxt = p->next;
      if (!(p->kind == TOK_PUNCT && tok_eq(p, "##")) && p->len > 0) {
        p->next = NULL;
        cur->next = p;
        cur = p;
      }
      p = nxt;
    }
  }
  return head.next;
}

static int find_param_idx(const Macro *m, const char *name, bool *out_is_va) {
  *out_is_va = false;
  if (m->is_variadic && (name == m->va_name || strcmp(name, m->va_name) == 0)) {
    *out_is_va = true;
    return m->nparams;
  }
  int idx = 0;
  for (const MacroParam *p = m->params; p; p = p->next, ++idx) {
    if (p->name == name || strcmp(p->name, name) == 0) return idx;
  }
  return -1;
}

static Token *clone_list_with_loc(const Token *src, const Token *site, bool first_space) {
  Token head;
  head.next = NULL;
  Token *cur = &head;
  bool first = true;
  for (const Token *p = src; p; p = p->next) {
    Token *c = clone_tok(p);
    if (first) {
      c->leading_space = first_space;
      c->at_bol = false;
      first = false;
    }
    cur->next = c;
    cur = c;
  }
  (void)site;
  return head.next;
}

static Token *substitute_object(const Macro *m, const Token *site) {
  Token head;
  head.next = NULL;
  Token *cur = &head;
  for (const Token *bt = m->body; bt; bt = bt->next) {
    Token *c = clone_tok(bt);
    c->file = site->file;
    c->line = site->line;
    cur->next = c;
    cur = c;
  }
  Token *res = apply_token_paste(head.next, site);
  HideNode *hs = hideset_add(site->hideset, m->name);
  add_hideset_list(res, hs);
  if (res) {
    res->leading_space = site->leading_space;
    res->at_bol = site->at_bol;
  }
  return res;
}

static Token *substitute_func(CppCtx *ctx, const Macro *m, const Token *site,
                              const Token *rparen_tok, Token **raw_args, int nargs,
                              bool in_if_expr) {
  int total_slots = m->nparams + (m->is_variadic ? 1 : 0);
  Token **slot_raw = (Token **)arena_alloc((size_t)(total_slots + 1) * sizeof(Token *));
  Token **slot_exp = (Token **)arena_alloc((size_t)(total_slots + 1) * sizeof(Token *));
  bool *slot_exp_ready = (bool *)arena_alloc((size_t)(total_slots + 1) * sizeof(bool));

  for (int i = 0; i < m->nparams; ++i) {
    slot_raw[i] = (i < nargs) ? raw_args[i] : NULL;
  }
  bool va_empty = true;
  if (m->is_variadic) {
    Token va_head;
    va_head.next = NULL;
    Token *vc = &va_head;
    for (int i = m->nparams; i < nargs; ++i) {
      if (i > m->nparams) {
        Token *comma = make_synth_tok(TOK_PUNCT, ",", site);
        comma->leading_space = false;
        comma->at_bol = false;
        vc->next = comma;
        vc = comma;
      }
      bool first = true;
      for (const Token *a = raw_args[i]; a; a = a->next) {
        Token *c = clone_tok(a);
        if (first && i > m->nparams) c->leading_space = true;
        first = false;
        vc->next = c;
        vc = c;
      }
    }
    slot_raw[m->nparams] = va_head.next;
    va_empty = (va_head.next == NULL);
  }

  Token stage_head;
  stage_head.next = NULL;
  Token *sc = &stage_head;

  const Token *prev_bt = NULL;
  for (const Token *bt = m->body; bt; prev_bt = bt, bt = bt->next) {
    /* #param stringification */
    if (bt->kind == TOK_PUNCT && tok_eq(bt, "#") && bt->next && bt->next->kind == TOK_IDENT) {
      bool is_va = false;
      int pidx = find_param_idx(m, bt->next->str, &is_va);
      if (pidx >= 0) {
        sc->next = stringify_arg(slot_raw[pidx], site, bt->leading_space);
        sc = sc->next;
        prev_bt = bt->next;
        bt = bt->next;
        continue;
      }
    }
    /* GNU `, ## __VA_ARGS__` comma elision */
    if (m->is_variadic && bt->kind == TOK_PUNCT && tok_eq(bt, ",") && bt->next &&
        bt->next->kind == TOK_PUNCT && tok_eq(bt->next, "##") && bt->next->next &&
        bt->next->next->kind == TOK_IDENT &&
        (bt->next->next->str == m->va_name || strcmp(bt->next->next->str, m->va_name) == 0)) {
      if (!va_empty) {
        Token *comma = clone_tok(bt);
        comma->file = site->file;
        comma->line = site->line;
        sc->next = comma;
        sc = comma;
        int vslot = m->nparams;
        if (!slot_exp_ready[vslot]) {
          slot_exp[vslot] =
              expand_list(ctx, clone_list_with_loc(slot_raw[vslot], site, false), in_if_expr);
          slot_exp_ready[vslot] = true;
        }
        Token *va_copy = clone_list_with_loc(slot_exp[vslot], site, true);
        sc = append_list(sc, va_copy);
        while (sc->next) sc = sc->next;
      }
      bt = bt->next->next;
      continue;
    }

    bool left_paste = (bt->next && bt->next->kind == TOK_PUNCT && tok_eq(bt->next, "##"));
    bool right_paste = (prev_bt && prev_bt->kind == TOK_PUNCT && tok_eq(prev_bt, "##"));

    if (bt->kind == TOK_IDENT) {
      bool is_va = false;
      int pidx = find_param_idx(m, bt->str, &is_va);
      if (pidx >= 0) {
        if (left_paste || right_paste) {
          if (!slot_raw[pidx]) {
            /* Empty placeholder token for ## pasting */
            Token *emp = (Token *)arena_alloc(sizeof(Token));
            emp->kind = TOK_IDENT;
            emp->str = "";
            emp->len = 0;
            emp->file = site->file;
            emp->line = site->line;
            emp->leading_space = bt->leading_space;
            sc->next = emp;
            sc = emp;
          } else {
            Token *rc = clone_list_with_loc(slot_raw[pidx], site, bt->leading_space);
            sc = append_list(sc, rc);
            while (sc->next) sc = sc->next;
          }
        } else {
          if (!slot_exp_ready[pidx]) {
            slot_exp[pidx] =
                expand_list(ctx, clone_list_with_loc(slot_raw[pidx], site, false), in_if_expr);
            slot_exp_ready[pidx] = true;
          }
          Token *ec = clone_list_with_loc(slot_exp[pidx], site, bt->leading_space);
          if (ec) {
            sc = append_list(sc, ec);
            while (sc->next) sc = sc->next;
          }
        }
        continue;
      }
    }

    Token *c = clone_tok(bt);
    c->file = site->file;
    c->line = site->line;
    sc->next = c;
    sc = c;
  }

  Token *res = apply_token_paste(stage_head.next, site);
  HideNode *base_hs = hideset_add(hideset_intersect(site->hideset, rparen_tok->hideset), m->name);
  add_hideset_list(res, base_hs);
  if (res) {
    res->leading_space = site->leading_space;
    res->at_bol = site->at_bol;
  }
  return res;
}

static Token *skip_nl(Token *t) {
  while (t && t->kind == TOK_NL) t = t->next;
  return t;
}

static Token *expand_list(CppCtx *ctx, Token *cur, bool in_if_expr) {
  Token out_head;
  out_head.next = NULL;
  Token *out_tail = &out_head;

  while (cur && cur->kind != TOK_EOF) {
    Token *t = cur;
    cur = cur->next;
    t->next = NULL;

    if (in_if_expr && t->kind == TOK_IDENT && tok_eq(t, "defined")) {
      cur = skip_nl(cur);
      const char *mname = NULL;
      if (cur && cur->kind == TOK_PUNCT && tok_eq(cur, "(")) {
        cur = skip_nl(cur->next);
        if (cur && cur->kind == TOK_IDENT) {
          mname = cur->str;
          cur = skip_nl(cur->next);
        }
        if (cur && tok_eq(cur, ")")) cur = cur->next;
      } else if (cur && cur->kind == TOK_IDENT) {
        mname = cur->str;
        cur = cur->next;
      }
      out_tail->next = make_synth_tok(TOK_NUM, is_macro_defined(ctx, mname) ? "1" : "0", t);
      out_tail = out_tail->next;
      continue;
    }

    if (t->kind != TOK_IDENT || hideset_contains(t->hideset, t->str)) {
      out_tail->next = t;
      out_tail = t;
      continue;
    }

    if (tok_eq(t, "__FILE__")) {
      out_tail->next = make_synth_tok(TOK_STR, quote_str_val(t->file ? t->file : ""), t);
      out_tail = out_tail->next;
      continue;
    }
    if (tok_eq(t, "__LINE__")) {
      out_tail->next = make_synth_tok(TOK_NUM, arena_fmt("%d", t->line), t);
      out_tail = out_tail->next;
      continue;
    }
    if (tok_eq(t, "__DATE__")) {
      out_tail->next = make_synth_tok(TOK_STR, "\"Jan  2 2027\"", t);
      out_tail = out_tail->next;
      continue;
    }
    if (tok_eq(t, "__TIME__")) {
      out_tail->next = make_synth_tok(TOK_STR, "\"00:00:00\"", t);
      out_tail = out_tail->next;
      continue;
    }
    if (tok_eq(t, "__COUNTER__")) {
      out_tail->next = make_synth_tok(TOK_NUM, arena_fmt("%d", ctx->counter++), t);
      out_tail = out_tail->next;
      continue;
    }

    Macro *m = (Macro *)strmap_get(&ctx->macros, t->str);
    if (!m) {
      out_tail->next = t;
      out_tail = t;
      continue;
    }

    if (!m->is_func) {
      Token *repl = substitute_object(m, t);
      cur = append_list(repl, cur);
      continue;
    }

    Token *lp = skip_nl(cur);
    if (!lp || lp->kind != TOK_PUNCT || !tok_eq(lp, "(")) {
      out_tail->next = t;
      out_tail = t;
      continue;
    }

    /* Consume '(' and collect balanced macro arguments */
    cur = lp->next;
    PtrVec args_vec;
    memset(&args_vec, 0, sizeof(args_vec));
    Token arg_head;
    arg_head.next = NULL;
    Token *arg_tail = &arg_head;
    int depth = 0;
    Token *rparen = NULL;

    while (cur && cur->kind != TOK_EOF) {
      Token *a = cur;
      cur = cur->next;
      a->next = NULL;
      if (a->kind == TOK_NL) {
        if (cur) cur->leading_space = true;
        continue;
      }
      if (a->kind == TOK_PUNCT && tok_eq(a, "(")) {
        depth++;
        arg_tail->next = a;
        arg_tail = a;
      } else if (a->kind == TOK_PUNCT && tok_eq(a, ")")) {
        if (depth == 0) {
          rparen = a;
          break;
        }
        depth--;
        arg_tail->next = a;
        arg_tail = a;
      } else if (a->kind == TOK_PUNCT && tok_eq(a, ",") && depth == 0) {
        pvec_push(&args_vec, arg_head.next);
        arg_head.next = NULL;
        arg_tail = &arg_head;
      } else {
        arg_tail->next = a;
        arg_tail = a;
      }
    }
    if (!rparen) diag_error_tok(t, "unterminated macro invocation '%s'", m->name);

    if (arg_head.next != NULL || args_vec.len > 0 || m->nparams > 0 || m->is_variadic) {
      if (!(m->nparams == 0 && !m->is_variadic && args_vec.len == 0 && arg_head.next == NULL)) {
        pvec_push(&args_vec, arg_head.next);
      }
    }

    Token *repl = substitute_func(ctx, m, t, rparen, (Token **)args_vec.items, args_vec.len,
                                  in_if_expr);
    cur = append_list(repl, cur);
  }

  return out_head.next;
}

/* =========================================================================
 * #if / #elif 64-bit Constant Expression Evaluator
 * ========================================================================= */
typedef struct IfVal IfVal;
struct IfVal {
  uint64_t u;
  bool uns;
};

typedef struct IfParser IfParser;
struct IfParser {
  Token *cur;
  const char *file;
  int line;
};

static bool if_eat(IfParser *p, const char *punct) {
  if (p->cur && p->cur->kind == TOK_PUNCT && tok_eq(p->cur, punct)) {
    p->cur = p->cur->next;
    return true;
  }
  return false;
}

static IfVal if_parse_cond(IfParser *p);

static IfVal if_parse_primary(IfParser *p) {
  if (if_eat(p, "(")) {
    IfVal v = if_parse_cond(p);
    if_eat(p, ")");
    return v;
  }
  Token *t = p->cur;
  if (!t) {
    IfVal z = {0, false};
    return z;
  }
  p->cur = t->next;
  if (t->kind == TOK_NUM) {
    bool uns = false;
    for (int i = 0; i < t->len; ++i) {
      if (t->str[i] == 'u' || t->str[i] == 'U') uns = true;
    }
    uint64_t v = 0;
    if (t->len > 2 && t->str[0] == '0' && (t->str[1] == 'b' || t->str[1] == 'B')) {
      for (int i = 2; i < t->len && (t->str[i] == '0' || t->str[i] == '1'); ++i) {
        v = (v << 1) | (uint64_t)(t->str[i] - '0');
      }
    } else {
      v = strtoull(t->str, NULL, 0);
    }
    IfVal res = {v, uns};
    return res;
  }
  if (t->kind == TOK_CHAR) {
    Token tmp = *t;
    tmp.next = NULL;
    finalize_literal_tokens(&tmp);
    IfVal res = {tmp.ival, false};
    return res;
  }
  if (t->kind == TOK_IDENT && tok_eq(t, "true")) {
    IfVal res = {1, false};
    return res;
  }
  IfVal z = {0, false};
  return z;
}

static IfVal if_parse_unary(IfParser *p) {
  if (if_eat(p, "+")) return if_parse_unary(p);
  if (if_eat(p, "-")) {
    IfVal v = if_parse_unary(p);
    v.u = (uint64_t)(-(int64_t)v.u);
    return v;
  }
  if (if_eat(p, "~")) {
    IfVal v = if_parse_unary(p);
    v.u = ~v.u;
    return v;
  }
  if (if_eat(p, "!")) {
    IfVal v = if_parse_unary(p);
    IfVal r = {v.u == 0 ? 1ULL : 0ULL, false};
    return r;
  }
  return if_parse_primary(p);
}

static IfVal if_parse_mul(IfParser *p) {
  IfVal l = if_parse_unary(p);
  for (;;) {
    if (if_eat(p, "*")) {
      IfVal r = if_parse_unary(p);
      l.u = l.u * r.u;
      l.uns = l.uns || r.uns;
    } else if (if_eat(p, "/")) {
      IfVal r = if_parse_unary(p);
      bool u = l.uns || r.uns;
      if (r.u == 0) l.u = 0;
      else if (u) l.u = l.u / r.u;
      else {
        int64_t a = (int64_t)l.u, b = (int64_t)r.u;
        l.u = (uint64_t)((a == INT64_MIN && b == -1) ? INT64_MIN : (a / b));
      }
      l.uns = u;
    } else if (if_eat(p, "%")) {
      IfVal r = if_parse_unary(p);
      bool u = l.uns || r.uns;
      if (r.u == 0) l.u = 0;
      else if (u) l.u = l.u % r.u;
      else {
        int64_t a = (int64_t)l.u, b = (int64_t)r.u;
        l.u = (uint64_t)((a == INT64_MIN && b == -1) ? 0 : (a % b));
      }
      l.uns = u;
    } else {
      break;
    }
  }
  return l;
}

static IfVal if_parse_add(IfParser *p) {
  IfVal l = if_parse_mul(p);
  for (;;) {
    if (if_eat(p, "+")) {
      IfVal r = if_parse_mul(p);
      l.u += r.u;
      l.uns = l.uns || r.uns;
    } else if (if_eat(p, "-")) {
      IfVal r = if_parse_mul(p);
      l.u -= r.u;
      l.uns = l.uns || r.uns;
    } else {
      break;
    }
  }
  return l;
}

static IfVal if_parse_shift(IfParser *p) {
  IfVal l = if_parse_add(p);
  for (;;) {
    if (if_eat(p, "<<")) {
      IfVal r = if_parse_add(p);
      l.u = l.u << (r.u & 63);
    } else if (if_eat(p, ">>")) {
      IfVal r = if_parse_add(p);
      l.u = l.uns ? (l.u >> (r.u & 63)) : (uint64_t)((int64_t)l.u >> (r.u & 63));
    } else {
      break;
    }
  }
  return l;
}

static IfVal if_parse_rel(IfParser *p) {
  IfVal l = if_parse_shift(p);
  for (;;) {
    if (if_eat(p, "<")) {
      IfVal r = if_parse_shift(p);
      bool u = l.uns || r.uns;
      l.u = (u ? (l.u < r.u) : ((int64_t)l.u < (int64_t)r.u)) ? 1ULL : 0ULL;
      l.uns = false;
    } else if (if_eat(p, "<=")) {
      IfVal r = if_parse_shift(p);
      bool u = l.uns || r.uns;
      l.u = (u ? (l.u <= r.u) : ((int64_t)l.u <= (int64_t)r.u)) ? 1ULL : 0ULL;
      l.uns = false;
    } else if (if_eat(p, ">")) {
      IfVal r = if_parse_shift(p);
      bool u = l.uns || r.uns;
      l.u = (u ? (l.u > r.u) : ((int64_t)l.u > (int64_t)r.u)) ? 1ULL : 0ULL;
      l.uns = false;
    } else if (if_eat(p, ">=")) {
      IfVal r = if_parse_shift(p);
      bool u = l.uns || r.uns;
      l.u = (u ? (l.u >= r.u) : ((int64_t)l.u >= (int64_t)r.u)) ? 1ULL : 0ULL;
      l.uns = false;
    } else {
      break;
    }
  }
  return l;
}

static IfVal if_parse_eq(IfParser *p) {
  IfVal l = if_parse_rel(p);
  for (;;) {
    if (if_eat(p, "==")) {
      IfVal r = if_parse_rel(p);
      l.u = (l.u == r.u) ? 1ULL : 0ULL;
      l.uns = false;
    } else if (if_eat(p, "!=")) {
      IfVal r = if_parse_rel(p);
      l.u = (l.u != r.u) ? 1ULL : 0ULL;
      l.uns = false;
    } else {
      break;
    }
  }
  return l;
}

static IfVal if_parse_band(IfParser *p) {
  IfVal l = if_parse_eq(p);
  while (if_eat(p, "&")) {
    IfVal r = if_parse_eq(p);
    l.u &= r.u;
    l.uns = l.uns || r.uns;
  }
  return l;
}

static IfVal if_parse_bxor(IfParser *p) {
  IfVal l = if_parse_band(p);
  while (if_eat(p, "^")) {
    IfVal r = if_parse_band(p);
    l.u ^= r.u;
    l.uns = l.uns || r.uns;
  }
  return l;
}

static IfVal if_parse_bor(IfParser *p) {
  IfVal l = if_parse_bxor(p);
  while (if_eat(p, "|")) {
    IfVal r = if_parse_bxor(p);
    l.u |= r.u;
    l.uns = l.uns || r.uns;
  }
  return l;
}

static IfVal if_parse_land(IfParser *p) {
  IfVal l = if_parse_bor(p);
  while (if_eat(p, "&&")) {
    IfVal r = if_parse_bor(p);
    l.u = (l.u != 0 && r.u != 0) ? 1ULL : 0ULL;
    l.uns = false;
  }
  return l;
}

static IfVal if_parse_lor(IfParser *p) {
  IfVal l = if_parse_land(p);
  while (if_eat(p, "||")) {
    IfVal r = if_parse_land(p);
    l.u = (l.u != 0 || r.u != 0) ? 1ULL : 0ULL;
    l.uns = false;
  }
  return l;
}

static IfVal if_parse_cond(IfParser *p) {
  IfVal c = if_parse_lor(p);
  if (if_eat(p, "?")) {
    IfVal t = if_parse_cond(p);
    if (!if_eat(p, ":")) diag_error_at(p->file, p->line, "expected ':' in #if expression");
    IfVal f = if_parse_cond(p);
    IfVal res = {c.u != 0 ? t.u : f.u, t.uns || f.uns};
    return res;
  }
  return c;
}

static bool eval_if_expr(CppCtx *ctx, Token *line_expr, const char *file, int line) {
  /* Pre-pass for __has_builtin / __has_attribute */
  Token pre_head;
  pre_head.next = NULL;
  Token *pc = &pre_head;
  for (Token *t = line_expr; t;) {
    if (t->kind == TOK_IDENT &&
        (tok_eq(t, "__has_builtin") || tok_eq(t, "__has_attribute")) && t->next &&
        tok_eq(t->next, "(")) {
      bool is_attr = tok_eq(t, "__has_attribute");
      Token *arg = t->next->next;
      const char *aname = arg ? arg->str : "";
      Token *end = arg;
      while (end && !tok_eq(end, ")")) end = end->next;
      bool ok = false;
      if (is_attr) {
        ok = (strcmp(aname, "aligned") == 0 || strcmp(aname, "packed") == 0 ||
              strcmp(aname, "__aligned__") == 0 || strcmp(aname, "__packed__") == 0);
      } else {
        ok = (strncmp(aname, "__builtin_", 10) == 0);
      }
      pc->next = make_synth_tok(TOK_NUM, ok ? "1" : "0", t);
      pc = pc->next;
      t = end ? end->next : NULL;
      continue;
    }
    Token *nxt = t->next;
    t->next = NULL;
    pc->next = t;
    pc = t;
    t = nxt;
  }

  Token *exp = expand_list(ctx, pre_head.next, true);
  Token clean_head;
  clean_head.next = NULL;
  Token *cc = &clean_head;
  for (Token *t = exp; t;) {
    Token *nxt = t->next;
    if (t->kind != TOK_NL && t->kind != TOK_EOF) {
      t->next = NULL;
      cc->next = t;
      cc = t;
    }
    t = nxt;
  }
  if (!clean_head.next) return false;
  IfParser parser = {clean_head.next, file, line};
  return if_parse_cond(&parser).u != 0;
}

static void handle_define(CppCtx *ctx, Token *name_tok) {
  if (!name_tok || name_tok->kind != TOK_IDENT) {
    diag_error_tok(name_tok, "expected identifier after #define");
  }
  Macro *m = (Macro *)arena_alloc(sizeof(Macro));
  m->name = name_tok->str;
  m->va_name = str_intern("__VA_ARGS__");
  Token *p = name_tok->next;

  if (p && p->kind == TOK_PUNCT && tok_eq(p, "(") && !p->leading_space) {
    m->is_func = true;
    p = p->next;
    MacroParam param_head;
    param_head.next = NULL;
    MacroParam *ptail = &param_head;
    while (p && !(p->kind == TOK_PUNCT && tok_eq(p, ")"))) {
      if (p->kind == TOK_PUNCT && tok_eq(p, "...")) {
        m->is_variadic = true;
        m->va_name = str_intern("__VA_ARGS__");
        p = p->next;
        break;
      }
      if (p->kind != TOK_IDENT) diag_error_tok(p, "invalid macro parameter name");
      const char *pname = p->str;
      p = p->next;
      if (p && p->kind == TOK_PUNCT && tok_eq(p, "...")) {
        m->is_variadic = true;
        m->va_name = pname;
        p = p->next;
        break;
      }
      MacroParam *mp = (MacroParam *)arena_alloc(sizeof(MacroParam));
      mp->name = pname;
      ptail->next = mp;
      ptail = mp;
      m->nparams++;
      if (p && p->kind == TOK_PUNCT && tok_eq(p, ",")) p = p->next;
    }
    if (!p || !tok_eq(p, ")")) diag_error_tok(name_tok, "missing ')' in #define");
    p = p->next;
    m->params = param_head.next;
  }

  Token bhead;
  bhead.next = NULL;
  Token *btail = &bhead;
  bool first = true;
  for (; p; p = p->next) {
    Token *c = clone_tok(p);
    if (first) {
      c->leading_space = false;
      first = false;
    }
    btail->next = c;
    btail = c;
  }
  m->body = bhead.next;
  strmap_put(&ctx->macros, m->name, m);
}

static Token *process_file_impl(CppCtx *ctx, const char *filepath, int depth) {
  if (depth > 64) diag_error_at(filepath, 1, "#include nested too deeply");
  const char *intern_path = str_intern(filepath);
  if (strmap_has(&ctx->pragma_once, intern_path)) return NULL;

  char *raw = read_entire_file(filepath, NULL);
  if (!raw) diag_error_at(filepath, 1, "cannot open '%s'", filepath);
  Token *cur = lex_string(raw, intern_path, 1);

  CondIf *conds = NULL;
  Token out_head;
  out_head.next = NULL;
  Token *out_tail = &out_head;

  Token chunk_head;
  chunk_head.next = NULL;
  Token *chunk_tail = &chunk_head;

  while (cur && cur->kind != TOK_EOF) {
    bool active = (!conds || conds->active);

    if (cur->at_bol && cur->kind == TOK_PUNCT && tok_eq(cur, "#")) {
      /* Flush active chunk before directive */
      if (chunk_head.next) {
        Token *exp = expand_list(ctx, chunk_head.next, false);
        if (exp) {
          out_tail->next = exp;
          while (out_tail->next) out_tail = out_tail->next;
        }
        chunk_head.next = NULL;
        chunk_tail = &chunk_head;
      }

      Token *hash_tok = cur;
      cur = cur->next;
      Token line_head;
      line_head.next = NULL;
      Token *lt = &line_head;
      while (cur && cur->kind != TOK_NL && cur->kind != TOK_EOF) {
        Token *nxt = cur->next;
        cur->next = NULL;
        lt->next = cur;
        lt = cur;
        cur = nxt;
      }
      if (cur && cur->kind == TOK_NL) cur = cur->next;

      Token *cmd = line_head.next;
      if (!cmd) continue;

      if (tok_eq(cmd, "ifdef") || tok_eq(cmd, "ifndef")) {
        bool parent = active;
        bool cval = false;
        if (parent && cmd->next && cmd->next->kind == TOK_IDENT) {
          bool def = is_macro_defined(ctx, cmd->next->str);
          cval = tok_eq(cmd, "ifdef") ? def : !def;
        }
        CondIf *f = (CondIf *)arena_alloc(sizeof(CondIf));
        f->prev = conds;
        f->parent_active = parent;
        f->branch_taken = parent && cval;
        f->active = parent && cval;
        conds = f;
        continue;
      }
      if (tok_eq(cmd, "if")) {
        bool parent = active;
        bool cval = parent ? eval_if_expr(ctx, cmd->next, intern_path, hash_tok->line) : false;
        CondIf *f = (CondIf *)arena_alloc(sizeof(CondIf));
        f->prev = conds;
        f->parent_active = parent;
        f->branch_taken = parent && cval;
        f->active = parent && cval;
        conds = f;
        continue;
      }
      if (tok_eq(cmd, "elif")) {
        if (!conds) diag_error_tok(hash_tok, "#elif without #if");
        if (!conds->parent_active || conds->branch_taken) {
          conds->active = false;
        } else {
          bool cval = eval_if_expr(ctx, cmd->next, intern_path, hash_tok->line);
          conds->active = cval;
          if (cval) conds->branch_taken = true;
        }
        continue;
      }
      if (tok_eq(cmd, "else")) {
        if (!conds) diag_error_tok(hash_tok, "#else without #if");
        conds->active = conds->parent_active && !conds->branch_taken;
        conds->branch_taken = true;
        continue;
      }
      if (tok_eq(cmd, "endif")) {
        if (!conds) diag_error_tok(hash_tok, "#endif without #if");
        conds = conds->prev;
        continue;
      }

      if (!active) continue;

      if (tok_eq(cmd, "define")) {
        handle_define(ctx, cmd->next);
      } else if (tok_eq(cmd, "undef")) {
        if (cmd->next && cmd->next->kind == TOK_IDENT) strmap_del(&ctx->macros, cmd->next->str);
      } else if (tok_eq(cmd, "include")) {
        Token *inc = cmd->next;
        bool angled = false;
        char *hdr = NULL;
        if (inc && inc->kind == TOK_STR) {
          hdr = unquote_str_tok(inc->str);
        } else if (inc && tok_eq(inc, "<")) {
          angled = true;
          StrBuf sb;
          sb_init(&sb);
          for (Token *p = inc->next; p && !tok_eq(p, ">"); p = p->next) {
            if (p != inc->next && p->leading_space) sb_putc(&sb, ' ');
            sb_puts(&sb, p->str);
          }
          hdr = arena_strndup(sb.data, sb.len);
          sb_free(&sb);
        } else {
          Token *exp = expand_list(ctx, inc, false);
          if (exp && exp->kind == TOK_STR) {
            hdr = unquote_str_tok(exp->str);
          } else if (exp && tok_eq(exp, "<")) {
            angled = true;
            StrBuf sb;
            sb_init(&sb);
            for (Token *p = exp->next; p && !tok_eq(p, ">"); p = p->next) sb_puts(&sb, p->str);
            hdr = arena_strndup(sb.data, sb.len);
            sb_free(&sb);
          } else {
            diag_error_tok(hash_tok, "malformed #include directive");
          }
        }
        const char *resolved = resolve_include_path(ctx, hdr, angled, intern_path, hash_tok->line);
        Token *sub = process_file_impl(ctx, resolved, depth + 1);
        if (sub) {
          out_tail->next = sub;
          while (out_tail->next) out_tail = out_tail->next;
        }
      } else if (tok_eq(cmd, "pragma")) {
        Token *p1 = cmd->next;
        if (p1 && tok_eq(p1, "once")) {
          strmap_put(&ctx->pragma_once, intern_path, (void *)1);
        } else if (p1 && (tok_eq(p1, "push_macro") || tok_eq(p1, "pop_macro")) && p1->next &&
                   tok_eq(p1->next, "(") && p1->next->next && p1->next->next->kind == TOK_STR) {
          const char *mname = str_intern(unquote_str_tok(p1->next->next->str));
          if (tok_eq(p1, "push_macro")) {
            MacroSave *ms = (MacroSave *)arena_alloc(sizeof(MacroSave));
            Macro *cur_m = (Macro *)strmap_get(&ctx->macros, mname);
            if (cur_m) {
              Macro *copy_m = (Macro *)arena_alloc(sizeof(Macro));
              *copy_m = *cur_m;
              ms->saved = copy_m;
            }
            ms->prev = (MacroSave *)strmap_get(&ctx->macro_stack, mname);
            strmap_put(&ctx->macro_stack, mname, ms);
          } else {
            MacroSave *ms = (MacroSave *)strmap_get(&ctx->macro_stack, mname);
            if (ms) {
              strmap_put(&ctx->macro_stack, mname, ms->prev);
              if (ms->saved) strmap_put(&ctx->macros, mname, ms->saved);
              else strmap_del(&ctx->macros, mname);
            }
          }
        }
      } else if (tok_eq(cmd, "error")) {
        StrBuf sb;
        sb_init(&sb);
        for (Token *p = cmd->next; p; p = p->next) {
          if (p != cmd->next && p->leading_space) sb_putc(&sb, ' ');
          sb_puts(&sb, p->str);
        }
        diag_error_tok(hash_tok, "#error %s", sb.data);
      } else if (tok_eq(cmd, "line") && cmd->next) {
        Token *exp = expand_list(ctx, cmd->next, false);
        if (exp && exp->kind == TOK_NUM) {
          int new_ln = atoi(exp->str);
          const char *new_f = intern_path;
          if (exp->next && exp->next->kind == TOK_STR) {
            new_f = str_intern(unquote_str_tok(exp->next->str));
          }
          int delta = new_ln - (cur ? cur->line : hash_tok->line + 1);
          for (Token *q = cur; q; q = q->next) {
            q->line += delta;
            q->file = new_f;
          }
        }
      }
      continue;
    }

    Token *nxt = cur->next;
    if (active) {
      cur->next = NULL;
      chunk_tail->next = cur;
      chunk_tail = cur;
    }
    cur = nxt;
  }

  if (chunk_head.next) {
    Token *exp = expand_list(ctx, chunk_head.next, false);
    if (exp) {
      out_tail->next = exp;
      while (out_tail->next) out_tail = out_tail->next;
    }
  }
  if (conds) diag_error_at(intern_path, 1, "unterminated #if/#ifdef directive");
  return out_head.next;
}

Token *preprocess_file(const char *filepath, const CppOpts *opts) {
  CppCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.opts = opts;
  strmap_init(&ctx.macros);
  strmap_init(&ctx.macro_stack);
  strmap_init(&ctx.pragma_once);
  init_predefined(&ctx);

  Token *body = process_file_impl(&ctx, filepath, 0);
  Token *eof = (Token *)arena_alloc(sizeof(Token));
  eof->kind = TOK_EOF;
  eof->str = str_intern("");
  eof->file = str_intern(filepath);
  eof->line = 1;
  return append_list(body, eof);
}
