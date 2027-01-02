#ifndef CC98_BOOTSTRAP_H
#define CC98_BOOTSTRAP_H

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Forward declarations (all struct typedefs declared upfront for C99/Flex)
 * ========================================================================= */
typedef struct StrBuf StrBuf;
typedef struct PtrVec PtrVec;
typedef struct IntVec IntVec;
typedef struct StrMapEntry StrMapEntry;
typedef struct StrMap StrMap;
typedef struct HideNode HideNode;
typedef struct Token Token;
typedef struct CppOpts CppOpts;

typedef struct Type Type;
typedef struct Member Member;
typedef struct ParamType ParamType;

typedef struct InitWrite InitWrite;
typedef struct RelocItem RelocItem;
typedef struct AstNode AstNode;
typedef struct SwitchCase SwitchCase;
typedef struct AstObj AstObj;

typedef struct IrOperand IrOperand;
typedef struct PhiIn PhiIn;
typedef struct IrSwitchCase IrSwitchCase;
typedef struct IrInst IrInst;
typedef struct IrBlock IrBlock;
typedef struct IrParam IrParam;
typedef struct IrFunc IrFunc;
typedef struct IrDataItem IrDataItem;
typedef struct IrGlobal IrGlobal;
typedef struct IrString IrString;
typedef struct IrModule IrModule;
typedef struct PassRec PassRec;

typedef struct LiveIv LiveIv;
typedef struct SaveSite SaveSite;
typedef struct RegAlloc RegAlloc;

/* =========================================================================
 * 1. Base utilities: Arena, StrBuf, PtrVec, IntVec, deterministic StrMap
 * ========================================================================= */
void *arena_alloc(size_t sz);
void *arena_realloc(void *old_ptr, size_t old_sz, size_t new_sz);
char *arena_strdup(const char *s);
char *arena_strndup(const char *s, size_t n);
char *arena_fmt(const char *fmt, ...);
const char *str_intern(const char *s);
const char *str_intern_len(const char *s, size_t len);
char *read_entire_file(const char *path, size_t *out_len);

struct StrBuf {
  char *data;
  size_t len;
  size_t cap;
};

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_clear(StrBuf *sb);
void sb_putc(StrBuf *sb, char c);
void sb_append(StrBuf *sb, const char *s, size_t n);
void sb_puts(StrBuf *sb, const char *s);
void sb_printf(StrBuf *sb, const char *fmt, ...);
char *sb_cstr(StrBuf *sb);

struct PtrVec {
  void **items;
  int len;
  int cap;
};

void pvec_push(PtrVec *v, void *item);

struct IntVec {
  int64_t *items;
  int len;
  int cap;
};

void ivec_push(IntVec *v, int64_t val);

struct StrMapEntry {
  const char *key; /* NULL = empty, (const char*)-1 = tombstone */
  void *val;
  uint64_t hash;
};

struct StrMap {
  StrMapEntry *entries;
  int cap;
  int count;
  int used;
};

void strmap_init(StrMap *m);
void *strmap_get(const StrMap *m, const char *key);
bool strmap_has(const StrMap *m, const char *key);
void strmap_put(StrMap *m, const char *key, void *val);
void strmap_del(StrMap *m, const char *key);

void diag_error_at(const char *file, int line, const char *fmt, ...);
void diag_error_tok(const Token *tok, const char *fmt, ...);

/* Auto-tunable compiler heuristics & pass schedule defaults (RSI Gen-4) */
#define CC98_DEF_INLINE_O2     10
#define CC98_DEF_INLINE_O3     64
#define CC98_DEF_INLINE_BUDGET 3
#define CC98_DEF_IFCONV_MAX    1
#define CC98_DEF_LOOP_SHIFT    1
#define CC98_DEF_CALL_MULT     1
#define CC98_DEF_SCORE_MODE    2
#define CC98_DEF_TRE_O2        0
#define CC98_DEF_EARLY_SCCP    0
#define CC98_DEF_POST_GVN      0

typedef struct TuneConfig TuneConfig;
struct TuneConfig {
  int inline_o2;
  int inline_o3;
  int inline_budget;
  int ifconv_max;
  int loop_shift;
  int call_mult;
  int score_mode;
  int tre_o2;
  int early_sccp;
  int post_gvn;
};

const TuneConfig *get_tune_config(void);

/* =========================================================================
 * 2. Lexer & Token-Stream C99 Preprocessor
 * ========================================================================= */
typedef enum {
  TOK_EOF = 0,
  TOK_NL,
  TOK_IDENT,
  TOK_NUM,
  TOK_STR,
  TOK_CHAR,
  TOK_PUNCT
} TokenKind;

