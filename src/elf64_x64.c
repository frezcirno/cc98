#include "cc98.h"

/* =========================================================================
 * Self-Contained x86-64 Machine-Code Assembler & ELF64 Relocatable (.o) Writer
 * Directly encodes AT&T x86-64 assembly produced by codegen_x64.c into ELF64
 * without invoking GNU `as`. Returns false on unfamiliar external `.s` syntax.
 * ========================================================================= */

/* Standard ELF64 constants & structures (defined locally so <elf.h> is not required) */
#define EI_NIDENT       16
#define ET_REL          1
#define EM_X86_64       62
#define EV_CURRENT      1

#define SHT_NULL        0
#define SHT_PROGBITS    1
#define SHT_SYMTAB      2
#define SHT_STRTAB      3
#define SHT_RELA        4
#define SHT_NOBITS      8

#define SHF_WRITE       0x1
#define SHF_ALLOC       0x2
#define SHF_EXECINSTR   0x4
#define SHF_INFO_LINK   0x40

#define STB_LOCAL       0
#define STB_GLOBAL      1
#define STT_NOTYPE      0
#define STT_OBJECT      1
#define STT_FUNC        2
#define STT_SECTION     3

#define R_X86_64_64     1
#define R_X86_64_PC32   2
#define R_X86_64_PLT32  4

typedef struct Elf64_Ehdr_c {
  uint8_t  e_ident[EI_NIDENT];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
} Elf64_Ehdr_c;

typedef struct Elf64_Shdr_c {
  uint32_t sh_name;
  uint32_t sh_type;
  uint64_t sh_flags;
  uint64_t sh_addr;
  uint64_t sh_offset;
  uint64_t sh_size;
  uint32_t sh_link;
  uint32_t sh_info;
  uint64_t sh_addralign;
  uint64_t sh_entsize;
} Elf64_Shdr_c;

typedef struct Elf64_Sym_c {
  uint32_t st_name;
  uint8_t  st_info;
  uint8_t  st_other;
  uint16_t st_shndx;
  uint64_t st_value;
  uint64_t st_size;
} Elf64_Sym_c;

typedef struct Elf64_Rela_c {
  uint64_t r_offset;
  uint64_t r_info;
  int64_t  r_addend;
} Elf64_Rela_c;

enum { SEC_TEXT = 1, SEC_DATA = 2, SEC_RODATA = 3, SEC_BSS = 4, SEC_NOTE = 5 };

typedef struct ByteBuf ByteBuf;
struct ByteBuf {
  uint8_t *data;
  size_t len;
  size_t cap;
  size_t max_align;
};

static void bb_put1(ByteBuf *b, uint8_t v) {
  if (b->len + 1 > b->cap) {
    size_t nc = b->cap == 0 ? 1024 : b->cap * 2;
    b->data = (uint8_t *)arena_realloc(b->data, b->cap, nc);
    b->cap = nc;
  }
  b->data[b->len++] = v;
}

static void bb_put2(ByteBuf *b, uint16_t v) {
  bb_put1(b, (uint8_t)(v & 0xff));
  bb_put1(b, (uint8_t)((v >> 8) & 0xff));
}

static void bb_put4(ByteBuf *b, uint32_t v) {
  bb_put1(b, (uint8_t)(v & 0xff));
  bb_put1(b, (uint8_t)((v >> 8) & 0xff));
  bb_put1(b, (uint8_t)((v >> 16) & 0xff));
  bb_put1(b, (uint8_t)((v >> 24) & 0xff));
}

static void bb_put8(ByteBuf *b, uint64_t v) {
  bb_put4(b, (uint32_t)(v & 0xffffffffu));
  bb_put4(b, (uint32_t)(v >> 32));
}

static void bb_pad(ByteBuf *b, size_t al, uint8_t fill) {
  if (al > b->max_align) b->max_align = al;
  if (al <= 1) return;
  while ((b->len & (al - 1)) != 0) bb_put1(b, fill);
}

typedef struct AsmSym AsmSym;
struct AsmSym {
  const char *name;
  int sec;          /* 0 = undefined, SEC_TEXT..SEC_BSS */
  uint64_t offset;
  uint64_t size;
  bool is_global;
  int stt_type;     /* STT_NOTYPE, STT_FUNC, STT_OBJECT */
  int elf_sym_idx;
};

typedef enum {
  FIX_REL32_BR = 1,   /* jmp / jcc target in .text (resolved locally if same section) */
  FIX_SHORT_BR,       /* relaxed 2-byte rel8 jmp/jcc (already patched during relaxation) */
  FIX_PLT32_CALL,     /* call target */
  FIX_RIP_PC32,       /* sym+addend(%rip) -> disp32 at offset, r_addend = addend - next_disp */
  FIX_ABS64,          /* .quad sym+addend in .data/.rodata */
  FIX_DIFF32          /* .long symA - symB in .rodata jump tables */
} FixKind;

typedef struct Fixup Fixup;
struct Fixup {
  FixKind kind;
  int sec;
  int br_cc;          /* -1 for jmp, 0..15 for j<cc> */
  size_t patch_off;
  int next_rip_delta; /* bytes from patch_off to end of instruction (usually 4; >4 if imm follows!) */
  const char *sym;
  const char *sym_sub; /* for FIX_DIFF32 */
  int64_t addend;
};

typedef struct AsmCtx AsmCtx;
struct AsmCtx {
  ByteBuf secs[6]; /* [1]=text, [2]=data, [3]=rodata, [4]=bss (len only), [5]=note */
  int cur_sec;
  bool has_mid_text_align;
  StrMap sym_map;  /* name -> AsmSym* */
  PtrVec syms;     /* AsmSym* in creation order */
  PtrVec fixups;   /* Fixup* */
};

static AsmSym *get_or_create_sym(AsmCtx *ctx, const char *raw_name) {
  const char *nm = str_intern(raw_name);
  AsmSym *s = (AsmSym *)strmap_get(&ctx->sym_map, nm);
  if (!s) {
    s = (AsmSym *)arena_alloc(sizeof(AsmSym));
    s->name = nm;
    strmap_put(&ctx->sym_map, nm, s);
    pvec_push(&ctx->syms, s);
  }
  return s;
}

static void add_fixup(AsmCtx *ctx, FixKind kind, int sec, size_t off, int rip_delta,
                      const char *sym, const char *sym_sub, int64_t addend) {
  Fixup *f = (Fixup *)arena_alloc(sizeof(Fixup));
  f->kind = kind;
  f->sec = sec;
  f->patch_off = off;
  f->next_rip_delta = rip_delta;
  f->sym = str_intern(sym);
  f->sym_sub = sym_sub ? str_intern(sym_sub) : NULL;
  f->addend = addend;
  pvec_push(&ctx->fixups, f);
}

/* =========================================================================
 * Operand Parser & x86-64 ModRM/SIB/REX Helpers
 * ========================================================================= */
typedef enum { OPND_REG = 1, OPND_XMM, OPND_IMM, OPND_MEM, OPND_LABEL } OpndKind;

typedef struct AsmOpnd AsmOpnd;
struct AsmOpnd {
  OpndKind kind;
  int reg;       /* 0..15 */
  int reg_bits;  /* 8, 16, 32, 64 */
  bool high_byte;/* false; %sil/%dil/%bpl/%spl need REX */
  bool needs_rex8;
  int64_t imm;

  /* OPND_MEM: disp(base, index, scale) or sym+disp(%rip) */
  bool is_rip;
  const char *sym;
  int64_t disp;
  int base_reg;  /* -1 if none */
  int idx_reg;   /* -1 if none */
  int scale;     /* 1, 2, 4, 8 */
  bool indirect_star;
};

static bool parse_reg_name(const char *s, int *out_reg, int *out_bits, bool *out_rex8,
                           bool *out_is_xmm) {
  *out_rex8 = false;
  *out_is_xmm = false;
  if (s[0] != '%') return false;
  const char *r = s + 1;
  if (strncmp(r, "xmm", 3) == 0 && r[3] >= '0' && r[3] <= '9') {
    int n = atoi(r + 3);
    if (n >= 0 && n <= 15) {
      *out_reg = n;
      *out_bits = 128;
      *out_is_xmm = true;
      return true;
    }
    return false;
  }
  static const struct {
    const char *nm;
    int id;
    int bits;
    bool rex8;
  } tab[] = {
      {"rax", 0, 64, 0},  {"rcx", 1, 64, 0},  {"rdx", 2, 64, 0},  {"rbx", 3, 64, 0},
      {"rsp", 4, 64, 0},  {"rbp", 5, 64, 0},  {"rsi", 6, 64, 0},  {"rdi", 7, 64, 0},
      {"r8", 8, 64, 0},   {"r9", 9, 64, 0},   {"r10", 10, 64, 0}, {"r11", 11, 64, 0},
      {"r12", 12, 64, 0}, {"r13", 13, 64, 0}, {"r14", 14, 64, 0}, {"r15", 15, 64, 0},
      {"eax", 0, 32, 0},  {"ecx", 1, 32, 0},  {"edx", 2, 32, 0},  {"ebx", 3, 32, 0},
      {"esp", 4, 32, 0},  {"ebp", 5, 32, 0},  {"esi", 6, 32, 0},  {"edi", 7, 32, 0},
      {"r8d", 8, 32, 0},  {"r9d", 9, 32, 0},  {"r10d", 10, 32, 0},{"r11d", 11, 32, 0},
      {"r12d", 12, 32, 0},{"r13d", 13, 32, 0},{"r14d", 14, 32, 0},{"r15d", 15, 32, 0},
      {"ax", 0, 16, 0},   {"cx", 1, 16, 0},   {"dx", 2, 16, 0},   {"bx", 3, 16, 0},
      {"sp", 4, 16, 0},   {"bp", 5, 16, 0},   {"si", 6, 16, 0},   {"di", 7, 16, 0},
      {"r8w", 8, 16, 0},  {"r9w", 9, 16, 0},  {"r10w", 10, 16, 0},{"r11w", 11, 16, 0},
      {"r12w", 12, 16, 0},{"r13w", 13, 16, 0},{"r14w", 14, 16, 0},{"r15w", 15, 16, 0},
      {"al", 0, 8, 0},    {"cl", 1, 8, 0},    {"dl", 2, 8, 0},    {"bl", 3, 8, 0},
      {"spl", 4, 8, 1},   {"bpl", 5, 8, 1},   {"sil", 6, 8, 1},   {"dil", 7, 8, 1},
      {"r8b", 8, 8, 0},   {"r9b", 9, 8, 0},   {"r10b", 10, 8, 0}, {"r11b", 11, 8, 0},
      {"r12b", 12, 8, 0}, {"r13b", 13, 8, 0}, {"r14b", 14, 8, 0}, {"r15b", 15, 8, 0}};
  for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); ++i) {
    if (strcmp(r, tab[i].nm) == 0) {
      *out_reg = tab[i].id;
      *out_bits = tab[i].bits;
      *out_rex8 = tab[i].rex8;
      return true;
    }
  }
  return false;
}

