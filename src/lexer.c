#include "cc98.h"

bool tok_eq(const Token *t, const char *s) {
  if (!t || !t->str || !s) return false;
  const char *a = t->str;
  if (a == s) return true;
  if (a[0] != s[0]) return false;
  if (a[0] == '\0') return true;
  if (a[1] != s[1]) return false;
  if (a[1] == '\0') return true;
  return strcmp(a + 2, s + 2) == 0;
}

static bool is_ident1(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static bool is_ident2(unsigned char c) {
  return is_ident1(c) || (c >= '0' && c <= '9');
}

static Token *new_tok(TokenKind kind, const char *s, int len, const char *file, int line,
                      bool space, bool bol) {
  Token *t = (Token *)arena_alloc(sizeof(Token));
  t->kind = kind;
  t->str = str_intern_len(s, (size_t)len);
  t->len = len;
  t->file = file;
  t->line = line;
  t->leading_space = space;
  t->at_bol = bol;
  return t;
}

Token *lex_string(const char *raw, const char *filename, int start_line) {
  const char *fname = str_intern(filename ? filename : "<input>");
  size_t raw_len = strlen(raw);
  char *s = (char *)arena_alloc(raw_len + 2);
  int *line_at = (int *)arena_alloc((raw_len + 2) * sizeof(int));

  /* Phase 2: normalize CRLF and splice backslash-newline */
  size_t n = 0;
  int cur_line = start_line;
  for (size_t i = 0; i < raw_len; ++i) {
    if (raw[i] == '\r') {
      if (i + 1 < raw_len && raw[i + 1] == '\n') continue;
      s[n] = '\n';
      line_at[n++] = cur_line++;
      continue;
    }
    if (raw[i] == '\\') {
      if (i + 1 < raw_len && raw[i + 1] == '\n') {
        cur_line++;
        i++;
        continue;
      }
      if (i + 2 < raw_len && raw[i + 1] == '\r' && raw[i + 2] == '\n') {
        cur_line++;
        i += 2;
        continue;
      }
    }
    s[n] = raw[i];
    line_at[n++] = cur_line;
    if (raw[i] == '\n') cur_line++;
  }
  s[n] = '\0';
  line_at[n] = cur_line;

  Token head;
  memset(&head, 0, sizeof(head));
  Token *cur = &head;
  bool bol = true;
  bool space = false;
  size_t i = 0;

  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    int ln = line_at[i];

    if (c == '\n') {
      cur->next = new_tok(TOK_NL, "\n", 1, fname, ln, space, bol);
      cur = cur->next;
      bol = true;
      space = false;
      i++;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
      space = true;
      i++;
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '/') {
      space = true;
      i += 2;
      while (i < n && s[i] != '\n') i++;
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '*') {
      space = true;
      i += 2;
      while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
      if (i + 1 >= n) diag_error_at(fname, ln, "unterminated /* comment");
      i += 2;
      continue;
    }
    /* String or character literal (including wide L"..." / L'...') */
    if (c == '"' || c == '\'' || (c == 'L' && i + 1 < n && (s[i + 1] == '"' || s[i + 1] == '\''))) {
      size_t start = i;
      char quote = (char)c;
      if (c == 'L') {
        i++;
        quote = s[i];
      }
      i++;
      while (i < n && s[i] != quote) {
        if (s[i] == '\\' && i + 1 < n) i += 2;
        else if (s[i] == '\n') break;
        else i++;
      }
      if (i < n && s[i] == quote) i++;
      cur->next = new_tok(quote == '"' ? TOK_STR : TOK_CHAR, s + start, (int)(i - start), fname,
                          ln, space, bol);
      cur = cur->next;
      bol = false;
      space = false;
      continue;
    }
    /* pp-number */
    if ((c >= '0' && c <= '9') ||
        (c == '.' && i + 1 < n && s[i + 1] >= '0' && s[i + 1] <= '9')) {
      size_t start = i++;
      while (i < n) {
        unsigned char d = (unsigned char)s[i];
        if ((d == 'e' || d == 'E' || d == 'p' || d == 'P') && i + 1 < n &&
            (s[i + 1] == '+' || s[i + 1] == '-')) {
          i += 2;
        } else if (is_ident2(d) || d == '.') {
          i++;
        } else {
          break;
        }
      }
      cur->next = new_tok(TOK_NUM, s + start, (int)(i - start), fname, ln, space, bol);
      cur = cur->next;
      bol = false;
      space = false;
      continue;
    }
    /* Identifier */
    if (is_ident1(c)) {
      size_t start = i++;
      while (i < n && is_ident2((unsigned char)s[i])) i++;
      cur->next = new_tok(TOK_IDENT, s + start, (int)(i - start), fname, ln, space, bol);
      cur = cur->next;
      bol = false;
      space = false;
      continue;
    }
    /* Punctuators */
    int plen = 1;
    if (i + 3 <= n && (strncmp(s + i, "...", 3) == 0 || strncmp(s + i, "<<=", 3) == 0 ||
                       strncmp(s + i, ">>=", 3) == 0)) {
      plen = 3;
    } else if (i + 2 <= n) {
      static const char *const p2[] = {"->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&",
                                       "||", "*=", "/=", "%=", "+=", "-=", "&=", "^=", "|=", "##"};
      for (size_t k = 0; k < sizeof(p2) / sizeof(p2[0]); ++k) {
        if (s[i] == p2[k][0] && s[i + 1] == p2[k][1]) {
          plen = 2;
          break;
        }
      }
    }
    cur->next = new_tok(TOK_PUNCT, s + i, plen, fname, ln, space, bol);
    cur = cur->next;
    i += (size_t)plen;
    bol = false;
    space = false;
  }

  cur->next = new_tok(TOK_EOF, "", 0, fname, cur_line, false, bol);
  return head.next;
}