struct HideNode {
  const char *name;
  HideNode *next;
};

struct Token {
  TokenKind kind;
  const char *str;
  int len;
  const char *file;
  int line;
  bool leading_space;
  bool at_bol;

  /* Populated for TOK_NUM / TOK_CHAR / TOK_STR after preprocessing */
  uint64_t ival;
  double fval;
  bool is_float;
  bool is_float32;
  bool is_unsigned;
  int int_rank; /* 0 = int, 1 = long, 2 = long long */
  char *str_bytes;
  int str_len; /* includes NUL byte when used as C string literal */

  HideNode *hideset;
  Token *next;
};

struct CppOpts {
  PtrVec include_dirs;        /* const char* */
  PtrVec system_include_dirs; /* const char* */
  PtrVec defines;             /* const char* "NAME" or "NAME=VAL" */
  PtrVec undefs;              /* const char* "NAME" */
  const char *target;         /* "x86_64" or "rv64" */
  bool nostdinc;
};

Token *lex_string(const char *src, const char *filename, int start_line);
Token *finalize_literal_tokens(Token *head);
Token *preprocess_file(const char *filepath, const CppOpts *opts);
void render_tokens(const Token *tok, StrBuf *out);
bool tok_eq(const Token *t, const char *s);

/* =========================================================================
 * 3. LP64 Type System & Struct/Bitfield Layout
 * ========================================================================= */
typedef enum {
  TY_VOID = 0,
  TY_BOOL,
  TY_CHAR,
  TY_SHORT,
  TY_INT,
  TY_LONG,
  TY_FLOAT,
  TY_DOUBLE,
  TY_ENUM,
  TY_PTR,
  TY_ARRAY,
  TY_STRUCT,
  TY_UNION,
  TY_FUNC
} TypeKind;

struct Member {
  Member *next;
  const char *name;
  Type *ty;
  int idx;
  int offset;
  int bit_width;
  int bit_offset;
  int explicit_align;
};

struct ParamType {
  ParamType *next;
  const char *name;
  Type *ty;
};

struct Type {
  TypeKind kind;
  int size;
  int align;
  int explicit_align;
  bool is_unsigned;
  bool is_const;
  bool is_volatile;
  bool is_packed;
  bool is_incomplete;

  Type *base;
  int array_len;

  Member *members;

  Type *return_ty;
  ParamType *params;
  bool is_variadic;
  bool has_proto;
};

extern Type *ty_void;
extern Type *ty_bool;
extern Type *ty_char;
extern Type *ty_schar;
extern Type *ty_uchar;
extern Type *ty_short;
extern Type *ty_ushort;
extern Type *ty_int;
extern Type *ty_uint;
extern Type *ty_long;
extern Type *ty_ulong;
extern Type *ty_float;
extern Type *ty_double;

void types_init(void);
bool ty_is_integer(const Type *t);
bool ty_is_flonum(const Type *t);
bool ty_is_float32(const Type *t);
bool ty_is_numeric(const Type *t);
bool ty_is_ptr_like(const Type *t);
bool ty_is_struct_like(const Type *t);
bool ty_is_scalar(const Type *t);

Type *copy_type(const Type *t);
Type *with_align(Type *t, int align);
Type *with_volatile(Type *t, bool is_vol);
Type *pointer_to(Type *base);
Type *array_of(Type *base, int len);
Type *func_type(Type *ret_ty, ParamType *params, bool is_variadic, bool has_proto);
Type *int_promote(Type *t);
Type *promote_bitfield(Type *t, int bit_width);
Type *usual_arith_conv(Type *a, Type *b);
void layout_record(Type *rec);
Member *find_member(const Type *rec, const char *name, int *out_extra_off);

/* =========================================================================
 * 4. Typed AST (produced by parse.c)
 * ========================================================================= */