static char *trim_ws(char *s) {
  while (*s == ' ' || *s == '\t' || *s == '\r') s++;
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = '\0';
  return s;
}

static void parse_sym_plus_addend(const char *expr, const char **out_sym, int64_t *out_add) {
  const char *plus = strchr(expr, '+');
  const char *minus = (expr[0] == '-') ? strchr(expr + 1, '-') : strchr(expr, '-');
  const char *sep = plus ? plus : minus;
  if (!sep) {
    char *end = NULL;
    long long v = strtoll(expr, &end, 0);
    if (end && *end == '\0' && expr[0] != '\0') {
      *out_sym = NULL;
      *out_add = (int64_t)v;
      return;
    }
    *out_sym = str_intern(expr);
    *out_add = 0;
    return;
  }
  *out_sym = str_intern_len(expr, (size_t)(sep - expr));
  *out_add = (int64_t)strtoll(sep, NULL, 0);
}

static bool parse_operand(char *raw, AsmOpnd *o) {
  memset(o, 0, sizeof(*o));
  o->base_reg = -1;
  o->idx_reg = -1;
  o->scale = 1;
  char *s = trim_ws(raw);
  if (*s == '*') {
    o->indirect_star = true;
    s = trim_ws(s + 1);
  }
  if (*s == '$') {
    o->kind = OPND_IMM;
    o->imm = (int64_t)strtoll(s + 1, NULL, 0);
    return true;
  }
  if (*s == '%') {
    bool rex8 = false, is_xmm = false;
    int r = 0, bits = 0;
    if (!parse_reg_name(s, &r, &bits, &rex8, &is_xmm)) return false;
    o->kind = is_xmm ? OPND_XMM : OPND_REG;
    o->reg = r;
    o->reg_bits = bits;
    o->needs_rex8 = rex8;
    return true;
  }
  char *lp = strchr(s, '(');
  if (lp) {
    char *rp = strchr(lp, ')');
    if (!rp) return false;
    *lp = '\0';
    *rp = '\0';
    char *disp_str = trim_ws(s);
    char *inside = trim_ws(lp + 1);
    o->kind = OPND_MEM;
    if (disp_str[0] != '\0') {
      const char *sym = NULL;
      int64_t add = 0;
      parse_sym_plus_addend(disp_str, &sym, &add);
      o->sym = sym;
      o->disp = add;
    }
    if (strcmp(inside, "%rip") == 0) {
      o->is_rip = true;
      return o->sym != NULL;
    }
    /* Parse `base` or `base, index, scale` */
    char *c1 = strchr(inside, ',');
    if (!c1) {
      int r = 0, bits = 0; bool rx = false, xm = false;
      if (!parse_reg_name(trim_ws(inside), &r, &bits, &rx, &xm) || xm) return false;
      o->base_reg = r;
      return true;
    }
    *c1 = '\0';
    char *b_s = trim_ws(inside);
    char *rest = c1 + 1;
    char *c2 = strchr(rest, ',');
    char *i_s = rest;
    char *sc_s = NULL;
    if (c2) {
      *c2 = '\0';
      sc_s = trim_ws(c2 + 1);
    }
    i_s = trim_ws(i_s);
    if (b_s[0] != '\0') {
      int r = 0, bits = 0; bool rx = false, xm = false;
      if (!parse_reg_name(b_s, &r, &bits, &rx, &xm) || xm) return false;
      o->base_reg = r;
    }
    if (i_s[0] != '\0') {
      int r = 0, bits = 0; bool rx = false, xm = false;
      if (!parse_reg_name(i_s, &r, &bits, &rx, &xm) || xm || r == 4) return false;
      o->idx_reg = r;
    }
    if (sc_s && sc_s[0] != '\0') {
      o->scale = atoi(sc_s);
      if (o->scale != 1 && o->scale != 2 && o->scale != 4 && o->scale != 8) return false;
    }
    return true;
  }

  /* Bare label (branch or call target) */
  o->kind = OPND_LABEL;
  o->sym = str_intern(s);
  return true;
}

static void emit_rex(ByteBuf *b, bool w, int reg_field, int idx_field, int rm_field, bool force_rex) {
  uint8_t rex = 0x40;
  if (w) rex |= 0x08;
  if (reg_field >= 8) rex |= 0x04;
  if (idx_field >= 8) rex |= 0x02;
  if (rm_field >= 8) rex |= 0x01;
  if (rex != 0x40 || force_rex) bb_put1(b, rex);
}

static bool fits_s8(int64_t v) { return v >= -128 && v <= 127; }

/* Emit ModRM + optional SIB + displacement (and register RIP fixup if RIP-relative!).
 * `trailing_imm_bytes` is added to `next_rip_delta` for RIP-relative instructions with an immediate! */
static void emit_modrm_mem(AsmCtx *ctx, ByteBuf *b, int reg_field, const AsmOpnd *m,
                           int trailing_imm_bytes) {
  uint8_t rbits = (uint8_t)(reg_field & 7);
  if (m->is_rip) {
    bb_put1(b, (uint8_t)((0 << 6) | (rbits << 3) | 5));
    size_t patch = b->len;
    bb_put4(b, 0);
    add_fixup(ctx, FIX_RIP_PC32, ctx->cur_sec, patch, 4 + trailing_imm_bytes, m->sym, NULL,
              m->disp);
    return;
  }

  int base = m->base_reg;
  int idx = m->idx_reg;
  int sc_bits = (m->scale == 8) ? 3 : (m->scale == 4) ? 2 : (m->scale == 2) ? 1 : 0;
  bool need_sib = (idx >= 0) || ((base & 7) == 4);

  int mod = 0;
  if (m->disp == 0 && (base & 7) != 5) mod = 0;
  else if (fits_s8(m->disp)) mod = 1;
  else mod = 2;

  if (!need_sib) {
    bb_put1(b, (uint8_t)((mod << 6) | (rbits << 3) | (base & 7)));
  } else {
    bb_put1(b, (uint8_t)((mod << 6) | (rbits << 3) | 4));
    uint8_t ibits = (idx >= 0) ? (uint8_t)(idx & 7) : 4;
    uint8_t bbits = (uint8_t)(base & 7);
    bb_put1(b, (uint8_t)((sc_bits << 6) | (ibits << 3) | bbits));
  }

  if (mod == 1) bb_put1(b, (uint8_t)(int8_t)m->disp);
  else if (mod == 2) bb_put4(b, (uint32_t)(int32_t)m->disp);
}

static void emit_modrm_rr(ByteBuf *b, int reg_field, int rm_field) {
  bb_put1(b, (uint8_t)(0xc0 | ((reg_field & 7) << 3) | (rm_field & 7)));
}

static int parse_cc_code(const char *cc) {
  if (strcmp(cc, "o") == 0) return 0x0;
  if (strcmp(cc, "no") == 0) return 0x1;
  if (strcmp(cc, "b") == 0 || strcmp(cc, "nae") == 0 || strcmp(cc, "c") == 0) return 0x2;
  if (strcmp(cc, "ae") == 0 || strcmp(cc, "nb") == 0 || strcmp(cc, "nc") == 0) return 0x3;
  if (strcmp(cc, "e") == 0 || strcmp(cc, "z") == 0) return 0x4;
  if (strcmp(cc, "ne") == 0 || strcmp(cc, "nz") == 0) return 0x5;
  if (strcmp(cc, "be") == 0 || strcmp(cc, "na") == 0) return 0x6;
  if (strcmp(cc, "a") == 0 || strcmp(cc, "nbe") == 0) return 0x7;
  if (strcmp(cc, "s") == 0) return 0x8;
  if (strcmp(cc, "ns") == 0) return 0x9;
  if (strcmp(cc, "p") == 0 || strcmp(cc, "pe") == 0) return 0xa;
  if (strcmp(cc, "np") == 0 || strcmp(cc, "po") == 0) return 0xb;
  if (strcmp(cc, "l") == 0 || strcmp(cc, "nge") == 0) return 0xc;
  if (strcmp(cc, "ge") == 0 || strcmp(cc, "nl") == 0) return 0xd;
  if (strcmp(cc, "le") == 0 || strcmp(cc, "ng") == 0) return 0xe;
  if (strcmp(cc, "g") == 0 || strcmp(cc, "nle") == 0) return 0xf;
  return -1;
}