static int hex_val(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int read_escaped_char(const char **pp) {
  const char *p = *pp;
  if (*p >= '0' && *p <= '7') {
    int v = *p++ - '0';
    if (*p >= '0' && *p <= '7') {
      v = (v << 3) + (*p++ - '0');
      if (*p >= '0' && *p <= '7') v = (v << 3) + (*p++ - '0');
    }
    *pp = p;
    return v;
  }
  if (*p == 'x') {
    p++;
    int v = 0;
    while (hex_val((unsigned char)*p) >= 0) {
      v = (v << 4) + hex_val((unsigned char)*p++);
    }
    *pp = p;
    return v & 0xff;
  }
  int c = (unsigned char)*p++;
  *pp = p;
  switch (c) {
    case 'a': return '\a';
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'v': return '\v';
    case 'e': return 27;
    default: return c;
  }
}

static void decode_one_string(const char *raw, StrBuf *out) {
  const char *p = raw;
  if (*p == 'L') p++;
  if (*p == '"') p++;
  while (*p && *p != '"') {
    if (*p == '\\') {
      p++;
      int v = read_escaped_char(&p);
      sb_putc(out, (char)v);
    } else {
      sb_putc(out, *p++);
    }
  }
}

static void convert_pp_number(Token *t) {
  const char *s = t->str;
  bool is_hex = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'));
  bool is_bin = (s[0] == '0' && (s[1] == 'b' || s[1] == 'B'));
  bool has_dot_or_exp = false;
  for (const char *p = s; *p; ++p) {
    if (*p == '.') has_dot_or_exp = true;
    if (!is_hex && (*p == 'e' || *p == 'E')) has_dot_or_exp = true;
    if (is_hex && (*p == 'p' || *p == 'P')) has_dot_or_exp = true;
  }
  if (has_dot_or_exp) {
    char *end = NULL;
    t->fval = strtod(s, &end);
    t->is_float = true;
    if (end && (*end == 'f' || *end == 'F')) {
      t->is_float32 = true;
      t->fval = (double)(float)t->fval;
    }
    return;
  }

  const char *p = s;
  int base = 10;
  if (is_hex) {
    base = 16;
    p += 2;
  } else if (is_bin) {
    base = 2;
    p += 2;
  } else if (s[0] == '0' && s[1] >= '0' && s[1] <= '7') {
    base = 8;
  }

  uint64_t val = 0;
  while (*p) {
    int d = hex_val((unsigned char)*p);
    if (d < 0 || d >= base) break;
    val = val * (uint64_t)base + (uint64_t)d;
    p++;
  }

  bool u = false;
  int lcnt = 0;
  while (*p) {
    if (*p == 'u' || *p == 'U') {
      u = true;
      p++;
    } else if (*p == 'l' || *p == 'L') {
      lcnt++;
      p++;
    } else {
      diag_error_tok(t, "invalid integer literal suffix '%s'", t->str);
    }
  }

  /* C99 LP64 integer constant type determination */
  int rank = (lcnt >= 1) ? 1 : 0; /* on LP64, long and long long are both 64-bit */
  if (rank == 0) {
    if (u) {
      if (val > 0xffffffffULL) rank = 1;
    } else if (base == 10) {
      if (val > 0x7fffffffULL) rank = 1;
    } else {
      if (val > 0xffffffffULL) {
        rank = 1;
        if (val > 0x7fffffffffffffffULL) u = true;
      } else if (val > 0x7fffffffULL) {
        u = true;
      }
    }
  } else if (!u && base != 10 && val > 0x7fffffffffffffffULL) {
    u = true;
  }

  t->ival = val;
  t->is_unsigned = u;
  t->int_rank = rank;
}

Token *finalize_literal_tokens(Token *head) {
  /* 1. Strip TOK_NL tokens */
  Token dummy;
  dummy.next = head;
  Token *prev = &dummy;
  while (prev->next) {
    if (prev->next->kind == TOK_NL) {
      prev->next = prev->next->next;
    } else {
      prev = prev->next;
    }
  }

  /* 2. Merge adjacent TOK_STR tokens and decode literals */
  for (Token *t = dummy.next; t && t->kind != TOK_EOF; t = t->next) {
    if (t->kind == TOK_STR) {
      StrBuf sb;
      sb_init(&sb);
      decode_one_string(t->str, &sb);
      while (t->next && t->next->kind == TOK_STR) {
        decode_one_string(t->next->str, &sb);
        t->next = t->next->next;
      }
      t->str_len = (int)sb.len + 1;
      t->str_bytes = (char *)arena_alloc((size_t)t->str_len);
      if (sb.len > 0) memcpy(t->str_bytes, sb.data, sb.len);
      t->str_bytes[sb.len] = '\0';
      sb_free(&sb);
    } else if (t->kind == TOK_CHAR) {
      const char *p = t->str;
      bool wide = false;
      if (*p == 'L') {
        wide = true;
        p++;
      }
      if (*p == '\'') p++;
      int v = 0;
      if (*p == '\\') {
        p++;
        v = read_escaped_char(&p);
      } else {
        v = wide ? (unsigned char)*p : (signed char)*p;
      }
      t->ival = (uint64_t)(int64_t)v;
      t->int_rank = 0;
    } else if (t->kind == TOK_NUM) {
      convert_pp_number(t);
    }
  }
  return dummy.next;
}

static bool needs_sep(const Token *a, const Token *b) {
  if (!a || !b || a->kind == TOK_NL || b->kind == TOK_NL) return false;
  if (b->leading_space) return true;
  bool aw = (a->kind == TOK_IDENT || a->kind == TOK_NUM);
  bool bw = (b->kind == TOK_IDENT || b->kind == TOK_NUM);
  if (aw && bw) return true;
  if (a->kind == TOK_NUM && (tok_eq(b, ".") || tok_eq(b, "+") || tok_eq(b, "-"))) return true;
  if (tok_eq(a, ".") && b->kind == TOK_NUM) return true;
  if (a->kind == TOK_IDENT && tok_eq(a, "L") && (b->kind == TOK_STR || b->kind == TOK_CHAR))
    return true;
  if (a->kind == TOK_PUNCT && b->kind == TOK_PUNCT && a->len > 0 && b->len > 0) {
    char c1 = a->str[a->len - 1];
    char c2 = b->str[0];
    if (c1 == c2 && (c1 == '+' || c1 == '-' || c1 == '<' || c1 == '>' || c1 == '=' || c1 == '&' ||
                     c1 == '|' || c1 == '#' || c1 == '/' || c1 == '.')) {
      return true;
    }
    if (c2 == '=' && (c1 == '<' || c1 == '>' || c1 == '!' || c1 == '=' || c1 == '+' || c1 == '-' ||
                      c1 == '*' || c1 == '/' || c1 == '%' || c1 == '&' || c1 == '^' || c1 == '|')) {
      return true;
    }
    if (c1 == '-' && c2 == '>') return true;
    if (c1 == '/' && (c2 == '*' || c2 == '/')) return true;
  }
  return false;
}

void render_tokens(const Token *tok, StrBuf *out) {
  const Token *prev = NULL;
  for (const Token *t = tok; t && t->kind != TOK_EOF; t = t->next) {
    if (t->kind == TOK_NL) {
      if (out->len > 0 && out->data[out->len - 1] != '\n') sb_putc(out, '\n');
      prev = t;
      continue;
    }
    if (prev && needs_sep(prev, t)) sb_putc(out, ' ');
    sb_append(out, t->str, (size_t)t->len);
    prev = t;
  }
  if (out->len > 0 && out->data[out->len - 1] != '\n') sb_putc(out, '\n');
}