typedef enum {
  ND_NULL_EXPR = 0,
  ND_NUM,       /* ival or fval */
  ND_VAR,       /* obj */
  ND_STR,       /* global string obj */
  ND_MEMBER,    /* lhs . member (with extra offset + bitfield metadata) */
  ND_ADDR,      /* &lhs */
  ND_DEREF,     /* *lhs */
  ND_CAST,      /* (ty)lhs */
  ND_NEG,       /* -lhs */
  ND_BITNOT,    /* ~lhs */
  ND_LOGNOT,    /* !lhs */
  ND_ADD,       /* integer/float/pointer add */
  ND_SUB,       /* integer/float/pointer sub (NOT ptr-ptr) */
  ND_PTR_DIFF,  /* (lhs - rhs) / elem_size */
  ND_MUL,
  ND_DIV,
  ND_MOD,
  ND_BITAND,
  ND_BITOR,
  ND_BITXOR,
  ND_SHL,
  ND_SHR,
  ND_EQ,
  ND_NE,
  ND_LT,
  ND_LE,
  ND_LOGAND,
  ND_LOGOR,
  ND_COND,      /* cond ? then_e : else_e */
  ND_COMMA,     /* lhs, rhs */
  ND_ASSIGN,    /* lhs = rhs */
  ND_OP_ASSIGN, /* compound: arith_kind on (lhs, rhs) without re-evaluating lhs addr */
  ND_POST_INCDEC, /* lhs++ / lhs-- (ival = +1 or -1) */
  ND_CALL,      /* callee_expr or callee_name, args list */
  ND_BUILTIN,   /* builtin_id, args list */
  ND_ALLOCA,    /* __builtin_alloca(lhs) */
  ND_VA_START,  /* __builtin_va_start(lhs) */
  ND_VA_ARG,    /* __cc98_va_arg(ap, size, is_float) */
  ND_INIT_LOCAL,/* zero/init automatic variable `obj` with writes list */

  /* Statements */
  ND_EXPR_STMT,
  ND_BLOCK,
  ND_IF,
  ND_WHILE,
  ND_DO_WHILE,
  ND_FOR,
  ND_SWITCH,
  ND_CASE,
  ND_DEFAULT,
  ND_BREAK,
  ND_CONTINUE,
  ND_GOTO,
  ND_LABEL,
  ND_RETURN
} NodeKind;

typedef enum {
  BI_CTZ32 = 1,
  BI_CTZ64,
  BI_CLZ32,
  BI_CLZ64,
  BI_POPCNT32,
  BI_POPCNT64,
  BI_PARITY32,
  BI_PARITY64,
  BI_FFS32,
  BI_FFS64,
  BI_BSWAP16,
  BI_BSWAP32,
  BI_BSWAP64,
  BI_COPYSIGN64,
  BI_COPYSIGN32,
  BI_ISINF,
  BI_ISINF_SIGN,
  BI_ISFINITE,
  BI_ISNAN,
  BI_PREFETCH,
  BI_ISUNORDERED,
  BI_ISLESS,
  BI_ISLESSEQUAL,
  BI_ISGREATER,
  BI_ISGREATEREQUAL,
  BI_ISLESSGREATER,
  BI_SIGNBIT
} BuiltinId;

struct InitWrite {
  InitWrite *next;
  int offset;
  Type *ty;
  int bit_width;
  int bit_offset;
  AstNode *expr; /* scalar or struct rvalue */
};

struct RelocItem {
  RelocItem *next;
  int offset;
  const char *sym;
  int64_t addend;
};

struct SwitchCase {
  SwitchCase *next;
  int64_t val;
  int bb_label_id;
  IrBlock *ir_bb;
};

struct AstNode {
  NodeKind kind;
  AstNode *next;
  Type *ty;
  const Token *tok;

  AstNode *lhs;
  AstNode *rhs;
  AstNode *cond;
  AstNode *then_br;
  AstNode *else_br;
  AstNode *init;
  AstNode *inc;
  AstNode *body;

  /* ND_VAR / ND_INIT_LOCAL */
  AstObj *obj;
  InitWrite *init_writes;
  bool zero_first;

  /* ND_MEMBER */
  int member_offset;
  int bit_width;
  int bit_offset;

  /* ND_NUM / ND_POST_INCDEC / ND_OP_ASSIGN / ND_BUILTIN */
  uint64_t ival;
  double fval;
  NodeKind op_kind; /* for ND_OP_ASSIGN: ND_ADD, ND_SUB, ND_MUL, ... */
  BuiltinId builtin_id;

  /* ND_CALL */
  const char *callee_name;
  Type *func_ty;
  AstNode *args;

  /* ND_GOTO / ND_LABEL / ND_SWITCH / ND_CASE / ND_DEFAULT */
  const char *label_name;
  SwitchCase *cases;
  SwitchCase *default_case;
  SwitchCase *case_ref;
};

struct AstObj {
  AstObj *next;
  const char *name;
  Type *ty;
  bool is_local;
  bool is_param;
  bool is_function;
  bool is_definition;
  bool is_static;
  bool is_inline;
  bool is_extern;
  bool is_string_lit;
  int align;

  /* Global initializer bytes + relocations */
  bool has_init;
  uint8_t *init_buf;
  RelocItem *relocs;
  const char *raw_str_escaped; /* for .asciz string literals */

  /* Function definition */
  AstObj *params;
  AstObj *locals;
  AstNode *body;