static void emit_sse_op(AsmCtx *ctx, ByteBuf *b, uint8_t pref, uint8_t op2, const AsmOpnd *src,
                        const AsmOpnd *dst, bool rex_w) {
  if (pref != 0) bb_put1(b, pref);
  int r = dst->reg;
  int idx = (src->kind == OPND_MEM && src->idx_reg >= 0) ? src->idx_reg : 0;
  int rm = (src->kind == OPND_MEM) ? (src->base_reg >= 0 ? src->base_reg : 0) : src->reg;
  emit_rex(b, rex_w, r, idx, rm, false);
  bb_put1(b, 0x0f);
  bb_put1(b, op2);
  if (src->kind == OPND_MEM) emit_modrm_mem(ctx, b, r, src, 0);
  else emit_modrm_rr(b, r, src->reg);
}

static bool encode_instruction(AsmCtx *ctx, const char *mnem, AsmOpnd *ops, int nops) {
  ByteBuf *b = &ctx->secs[ctx->cur_sec];

  /* 0-operand instructions */
  if (nops == 0) {
    if (strcmp(mnem, "ret") == 0) { bb_put1(b, 0xc3); return true; }
    if (strcmp(mnem, "leave") == 0) { bb_put1(b, 0xc9); return true; }
    if (strcmp(mnem, "cqto") == 0) { bb_put1(b, 0x48); bb_put1(b, 0x99); return true; }
    if (strcmp(mnem, "cltd") == 0) { bb_put1(b, 0x99); return true; }
    if (strcmp(mnem, "nop") == 0) { bb_put1(b, 0x90); return true; }
    return false;
  }

  /* 1-operand instructions */
  if (nops == 1) {
    AsmOpnd *a = &ops[0];
    if (strcmp(mnem, "pushq") == 0 && a->kind == OPND_REG) {
      if (a->reg >= 8) bb_put1(b, 0x41);
      bb_put1(b, (uint8_t)(0x50 + (a->reg & 7)));
      return true;
    }
    if (strcmp(mnem, "popq") == 0 && a->kind == OPND_REG) {
      if (a->reg >= 8) bb_put1(b, 0x41);
      bb_put1(b, (uint8_t)(0x58 + (a->reg & 7)));
      return true;
    }
    if ((strcmp(mnem, "idivl") == 0 || strcmp(mnem, "divl") == 0) && a->kind == OPND_REG) {
      int subop = strcmp(mnem, "divl") == 0 ? 6 : 7;
      emit_rex(b, false, 0, 0, a->reg, false);
      bb_put1(b, 0xf7);
      emit_modrm_rr(b, subop, a->reg);
      return true;
    }
    if ((strcmp(mnem, "negq") == 0 || strcmp(mnem, "notq") == 0 || strcmp(mnem, "mulq") == 0 ||
         strcmp(mnem, "imulq") == 0 || strcmp(mnem, "idivq") == 0 || strcmp(mnem, "divq") == 0) &&
        a->kind == OPND_REG) {
      int subop = strcmp(mnem, "notq") == 0    ? 2
                  : strcmp(mnem, "negq") == 0  ? 3
                  : strcmp(mnem, "mulq") == 0  ? 4
                  : strcmp(mnem, "imulq") == 0 ? 5
                  : strcmp(mnem, "divq") == 0  ? 6
                                               : 7;
      emit_rex(b, true, 0, 0, a->reg, false);
      bb_put1(b, 0xf7);
      emit_modrm_rr(b, subop, a->reg);
      return true;
    }
    if (strncmp(mnem, "set", 3) == 0 && a->kind == OPND_REG) {
      int cc = parse_cc_code(mnem + 3);
      if (cc < 0) return false;
      emit_rex(b, false, 0, 0, a->reg, a->needs_rex8);
      bb_put1(b, 0x0f);
      bb_put1(b, (uint8_t)(0x90 + cc));
      emit_modrm_rr(b, 0, a->reg);
      return true;
    }
    if (strcmp(mnem, "jmp") == 0) {
      if (a->indirect_star && a->kind == OPND_REG) {
        if (a->reg >= 8) bb_put1(b, 0x41);
        bb_put1(b, 0xff);
        emit_modrm_rr(b, 4, a->reg);
        return true;
      }
      if (a->kind == OPND_LABEL) {
        bb_put1(b, 0xe9);
        size_t patch = b->len;
        bb_put4(b, 0);
        add_fixup(ctx, FIX_REL32_BR, ctx->cur_sec, patch, 4, a->sym, NULL, 0);
        ((Fixup *)ctx->fixups.items[ctx->fixups.len - 1])->br_cc = -1;
        return true;
      }
      return false;
    }
    if (mnem[0] == 'j' && a->kind == OPND_LABEL) {
      int cc = parse_cc_code(mnem + 1);
      if (cc < 0) return false;
      bb_put1(b, 0x0f);
      bb_put1(b, (uint8_t)(0x80 + cc));
      size_t patch = b->len;
      bb_put4(b, 0);
      add_fixup(ctx, FIX_REL32_BR, ctx->cur_sec, patch, 4, a->sym, NULL, 0);
      ((Fixup *)ctx->fixups.items[ctx->fixups.len - 1])->br_cc = cc;
      return true;
    }
    if (strcmp(mnem, "call") == 0) {
      if (a->indirect_star && a->kind == OPND_REG) {
        if (a->reg >= 8) bb_put1(b, 0x41);
        bb_put1(b, 0xff);
        emit_modrm_rr(b, 2, a->reg);
        return true;
      }
      if (a->kind == OPND_LABEL) {
        bb_put1(b, 0xe8);
        size_t patch = b->len;
        bb_put4(b, 0);
        add_fixup(ctx, FIX_PLT32_CALL, ctx->cur_sec, patch, 4, a->sym, NULL, 0);
        return true;
      }
      return false;
    }
    return false;
  }

  /* 3-operand instruction: `imulq $imm, src_reg, dst_reg` */
  if (nops == 3 && strcmp(mnem, "imulq") == 0 && ops[0].kind == OPND_IMM &&
      ops[1].kind == OPND_REG && ops[2].kind == OPND_REG) {
    emit_rex(b, true, ops[2].reg, 0, ops[1].reg, false);
    if (fits_s8(ops[0].imm)) {
      bb_put1(b, 0x6b);
      emit_modrm_rr(b, ops[2].reg, ops[1].reg);
      bb_put1(b, (uint8_t)(int8_t)ops[0].imm);
    } else {
      bb_put1(b, 0x69);
      emit_modrm_rr(b, ops[2].reg, ops[1].reg);
      bb_put4(b, (uint32_t)(int32_t)ops[0].imm);
    }
    return true;
  }
  if (nops == 3) {
    /* pshufd $imm8, xmm/m128, xmm */
    if (strcmp(mnem, "pshufd") == 0 && ops[0].kind == OPND_IMM &&
        (ops[1].kind == OPND_XMM || ops[1].kind == OPND_MEM) && ops[2].kind == OPND_XMM) {
      bb_put1(b, 0x66);
      int r = ops[2].reg;
      int idx = (ops[1].kind == OPND_MEM && ops[1].idx_reg >= 0) ? ops[1].idx_reg : 0;
      int rm = (ops[1].kind == OPND_MEM) ? (ops[1].base_reg >= 0 ? ops[1].base_reg : 0) : ops[1].reg;
      emit_rex(b, false, r, idx, rm, false);
      bb_put1(b, 0x0f);
      bb_put1(b, 0x70);
      if (ops[1].kind == OPND_MEM) emit_modrm_mem(ctx, b, r, &ops[1], 1);
      else emit_modrm_rr(b, r, ops[1].reg);
      bb_put1(b, (uint8_t)(ops[0].imm & 0xff));
      return true;
    }
    return false;
  }
  if (nops != 2) return false;

  AsmOpnd *src = &ops[0];
  AsmOpnd *dst = &ops[1];

  /* movabsq $imm64, %r64 */
  if (strcmp(mnem, "movabsq") == 0 && src->kind == OPND_IMM && dst->kind == OPND_REG) {
    emit_rex(b, true, 0, 0, dst->reg, false);
    bb_put1(b, (uint8_t)(0xb8 + (dst->reg & 7)));
    bb_put8(b, (uint64_t)src->imm);
    return true;
  }

  /* movq (GPR, XMM, Mem, Imm32) */
  if (strcmp(mnem, "movq") == 0) {
    if (src->kind == OPND_IMM && dst->kind == OPND_REG) {
      emit_rex(b, true, 0, 0, dst->reg, false);
      bb_put1(b, 0xc7);
      emit_modrm_rr(b, 0, dst->reg);
      bb_put4(b, (uint32_t)(int32_t)src->imm);
      return true;
    }
    if (src->kind == OPND_IMM && dst->kind == OPND_MEM) {
      emit_rex(b, true, 0, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0xc7);
      emit_modrm_mem(ctx, b, 0, dst, 4);
      bb_put4(b, (uint32_t)(int32_t)src->imm);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_REG) {
      emit_rex(b, true, src->reg, 0, dst->reg, false);
      bb_put1(b, 0x89);
      emit_modrm_rr(b, src->reg, dst->reg);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_MEM) {
      emit_rex(b, true, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x89);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    if (src->kind == OPND_MEM && dst->kind == OPND_REG) {
      emit_rex(b, true, dst->reg, src->idx_reg >= 0 ? src->idx_reg : 0,
               src->base_reg >= 0 ? src->base_reg : 0, false);
      bb_put1(b, 0x8b);
      emit_modrm_mem(ctx, b, dst->reg, src, 0);
      return true;
    }
    /* GPR <-> XMM & XMM <-> XMM/Mem */
    if (src->kind == OPND_REG && dst->kind == OPND_XMM) {
      bb_put1(b, 0x66);
      emit_rex(b, true, dst->reg, 0, src->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x6e);
      emit_modrm_rr(b, dst->reg, src->reg);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_REG) {
      bb_put1(b, 0x66);
      emit_rex(b, true, src->reg, 0, dst->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x7e);
      emit_modrm_rr(b, src->reg, dst->reg);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_XMM) {
      emit_sse_op(ctx, b, 0xf3, 0x7e, src, dst, false);
      return true;
    }
    if (src->kind == OPND_MEM && dst->kind == OPND_XMM) {
      emit_sse_op(ctx, b, 0xf3, 0x7e, src, dst, false);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_MEM) {
      bb_put1(b, 0x66);
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x0f); bb_put1(b, 0xd6);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    return false;
  }

  /* movd (32-bit GPR <-> XMM) */
  if (strcmp(mnem, "movd") == 0) {
    if (src->kind == OPND_REG && dst->kind == OPND_XMM) {
      bb_put1(b, 0x66);
      emit_rex(b, false, dst->reg, 0, src->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x6e);
      emit_modrm_rr(b, dst->reg, src->reg);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_REG) {
      bb_put1(b, 0x66);
      emit_rex(b, false, src->reg, 0, dst->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x7e);
      emit_modrm_rr(b, src->reg, dst->reg);
      return true;
    }
    return false;
  }

  /* movl / movw / movb */
  if (strcmp(mnem, "movl") == 0) {
    if (src->kind == OPND_IMM && dst->kind == OPND_REG) {
      emit_rex(b, false, 0, 0, dst->reg, false);
      bb_put1(b, (uint8_t)(0xb8 + (dst->reg & 7)));
      bb_put4(b, (uint32_t)src->imm);
      return true;
    }
    if (src->kind == OPND_IMM && dst->kind == OPND_MEM) {
      emit_rex(b, false, 0, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0xc7);
      emit_modrm_mem(ctx, b, 0, dst, 4);
      bb_put4(b, (uint32_t)src->imm);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_REG) {
      emit_rex(b, false, src->reg, 0, dst->reg, false);
      bb_put1(b, 0x89);
      emit_modrm_rr(b, src->reg, dst->reg);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_MEM) {
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x89);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    if (src->kind == OPND_MEM && dst->kind == OPND_REG) {
      emit_rex(b, false, dst->reg, src->idx_reg >= 0 ? src->idx_reg : 0,
               src->base_reg >= 0 ? src->base_reg : 0, false);
      bb_put1(b, 0x8b);
      emit_modrm_mem(ctx, b, dst->reg, src, 0);
      return true;
    }
    return false;
  }

  if (strcmp(mnem, "movw") == 0) {
    if (src->kind == OPND_IMM && dst->kind == OPND_MEM) {
      bb_put1(b, 0x66);
      emit_rex(b, false, 0, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0xc7);
      emit_modrm_mem(ctx, b, 0, dst, 2);
      bb_put2(b, (uint16_t)src->imm);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_MEM) {
      bb_put1(b, 0x66);
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x89);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    return false;
  }

  if (strcmp(mnem, "movb") == 0) {
    if (src->kind == OPND_IMM && dst->kind == OPND_MEM) {
      emit_rex(b, false, 0, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0xc6);
      emit_modrm_mem(ctx, b, 0, dst, 1);
      bb_put1(b, (uint8_t)src->imm);
      return true;
    }
    if (src->kind == OPND_REG && dst->kind == OPND_MEM) {
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, src->needs_rex8);
      bb_put1(b, 0x88);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    return false;
  }

  /* Sign / zero extending moves */
  if ((strcmp(mnem, "movslq") == 0 || strcmp(mnem, "movzbq") == 0 || strcmp(mnem, "movzbl") == 0 ||
       strcmp(mnem, "movsbq") == 0 || strcmp(mnem, "movzwq") == 0 || strcmp(mnem, "movzwl") == 0 ||
       strcmp(mnem, "movswq") == 0) &&
      dst->kind == OPND_REG) {
    bool w64 = (mnem[strlen(mnem) - 1] == 'q');
    bool force_r = (src->kind == OPND_REG && src->needs_rex8);
    int idx = (src->kind == OPND_MEM && src->idx_reg >= 0) ? src->idx_reg : 0;
    int rm = (src->kind == OPND_MEM) ? (src->base_reg >= 0 ? src->base_reg : 0) : src->reg;
    emit_rex(b, w64, dst->reg, idx, rm, force_r);
    if (strcmp(mnem, "movslq") == 0) {
      bb_put1(b, 0x63);
    } else {
      bb_put1(b, 0x0f);
      if (strncmp(mnem, "movzb", 5) == 0) bb_put1(b, 0xb6);
      else if (strncmp(mnem, "movzw", 5) == 0) bb_put1(b, 0xb7);
      else if (strncmp(mnem, "movsb", 5) == 0) bb_put1(b, 0xbe);
      else bb_put1(b, 0xbf);
    }
    if (src->kind == OPND_MEM) emit_modrm_mem(ctx, b, dst->reg, src, 0);
    else emit_modrm_rr(b, dst->reg, src->reg);
    return true;
  }

  /* leaq mem, %r64 */
  if (strcmp(mnem, "leaq") == 0 && src->kind == OPND_MEM && dst->kind == OPND_REG) {
    emit_rex(b, true, dst->reg, src->idx_reg >= 0 ? src->idx_reg : 0,
             src->base_reg >= 0 ? src->base_reg : 0, false);
    bb_put1(b, 0x8d);
    emit_modrm_mem(ctx, b, dst->reg, src, 0);
    return true;
  }

  /* Standard ALU binary ops: add/sub/and/or/xor/cmp across 8/16/32/64-bit reg, imm, and mem */
  {
    int grp = -1;
    int width = 64;
    if (strcmp(mnem, "addq") == 0) grp = 0;
    else if (strcmp(mnem, "orq") == 0) grp = 1;
    else if (strcmp(mnem, "andq") == 0) grp = 4;
    else if (strcmp(mnem, "subq") == 0) grp = 5;
    else if (strcmp(mnem, "xorq") == 0) grp = 6;
    else if (strcmp(mnem, "cmpq") == 0) grp = 7;
    else if (strcmp(mnem, "addl") == 0) { grp = 0; width = 32; }
    else if (strcmp(mnem, "orl") == 0) { grp = 1; width = 32; }
    else if (strcmp(mnem, "andl") == 0) { grp = 4; width = 32; }
    else if (strcmp(mnem, "subl") == 0) { grp = 5; width = 32; }
    else if (strcmp(mnem, "xorl") == 0) { grp = 6; width = 32; }
    else if (strcmp(mnem, "cmpl") == 0) { grp = 7; width = 32; }
    else if (strcmp(mnem, "cmpw") == 0) { grp = 7; width = 16; }
    else if (strcmp(mnem, "orb") == 0) { grp = 1; width = 8; }
    else if (strcmp(mnem, "andb") == 0) { grp = 4; width = 8; }
    else if (strcmp(mnem, "cmpb") == 0) { grp = 7; width = 8; }

    if (grp >= 0 && dst->kind == OPND_REG) {
      if (src->kind == OPND_IMM && width >= 32) {
        emit_rex(b, width == 64, 0, 0, dst->reg, false);
        if (fits_s8(src->imm)) {
          bb_put1(b, 0x83);
          emit_modrm_rr(b, grp, dst->reg);
          bb_put1(b, (uint8_t)(int8_t)src->imm);
        } else {
          bb_put1(b, 0x81);
          emit_modrm_rr(b, grp, dst->reg);
          bb_put4(b, (uint32_t)(int32_t)src->imm);
        }
        return true;
      }
      if (src->kind == OPND_REG) {
        if (width == 16) bb_put1(b, 0x66);
        bool f8 = (width == 8 && (src->needs_rex8 || dst->needs_rex8));
        emit_rex(b, width == 64, src->reg, 0, dst->reg, f8);
        uint8_t op = (uint8_t)((grp << 3) | (width == 8 ? 0 : 1));
        bb_put1(b, op);
        emit_modrm_rr(b, src->reg, dst->reg);
        return true;
      }
      if (src->kind == OPND_MEM) {
        if (width == 16) bb_put1(b, 0x66);
        bool f8 = (width == 8 && dst->needs_rex8);
        emit_rex(b, width == 64, dst->reg, src->idx_reg >= 0 ? src->idx_reg : 0,
                 src->base_reg >= 0 ? src->base_reg : 0, f8);
        uint8_t op = (uint8_t)((grp << 3) | (width == 8 ? 2 : 3));
        bb_put1(b, op);
        emit_modrm_mem(ctx, b, dst->reg, src, 0);
        return true;
      }
    }
    if (grp >= 0 && dst->kind == OPND_MEM) {
      if (src->kind == OPND_IMM) {
        if (width == 16) bb_put1(b, 0x66);
        emit_rex(b, width == 64, 0, dst->idx_reg >= 0 ? dst->idx_reg : 0,
                 dst->base_reg >= 0 ? dst->base_reg : 0, false);
        if (width == 8) {
          bb_put1(b, 0x80);
          emit_modrm_mem(ctx, b, grp, dst, 1);
          bb_put1(b, (uint8_t)src->imm);
        } else if (fits_s8(src->imm)) {
          bb_put1(b, 0x83);
          emit_modrm_mem(ctx, b, grp, dst, 1);
          bb_put1(b, (uint8_t)(int8_t)src->imm);
        } else if (width == 16) {
          bb_put1(b, 0x81);
          emit_modrm_mem(ctx, b, grp, dst, 2);
          bb_put2(b, (uint16_t)src->imm);
        } else {
          bb_put1(b, 0x81);
          emit_modrm_mem(ctx, b, grp, dst, 4);
          bb_put4(b, (uint32_t)(int32_t)src->imm);
        }
        return true;
      }
      if (src->kind == OPND_REG) {
        if (width == 16) bb_put1(b, 0x66);
        bool f8 = (width == 8 && src->needs_rex8);
        emit_rex(b, width == 64, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
                 dst->base_reg >= 0 ? dst->base_reg : 0, f8);
        uint8_t op = (uint8_t)((grp << 3) | (width == 8 ? 0 : 1));
        bb_put1(b, op);
        emit_modrm_mem(ctx, b, src->reg, dst, 0);
        return true;
      }
    }
  }

  /* 2-op imulq */
  if (strcmp(mnem, "imulq") == 0 && dst->kind == OPND_REG) {
    if (src->kind == OPND_REG) {
      emit_rex(b, true, dst->reg, 0, src->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0xaf);
      emit_modrm_rr(b, dst->reg, src->reg);
      return true;
    }
    if (src->kind == OPND_IMM) {
      emit_rex(b, true, dst->reg, 0, dst->reg, false);
      if (fits_s8(src->imm)) {
        bb_put1(b, 0x6b);
        emit_modrm_rr(b, dst->reg, dst->reg);
        bb_put1(b, (uint8_t)(int8_t)src->imm);
      } else {
        bb_put1(b, 0x69);
        emit_modrm_rr(b, dst->reg, dst->reg);
        bb_put4(b, (uint32_t)(int32_t)src->imm);
      }
      return true;
    }
  }

  /* testq / testl reg, reg */
  if ((strcmp(mnem, "testq") == 0 || strcmp(mnem, "testl") == 0) && src->kind == OPND_REG &&
      dst->kind == OPND_REG) {
    emit_rex(b, mnem[4] == 'q', src->reg, 0, dst->reg, false);
    bb_put1(b, 0x85);
    emit_modrm_rr(b, src->reg, dst->reg);
    return true;
  }

  /* Shifts: salq/shlq, shrq, sarq */
  if ((strcmp(mnem, "salq") == 0 || strcmp(mnem, "shlq") == 0 || strcmp(mnem, "shrq") == 0 ||
       strcmp(mnem, "sarq") == 0) &&
      dst->kind == OPND_REG) {
    int sgrp = strcmp(mnem, "shrq") == 0 ? 5 : (strcmp(mnem, "sarq") == 0 ? 7 : 4);
    emit_rex(b, true, 0, 0, dst->reg, false);
    if (src->kind == OPND_IMM) {
      bb_put1(b, 0xc1);
      emit_modrm_rr(b, sgrp, dst->reg);
      bb_put1(b, (uint8_t)(src->imm & 63));
      return true;
    }
    if (src->kind == OPND_REG && src->reg == 1) {
      bb_put1(b, 0xd3);
      emit_modrm_rr(b, sgrp, dst->reg);
      return true;
    }
  }

  /* cmov<cc>q src_reg, dst_reg */
  if (strncmp(mnem, "cmov", 4) == 0 && mnem[strlen(mnem) - 1] == 'q' && src->kind == OPND_REG &&
      dst->kind == OPND_REG) {
    char ccbuf[8];
    size_t clen = strlen(mnem) - 5;
    if (clen >= sizeof(ccbuf)) return false;
    memcpy(ccbuf, mnem + 4, clen);
    ccbuf[clen] = '\0';
    int cc = parse_cc_code(ccbuf);
    if (cc < 0) return false;
    emit_rex(b, true, dst->reg, 0, src->reg, false);
    bb_put1(b, 0x0f);
    bb_put1(b, (uint8_t)(0x40 + cc));
    emit_modrm_rr(b, dst->reg, src->reg);
    return true;
  }

  /* SSE / SSE2 scalar FP & 128-bit integer vector instructions */
  if (strcmp(mnem, "movsd") == 0 || strcmp(mnem, "movss") == 0) {
    uint8_t pf = strcmp(mnem, "movsd") == 0 ? 0xf2 : 0xf3;
    if ((src->kind == OPND_XMM || src->kind == OPND_MEM) && dst->kind == OPND_XMM) {
      emit_sse_op(ctx, b, pf, 0x10, src, dst, false);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_MEM) {
      bb_put1(b, pf);
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x11);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    return false;
  }
  if (strcmp(mnem, "movdqu") == 0 || strcmp(mnem, "movdqa") == 0) {
    uint8_t pf = strcmp(mnem, "movdqu") == 0 ? 0xf3 : 0x66;
    if ((src->kind == OPND_XMM || src->kind == OPND_MEM) && dst->kind == OPND_XMM) {
      emit_sse_op(ctx, b, pf, 0x6f, src, dst, false);
      return true;
    }
    if (src->kind == OPND_XMM && dst->kind == OPND_MEM) {
      bb_put1(b, pf);
      emit_rex(b, false, src->reg, dst->idx_reg >= 0 ? dst->idx_reg : 0,
               dst->base_reg >= 0 ? dst->base_reg : 0, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x7f);
      emit_modrm_mem(ctx, b, src->reg, dst, 0);
      return true;
    }
    return false;
  }

  if (dst->kind == OPND_XMM && (src->kind == OPND_XMM || src->kind == OPND_MEM)) {
    if (strcmp(mnem, "addsd") == 0) { emit_sse_op(ctx, b, 0xf2, 0x58, src, dst, false); return true; }
    if (strcmp(mnem, "addss") == 0) { emit_sse_op(ctx, b, 0xf3, 0x58, src, dst, false); return true; }
    if (strcmp(mnem, "subsd") == 0) { emit_sse_op(ctx, b, 0xf2, 0x5c, src, dst, false); return true; }
    if (strcmp(mnem, "subss") == 0) { emit_sse_op(ctx, b, 0xf3, 0x5c, src, dst, false); return true; }
    if (strcmp(mnem, "mulsd") == 0) { emit_sse_op(ctx, b, 0xf2, 0x59, src, dst, false); return true; }
    if (strcmp(mnem, "mulss") == 0) { emit_sse_op(ctx, b, 0xf3, 0x59, src, dst, false); return true; }
    if (strcmp(mnem, "divsd") == 0) { emit_sse_op(ctx, b, 0xf2, 0x5e, src, dst, false); return true; }
    if (strcmp(mnem, "divss") == 0) { emit_sse_op(ctx, b, 0xf3, 0x5e, src, dst, false); return true; }
    if (strcmp(mnem, "xorpd") == 0) { emit_sse_op(ctx, b, 0x66, 0x57, src, dst, false); return true; }
    if (strcmp(mnem, "xorps") == 0) { emit_sse_op(ctx, b, 0x00, 0x57, src, dst, false); return true; }
    if (strcmp(mnem, "ucomisd") == 0) { emit_sse_op(ctx, b, 0x66, 0x2e, src, dst, false); return true; }
    if (strcmp(mnem, "cvtss2sd") == 0) { emit_sse_op(ctx, b, 0xf3, 0x5a, src, dst, false); return true; }
    if (strcmp(mnem, "cvtsd2ss") == 0) { emit_sse_op(ctx, b, 0xf2, 0x5a, src, dst, false); return true; }
    if (strcmp(mnem, "pxor") == 0) { emit_sse_op(ctx, b, 0x66, 0xef, src, dst, false); return true; }
    if (strcmp(mnem, "por") == 0) { emit_sse_op(ctx, b, 0x66, 0xeb, src, dst, false); return true; }
    if (strcmp(mnem, "pand") == 0) { emit_sse_op(ctx, b, 0x66, 0xdb, src, dst, false); return true; }
    if (strcmp(mnem, "paddd") == 0) { emit_sse_op(ctx, b, 0x66, 0xfe, src, dst, false); return true; }
    if (strcmp(mnem, "psubd") == 0) { emit_sse_op(ctx, b, 0x66, 0xfa, src, dst, false); return true; }
    if (strcmp(mnem, "pmuludq") == 0) { emit_sse_op(ctx, b, 0x66, 0xf4, src, dst, false); return true; }
    if (strcmp(mnem, "punpckldq") == 0) { emit_sse_op(ctx, b, 0x66, 0x62, src, dst, false); return true; }
  }
  if (src->kind == OPND_IMM && dst->kind == OPND_XMM) {
    if (strcmp(mnem, "psrlq") == 0) {
      bb_put1(b, 0x66);
      emit_rex(b, false, 0, 0, dst->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x73);
      emit_modrm_rr(b, 2, dst->reg);
      bb_put1(b, (uint8_t)(src->imm & 0xff));
      return true;
    }
    if (strcmp(mnem, "pslld") == 0) {
      bb_put1(b, 0x66);
      emit_rex(b, false, 0, 0, dst->reg, false);
      bb_put1(b, 0x0f); bb_put1(b, 0x72);
      emit_modrm_rr(b, 6, dst->reg);
      bb_put1(b, (uint8_t)(src->imm & 0xff));
      return true;
    }
  }
  if (strcmp(mnem, "cvtsi2sdq") == 0 && src->kind == OPND_REG && dst->kind == OPND_XMM) {
    emit_sse_op(ctx, b, 0xf2, 0x2a, src, dst, true);
    return true;
  }
  if (strcmp(mnem, "cvtsi2ssq") == 0 && src->kind == OPND_REG && dst->kind == OPND_XMM) {
    emit_sse_op(ctx, b, 0xf3, 0x2a, src, dst, true);
    return true;
  }
  if (strcmp(mnem, "cvttsd2siq") == 0 && (src->kind == OPND_XMM || src->kind == OPND_MEM) &&
      dst->kind == OPND_REG) {
    emit_sse_op(ctx, b, 0xf2, 0x2c, src, dst, true);
    return true;
  }

  return false;
}

/* =========================================================================
 * Line-by-Line Assembly Parser & ELF64 Relocatable Object File Serializer
 * ========================================================================= */
static int split_asm_operands(char *s, char **out, int max_out) {
  s = trim_ws(s);
  if (*s == '\0') return 0;
  int n = 0;
  int depth = 0;
  char *cur = s;
  for (char *p = s; *p; ++p) {
    if (*p == '(') depth++;
    else if (*p == ')') depth--;
    else if (*p == ',' && depth == 0) {
      *p = '\0';
      if (n < max_out) out[n++] = cur;
      cur = p + 1;
    }
  }
  if (n < max_out) out[n++] = cur;
  return n;
}

static uint32_t strtab_add(ByteBuf *st, const char *s) {
  if (st->len == 0) bb_put1(st, 0);
  if (!s || !s[0]) return 0;
  uint32_t off = (uint32_t)st->len;
  for (size_t i = 0; s[i]; ++i) bb_put1(st, (uint8_t)s[i]);
  bb_put1(st, 0);
  return off;
}

bool assemble_x86_64_elf64(const char *asm_text, const char *out_obj_path) {
  AsmCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  strmap_init(&ctx.sym_map);
  ctx.cur_sec = SEC_TEXT;
  ctx.secs[SEC_TEXT].max_align = 16;
  ctx.secs[SEC_DATA].max_align = 8;
  ctx.secs[SEC_RODATA].max_align = 4;
  ctx.secs[SEC_BSS].max_align = 8;
  ctx.secs[SEC_NOTE].max_align = 1;

  const char *p = asm_text;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t l = nl ? (size_t)(nl - p) : strlen(p);
    char *line = arena_strndup(p, l);
    p = nl ? nl + 1 : p + l;

    char *s = trim_ws(line);
    if (*s == '\0' || *s == '#') continue;

    /* Label definition: `foo:` or `.Lfoo:` */
    char *colon = strchr(s, ':');
    if (colon && strchr(s, '"') == NULL) {
      *colon = '\0';
      char *lbl = trim_ws(s);
      AsmSym *sym = get_or_create_sym(&ctx, lbl);
      sym->sec = ctx.cur_sec;
      sym->offset = ctx.secs[ctx.cur_sec].len;
      s = trim_ws(colon + 1);
      if (*s == '\0') continue;
    }

    /* Directives */
    if (*s == '.') {
      if (strncmp(s, ".section", 8) == 0) {
        char *sec = trim_ws(s + 8);
        if (strncmp(sec, ".text", 5) == 0) ctx.cur_sec = SEC_TEXT;
        else if (strncmp(sec, ".data", 5) == 0) ctx.cur_sec = SEC_DATA;
        else if (strncmp(sec, ".rodata", 7) == 0) ctx.cur_sec = SEC_RODATA;
        else if (strncmp(sec, ".bss", 4) == 0) ctx.cur_sec = SEC_BSS;
        else if (strncmp(sec, ".note.GNU-stack", 15) == 0) ctx.cur_sec = SEC_NOTE;
        else return false;
        continue;
      }
      if (strcmp(s, ".text") == 0) { ctx.cur_sec = SEC_TEXT; continue; }
      if (strcmp(s, ".data") == 0) { ctx.cur_sec = SEC_DATA; continue; }
      if (strcmp(s, ".bss") == 0) { ctx.cur_sec = SEC_BSS; continue; }
      if (strncmp(s, ".globl", 6) == 0 || strncmp(s, ".global", 7) == 0) {
        char *nm = trim_ws(s + (s[5] == 'l' ? 6 : 7));
        get_or_create_sym(&ctx, nm)->is_global = true;
        continue;
      }
      if (strncmp(s, ".type", 5) == 0) {
        char *rest = trim_ws(s + 5);
        char *cm = strchr(rest, ',');
        if (cm) {
          *cm = '\0';
          AsmSym *sym = get_or_create_sym(&ctx, trim_ws(rest));
          char *tp = trim_ws(cm + 1);
          if (strstr(tp, "function")) sym->stt_type = STT_FUNC;
          else if (strstr(tp, "object")) sym->stt_type = STT_OBJECT;
        }
        continue;
      }
      if (strncmp(s, ".size", 5) == 0) {
        char *rest = trim_ws(s + 5);
        char *cm = strchr(rest, ',');
        if (cm) {
          *cm = '\0';
          AsmSym *sym = get_or_create_sym(&ctx, trim_ws(rest));
          sym->size = (uint64_t)strtoull(trim_ws(cm + 1), NULL, 0);
        }
        continue;
      }
      if (strncmp(s, ".align", 6) == 0 || strncmp(s, ".balign", 7) == 0) {
        size_t al = (size_t)strtoull(trim_ws(s + (s[1] == 'b' ? 7 : 6)), NULL, 0);
        if (ctx.cur_sec == SEC_BSS) {
          if (al > ctx.secs[SEC_BSS].max_align) ctx.secs[SEC_BSS].max_align = al;
          if (al > 1) ctx.secs[SEC_BSS].len = (ctx.secs[SEC_BSS].len + al - 1) & ~(al - 1);
        } else {
          if (ctx.cur_sec == SEC_TEXT && ctx.secs[SEC_TEXT].len > 0 && al > 1)
            ctx.has_mid_text_align = true;
          bb_pad(&ctx.secs[ctx.cur_sec], al, ctx.cur_sec == SEC_TEXT ? 0x90 : 0x00);
        }
        continue;
      }
      if (strncmp(s, ".zero", 5) == 0) {
        size_t n = (size_t)strtoull(trim_ws(s + 5), NULL, 0);
        if (ctx.cur_sec == SEC_BSS) {
          ctx.secs[SEC_BSS].len += n;
        } else {
          for (size_t i = 0; i < n; ++i) bb_put1(&ctx.secs[ctx.cur_sec], 0);
        }
        continue;
      }
      if (strncmp(s, ".asciz", 6) == 0) {
        char *q = strchr(s + 6, '"');
        if (!q) return false;
        q++;
        ByteBuf *b = &ctx.secs[ctx.cur_sec];
        while (*q && *q != '"') {
          if (*q == '\\') {
            q++;
            if (*q >= '0' && *q <= '7') {
              int v = *q++ - '0';
              if (*q >= '0' && *q <= '7') v = (v << 3) + (*q++ - '0');
              if (*q >= '0' && *q <= '7') v = (v << 3) + (*q++ - '0');
              bb_put1(b, (uint8_t)v);
            } else {
              char e = *q++;
              if (e == 'n') bb_put1(b, '\n');
              else if (e == 'r') bb_put1(b, '\r');
              else if (e == 't') bb_put1(b, '\t');
              else bb_put1(b, (uint8_t)e);
            }
          } else {
            bb_put1(b, (uint8_t)(*q++));
          }
        }
        bb_put1(b, 0);
        continue;
      }
      if (strncmp(s, ".byte", 5) == 0) {
        int64_t v = (int64_t)strtoll(trim_ws(s + 5), NULL, 0);
        bb_put1(&ctx.secs[ctx.cur_sec], (uint8_t)v);
        continue;
      }
      if (strncmp(s, ".short", 6) == 0) {
        int64_t v = (int64_t)strtoll(trim_ws(s + 6), NULL, 0);
        bb_put2(&ctx.secs[ctx.cur_sec], (uint16_t)v);
        continue;
      }
      if (strncmp(s, ".long", 5) == 0) {
        char *val_s = trim_ws(s + 5);
        char *minus = strstr(val_s, " - ");
        ByteBuf *b = &ctx.secs[ctx.cur_sec];
        if (minus) {
          *minus = '\0';
          char *sa = trim_ws(val_s);
          char *sb_nm = trim_ws(minus + 3);
          size_t off = b->len;
          bb_put4(b, 0);
          add_fixup(&ctx, FIX_DIFF32, ctx.cur_sec, off, 0, sa, sb_nm, 0);
        } else {
          int64_t v = (int64_t)strtoll(val_s, NULL, 0);
          bb_put4(b, (uint32_t)v);
        }
        continue;
      }
      if (strncmp(s, ".quad", 5) == 0) {
        char *val_s = trim_ws(s + 5);
        ByteBuf *b = &ctx.secs[ctx.cur_sec];
        const char *sym = NULL;
        int64_t add = 0;
        parse_sym_plus_addend(val_s, &sym, &add);
        if (!sym) {
          bb_put8(b, (uint64_t)add);
        } else {
          size_t off = b->len;
          bb_put8(b, 0);
          add_fixup(&ctx, FIX_ABS64, ctx.cur_sec, off, 0, sym, NULL, add);
        }
        continue;
      }
      return false;
    }

    /* Machine instruction: `<mnem> [op0[, op1[, op2]]]` */
    char *sp = s;
    while (*sp && *sp != ' ' && *sp != '\t') sp++;
    char *arg_str = (char *)"";
    if (*sp) {
      *sp = '\0';
      arg_str = sp + 1;
    }
    char *raw_ops[4];
    int nops = split_asm_operands(arg_str, raw_ops, 4);
    AsmOpnd ops[4];
    for (int i = 0; i < nops; ++i) {
      if (!parse_operand(raw_ops[i], &ops[i])) return false;
    }
    if (!encode_instruction(&ctx, s, ops, nops)) return false;
  }

  /* =======================================================================
   * Resolve Local Branch/Diff Fixups & Build ELF64 Symbol + Rela Tables
   * ======================================================================= */
  /* Fixed section table layout:
   * 0: NULL
   * 1: .text        (PROGBITS)
   * 2: .data        (PROGBITS)
   * 3: .rodata      (PROGBITS)
   * 4: .bss         (NOBITS)
   * 5: .note.GNU-stack (PROGBITS)
   * 6: .symtab      (SYMTAB, link=7)
   * 7: .strtab      (STRTAB)
   * 8: .rela.text   (RELA, link=6, info=1)
   * 9: .rela.data   (RELA, link=6, info=2)
   * 10:.rela.rodata (RELA, link=6, info=3)
   * 11:.shstrtab    (STRTAB)
   */
  ByteBuf symtab, strtab, rela_text, rela_data, rela_rodata, shstrtab;
  memset(&symtab, 0, sizeof(symtab));
  memset(&strtab, 0, sizeof(strtab));
  memset(&rela_text, 0, sizeof(rela_text));
  memset(&rela_data, 0, sizeof(rela_data));
  memset(&rela_rodata, 0, sizeof(rela_rodata));
  memset(&shstrtab, 0, sizeof(shstrtab));

  /* Entry 0 in symtab: STN_UNDEF */
  for (int i = 0; i < (int)sizeof(Elf64_Sym_c); ++i) bb_put1(&symtab, 0);
  int next_sym_idx = 1;

  /* Entries 1..4 in symtab: STB_LOCAL STT_SECTION symbols for .text(1), .data(2), .rodata(3), .bss(4) */
  int sec_sym_idx[6] = {0, 0, 0, 0, 0, 0};
  for (int s = 1; s <= 4; ++s) {
    Elf64_Sym_c es;
    memset(&es, 0, sizeof(es));
    es.st_info = (uint8_t)((STB_LOCAL << 4) | STT_SECTION);
    es.st_shndx = (uint16_t)s;
    sec_sym_idx[s] = next_sym_idx++;
    for (size_t b = 0; b < sizeof(es); ++b) bb_put1(&symtab, ((const uint8_t *)&es)[b]);
  }

  /* Ensure every referenced symbol exists in ctx.syms */
  for (int i = 0; i < ctx.fixups.len; ++i) {
    Fixup *f = (Fixup *)ctx.fixups.items[i];
    get_or_create_sym(&ctx, f->sym);
    if (f->sym_sub) get_or_create_sym(&ctx, f->sym_sub);
  }

  /* Monotone fixed-point short-branch relaxation in .text (rel32 -> 2-byte rel8 jmp/jcc) */
  if (!ctx.has_mid_text_align && ctx.secs[SEC_TEXT].len > 0) {
    typedef struct {
      Fixup *fix;
      AsmSym *target;
      size_t inst_off;
      size_t end_off;
      int tgt_ub;
      int long_len;
      int saved;
    } BrCand;
    BrCand *brs = (BrCand *)arena_alloc((size_t)(ctx.fixups.len + 1) * sizeof(BrCand));
    int nbrs = 0;
    for (int i = 0; i < ctx.fixups.len; ++i) {
      Fixup *f = (Fixup *)ctx.fixups.items[i];
      if (f->kind != FIX_REL32_BR || f->sec != SEC_TEXT) continue;
      AsmSym *tgt = get_or_create_sym(&ctx, f->sym);
      if (tgt->sec != SEC_TEXT || tgt->is_global) continue;
      int llen = (f->br_cc < 0) ? 5 : 6;
      brs[nbrs].fix = f;
      brs[nbrs].target = tgt;
      brs[nbrs].inst_off = f->patch_off - (size_t)(llen - 4);
      brs[nbrs].end_off = f->patch_off + 4;
      brs[nbrs].tgt_ub = 0;
      brs[nbrs].long_len = llen;
      brs[nbrs].saved = 0;
      nbrs++;
    }
    if (nbrs > 0) {
      int *pend = (int *)arena_alloc((size_t)nbrs * sizeof(int));
      int npend = 0;
      for (int k = 0; k < nbrs; ++k) {
        size_t toff = brs[k].target->offset;
        int lo = 0, hi = nbrs;
        while (lo < hi) {
          int mid = (lo + hi) >> 1;
          if (brs[mid].end_off <= toff) lo = mid + 1;
          else hi = mid;
        }
        brs[k].tgt_ub = lo;
        pend[npend++] = k;
      }
      size_t *pref = (size_t *)arena_alloc((size_t)(nbrs + 1) * sizeof(size_t));
      bool changed = true;
      while (changed && npend > 0) {
        changed = false;
        pref[0] = 0;
        for (int k = 0; k < nbrs; ++k) pref[k + 1] = pref[k] + (size_t)brs[k].saved;
        int next_npend = 0;
        for (int pi = 0; pi < npend; ++pi) {
          int k = pend[pi];
          size_t cur_inst = brs[k].inst_off - pref[k];
          size_t toff = brs[k].target->offset;
          size_t cur_tgt = toff - pref[brs[k].tgt_ub];
          int64_t rel = (toff <= brs[k].inst_off)
                            ? ((int64_t)cur_tgt - (int64_t)(cur_inst + 2))
                            : ((int64_t)cur_tgt - (int64_t)(cur_inst + (size_t)brs[k].long_len));
          if (rel >= -128 && rel <= 127) {
            brs[k].saved = brs[k].long_len - 2;
            changed = true;
          } else {
            pend[next_npend++] = k;
          }
        }
        npend = next_npend;
      }
      pref[0] = 0;
      for (int k = 0; k < nbrs; ++k) pref[k + 1] = pref[k] + (size_t)brs[k].saved;
      if (pref[nbrs] > 0) {
        for (int i = 0; i < ctx.syms.len; ++i) {
          AsmSym *s = (AsmSym *)ctx.syms.items[i];
          if (s->sec != SEC_TEXT) continue;
          int lo = 0, hi = nbrs;
          while (lo < hi) {
            int mid = (lo + hi) >> 1;
            if (brs[mid].end_off <= s->offset) lo = mid + 1;
            else hi = mid;
          }
          s->offset -= pref[lo];
        }
        ByteBuf *tb = &ctx.secs[SEC_TEXT];
        size_t src_p = 0, dst_p = 0;
        for (int k = 0; k < nbrs; ++k) {
          if (brs[k].inst_off > src_p) {
            size_t chunk = brs[k].inst_off - src_p;
            if (dst_p != src_p) memmove(tb->data + dst_p, tb->data + src_p, chunk);
            dst_p += chunk;
          }
          if (brs[k].saved > 0) {
            brs[k].fix->kind = FIX_SHORT_BR;
            tb->data[dst_p++] = (brs[k].fix->br_cc < 0) ? 0xeb : (uint8_t)(0x70 + brs[k].fix->br_cc);
            int64_t rel = (int64_t)brs[k].target->offset - (int64_t)(dst_p + 1);
            tb->data[dst_p++] = (uint8_t)(int8_t)rel;
          } else {
            if (dst_p != brs[k].inst_off)
              memmove(tb->data + dst_p, tb->data + brs[k].inst_off, (size_t)brs[k].long_len);
            dst_p += (size_t)brs[k].long_len;
          }
          src_p = brs[k].end_off;
        }
        if (tb->len > src_p) {
          size_t tail = tb->len - src_p;
          if (dst_p != src_p) memmove(tb->data + dst_p, tb->data + src_p, tail);
          dst_p += tail;
        }
        tb->len = dst_p;

        for (int i = 0; i < ctx.fixups.len; ++i) {
          Fixup *f = (Fixup *)ctx.fixups.items[i];
          if (f->sec != SEC_TEXT || f->kind == FIX_SHORT_BR) continue;
          int lo = 0, hi = nbrs;
          while (lo < hi) {
            int mid = (lo + hi) >> 1;
            if (brs[mid].end_off <= f->patch_off) lo = mid + 1;
            else hi = mid;
          }
          f->patch_off -= pref[lo];
        }
      }
    }
  }

  /* Emit STB_LOCAL non-.L symbols first, then all STB_GLOBAL / undefined symbols */
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < ctx.syms.len; ++i) {
      AsmSym *s = (AsmSym *)ctx.syms.items[i];
      if (strncmp(s->name, ".L", 2) == 0 && s->sec != 0) continue; /* pure temporary label */
      bool is_glob = s->is_global || (s->sec == 0);
      if ((pass == 0 && is_glob) || (pass == 1 && !is_glob)) continue;

      Elf64_Sym_c es;
      memset(&es, 0, sizeof(es));
      es.st_name = strtab_add(&strtab, s->name);
      es.st_info = (uint8_t)(((is_glob ? STB_GLOBAL : STB_LOCAL) << 4) | (s->stt_type & 0xf));
      es.st_shndx = (uint16_t)s->sec;
      es.st_value = s->offset;
      es.st_size = s->size;
      s->elf_sym_idx = next_sym_idx++;
      for (size_t b = 0; b < sizeof(es); ++b) bb_put1(&symtab, ((const uint8_t *)&es)[b]);
    }
  }
  uint32_t first_global_sym = 5;
  for (int i = 0; i < ctx.syms.len; ++i) {
    AsmSym *s = (AsmSym *)ctx.syms.items[i];
    if (strncmp(s->name, ".L", 2) == 0 && s->sec != 0) continue;
    bool is_glob = s->is_global || (s->sec == 0);
    if (!is_glob) first_global_sym++;
  }

  /* Apply fixups or emit ELF64 relocations */
  for (int i = 0; i < ctx.fixups.len; ++i) {
    Fixup *f = (Fixup *)ctx.fixups.items[i];
    if (f->kind == FIX_SHORT_BR) continue;
    AsmSym *target = get_or_create_sym(&ctx, f->sym);
    uint8_t *patch_ptr = ctx.secs[f->sec].data + f->patch_off;

    if (f->kind == FIX_DIFF32) {
      AsmSym *sub = get_or_create_sym(&ctx, f->sym_sub);
      if (sub->sec == 0) return false;
      if (target->sec != 0 && target->sec == sub->sec && !target->is_global && !sub->is_global) {
        int32_t diff = (int32_t)((int64_t)target->offset - (int64_t)sub->offset);
        memcpy(patch_ptr, &diff, 4);
        continue;
      }
      if (sub->sec != f->sec || sub->is_global) return false;
      /* Cross-section `.long target - sub` where `sub` is in `f->sec` (e.g. PIC jump table in .rodata):
       * S + A - P == target - (P - (patch_off - sub->offset)) when A = (patch_off - sub->offset)! */
      f->addend += (int64_t)f->patch_off - (int64_t)sub->offset;
      f->next_rip_delta = 0;
    }

    if (f->kind == FIX_REL32_BR && target->sec == f->sec && !target->is_global) {
      int64_t rel = (int64_t)target->offset - (int64_t)(f->patch_off + (size_t)f->next_rip_delta);
      int32_t rel32 = (int32_t)rel;
      memcpy(patch_ptr, &rel32, 4);
      continue;
    }

    if (f->kind == FIX_RIP_PC32 && target->sec == f->sec && !target->is_global) {
      int64_t rel =
          (int64_t)target->offset + f->addend - (int64_t)(f->patch_off + (size_t)f->next_rip_delta);
      int32_t rel32 = (int32_t)rel;
      memcpy(patch_ptr, &rel32, 4);
      continue;
    }

    Elf64_Rela_c rel;
    memset(&rel, 0, sizeof(rel));
    rel.r_offset = f->patch_off;
    uint32_t sym_idx = 0;
    int64_t base_add = f->addend;

    if (target->sec != 0 && !target->is_global && target->elf_sym_idx == 0) {
      /* Section-relative relocation against local `.L*` label (e.g. `.Lstr.0`, `.Ljt_0`) */
      sym_idx = (uint32_t)sec_sym_idx[target->sec];
      base_add += (int64_t)target->offset;
    } else {
      sym_idx = (uint32_t)target->elf_sym_idx;
    }

    uint32_t rtype = R_X86_64_PC32;
    if (f->kind == FIX_ABS64) {
      rtype = R_X86_64_64;
      rel.r_addend = base_add;
    } else if (f->kind == FIX_PLT32_CALL) {
      rtype = R_X86_64_PLT32;
      rel.r_addend = base_add - f->next_rip_delta;
    } else {
      rtype = R_X86_64_PC32;
      rel.r_addend = base_add - f->next_rip_delta;
    }
    rel.r_info = ((uint64_t)sym_idx << 32) | (uint64_t)rtype;

    ByteBuf *rb = (f->sec == SEC_TEXT)     ? &rela_text
                  : (f->sec == SEC_DATA)   ? &rela_data
                  : (f->sec == SEC_RODATA) ? &rela_rodata
                                           : NULL;
    if (!rb) return false;
    for (size_t b = 0; b < sizeof(rel); ++b) bb_put1(rb, ((const uint8_t *)&rel)[b]);
  }

  if (strtab.len == 0) bb_put1(&strtab, 0);

  /* Section header names */
  uint32_t nm_null = strtab_add(&shstrtab, "");
  uint32_t nm_text = strtab_add(&shstrtab, ".text");
  uint32_t nm_data = strtab_add(&shstrtab, ".data");
  uint32_t nm_rodata = strtab_add(&shstrtab, ".rodata");
  uint32_t nm_bss = strtab_add(&shstrtab, ".bss");
  uint32_t nm_note = strtab_add(&shstrtab, ".note.GNU-stack");
  uint32_t nm_symtab = strtab_add(&shstrtab, ".symtab");
  uint32_t nm_strtab = strtab_add(&shstrtab, ".strtab");
  uint32_t nm_rtext = strtab_add(&shstrtab, ".rela.text");
  uint32_t nm_rdata = strtab_add(&shstrtab, ".rela.data");
  uint32_t nm_rrodata = strtab_add(&shstrtab, ".rela.rodata");
  uint32_t nm_shstr = strtab_add(&shstrtab, ".shstrtab");
  (void)nm_null;

  ByteBuf out;
  memset(&out, 0, sizeof(out));
  for (size_t i = 0; i < sizeof(Elf64_Ehdr_c); ++i) bb_put1(&out, 0);

  Elf64_Shdr_c shdrs[12];
  memset(shdrs, 0, sizeof(shdrs));

  /* Helper to append section payload and fill Elf64_Shdr_c */
  const uint32_t sec_names[6] = {0, nm_text, nm_data, nm_rodata, nm_bss, nm_note};
  const uint64_t sec_flags[6] = {0, SHF_ALLOC | SHF_EXECINSTR, SHF_ALLOC | SHF_WRITE, SHF_ALLOC,
                                 SHF_ALLOC | SHF_WRITE, 0};
  for (int s = 1; s <= 5; ++s) {
    shdrs[s].sh_name = sec_names[s];
    shdrs[s].sh_type = (s == SEC_BSS) ? SHT_NOBITS : SHT_PROGBITS;
    shdrs[s].sh_flags = sec_flags[s];
    shdrs[s].sh_addralign = ctx.secs[s].max_align > 0 ? ctx.secs[s].max_align : 1;
    if (s == SEC_BSS) {
      shdrs[s].sh_offset = out.len;
      shdrs[s].sh_size = ctx.secs[s].len;
    } else {
      bb_pad(&out, (size_t)shdrs[s].sh_addralign, 0);
      shdrs[s].sh_offset = out.len;
      shdrs[s].sh_size = ctx.secs[s].len;
      for (size_t k = 0; k < ctx.secs[s].len; ++k) bb_put1(&out, ctx.secs[s].data[k]);
    }
  }

  /* 6: .symtab */
  bb_pad(&out, 8, 0);
  shdrs[6].sh_name = nm_symtab;
  shdrs[6].sh_type = SHT_SYMTAB;
  shdrs[6].sh_offset = out.len;
  shdrs[6].sh_size = symtab.len;
  shdrs[6].sh_link = 7;
  shdrs[6].sh_info = first_global_sym;
  shdrs[6].sh_addralign = 8;
  shdrs[6].sh_entsize = sizeof(Elf64_Sym_c);
  for (size_t k = 0; k < symtab.len; ++k) bb_put1(&out, symtab.data[k]);

  /* 7: .strtab */
  shdrs[7].sh_name = nm_strtab;
  shdrs[7].sh_type = SHT_STRTAB;
  shdrs[7].sh_offset = out.len;
  shdrs[7].sh_size = strtab.len;
  shdrs[7].sh_addralign = 1;
  for (size_t k = 0; k < strtab.len; ++k) bb_put1(&out, strtab.data[k]);

  /* 8: .rela.text */
  bb_pad(&out, 8, 0);
  shdrs[8].sh_name = nm_rtext;
  shdrs[8].sh_type = SHT_RELA;
  shdrs[8].sh_flags = SHF_INFO_LINK;
  shdrs[8].sh_offset = out.len;
  shdrs[8].sh_size = rela_text.len;
  shdrs[8].sh_link = 6;
  shdrs[8].sh_info = SEC_TEXT;
  shdrs[8].sh_addralign = 8;
  shdrs[8].sh_entsize = sizeof(Elf64_Rela_c);
  for (size_t k = 0; k < rela_text.len; ++k) bb_put1(&out, rela_text.data[k]);

  /* 9: .rela.data */
  bb_pad(&out, 8, 0);
  shdrs[9].sh_name = nm_rdata;
  shdrs[9].sh_type = SHT_RELA;
  shdrs[9].sh_flags = SHF_INFO_LINK;
  shdrs[9].sh_offset = out.len;
  shdrs[9].sh_size = rela_data.len;
  shdrs[9].sh_link = 6;
  shdrs[9].sh_info = SEC_DATA;
  shdrs[9].sh_addralign = 8;
  shdrs[9].sh_entsize = sizeof(Elf64_Rela_c);
  for (size_t k = 0; k < rela_data.len; ++k) bb_put1(&out, rela_data.data[k]);

  /* 10: .rela.rodata */
  bb_pad(&out, 8, 0);
  shdrs[10].sh_name = nm_rrodata;
  shdrs[10].sh_type = SHT_RELA;
  shdrs[10].sh_flags = SHF_INFO_LINK;
  shdrs[10].sh_offset = out.len;
  shdrs[10].sh_size = rela_rodata.len;
  shdrs[10].sh_link = 6;
  shdrs[10].sh_info = SEC_RODATA;
  shdrs[10].sh_addralign = 8;
  shdrs[10].sh_entsize = sizeof(Elf64_Rela_c);
  for (size_t k = 0; k < rela_rodata.len; ++k) bb_put1(&out, rela_rodata.data[k]);

  /* 11: .shstrtab */
  shdrs[11].sh_name = nm_shstr;
  shdrs[11].sh_type = SHT_STRTAB;
  shdrs[11].sh_offset = out.len;
  shdrs[11].sh_size = shstrtab.len;
  shdrs[11].sh_addralign = 1;
  for (size_t k = 0; k < shstrtab.len; ++k) bb_put1(&out, shstrtab.data[k]);

  /* Section Header Table */
  bb_pad(&out, 8, 0);
  uint64_t shoff = out.len;
  for (int i = 0; i < 12; ++i) {
    for (size_t b = 0; b < sizeof(Elf64_Shdr_c); ++b) bb_put1(&out, ((const uint8_t *)&shdrs[i])[b]);
  }

  /* Fill ELF64 Header at offset 0 */
  Elf64_Ehdr_c eh;
  memset(&eh, 0, sizeof(eh));
  eh.e_ident[0] = 0x7f;
  eh.e_ident[1] = 'E';
  eh.e_ident[2] = 'L';
  eh.e_ident[3] = 'F';
  eh.e_ident[4] = 2; /* ELFCLASS64 */
  eh.e_ident[5] = 1; /* ELFDATA2LSB */
  eh.e_ident[6] = 1; /* EV_CURRENT */
  eh.e_type = ET_REL;
  eh.e_machine = EM_X86_64;
  eh.e_version = EV_CURRENT;
  eh.e_shoff = shoff;
  eh.e_ehsize = sizeof(Elf64_Ehdr_c);
  eh.e_shentsize = sizeof(Elf64_Shdr_c);
  eh.e_shnum = 12;
  eh.e_shstrndx = 11;
  memcpy(out.data, &eh, sizeof(eh));

  FILE *fp = fopen(out_obj_path, "wb");
  if (!fp) return false;
  size_t wr = fwrite(out.data, 1, out.len, fp);
  fclose(fp);
  return wr == out.len;
}