  /* Used during IRGen */
  int ir_alloca_vreg;
  bool ir_direct_ptr; /* RV64 >16B struct param passed by pointer */
  int ir_ptr_vreg;
};

AstObj *parse_translation_unit(Token *tok);

/* =========================================================================
 * 5. SSA IR & Verification & Exporters
 * ========================================================================= */
typedef enum {
  IRT_VOID = 0,
  IRT_I64,
  IRT_PTR
} IrType;

typedef enum {
  IR_ALLOCA = 0,
  IR_DYNALLOCA,
  IR_LOAD,
  IR_STORE,
  IR_GEP,
  IR_ADD,
  IR_SUB,
  IR_MUL,
  IR_SDIV,
  IR_SREM,
  IR_UDIV,
  IR_UREM,
  IR_AND,
  IR_OR,
  IR_XOR,
  IR_SHL,
  IR_ASHR,
  IR_LSHR,
  IR_NEG,
  IR_NOT,
  IR_LNOT,
  IR_FADD,
  IR_FSUB,
  IR_FMUL,
  IR_FDIV,
  IR_FNEG,
  IR_SITOFP,
  IR_UITOFP,
  IR_FPTOSI,
  IR_FPTOUI,
  IR_F32ROUND,
  IR_F32PACK,
  IR_F32UNPACK,
  IR_ICMP,
  IR_FCMP,
  IR_SELECT,
  IR_BR,
  IR_CONDBR,
  IR_SWITCH,
  IR_RET,
  IR_CALL,
  IR_CALLRET2,
  IR_VASTART,
  IR_PHI,
  IR_COPY,
  IR_VZERO128,
  IR_VBCAST32,
  IR_VLOAD128,
  IR_VSTORE128,
  IR_VADD32,
  IR_VSUB32,
  IR_VMUL32,
  IR_VPAND128,
  IR_VPOR128,
  IR_VPXOR128,
  IR_VPSLLD_IMM
} IrOp;

typedef enum {
  ICMP_EQ = 0,
  ICMP_NE,
  ICMP_LT,
  ICMP_LE,
  ICMP_GT,
  ICMP_GE,
  ICMP_ULT,
  ICMP_ULE,
  ICMP_UGT,
  ICMP_UGE
} IrCmpPred;

typedef enum {
  OP_NONE = 0,
  OP_VREG,
  OP_IMM,
  OP_GLOBAL
} IrOpKind;

struct IrOperand {
  IrOpKind kind;
  int vreg;
  union {
    int64_t imm;
    const char *global_name;
  };
};

struct PhiIn {
  IrOperand val;
  IrBlock *block;
};

struct IrSwitchCase {
  int64_t val;
  IrBlock *target;
};

struct IrInst {
  IrInst *prev;
  IrInst *next;
  IrBlock *parent;
  int uid; /* dense instruction ID inside function */

  IrOp op;
  IrType type;
  int result; /* -1 if no result */

  IrOperand args[4]; /* inline storage for <=4 args */
  IrOperand *call_args; /* heap/arena array when nargs > 4 or IR_CALL */
  int nargs;

  IrCmpPred pred;
  IrBlock *target_true;
  IrBlock *target_false;

  const char *callee;
  bool indirect;
  bool *arg_float;
  bool *arg_stack;
  int ncall_meta;
  bool ret_float;
  int ret2;
  int ret_ext;

  int alloc_slots;
  int alloc_align;
  int gep_stride;
  int mem_width;
  bool mem_unsigned;
  bool mem_float32;
  bool mem_volatile;
  bool fp32;

  PhiIn *phi_in;
  int nphi;
  int phi_cap;

  IrSwitchCase *sw_cases;
  int nsw;
  IrBlock *sw_default;
};

struct IrBlock {
  int id;
  const char *name;
  IrInst *head;
  IrInst *tail;
  IrBlock **preds;
  int npreds;
  int pred_cap;
  IrBlock **succs;
  int nsuccs;
  int succ_cap;
  IrBlock *next;
};

struct IrParam {
  const char *name;
  int vreg;
  IrType type;
  bool is_float;
  bool on_stack;
  int ext_width;
  bool ext_unsigned;
};

struct IrFunc {
  IrFunc *next;
  const char *name;
  IrType ret_type;
  bool ret_float;
  int ret2;
  bool is_decl;
  bool is_variadic;
  bool is_static;
  bool is_inline;

  IrParam *params;
  int nparams;
  int param_cap;

  IrBlock *blocks_head;
  IrBlock *blocks_tail;
  int nblocks;
  int next_vreg;
  int next_block_id;
};

typedef enum {
  DATA_INT = 0,
  DATA_SYM,
  DATA_ZERO
} DataKind;

struct IrDataItem {
  DataKind kind;
  int size;
  int64_t val;
  const char *sym;
};

struct IrGlobal {
  IrGlobal *next;
  const char *name;
  int size;
  int align;
  bool is_static;
  bool has_init;
  IrDataItem *items;
  int nitems;
};

struct IrString {
  IrString *next;
  const char *label;
  const char *escaped;
  const uint8_t *raw_bytes;
  int raw_len; /* includes trailing NUL */
};

struct IrModule {
  IrGlobal *globals_head;
  IrGlobal *globals_tail;
  IrString *strings_head;
  IrString *strings_tail;
  IrFunc *funcs_head;
  IrFunc *funcs_tail;
  StrMap func_map;
  bool is_rv64;
};

bool ir_op_is_vec(IrOp op);

struct PassRec {
  const char *name;
  size_t before_insts;
  size_t after_insts;
  bool changed;
  char *ir_snap;
};

IrOperand op_none(void);
IrOperand op_vreg(int v);
IrOperand op_imm(int64_t v);
IrOperand op_fimm(double d);
IrOperand op_global(const char *name);
bool op_same(IrOperand a, IrOperand b);

IrModule *ir_module_new(void);
IrFunc *ir_find_func(IrModule *m, const char *name);
IrFunc *ir_create_func(IrModule *m, const char *name, IrType ret_ty, bool is_decl);
int ir_alloc_vreg(IrFunc *fn);
IrBlock *ir_create_block(IrFunc *fn, const char *prefix);
bool ir_block_terminated(const IrBlock *bb);
bool ir_inst_is_term(IrOp op);

IrInst *ir_inst_new(IrOp op);
IrOperand ir_inst_arg(const IrInst *in, int idx);
void ir_inst_set_arg(IrInst *in, int idx, IrOperand op);
void ir_append_inst(IrBlock *bb, IrInst *in);
void ir_insert_before(IrBlock *bb, IrInst *pos, IrInst *in);
void ir_remove_inst(IrBlock *bb, IrInst *in);
void ir_phi_add(IrInst *phi, IrOperand val, IrBlock *pred);
void ir_rebuild_cfg(IrFunc *fn);
size_t ir_count_module_insts(const IrModule *m);

bool ir_verify_module(IrModule *m);
void ir_print_inst(const IrInst *in, StrBuf *sb);
void ir_print_func(const IrFunc *fn, StrBuf *sb);
void ir_print_module(const IrModule *m, StrBuf *sb);
void ir_export_cfg(const IrModule *m, StrBuf *sb);
void json_escape_append(StrBuf *sb, const char *s);

IrModule *irgen_module(AstObj *tu, bool is_rv64);

/* =========================================================================
 * 6. SSA Middle-End Optimizer & Post-SSA Lowering
 * ========================================================================= */
bool run_opt_pipeline(IrModule *mod, int opt_level, bool print_after_all, bool pass_stats,
                      bool capture_snaps, PtrVec *out_records);
void run_post_ssa_passes(IrModule *mod, int opt_level);

/* =========================================================================
 * 7. Segmented Register Allocator, Dual Backends & Native ELF64 Writer
 * ========================================================================= */
struct LiveIv {
  int vreg;
  int start;
  int end;
  int segments;
  bool crosses_call;
  bool fp_only;
  double spill_cost;
};

struct SaveSite {
  const IrInst *call_inst;
  uint32_t mask;
};

struct RegAlloc {
  int *reg_of;      /* size = fn->next_vreg; -1 if unassigned/spilled */
  bool *is_spilled; /* size = fn->next_vreg */
  int nvregs;
  uint32_t used_callee_mask;
  uint32_t call_save_mask;
  SaveSite *save_sites;
  int nsave_sites;
  LiveIv *intervals;
  int nintervals;
};

RegAlloc regalloc_run(IrFunc *fn, int num_caller, int num_callee, int num_fp, const bool *skip_vreg,
                      const bool *is_remat);
void regalloc_dump(const IrFunc *fn, const RegAlloc *ra, const char *const *reg_names);
uint32_t regalloc_call_mask(const RegAlloc *ra, const IrInst *call_inst);

void emit_x86_64_module(IrModule *mod, StrBuf *out, bool dump_ra, PtrVec *out_json_ra);
void emit_rv64_module(IrModule *mod, StrBuf *out, bool dump_ra, PtrVec *out_json_ra);

/* Native x86-64 AT&T assembly -> ELF64 relocatable .o writer (zero `as` dependency) */
bool assemble_x86_64_elf64(const char *asm_text, const char *out_obj_path);

#endif
