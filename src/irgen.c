#include "cc98.h"

/* =========================================================================
 * Target-Aware AST -> SSA-Ready IR Lowering (SysV AMD64 & RISC-V LP64D)
 * ========================================================================= */
typedef struct GenCtx GenCtx;
struct GenCtx {
  IrModule *mod;
  IrFunc *fn;
  IrBlock *bb;
  Type *ret_ty;
  IrOperand sret_ptr;
  bool rv64;

  IrBlock **break_stack;
  int nbreak;
  int break_cap;
  IrBlock **cont_stack;
  int ncont;
  int cont_cap;

  StrMap goto_labels; /* label_name -> IrBlock* */
};

typedef struct LVal LVal;
struct LVal {
  IrOperand addr;
  Type *ty;
  int bit_width;
  int bit_offset;
};

typedef struct StructClass StructClass;
struct StructClass {
  bool memory;
  int n;
  bool sse[2];
  bool fp32[2];
  bool sext32[2];
  int off[2];
  int sz[2];
};

typedef struct FlatLeaf FlatLeaf;
struct FlatLeaf {
  int off;
  int sz;
  bool is_f;
  bool is_f32;
  bool is_signed_int;
};

static void push_bb(IrBlock ***stk, int *len, int *cap, IrBlock *b) {
  if (*len >= *cap) {
    int nc = *cap == 0 ? 8 : *cap * 2;
    *stk = (IrBlock **)arena_realloc(*stk, (size_t)(*cap) * sizeof(IrBlock *),
                                     (size_t)nc * sizeof(IrBlock *));
    *cap = nc;
  }
  (*stk)[(*len)++] = b;
}

static IrOperand emit_alloca_entry(GenCtx *g, int slots, int align) {
  IrInst *in = ir_inst_new(IR_ALLOCA);
  in->type = IRT_PTR;
  in->result = ir_alloc_vreg(g->fn);
  in->alloc_slots = slots > 0 ? slots : 1;
  in->alloc_align = align >= 8 ? align : 8;
  IrBlock *entry = g->fn->blocks_head;
  IrInst *pos = entry->head;
  while (pos && pos->op == IR_ALLOCA) pos = pos->next;
  ir_insert_before(entry, pos, in);
  return op_vreg(in->result);
}

static IrOperand emit_obj_slot(GenCtx *g, const Type *ty, int extra_align) {
  int sz = ty->size > 0 ? ty->size : 8;
  int al = ty->align > extra_align ? ty->align : extra_align;
  if (ty->explicit_align > al) al = ty->explicit_align;
  if (al > 16) {
    int slots = (sz + al + 7) / 8;
    IrOperand raw = emit_alloca_entry(g, slots, 16);
    IrBlock *entry = g->fn->blocks_head;
    IrInst *pos = entry->head;
    while (pos && pos->op == IR_ALLOCA) pos = pos->next;

    IrInst *add_in = ir_inst_new(IR_ADD);
    add_in->type = IRT_I64;
    add_in->result = ir_alloc_vreg(g->fn);
    add_in->nargs = 2;
    add_in->args[0] = raw;
    add_in->args[1] = op_imm((int64_t)(al - 1));
    ir_insert_before(entry, pos, add_in);

    IrInst *and_in = ir_inst_new(IR_AND);
    and_in->type = IRT_I64;
    and_in->result = ir_alloc_vreg(g->fn);
    and_in->nargs = 2;
    and_in->args[0] = op_vreg(add_in->result);
    and_in->args[1] = op_imm(-(int64_t)al);
    ir_insert_before(entry, pos, and_in);
    return op_vreg(and_in->result);
  }
  int slots = (sz + 7) / 8;
  return emit_alloca_entry(g, slots, al < 8 ? 8 : al);
}

static IrOperand emit_unop(GenCtx *g, IrOp op, IrOperand a, bool fp32) {
  IrInst *in = ir_inst_new(op);
  in->type = (op == IR_DYNALLOCA) ? IRT_PTR : IRT_I64;
  in->result = ir_alloc_vreg(g->fn);
  in->nargs = 1;
  in->args[0] = a;
  in->fp32 = fp32;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static IrOperand emit_binop(GenCtx *g, IrOp op, IrOperand a, IrOperand b, bool fp32) {
  IrInst *in = ir_inst_new(op);
  in->type = IRT_I64;
  in->result = ir_alloc_vreg(g->fn);
  in->nargs = 2;
  in->args[0] = a;
  in->args[1] = b;
  in->fp32 = fp32;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static IrOperand emit_cmp(GenCtx *g, IrOp op, IrCmpPred pred, IrOperand a, IrOperand b) {
  IrInst *in = ir_inst_new(op);
  in->type = IRT_I64;
  in->result = ir_alloc_vreg(g->fn);
  in->pred = pred;
  in->nargs = 2;
  in->args[0] = a;
  in->args[1] = b;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static IrOperand emit_select(GenCtx *g, IrOperand cond, IrOperand tv, IrOperand fv) {
  IrInst *in = ir_inst_new(IR_SELECT);
  in->type = IRT_I64;
  in->result = ir_alloc_vreg(g->fn);
  in->nargs = 3;
  in->args[0] = cond;
  in->args[1] = tv;
  in->args[2] = fv;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static IrOperand emit_gep(GenCtx *g, IrOperand base, IrOperand idx, int stride) {
  IrInst *in = ir_inst_new(IR_GEP);
  in->type = IRT_PTR;
  in->result = ir_alloc_vreg(g->fn);
  in->nargs = 2;
  in->args[0] = base;
  in->args[1] = idx;
  in->gep_stride = stride;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static IrOperand emit_load(GenCtx *g, IrOperand ptr, int width, bool is_uns, bool is_f32,
                           bool is_vol) {
  IrInst *in = ir_inst_new(IR_LOAD);
  in->type = IRT_I64;
  in->result = ir_alloc_vreg(g->fn);
  in->nargs = 1;
  in->args[0] = ptr;
  in->mem_width = width;
  in->mem_unsigned = is_uns;
  in->mem_float32 = is_f32;
  in->mem_volatile = is_vol;
  ir_append_inst(g->bb, in);
  return op_vreg(in->result);
}

static void emit_store(GenCtx *g, IrOperand val, IrOperand ptr, int width, bool is_f32,
                       bool is_vol) {
  IrInst *in = ir_inst_new(IR_STORE);
  in->type = IRT_VOID;
  in->nargs = 2;
  in->args[0] = val;
  in->args[1] = ptr;
  in->mem_width = width;
  in->mem_float32 = is_f32;
  in->mem_volatile = is_vol;
  ir_append_inst(g->bb, in);
}

static void emit_br(GenCtx *g, IrBlock *target) {
  if (ir_block_terminated(g->bb)) return;
  IrInst *in = ir_inst_new(IR_BR);
  in->target_true = target;
  ir_append_inst(g->bb, in);
}

static void emit_condbr(GenCtx *g, IrOperand cond, IrBlock *t_bb, IrBlock *f_bb) {
  if (ir_block_terminated(g->bb)) return;
  IrInst *in = ir_inst_new(IR_CONDBR);
  in->nargs = 1;
  in->args[0] = cond;
  in->target_true = t_bb;
  in->target_false = f_bb;
  ir_append_inst(g->bb, in);
}

static IrOperand normalize_int(GenCtx *g, IrOperand v, const Type *ty) {
  if (!ty || ty->size >= 8) return v;
  if (ty->kind == TY_BOOL) return emit_cmp(g, IR_ICMP, ICMP_NE, v, op_imm(0));
  int bits = ty->size * 8;
  if (v.kind == OP_IMM) {
    uint64_t u = (uint64_t)v.imm;
    if (ty->is_unsigned) {
      return op_imm((int64_t)(u & ((1ULL << bits) - 1ULL)));
    }
    int sh = 64 - bits;
    return op_imm((int64_t)((int64_t)(u << sh) >> sh));
  }
  if (ty->is_unsigned) {
    int64_t mask = (int64_t)((1ULL << bits) - 1ULL);
    return emit_binop(g, IR_AND, v, op_imm(mask), false);
  }
  IrOperand shl = emit_binop(g, IR_SHL, v, op_imm(64 - bits), false);
  return emit_binop(g, IR_ASHR, shl, op_imm(64 - bits), false);
}

/* =========================================================================
 * Aggregate Classification (System V AMD64 & RISC-V LP64D)
 * ========================================================================= */
static void flatten_leaves(const Type *t, int off, FlatLeaf *out, int *nout, int max_out,
                           bool *has_union_or_bf) {
  if (ty_is_struct_like(t)) {
    if (t->kind == TY_UNION) *has_union_or_bf = true;
    for (const Member *m = t->members; m; m = m->next) {
      if (m->bit_width == 0) continue;
      if (m->bit_width > 0) {
        *has_union_or_bf = true;
        if (*nout < max_out) {
          out[*nout].off = off + m->offset;
          out[*nout].sz = m->ty->size;
          out[*nout].is_f = false;
          out[*nout].is_f32 = false;
          out[*nout].is_signed_int = false;
          (*nout)++;
        }
      } else {
        flatten_leaves(m->ty, off + m->offset, out, nout, max_out, has_union_or_bf);
      }
    }
    return;
  }
  if (t->kind == TY_ARRAY) {
    int esz = t->base->size;
    for (int i = 0; i < t->array_len && i * esz < 16; ++i) {
      flatten_leaves(t->base, off + i * esz, out, nout, max_out, has_union_or_bf);
    }
    return;
  }
  if (*nout < max_out) {
    out[*nout].off = off;
    out[*nout].sz = t->size;
    out[*nout].is_f = ty_is_flonum(t);
    out[*nout].is_f32 = ty_is_float32(t);
    out[*nout].is_signed_int = ty_is_integer(t) && !t->is_unsigned;
    (*nout)++;
  }
}

static StructClass classify_int_chunks(const Type *t) {
  StructClass c;
  memset(&c, 0, sizeof(c));
  c.memory = true;
  if (!t || t->size <= 0 || t->size > 16) return c;
  c.memory = false;
  c.n = (t->size + 7) / 8;
  c.off[0] = 0;
  c.sz[0] = t->size < 8 ? t->size : 8;
  c.off[1] = 8;
  c.sz[1] = t->size > 8 ? (t->size - 8) : 0;
  return c;
}

static StructClass classify_struct(const GenCtx *g, const Type *t) {
  StructClass c;
  memset(&c, 0, sizeof(c));
  c.memory = true;
  if (!t || t->size <= 0 || t->size > 16) return c;

  FlatLeaf leaves[32];
  int nleaves = 0;
  bool has_ubf = false;
  flatten_leaves(t, 0, leaves, &nleaves, 32, &has_ubf);

  if (g->rv64) {
    if (!has_ubf && nleaves == 1 && leaves[0].is_f) {
      c.memory = false;
      c.n = 1;
      c.sse[0] = true;
      c.fp32[0] = leaves[0].is_f32;
      c.off[0] = leaves[0].off;
      c.sz[0] = leaves[0].sz;
      return c;
    }
    if (!has_ubf && nleaves == 2 && (leaves[0].is_f || leaves[1].is_f)) {
      c.memory = false;
      c.n = 2;
      for (int k = 0; k < 2; ++k) {
        c.sse[k] = leaves[k].is_f;
        c.fp32[k] = leaves[k].is_f32;
        c.sext32[k] = !leaves[k].is_f && leaves[k].is_signed_int && leaves[k].sz < 8;
        c.off[k] = leaves[k].off;
        c.sz[k] = leaves[k].sz;
      }
      return c;
    }
    return classify_int_chunks(t);
  }

  c = classify_int_chunks(t);
  bool has_int[2] = {false, false};
  bool any[2] = {false, false};
  for (int i = 0; i < nleaves; ++i) {
    int idx = leaves[i].off / 8;
    if (idx < 0 || idx > 1) {
      c.memory = true;
      return c;
    }
    any[idx] = true;
    if (!leaves[i].is_f) has_int[idx] = true;
  }
  for (int i = 0; i < c.n; ++i) c.sse[i] = any[i] && !has_int[i];
  return c;
}

static IrOperand addr_at(GenCtx *g, IrOperand base, int off) {
  return off == 0 ? base : emit_gep(g, base, op_imm(off), 1);
}

static IrOperand load_chunk(GenCtx *g, IrOperand base, int off, int n) {
  if (n >= 8) return emit_load(g, addr_at(g, base, off), 8, false, false, false);
  IrOperand acc = op_imm(0);
  bool have = false;
  int pos = 0;
  static const int ws[3] = {4, 2, 1};
  for (int wi = 0; wi < 3; ++wi) {
    int w = ws[wi];
    while (n - pos >= w) {
      IrOperand v = emit_load(g, addr_at(g, base, off + pos), w, true, false, false);
      if (pos > 0) v = emit_binop(g, IR_SHL, v, op_imm(pos * 8), false);
      acc = have ? emit_binop(g, IR_OR, acc, v, false) : v;
      have = true;
      pos += w;
    }
  }
  return acc;
}

static void store_chunk(GenCtx *g, IrOperand base, int off, IrOperand v, int n) {
  if (n >= 8) {
    emit_store(g, v, addr_at(g, base, off), 8, false, false);
    return;
  }
  int pos = 0;
  static const int ws[3] = {4, 2, 1};
  for (int wi = 0; wi < 3; ++wi) {
    int w = ws[wi];
    while (n - pos >= w) {
      IrOperand part = pos > 0 ? emit_binop(g, IR_LSHR, v, op_imm(pos * 8), false) : v;
      emit_store(g, part, addr_at(g, base, off + pos), w, false, false);
      pos += w;
    }
  }
}

static IrOperand pack_struct_chunk(GenCtx *g, IrOperand base, const StructClass *c, int k,
                                   bool in_regs) {
  IrOperand v = load_chunk(g, base, c->off[k], c->sz[k]);
  if (g->rv64 && in_regs) {
    if (c->fp32[k]) {
      v = emit_binop(g, IR_OR, v, op_imm((int64_t)0xffffffff00000000ULL), false);
    } else if (c->sext32[k]) {
      int bits = c->sz[k] * 8;
      IrOperand shl = emit_binop(g, IR_SHL, v, op_imm(64 - bits), false);
      v = emit_binop(g, IR_ASHR, shl, op_imm(64 - bits), false);
    }
  }
  return v;
}

static void emit_copy_bytes(GenCtx *g, IrOperand dst, IrOperand src, int sz) {
  if (sz <= 0) return;
  if (sz <= 64) {
    int pos = 0;
    static const int ws[4] = {8, 4, 2, 1};
    for (int wi = 0; wi < 4; ++wi) {
      int w = ws[wi];
      while (sz - pos >= w) {
        IrOperand v = emit_load(g, addr_at(g, src, pos), w, true, false, false);
        emit_store(g, v, addr_at(g, dst, pos), w, false, false);
        pos += w;
      }
    }
    return;
  }
  IrInst *call = ir_inst_new(IR_CALL);
  call->type = IRT_I64;
  call->result = ir_alloc_vreg(g->fn);
  call->callee = str_intern("memcpy");
  call->nargs = 3;
  call->args[0] = dst;
  call->args[1] = src;
  call->args[2] = op_imm(sz);
  ir_append_inst(g->bb, call);
}

static void emit_zero_bytes(GenCtx *g, IrOperand dst, int sz) {
  if (sz <= 0) return;
  if (sz <= 64) {
    int pos = 0;
    static const int ws[4] = {8, 4, 2, 1};
    for (int wi = 0; wi < 4; ++wi) {
      int w = ws[wi];
      while (sz - pos >= w) {
        emit_store(g, op_imm(0), addr_at(g, dst, pos), w, false, false);
        pos += w;
      }
    }
    return;
  }
  IrInst *call = ir_inst_new(IR_CALL);
  call->type = IRT_I64;
  call->result = ir_alloc_vreg(g->fn);
  call->callee = str_intern("memset");
  call->nargs = 3;
  call->args[0] = dst;
  call->args[1] = op_imm(0);
  call->args[2] = op_imm(sz);
  ir_append_inst(g->bb, call);
}

/* =========================================================================
 * LValue / RValue Load, Store, Conversion & Expression Lowering
 * ========================================================================= */
static IrOperand gen_expr(GenCtx *g, const AstNode *n);
static LVal gen_lval(GenCtx *g, const AstNode *n);

static IrOperand var_address(GenCtx *g, AstObj *obj) {
  if (!obj->is_local || obj->is_static) return op_global(obj->name);
  if (obj->ir_direct_ptr) return op_vreg(obj->ir_ptr_vreg);
  if (obj->ir_alloca_vreg < 0) {
    IrOperand slot = emit_obj_slot(g, obj->ty, obj->align);
    obj->ir_alloca_vreg = slot.vreg;
  }
  return op_vreg(obj->ir_alloca_vreg);
}

static int bitfield_storage_width(const LVal *lv) {
  int need = (lv->bit_offset + lv->bit_width + 7) / 8;
  int w = lv->ty->size > 0 ? lv->ty->size : 4;
  if (w < need) {
    if (need <= 2) w = 2;
    else if (need <= 4) w = 4;
    else w = 8;
  }
  return w;
}

static IrOperand load_lval(GenCtx *g, const LVal *lv) {
  if (ty_is_struct_like(lv->ty) || lv->ty->kind == TY_ARRAY || lv->ty->kind == TY_FUNC) {
    return lv->addr;
  }
  if (lv->bit_width > 0) {
    int w = bitfield_storage_width(lv);
    IrOperand unit = emit_load(g, lv->addr, w, true, false, lv->ty->is_volatile);
    int hi = 64 - (lv->bit_offset + lv->bit_width);
    int lo = 64 - lv->bit_width;
    IrOperand s = emit_binop(g, IR_SHL, unit, op_imm(hi), false);
    return emit_binop(g, lv->ty->is_unsigned ? IR_LSHR : IR_ASHR, s, op_imm(lo), false);
  }
  int w = lv->ty->size;
  if (w != 1 && w != 2 && w != 4 && w != 8) w = 8;
  return emit_load(g, lv->addr, w, lv->ty->is_unsigned, ty_is_float32(lv->ty), lv->ty->is_volatile);
}

static IrOperand store_lval(GenCtx *g, const LVal *lv, IrOperand val) {
  if (ty_is_struct_like(lv->ty)) {
    emit_copy_bytes(g, lv->addr, val, lv->ty->size);
    return lv->addr;
  }
  if (lv->bit_width > 0) {
    int w = bitfield_storage_width(lv);
    IrOperand unit = emit_load(g, lv->addr, w, true, false, lv->ty->is_volatile);
    uint64_t mask = (lv->bit_width >= 64) ? ~0ULL : ((1ULL << lv->bit_width) - 1ULL);
    IrOperand cleared = emit_binop(g, IR_AND, unit, op_imm((int64_t)~(mask << lv->bit_offset)), false);
    IrOperand masked = emit_binop(g, IR_AND, val, op_imm((int64_t)mask), false);
    IrOperand shifted = lv->bit_offset > 0 ? emit_binop(g, IR_SHL, masked, op_imm(lv->bit_offset), false) : masked;
    IrOperand merged = emit_binop(g, IR_OR, cleared, shifted, false);
    emit_store(g, merged, lv->addr, w, false, lv->ty->is_volatile);
    /* Return truncated/sign-extended assigned bitfield value */
    int sh = 64 - lv->bit_width;
    if (lv->ty->is_unsigned) return masked;
    return emit_binop(g, IR_ASHR, emit_binop(g, IR_SHL, masked, op_imm(sh), false), op_imm(sh), false);
  }
  if (lv->ty->kind == TY_BOOL) val = emit_cmp(g, IR_ICMP, ICMP_NE, val, op_imm(0));
  int w = lv->ty->size;
  if (w != 1 && w != 2 && w != 4 && w != 8) w = 8;
  emit_store(g, val, lv->addr, w, ty_is_float32(lv->ty), lv->ty->is_volatile);
  if (ty_is_float32(lv->ty)) return emit_unop(g, IR_F32ROUND, val, false);
  return val;
}

static IrOperand convert_val(GenCtx *g, IrOperand v, const Type *from, const Type *to) {
  if (!from || !to || to->kind == TY_VOID) return v;
  if (to->kind == TY_BOOL) {
    if (ty_is_flonum(from)) return emit_cmp(g, IR_FCMP, ICMP_NE, v, op_fimm(0.0));
    return emit_cmp(g, IR_ICMP, ICMP_NE, v, op_imm(0));
  }
  if (ty_is_flonum(from) && ty_is_flonum(to)) {
    if (from->kind == TY_DOUBLE && to->kind == TY_FLOAT) return emit_unop(g, IR_F32ROUND, v, false);
    return v;
  }
  if (ty_is_integer(from) && ty_is_flonum(to)) {
    IrOperand iv = (from->size < 8 && from->is_unsigned) ? normalize_int(g, v, from) : v;
    IrOp op = (from->is_unsigned && from->size == 8) ? IR_UITOFP : IR_SITOFP;
    return emit_unop(g, op, iv, ty_is_float32(to));
  }
  if (ty_is_flonum(from) && ty_is_integer(to)) {
    IrOp op = (to->is_unsigned && to->size == 8) ? IR_FPTOUI : IR_FPTOSI;
    IrOperand iv = emit_unop(g, op, v, false);
    return normalize_int(g, iv, to);
  }
  if (!ty_is_integer(to) || to->size >= 8) return v;
  int fsz = ty_is_integer(from) ? from->size : 8;
  bool funs = ty_is_integer(from) ? from->is_unsigned : true;
  bool needs = (fsz > to->size) || (fsz == to->size && funs != to->is_unsigned) ||
               (fsz < to->size && to->is_unsigned && !funs);
  if (!needs) return v;
  return normalize_int(g, v, to);
}

static IrOperand gen_cond_bool(GenCtx *g, const AstNode *n) {
  IrOperand v = gen_expr(g, n);
  if (ty_is_flonum(n->ty)) return emit_cmp(g, IR_FCMP, ICMP_NE, v, op_fimm(0.0));
  if (v.kind == OP_IMM) return op_imm(v.imm != 0 ? 1 : 0);
  return v;
}

static bool is_user_defined_func(const GenCtx *g, const char *name) {
  for (const IrFunc *f = g->mod->funcs_head; f; f = f->next) {
    if (!f->is_decl && (f->name == name || strcmp(f->name, name) == 0)) return true;
  }
  return false;
}

static bool extract_str_lit(const AstNode *e, const uint8_t **out_bytes, int *out_cstrlen) {
  while (e && e->kind == ND_CAST && ty_is_ptr_like(e->ty)) e = e->lhs;
  if (e && e->kind == ND_ADDR) e = e->lhs;
  if (!e || (e->kind != ND_STR && e->kind != ND_VAR) || !e->obj || !e->obj->is_string_lit ||
      !e->obj->init_buf || !e->obj->ty || e->obj->ty->kind != TY_ARRAY || !e->obj->ty->base ||
      e->obj->ty->base->size != 1 || e->obj->ty->size < 1)
    return false;
  const uint8_t *b = e->obj->init_buf;
  int max_n = e->obj->ty->size;
  int len = 0;
  while (len < max_n && b[len] != 0) len++;
  if (len >= max_n) return false;
  *out_bytes = b;
  *out_cstrlen = len;
  return true;
}

static bool extract_const_int(const AstNode *e, int64_t *out_val) {
  while (e && e->kind == ND_CAST && ty_is_integer(e->ty) && e->lhs && ty_is_integer(e->lhs->ty) &&
         e->ty->size >= 4) {
    e = e->lhs;
  }
  if (e && e->kind == ND_NUM && ty_is_integer(e->ty)) {
    *out_val = (int64_t)e->ival;
    return true;
  }
  return false;
}

static void gen_branch(GenCtx *g, const AstNode *n, IrBlock *t_bb, IrBlock *f_bb) {
  if (!n) {
    emit_br(g, t_bb);
    return;
  }
  if (n->kind == ND_LOGNOT) {
    gen_branch(g, n->lhs, f_bb, t_bb);
    return;
  }
  if (n->kind == ND_CAST && n->ty->kind == TY_BOOL) {
    gen_branch(g, n->lhs, t_bb, f_bb);
    return;
  }
  if (n->kind == ND_COMMA) {
    gen_expr(g, n->lhs);
    gen_branch(g, n->rhs, t_bb, f_bb);
    return;
  }
  if (n->kind == ND_LOGAND) {
    IrBlock *rhs_bb = ir_create_block(g->fn, "land.rhs");
    gen_branch(g, n->lhs, rhs_bb, f_bb);
    g->bb = rhs_bb;
    gen_branch(g, n->rhs, t_bb, f_bb);
    return;
  }
  if (n->kind == ND_LOGOR) {
    IrBlock *rhs_bb = ir_create_block(g->fn, "lor.rhs");
    gen_branch(g, n->lhs, t_bb, rhs_bb);
    g->bb = rhs_bb;
    gen_branch(g, n->rhs, t_bb, f_bb);
    return;
  }
  IrOperand c = gen_cond_bool(g, n);
  emit_condbr(g, c, t_bb, f_bb);
}

static LVal gen_lval(GenCtx *g, const AstNode *n) {
  LVal lv;
  memset(&lv, 0, sizeof(lv));
  switch (n->kind) {
    case ND_VAR:
    case ND_STR:
      lv.addr = var_address(g, n->obj);
      lv.ty = n->ty;
      return lv;
    case ND_DEREF:
      lv.addr = gen_expr(g, n->lhs);
      lv.ty = n->ty;
      return lv;
    case ND_MEMBER: {
      LVal base = gen_lval(g, n->lhs);
      lv.addr = addr_at(g, base.addr, n->member_offset);
      lv.ty = n->ty;
      lv.bit_width = n->bit_width;
      lv.bit_offset = n->bit_offset;
      return lv;
    }
    case ND_COMMA:
      gen_expr(g, n->lhs);
      return gen_lval(g, n->rhs);
    default:
      /* Struct rvalue (e.g. `make_pair().a`) whose expression returned an address */
      if (ty_is_struct_like(n->ty)) {
        lv.addr = gen_expr(g, n);
        lv.ty = n->ty;
        return lv;
      }
      diag_error_tok(n->tok, "expression is not an lvalue");
      return lv;
  }
}

static int ret_ext_code(const Type *t) {
  if (!t) return 0;
  switch (t->kind) {
    case TY_BOOL: return 2;
    case TY_CHAR: return t->is_unsigned ? 2 : 1;
    case TY_SHORT: return t->is_unsigned ? 4 : 3;
    case TY_INT:
    case TY_ENUM: return t->is_unsigned ? 6 : 5;
    default: return 0;
  }
}

static IrOperand emit_builtin(GenCtx *g, BuiltinId bid, const AstNode *args) {
  IrOperand a0 = args ? gen_expr(g, args) : op_imm(0);
  IrOperand a1 = (args && args->next) ? gen_expr(g, args->next) : op_imm(0);

  switch (bid) {
    case BI_PREFETCH:
      for (const AstNode *p = (args && args->next) ? args->next->next : NULL; p; p = p->next) {
        gen_expr(g, p);
      }
      return op_none();
    case BI_ISUNORDERED:
    case BI_ISLESS:
    case BI_ISLESSEQUAL:
    case BI_ISGREATER:
    case BI_ISGREATEREQUAL:
    case BI_ISLESSGREATER: {
      if (args && !ty_is_flonum(args->ty)) a0 = convert_val(g, a0, args->ty, ty_double);
      if (args && args->next && !ty_is_flonum(args->next->ty))
        a1 = convert_val(g, a1, args->next->ty, ty_double);
      IrOperand u0 = emit_cmp(g, IR_FCMP, ICMP_NE, a0, a0);
      IrOperand u1 = emit_cmp(g, IR_FCMP, ICMP_NE, a1, a1);
      IrOperand un = emit_binop(g, IR_OR, u0, u1, false);
      if (bid == BI_ISUNORDERED) return un;
      IrOperand ord = emit_cmp(g, IR_ICMP, ICMP_EQ, un, op_imm(0));
      IrCmpPred p = (bid == BI_ISLESS)           ? ICMP_LT
                    : (bid == BI_ISLESSEQUAL)    ? ICMP_LE
                    : (bid == BI_ISGREATER)      ? ICMP_GT
                    : (bid == BI_ISGREATEREQUAL) ? ICMP_GE
                                                 : ICMP_NE;
      IrOperand cmp = emit_cmp(g, IR_FCMP, p, a0, a1);
      return emit_binop(g, IR_AND, ord, cmp, false);
    }
    case BI_SIGNBIT: {
      if (args && !ty_is_flonum(args->ty)) a0 = convert_val(g, a0, args->ty, ty_double);
      return emit_binop(g, IR_LSHR, a0, op_imm(63), false);
    }
    case BI_BSWAP16: {
      IrOperand x = emit_binop(g, IR_AND, a0, op_imm(0xffff), false);
      IrOperand hi = emit_binop(g, IR_AND, emit_binop(g, IR_SHL, x, op_imm(8), false), op_imm(0xff00), false);
      IrOperand lo = emit_binop(g, IR_LSHR, x, op_imm(8), false);
      return emit_binop(g, IR_OR, hi, lo, false);
    }
    case BI_BSWAP32: {
      IrOperand x = emit_binop(g, IR_AND, a0, op_imm(0xffffffffLL), false);
      IrOperand b0 = emit_binop(g, IR_AND, emit_binop(g, IR_SHL, x, op_imm(24), false), op_imm(0xff000000LL), false);
      IrOperand b1 = emit_binop(g, IR_AND, emit_binop(g, IR_SHL, x, op_imm(8), false), op_imm(0x00ff0000LL), false);
      IrOperand b2 = emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, x, op_imm(8), false), op_imm(0x0000ff00LL), false);
      IrOperand b3 = emit_binop(g, IR_LSHR, x, op_imm(24), false);
      return emit_binop(g, IR_OR, emit_binop(g, IR_OR, b0, b1, false),
                        emit_binop(g, IR_OR, b2, b3, false), false);
    }
    case BI_BSWAP64: {
      IrOperand acc = op_imm(0);
      for (int i = 0; i < 8; ++i) {
        IrOperand byte_v = emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, a0, op_imm(i * 8), false),
                                      op_imm(0xff), false);
        IrOperand placed = emit_binop(g, IR_SHL, byte_v, op_imm((7 - i) * 8), false);
        acc = (i == 0) ? placed : emit_binop(g, IR_OR, acc, placed, false);
      }
      return acc;
    }
    case BI_POPCNT32:
    case BI_POPCNT64:
    case BI_PARITY32:
    case BI_PARITY64: {
      IrOperand x = (bid == BI_POPCNT32 || bid == BI_PARITY32)
                        ? emit_binop(g, IR_AND, a0, op_imm(0xffffffffLL), false)
                        : a0;
      IrOperand m1 = op_imm(0x5555555555555555LL);
      IrOperand m2 = op_imm(0x3333333333333333LL);
      IrOperand m4 = op_imm(0x0f0f0f0f0f0f0f0fLL);
      IrOperand h01 = op_imm(0x0101010101010101LL);
      x = emit_binop(g, IR_SUB, x, emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, x, op_imm(1), false), m1, false), false);
      x = emit_binop(g, IR_ADD, emit_binop(g, IR_AND, x, m2, false),
                     emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, x, op_imm(2), false), m2, false), false);
      x = emit_binop(g, IR_AND, emit_binop(g, IR_ADD, x, emit_binop(g, IR_LSHR, x, op_imm(4), false), false), m4, false);
      IrOperand cnt = emit_binop(g, IR_LSHR, emit_binop(g, IR_MUL, x, h01, false), op_imm(56), false);
      if (bid == BI_PARITY32 || bid == BI_PARITY64) return emit_binop(g, IR_AND, cnt, op_imm(1), false);
      return cnt;
    }
    case BI_CTZ32:
    case BI_CTZ64:
    case BI_FFS32:
    case BI_FFS64: {
      bool is32 = (bid == BI_CTZ32 || bid == BI_FFS32);
      IrOperand x = is32 ? emit_binop(g, IR_AND, a0, op_imm(0xffffffffLL), false) : a0;
      /* Isolate lowest set bit `lsb = x & -x`, then popcount(lsb - 1) */
      IrOperand lsb = emit_binop(g, IR_AND, x, emit_unop(g, IR_NEG, x, false), false);
      IrOperand m = emit_binop(g, IR_SUB, lsb, op_imm(1), false);
      if (is32) m = emit_binop(g, IR_AND, m, op_imm(0xffffffffLL), false);
      IrOperand m1 = op_imm(0x5555555555555555LL);
      IrOperand m2 = op_imm(0x3333333333333333LL);
      IrOperand m4 = op_imm(0x0f0f0f0f0f0f0f0fLL);
      IrOperand h01 = op_imm(0x0101010101010101LL);
      m = emit_binop(g, IR_SUB, m, emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, m, op_imm(1), false), m1, false), false);
      m = emit_binop(g, IR_ADD, emit_binop(g, IR_AND, m, m2, false),
                     emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, m, op_imm(2), false), m2, false), false);
      m = emit_binop(g, IR_AND, emit_binop(g, IR_ADD, m, emit_binop(g, IR_LSHR, m, op_imm(4), false), false), m4, false);
      IrOperand ctz = emit_binop(g, IR_LSHR, emit_binop(g, IR_MUL, m, h01, false), op_imm(56), false);
      if (bid == BI_FFS32 || bid == BI_FFS64) {
        IrOperand nz = emit_cmp(g, IR_ICMP, ICMP_NE, x, op_imm(0));
        return emit_select(g, nz, emit_binop(g, IR_ADD, ctz, op_imm(1), false), op_imm(0));
      }
      return ctz;
    }
    case BI_CLZ32:
    case BI_CLZ64: {
      bool is32 = (bid == BI_CLZ32);
      IrOperand x = is32 ? emit_binop(g, IR_AND, a0, op_imm(0xffffffffLL), false) : a0;
      static const int shifts[6] = {1, 2, 4, 8, 16, 32};
      for (int i = 0; i < (is32 ? 5 : 6); ++i) {
        x = emit_binop(g, IR_OR, x, emit_binop(g, IR_LSHR, x, op_imm(shifts[i]), false), false);
      }
      IrOperand m1 = op_imm(0x5555555555555555LL);
      IrOperand m2 = op_imm(0x3333333333333333LL);
      IrOperand m4 = op_imm(0x0f0f0f0f0f0f0f0fLL);
      IrOperand h01 = op_imm(0x0101010101010101LL);
      x = emit_binop(g, IR_SUB, x, emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, x, op_imm(1), false), m1, false), false);
      x = emit_binop(g, IR_ADD, emit_binop(g, IR_AND, x, m2, false),
                     emit_binop(g, IR_AND, emit_binop(g, IR_LSHR, x, op_imm(2), false), m2, false), false);
      x = emit_binop(g, IR_AND, emit_binop(g, IR_ADD, x, emit_binop(g, IR_LSHR, x, op_imm(4), false), false), m4, false);
      IrOperand ones = emit_binop(g, IR_LSHR, emit_binop(g, IR_MUL, x, h01, false), op_imm(56), false);
      return emit_binop(g, IR_SUB, op_imm(is32 ? 32 : 64), ones, false);
    }
    case BI_COPYSIGN64:
    case BI_COPYSIGN32: {
      /* All FP carriers in GPR/vreg are IEEE-754 binary64 bit patterns */
      IrOperand mag = emit_binop(g, IR_AND, a0, op_imm(0x7fffffffffffffffLL), false);
      IrOperand sgn = emit_binop(g, IR_AND, a1, op_imm((int64_t)0x8000000000000000ULL), false);
      IrOperand res = emit_binop(g, IR_OR, mag, sgn, false);
      if (bid == BI_COPYSIGN32) res = emit_unop(g, IR_F32ROUND, res, false);
      return res;
    }
    case BI_ISNAN:
      return emit_cmp(g, IR_FCMP, ICMP_NE, a0, a0);
    case BI_ISINF:
    case BI_ISINF_SIGN: {
      IrOperand mag = emit_binop(g, IR_AND, a0, op_imm(0x7fffffffffffffffLL), false);
      IrOperand is_i = emit_cmp(g, IR_ICMP, ICMP_EQ, mag, op_imm(0x7ff0000000000000LL));
      if (bid == BI_ISINF) return is_i;
      IrOperand neg = emit_cmp(g, IR_ICMP, ICMP_LT, a0, op_imm(0));
      IrOperand sgn = emit_select(g, neg, op_imm(-1), op_imm(1));
      return emit_select(g, is_i, sgn, op_imm(0));
    }
    case BI_ISFINITE: {
      IrOperand mag = emit_binop(g, IR_AND, a0, op_imm(0x7fffffffffffffffLL), false);
      return emit_cmp(g, IR_ICMP, ICMP_ULT, mag, op_imm(0x7ff0000000000000LL));
    }
  }
  return op_imm(0);
}

static bool try_emit_libc_builtin(GenCtx *g, const AstNode *n, IrOperand *out) {
  if (!n->callee_name || is_user_defined_func(g, n->callee_name)) return false;
  const char *cn = n->callee_name;
  const AstNode *a0 = n->args;
  const AstNode *a1 = a0 ? a0->next : NULL;
  const AstNode *a2 = a1 ? a1->next : NULL;

  /* 1. strlen("literal") -> compile-time constant */
  if (strcmp(cn, "strlen") == 0 && a0 && !a1) {
    const uint8_t *lit = NULL;
    int len = 0;
    if (extract_str_lit(a0, &lit, &len)) {
      *out = op_imm(len);
      return true;
    }
  }

  /* 2. Zero-block strcmp(s, "") / strcmp("a", "b") */
  if (strcmp(cn, "strcmp") == 0 && a0 && a1 && !a2) {
    const uint8_t *lit0 = NULL, *lit1 = NULL;
    int len0 = 0, len1 = 0;
    bool s0 = extract_str_lit(a0, &lit0, &len0);
    bool s1 = extract_str_lit(a1, &lit1, &len1);
    if (s0 && s1) {
      *out = op_imm(strcmp((const char *)lit0, (const char *)lit1));
      return true;
    }
    if (s1 && len1 == 0) {
      IrOperand p = gen_expr(g, a0);
      *out = emit_load(g, p, 1, true, false, false);
      return true;
    }
    if (s0 && len0 == 0) {
      IrOperand p = gen_expr(g, a1);
      IrOperand ch = emit_load(g, p, 1, true, false, false);
      *out = emit_unop(g, IR_NEG, ch, false);
      return true;
    }
  }

  /* 3. Small constant-size memset / memcpy / memmove on x86-64 (unaligned-safe, unlocks SROA!) */
  if (!g->rv64 && a0 && a1 && a2 && !a2->next) {
    int64_t sz = -1;
    if ((strcmp(cn, "memset") == 0 || strcmp(cn, "__builtin_memset") == 0) &&
        extract_const_int(a2, &sz) && sz >= 0 && sz <= 32) {
      int64_t cval = 0;
      if (extract_const_int(a1, &cval)) {
        IrOperand dst = gen_expr(g, a0);
        uint64_t b = (uint8_t)cval;
        uint64_t pat = b * 0x0101010101010101ULL;
        int pos = 0;
        static const int ws[4] = {8, 4, 2, 1};
        for (int wi = 0; wi < 4; ++wi) {
          int w = ws[wi];
          while (sz - pos >= w) {
            int64_t imm = (w == 8)   ? (int64_t)pat
                          : (w == 4) ? (int64_t)(int32_t)(uint32_t)pat
                          : (w == 2) ? (int64_t)(uint16_t)pat
                                     : (int64_t)b;
            emit_store(g, op_imm(imm), addr_at(g, dst, pos), w, false, false);
            pos += w;
          }
        }
        *out = dst;
        return true;
      }
    }
    if ((strcmp(cn, "memcpy") == 0 || strcmp(cn, "__builtin_memcpy") == 0 ||
         strcmp(cn, "memmove") == 0 || strcmp(cn, "__builtin_memmove") == 0) &&
        extract_const_int(a2, &sz) && (sz == 0 || sz == 1 || sz == 2 || sz == 4 || sz == 8 || sz == 16)) {
      IrOperand dst = gen_expr(g, a0);
      IrOperand src = gen_expr(g, a1);
      if (sz == 16) {
        IrOperand v0 = emit_load(g, src, 8, true, false, false);
        IrOperand v1 = emit_load(g, addr_at(g, src, 8), 8, true, false, false);
        emit_store(g, v0, dst, 8, false, false);
        emit_store(g, v1, addr_at(g, dst, 8), 8, false, false);
      } else if (sz > 0) {
        IrOperand v0 = emit_load(g, src, (int)sz, true, false, false);
        emit_store(g, v0, dst, (int)sz, false, false);
      }
      *out = dst;
      return true;
    }
  }
  return false;
}

static IrOperand gen_call(GenCtx *g, const AstNode *n) {
  bool indirect = (n->callee_name == NULL);
  if (!indirect) {
    IrOperand bi_res = op_none();
    if (try_emit_libc_builtin(g, n, &bi_res)) return bi_res;
  }
  IrOperand fn_ptr = indirect ? gen_expr(g, n->lhs) : op_none();
  const Type *fty = n->func_ty;
  const Type *ret_ty = n->ty ? n->ty : ty_int;

  /* Ensure direct callee symbol exists as declaration in IrModule */
  if (!indirect && !ir_find_func(g->mod, n->callee_name)) {
    IrFunc *decl = ir_create_func(g->mod, n->callee_name,
                                  ret_ty->kind == TY_VOID ? IRT_VOID : IRT_I64, true);
    decl->ret_float = ty_is_flonum(ret_ty);
    decl->is_variadic = fty ? fty->is_variadic : false;
  }

  bool struct_ret = ty_is_struct_like(ret_ty);
  StructClass rc = struct_ret ? classify_struct(g, ret_ty) : classify_int_chunks(NULL);
  bool use_sret = struct_ret && rc.memory;

  PtrVec op_vec;
  IntVec flt_vec;
  IntVec stk_vec;
  memset(&op_vec, 0, sizeof(op_vec));
  memset(&flt_vec, 0, sizeof(flt_vec));
  memset(&stk_vec, 0, sizeof(stk_vec));

  auto_push_arg:
  (void)0;
  if (indirect) {
    IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
    *box = fn_ptr;
    pvec_push(&op_vec, box);
  }

  int gp_used = 0, fp_used = 0;
  IrOperand sret_slot = op_none();
  if (use_sret) {
    sret_slot = emit_obj_slot(g, ret_ty, 8);
    IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
    *box = sret_slot;
    pvec_push(&op_vec, box);
    ivec_push(&flt_vec, 0);
    ivec_push(&stk_vec, 0);
    gp_used = 1;
  }

  int proto_cnt = 0;
  if (fty && fty->has_proto) {
    for (const ParamType *pp = fty->params; pp; pp = pp->next) proto_cnt++;
  }

  int arg_idx = 0;
  for (const AstNode *a = n->args; a; a = a->next, ++arg_idx) {
    IrOperand av = gen_expr(g, a);
    const Type *at = a->ty;
    bool unnamed = (fty && fty->is_variadic && arg_idx >= proto_cnt);

    if (ty_is_struct_like(at)) {
      int st_sz = at->size;
      if (g->rv64 && st_sz > 16) {
        IrOperand copy = emit_obj_slot(g, at, 8);
        emit_copy_bytes(g, copy, av, st_sz);
        IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
        *box = copy;
        pvec_push(&op_vec, box);
        ivec_push(&flt_vec, 0);
        ivec_push(&stk_vec, 0);
        gp_used++;
        continue;
      }
      StructClass c = classify_struct(g, at);
      int need_g = 0, need_f = 0;
      for (int k = 0; k < c.n; ++k) {
        if (c.sse[k]) need_f++;
        else need_g++;
      }
      bool in_regs = !c.memory && !(g->rv64 && unnamed) &&
                     (gp_used + need_g <= (g->rv64 ? 8 : 6)) && (fp_used + need_f <= 8);
      if (in_regs) {
        for (int k = 0; k < c.n; ++k) {
          IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
          *box = pack_struct_chunk(g, av, &c, k, true);
          pvec_push(&op_vec, box);
          ivec_push(&flt_vec, c.sse[k] ? 1 : 0);
          ivec_push(&stk_vec, 0);
        }
        gp_used += need_g;
        fp_used += need_f;
      } else {
        int nchunks = (st_sz + 7) / 8;
        for (int k = 0; k < nchunks; ++k) {
          int csz = (st_sz - k * 8) < 8 ? (st_sz - k * 8) : 8;
          IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
          *box = load_chunk(g, av, k * 8, csz);
          pvec_push(&op_vec, box);
          ivec_push(&flt_vec, 0);
          ivec_push(&stk_vec, g->rv64 ? 0 : 1);
        }
        if (g->rv64) gp_used += nchunks;
      }
      continue;
    }

    bool fp = ty_is_flonum(at) && (!g->rv64 || (!unnamed && fp_used < 8));
    if (ty_is_float32(at)) av = emit_unop(g, IR_F32PACK, av, false);
    if (g->rv64 && ty_is_integer(at) && at->size == 4 && at->is_unsigned) {
      av = normalize_int(g, av, ty_int); /* RV64 LP64 sign-extends 32-bit unsigned args */
    }
    IrOperand *box = (IrOperand *)arena_alloc(sizeof(IrOperand));
    *box = av;
    pvec_push(&op_vec, box);
    ivec_push(&flt_vec, fp ? 1 : 0);
    ivec_push(&stk_vec, 0);
    if (fp) fp_used++;
    else gp_used++;
  }

  IrInst *call = ir_inst_new(IR_CALL);
  call->type = (ret_ty->kind == TY_VOID && !use_sret) ? IRT_VOID : IRT_I64;
  if (call->type != IRT_VOID) call->result = ir_alloc_vreg(g->fn);
  call->indirect = indirect;
  call->callee = indirect ? NULL : n->callee_name;
  call->nargs = op_vec.len;
  call->call_args = (IrOperand *)arena_alloc((size_t)(op_vec.len + 1) * sizeof(IrOperand));
  for (int i = 0; i < op_vec.len; ++i) call->call_args[i] = *(IrOperand *)op_vec.items[i];
  call->ncall_meta = flt_vec.len;
  call->arg_float = (bool *)arena_alloc((size_t)(flt_vec.len + 1) * sizeof(bool));
  call->arg_stack = (bool *)arena_alloc((size_t)(stk_vec.len + 1) * sizeof(bool));
  for (int i = 0; i < flt_vec.len; ++i) {
    call->arg_float[i] = flt_vec.items[i] != 0;
    call->arg_stack[i] = stk_vec.items[i] != 0;
  }

  if (struct_ret) {
    if (use_sret) {
      ir_append_inst(g->bb, call);
      return sret_slot;
    }
    call->ret_float = rc.sse[0];
    call->ret2 = (rc.n == 2) ? (rc.sse[1] ? 2 : 1) : 0;
    call->ret_ext = 0;
    ir_append_inst(g->bb, call);
    IrOperand r1 = op_vreg(call->result);
    IrOperand r2 = op_none();
    if (rc.n == 2) {
      IrInst *c2 = ir_inst_new(IR_CALLRET2);
      c2->type = IRT_I64;
      c2->result = ir_alloc_vreg(g->fn);
      c2->ret_float = rc.sse[1];
      c2->ncall_meta = 1;
      c2->arg_float = (bool *)arena_alloc(sizeof(bool));
      c2->arg_float[0] = rc.sse[0];
      ir_append_inst(g->bb, c2);
      r2 = op_vreg(c2->result);
    }
    IrOperand tmp = emit_obj_slot(g, ret_ty, 8);
    store_chunk(g, tmp, rc.off[0], r1, rc.sz[0]);
    if (rc.n == 2) store_chunk(g, tmp, rc.off[1], r2, rc.sz[1]);
    return tmp;
  }

  call->ret_float = ty_is_flonum(ret_ty);
  call->ret_ext = ret_ext_code(ret_ty);
  ir_append_inst(g->bb, call);
  if (call->type == IRT_VOID) return op_none();
  IrOperand res = op_vreg(call->result);
  if (ty_is_float32(ret_ty)) res = emit_unop(g, IR_F32UNPACK, res, false);
  return res;
  goto auto_push_arg;
}

static IrOperand eval_arith_op(GenCtx *g, NodeKind k, IrOperand l, const Type *lty, IrOperand r,
                               const Type *rty, const Type *res_ty) {
  /* Pointer arithmetic */
  if ((k == ND_ADD || k == ND_SUB) && ty_is_ptr_like(lty) && ty_is_integer(rty)) {
    int stride = (lty->base && lty->base->size > 0) ? lty->base->size : 1;
    IrOperand idx = convert_val(g, r, rty, ty_long);
    if (k == ND_SUB) idx = (idx.kind == OP_IMM) ? op_imm(-idx.imm) : emit_unop(g, IR_NEG, idx, false);
    if (idx.kind == OP_IMM) return addr_at(g, l, (int)(idx.imm * stride));
    return emit_gep(g, l, idx, stride);
  }
  if (k == ND_PTR_DIFF) {
    int stride = (lty->base && lty->base->size > 0) ? lty->base->size : 1;
    IrOperand diff = emit_binop(g, IR_SUB, l, r, false);
    return stride == 1 ? diff : emit_binop(g, IR_SDIV, diff, op_imm(stride), false);
  }

  if (k == ND_SHL || k == ND_SHR) {
    Type *pt = int_promote((Type *)lty);
    IrOperand a = convert_val(g, l, lty, pt);
    IrOperand b = convert_val(g, r, rty, ty_int);
    IrOp iop = (k == ND_SHL) ? IR_SHL : (pt->is_unsigned ? IR_LSHR : IR_ASHR);
    IrOperand res = emit_binop(g, iop, a, b, false);
    if (k == ND_SHL && pt->size < 8) res = normalize_int(g, res, pt);
    return convert_val(g, res, pt, res_ty);
  }

  Type *ct = usual_arith_conv((Type *)lty, (Type *)rty);
  IrOperand a = convert_val(g, l, lty, ct);
  IrOperand b = convert_val(g, r, rty, ct);
  if (ty_is_flonum(ct)) {
    IrOp fop = (k == ND_ADD) ? IR_FADD : (k == ND_SUB) ? IR_FSUB : (k == ND_MUL) ? IR_FMUL : IR_FDIV;
    IrOperand res = emit_binop(g, fop, a, b, ty_is_float32(ct));
    return convert_val(g, res, ct, res_ty);
  }

  bool uns = ct->is_unsigned;
  IrOp iop = IR_ADD;
  switch (k) {
    case ND_ADD: iop = IR_ADD; break;
    case ND_SUB: iop = IR_SUB; break;
    case ND_MUL: iop = IR_MUL; break;
    case ND_DIV: iop = uns ? IR_UDIV : IR_SDIV; break;
    case ND_MOD: iop = uns ? IR_UREM : IR_SREM; break;
    case ND_BITAND: iop = IR_AND; break;
    case ND_BITOR: iop = IR_OR; break;
    case ND_BITXOR: iop = IR_XOR; break;
    default: break;
  }
  IrOperand res = emit_binop(g, iop, a, b, false);
  if (uns && ct->size < 8 && (iop == IR_ADD || iop == IR_SUB || iop == IR_MUL)) {
    res = normalize_int(g, res, ct);
  }
  return convert_val(g, res, ct, res_ty);
}

static IrOperand gen_expr(GenCtx *g, const AstNode *n) {
  if (!n) return op_none();
  switch (n->kind) {
    case ND_NULL_EXPR: return op_none();
    case ND_NUM:
      if (ty_is_flonum(n->ty)) return op_fimm(n->fval);
      return normalize_int(g, op_imm((int64_t)n->ival), n->ty);
    case ND_VAR:
    case ND_STR:
    case ND_DEREF:
    case ND_MEMBER: {
      LVal lv = gen_lval(g, n);
      return load_lval(g, &lv);
    }
    case ND_ADDR: {
      LVal lv = gen_lval(g, n->lhs);
      return lv.addr;
    }
    case ND_CAST: {
      IrOperand v = gen_expr(g, n->lhs);
      if (n->ty->kind == TY_VOID) return op_none();
      return convert_val(g, v, n->lhs->ty, n->ty);
    }
    case ND_NEG: {
      IrOperand v = gen_expr(g, n->lhs);
      if (ty_is_flonum(n->ty)) return emit_unop(g, IR_FNEG, v, ty_is_float32(n->ty));
      IrOperand r = emit_unop(g, IR_NEG, v, false);
      if (n->ty->is_unsigned && n->ty->size < 8) r = normalize_int(g, r, n->ty);
      return r;
    }
    case ND_BITNOT: {
      IrOperand v = gen_expr(g, n->lhs);
      IrOperand r = emit_unop(g, IR_NOT, v, false);
      return normalize_int(g, r, n->ty);
    }
    case ND_LOGNOT: {
      IrOperand v = gen_expr(g, n->lhs);
      if (ty_is_flonum(n->lhs->ty)) return emit_cmp(g, IR_FCMP, ICMP_EQ, v, op_fimm(0.0));
      return emit_cmp(g, IR_ICMP, ICMP_EQ, v, op_imm(0));
    }
    case ND_ADD:
    case ND_SUB:
    case ND_PTR_DIFF:
    case ND_MUL:
    case ND_DIV:
    case ND_MOD:
    case ND_BITAND:
    case ND_BITOR:
    case ND_BITXOR:
    case ND_SHL:
    case ND_SHR: {
      IrOperand l = gen_expr(g, n->lhs);
      IrOperand r = gen_expr(g, n->rhs);
      return eval_arith_op(g, n->kind, l, n->lhs->ty, r, n->rhs->ty, n->ty);
    }
    case ND_EQ:
    case ND_NE:
    case ND_LT:
    case ND_LE: {
      IrOperand l = gen_expr(g, n->lhs);
      IrOperand r = gen_expr(g, n->rhs);
      bool flt = ty_is_flonum(n->lhs->ty);
      bool uns = !flt && (n->lhs->ty->is_unsigned || ty_is_ptr_like(n->lhs->ty));
      IrCmpPred p = ICMP_EQ;
      if (n->kind == ND_EQ) p = ICMP_EQ;
      else if (n->kind == ND_NE) p = ICMP_NE;
      else if (n->kind == ND_LT) p = uns ? ICMP_ULT : ICMP_LT;
      else if (n->kind == ND_LE) p = uns ? ICMP_ULE : ICMP_LE;
      return emit_cmp(g, flt ? IR_FCMP : IR_ICMP, p, l, r);
    }
    case ND_LOGAND:
    case ND_LOGOR: {
      IrOperand slot = emit_alloca_entry(g, 1, 8);
      IrBlock *t_bb = ir_create_block(g->fn, "bool.true");
      IrBlock *f_bb = ir_create_block(g->fn, "bool.false");
      IrBlock *end_bb = ir_create_block(g->fn, "bool.end");
      gen_branch(g, n, t_bb, f_bb);

      g->bb = t_bb;
      emit_store(g, op_imm(1), slot, 8, false, false);
      emit_br(g, end_bb);

      g->bb = f_bb;
      emit_store(g, op_imm(0), slot, 8, false, false);
      emit_br(g, end_bb);

      g->bb = end_bb;
      return emit_load(g, slot, 8, false, false, false);
    }
    case ND_COND: {
      /* Zero-block IR_SELECT lowering for non-trapping pure scalar/pointer ternary arms */
      if (n->ty && n->ty->kind != TY_VOID && !ty_is_struct_like(n->ty) && !ty_is_flonum(n->ty)) {
        const AstNode *tb = n->then_br, *eb = n->else_br;
        while (tb && tb->kind == ND_CAST && !ty_is_flonum(tb->ty) && !ty_is_flonum(tb->lhs->ty))
          tb = tb->lhs;
        while (eb && eb->kind == ND_CAST && !ty_is_flonum(eb->ty) && !ty_is_flonum(eb->lhs->ty))
          eb = eb->lhs;
        bool t_pure = tb && ((tb->kind == ND_NUM && !ty_is_flonum(tb->ty)) || tb->kind == ND_STR ||
                             (tb->kind == ND_ADDR && tb->lhs &&
                              (tb->lhs->kind == ND_STR || tb->lhs->kind == ND_VAR)) ||
                             (tb->kind == ND_VAR && tb->ty && !tb->ty->is_volatile));
        bool e_pure = eb && ((eb->kind == ND_NUM && !ty_is_flonum(eb->ty)) || eb->kind == ND_STR ||
                             (eb->kind == ND_ADDR && eb->lhs &&
                              (eb->lhs->kind == ND_STR || eb->lhs->kind == ND_VAR)) ||
                             (eb->kind == ND_VAR && eb->ty && !eb->ty->is_volatile));
        if (t_pure && e_pure) {
          IrOperand cv = gen_cond_bool(g, n->cond);
          IrOperand tv = gen_expr(g, n->then_br);
          IrOperand ev = gen_expr(g, n->else_br);
          return emit_select(g, cv, tv, ev);
        }
      }
      IrBlock *t_bb = ir_create_block(g->fn, "cond.true");
      IrBlock *e_bb = ir_create_block(g->fn, "cond.false");
      IrBlock *end_bb = ir_create_block(g->fn, "cond.end");
      IrOperand slot = (n->ty->kind != TY_VOID) ? emit_obj_slot(g, n->ty, 8) : op_none();
      gen_branch(g, n->cond, t_bb, e_bb);

      g->bb = t_bb;
      IrOperand tv = gen_expr(g, n->then_br);
      if (n->ty->kind != TY_VOID) {
        if (ty_is_struct_like(n->ty)) emit_copy_bytes(g, slot, tv, n->ty->size);
        else emit_store(g, tv, slot, 8, false, false);
      }
      emit_br(g, end_bb);

      g->bb = e_bb;
      IrOperand ev = gen_expr(g, n->else_br);
      if (n->ty->kind != TY_VOID) {
        if (ty_is_struct_like(n->ty)) emit_copy_bytes(g, slot, ev, n->ty->size);
        else emit_store(g, ev, slot, 8, false, false);
      }
      emit_br(g, end_bb);

      g->bb = end_bb;
      if (n->ty->kind == TY_VOID) return op_none();
      if (ty_is_struct_like(n->ty)) return slot;
      return emit_load(g, slot, 8, false, false, false);
    }
    case ND_COMMA:
      gen_expr(g, n->lhs);
      return gen_expr(g, n->rhs);
    case ND_ASSIGN: {
      LVal lv = gen_lval(g, n->lhs);
      IrOperand rv = gen_expr(g, n->rhs);
      return store_lval(g, &lv, rv);
    }
    case ND_OP_ASSIGN: {
      LVal lv = gen_lval(g, n->lhs);
      IrOperand rv = gen_expr(g, n->rhs);
      IrOperand cur = load_lval(g, &lv);
      Type *lhs_val_ty = (lv.bit_width > 0) ? promote_bitfield(lv.ty, lv.bit_width) : lv.ty;
      IrOperand next_v = eval_arith_op(g, n->op_kind, cur, lhs_val_ty, rv, n->rhs->ty, lv.ty);
      return store_lval(g, &lv, next_v);
    }
    case ND_POST_INCDEC: {
      LVal lv = gen_lval(g, n->lhs);
      IrOperand old_v = load_lval(g, &lv);
      int64_t d = (int64_t)n->ival;
      IrOperand delta_op = ty_is_flonum(lv.ty) ? op_fimm((double)d) : op_imm(1);
      Type *delta_ty = ty_is_flonum(lv.ty) ? lv.ty : ty_int;
      Type *lhs_val_ty = (lv.bit_width > 0) ? promote_bitfield(lv.ty, lv.bit_width) : lv.ty;
      IrOperand next_v = eval_arith_op(g, d > 0 ? ND_ADD : ND_SUB, old_v, lhs_val_ty, delta_op,
                                       delta_ty, lv.ty);
      store_lval(g, &lv, next_v);
      return old_v;
    }
    case ND_CALL: return gen_call(g, n);
    case ND_BUILTIN: return emit_builtin(g, n->builtin_id, n->args);
    case ND_ALLOCA: {
      IrOperand sz = gen_expr(g, n->lhs);
      return emit_unop(g, IR_DYNALLOCA, sz, false);
    }
    case ND_VA_START: {
      IrOperand ap = gen_expr(g, n->lhs);
      IrInst *in = ir_inst_new(IR_VASTART);
      in->type = IRT_VOID;
      in->nargs = 1;
      in->args[0] = ap;
      ir_append_inst(g->bb, in);
      return op_none();
    }
    case ND_VA_ARG: {
      IrOperand ap = gen_expr(g, n->lhs);
      int64_t sz = (n->rhs && n->rhs->kind == ND_NUM) ? (int64_t)n->rhs->ival : 8;
      if (sz <= 0) sz = 8;
      if (g->rv64) {
        IrOperand cur = emit_load(g, ap, 8, false, false, false);
        int64_t slots = sz > 16 ? 1 : (sz + 7) / 8;
        emit_store(g, emit_gep(g, cur, op_imm(slots * 8), 1), ap, 8, false, false);
        if (sz > 16) cur = emit_load(g, cur, 8, false, false, false);
        return cur;
      }
      bool is_flt = (n->cond && n->cond->kind == ND_NUM && n->cond->ival != 0);
      IrOperand res_slot = emit_alloca_entry(g, 1, 8);
      IrOperand off_addr = is_flt ? emit_gep(g, ap, op_imm(4), 1) : ap;
      IrOperand off = emit_load(g, off_addr, 4, true, false, false);
      IrOperand in_regs = emit_cmp(g, IR_ICMP, ICMP_ULT, off, op_imm(is_flt ? 176 : 48));
      IrBlock *reg_bb = ir_create_block(g->fn, "va.reg");
      IrBlock *mem_bb = ir_create_block(g->fn, "va.mem");
      IrBlock *end_bb = ir_create_block(g->fn, "va.end");
      emit_condbr(g, in_regs, reg_bb, mem_bb);

      g->bb = reg_bb;
      IrOperand save_area = emit_load(g, emit_gep(g, ap, op_imm(16), 1), 8, false, false, false);
      IrOperand p = emit_gep(g, save_area, off, 1);
      emit_store(g, p, res_slot, 8, false, false);
      IrOperand noff = emit_binop(g, IR_ADD, off, op_imm(is_flt ? 16 : 8), false);
      emit_store(g, noff, off_addr, 4, false, false);
      emit_br(g, end_bb);

      g->bb = mem_bb;
      IrOperand ov_addr = emit_gep(g, ap, op_imm(8), 1);
      IrOperand ov = emit_load(g, ov_addr, 8, false, false, false);
      emit_store(g, ov, res_slot, 8, false, false);
      int64_t adv = ((sz + 7) / 8) * 8;
      emit_store(g, emit_gep(g, ov, op_imm(adv), 1), ov_addr, 8, false, false);
      emit_br(g, end_bb);

      g->bb = end_bb;
      return emit_load(g, res_slot, 8, false, false, false);
    }
    case ND_INIT_LOCAL: {
      IrOperand base = var_address(g, n->obj);
      if (n->zero_first) emit_zero_bytes(g, base, n->obj->ty->size);
      for (const InitWrite *w = n->init_writes; w; w = w->next) {
        IrOperand val = gen_expr(g, w->expr);
        LVal lv;
        lv.addr = addr_at(g, base, w->offset);
        lv.ty = w->ty;
        lv.bit_width = w->bit_width;
        lv.bit_offset = w->bit_offset;
        store_lval(g, &lv, val);
      }
      return op_none();
    }
    default:
      return op_none();
  }
}

/* =========================================================================
 * Statement & Function Lowering
 * ========================================================================= */
static IrBlock *get_goto_block(GenCtx *g, const char *name) {
  IrBlock *bb = (IrBlock *)strmap_get(&g->goto_labels, name);
  if (!bb) {
    bb = ir_create_block(g->fn, arena_fmt("lbl.%s", name));
    strmap_put(&g->goto_labels, name, bb);
  }
  return bb;
}

static void gen_stmt(GenCtx *g, const AstNode *n) {
  if (!n) return;
  switch (n->kind) {
    case ND_BLOCK:
      for (const AstNode *s = n->body; s; s = s->next) gen_stmt(g, s);
      break;
    case ND_INIT_LOCAL:
      gen_expr(g, n);
      break;
    case ND_EXPR_STMT:
      gen_expr(g, n->lhs);
      break;
    case ND_IF: {
      IrBlock *t_bb = ir_create_block(g->fn, "if.then");
      IrBlock *e_bb = n->else_br ? ir_create_block(g->fn, "if.else") : NULL;
      IrBlock *end_bb = ir_create_block(g->fn, "if.end");
      gen_branch(g, n->cond, t_bb, e_bb ? e_bb : end_bb);

      g->bb = t_bb;
      gen_stmt(g, n->then_br);
      emit_br(g, end_bb);

      if (e_bb) {
        g->bb = e_bb;
        gen_stmt(g, n->else_br);
        emit_br(g, end_bb);
      }
      g->bb = end_bb;
      break;
    }
    case ND_WHILE: {
      IrBlock *cond_bb = ir_create_block(g->fn, "while.cond");
      IrBlock *body_bb = ir_create_block(g->fn, "while.body");
      IrBlock *end_bb = ir_create_block(g->fn, "while.end");
      emit_br(g, cond_bb);

      g->bb = cond_bb;
      gen_branch(g, n->cond, body_bb, end_bb);

      push_bb(&g->break_stack, &g->nbreak, &g->break_cap, end_bb);
      push_bb(&g->cont_stack, &g->ncont, &g->cont_cap, cond_bb);
      g->bb = body_bb;
      gen_stmt(g, n->body);
      emit_br(g, cond_bb);
      g->nbreak--;
      g->ncont--;

      g->bb = end_bb;
      break;
    }
    case ND_DO_WHILE: {
      IrBlock *body_bb = ir_create_block(g->fn, "do.body");
      IrBlock *cond_bb = ir_create_block(g->fn, "do.cond");
      IrBlock *end_bb = ir_create_block(g->fn, "do.end");
      emit_br(g, body_bb);

      push_bb(&g->break_stack, &g->nbreak, &g->break_cap, end_bb);
      push_bb(&g->cont_stack, &g->ncont, &g->cont_cap, cond_bb);
      g->bb = body_bb;
      gen_stmt(g, n->body);
      emit_br(g, cond_bb);
      g->nbreak--;
      g->ncont--;

      g->bb = cond_bb;
      gen_branch(g, n->cond, body_bb, end_bb);

      g->bb = end_bb;
      break;
    }
    case ND_FOR: {
      if (n->init) gen_stmt(g, n->init);
      IrBlock *cond_bb = ir_create_block(g->fn, "for.cond");
      IrBlock *body_bb = ir_create_block(g->fn, "for.body");
      IrBlock *inc_bb = n->inc ? ir_create_block(g->fn, "for.inc") : cond_bb;
      IrBlock *end_bb = ir_create_block(g->fn, "for.end");
      emit_br(g, cond_bb);

      g->bb = cond_bb;
      if (n->cond) {
        gen_branch(g, n->cond, body_bb, end_bb);
      } else {
        emit_br(g, body_bb);
      }

      push_bb(&g->break_stack, &g->nbreak, &g->break_cap, end_bb);
      push_bb(&g->cont_stack, &g->ncont, &g->cont_cap, inc_bb);
      g->bb = body_bb;
      gen_stmt(g, n->body);
      emit_br(g, inc_bb);
      g->nbreak--;
      g->ncont--;

      if (n->inc) {
        g->bb = inc_bb;
        gen_expr(g, n->inc);
        emit_br(g, cond_bb);
      }
      g->bb = end_bb;
      break;
    }
    case ND_SWITCH: {
      IrOperand sv = gen_expr(g, n->cond);
      IrBlock *end_bb = ir_create_block(g->fn, "sw.end");
      for (SwitchCase *sc = n->cases; sc; sc = sc->next) {
        sc->ir_bb = ir_create_block(g->fn, "sw.case");
      }
      if (n->default_case) n->default_case->ir_bb = ir_create_block(g->fn, "sw.default");
      IrBlock *def_bb = n->default_case ? n->default_case->ir_bb : end_bb;

      int ncases = 0;
      int64_t min_v = 0, max_v = 0;
      for (SwitchCase *sc = n->cases; sc; sc = sc->next, ++ncases) {
        if (ncases == 0 || sc->val < min_v) min_v = sc->val;
        if (ncases == 0 || sc->val > max_v) max_v = sc->val;
      }

      bool use_jtab = false;
      if (ncases >= 4 && max_v >= min_v) {
        uint64_t span = (uint64_t)max_v - (uint64_t)min_v;
        if (span < 1024 && (span + 1) <= (uint64_t)ncases * 4) use_jtab = true;
      }

      if (use_jtab) {
        IrInst *sw = ir_inst_new(IR_SWITCH);
        sw->nargs = 1;
        sw->args[0] = sv;
        sw->sw_default = def_bb;
        sw->nsw = ncases;
        sw->sw_cases = (IrSwitchCase *)arena_alloc((size_t)ncases * sizeof(IrSwitchCase));
        int idx = 0;
        for (SwitchCase *sc = n->cases; sc; sc = sc->next, ++idx) {
          sw->sw_cases[idx].val = sc->val;
          sw->sw_cases[idx].target = sc->ir_bb;
        }
        if (!ir_block_terminated(g->bb)) ir_append_inst(g->bb, sw);
      } else {
        for (SwitchCase *sc = n->cases; sc; sc = sc->next) {
          IrOperand eq = emit_cmp(g, IR_ICMP, ICMP_EQ, sv, op_imm(sc->val));
          IrBlock *next_chk = ir_create_block(g->fn, "sw.chk");
          emit_condbr(g, eq, sc->ir_bb, next_chk);
          g->bb = next_chk;
        }
        emit_br(g, def_bb);
      }

      push_bb(&g->break_stack, &g->nbreak, &g->break_cap, end_bb);
      g->bb = ir_create_block(g->fn, "sw.dead");
      gen_stmt(g, n->body);
      emit_br(g, end_bb);
      g->nbreak--;

      g->bb = end_bb;
      break;
    }
    case ND_CASE:
    case ND_DEFAULT: {
      IrBlock *target = n->case_ref->ir_bb;
      emit_br(g, target);
      g->bb = target;
      gen_stmt(g, n->lhs);
      break;
    }
    case ND_BREAK:
      if (g->nbreak > 0) emit_br(g, g->break_stack[g->nbreak - 1]);
      g->bb = ir_create_block(g->fn, "after.break");
      break;
    case ND_CONTINUE:
      if (g->ncont > 0) emit_br(g, g->cont_stack[g->ncont - 1]);
      g->bb = ir_create_block(g->fn, "after.cont");
      break;
    case ND_GOTO:
      emit_br(g, get_goto_block(g, n->label_name));
      g->bb = ir_create_block(g->fn, "after.goto");
      break;
    case ND_LABEL: {
      IrBlock *lbb = get_goto_block(g, n->label_name);
      emit_br(g, lbb);
      g->bb = lbb;
      gen_stmt(g, n->lhs);
      break;
    }
    case ND_RETURN: {
      if (g->ret_ty->kind == TY_VOID) {
        if (n->lhs) gen_expr(g, n->lhs);
        if (!ir_block_terminated(g->bb)) ir_append_inst(g->bb, ir_inst_new(IR_RET));
      } else if (ty_is_struct_like(g->ret_ty)) {
        IrOperand val = gen_expr(g, n->lhs);
        StructClass rc = classify_struct(g, g->ret_ty);
        if (rc.memory) {
          emit_copy_bytes(g, g->sret_ptr, val, g->ret_ty->size);
          IrInst *ret = ir_inst_new(IR_RET);
          ret->nargs = 1;
          ret->args[0] = g->sret_ptr;
          if (!ir_block_terminated(g->bb)) ir_append_inst(g->bb, ret);
        } else {
          IrOperand c0 = pack_struct_chunk(g, val, &rc, 0, true);
          IrInst *ret = ir_inst_new(IR_RET);
          ret->nargs = rc.n;
          ret->args[0] = c0;
          if (rc.n == 2) ret->args[1] = pack_struct_chunk(g, val, &rc, 1, true);
          if (!ir_block_terminated(g->bb)) ir_append_inst(g->bb, ret);
        }
      } else {
        IrOperand v = n->lhs ? gen_expr(g, n->lhs) : op_imm(0);
        if (ty_is_float32(g->ret_ty)) v = emit_unop(g, IR_F32PACK, v, false);
        else if (g->rv64 && ty_is_integer(g->ret_ty) && g->ret_ty->size == 4 && g->ret_ty->is_unsigned)
          v = normalize_int(g, v, ty_int);
        IrInst *ret = ir_inst_new(IR_RET);
        ret->nargs = 1;
        ret->args[0] = v;
        if (!ir_block_terminated(g->bb)) ir_append_inst(g->bb, ret);
      }
      g->bb = ir_create_block(g->fn, "after.ret");
      break;
    }
    default:
      break;
  }
}

static void append_param(IrFunc *fn, IrParam p) {
  if (fn->nparams >= fn->param_cap) {
    int nc = fn->param_cap == 0 ? 8 : fn->param_cap * 2;
    fn->params = (IrParam *)arena_realloc(fn->params, (size_t)fn->param_cap * sizeof(IrParam),
                                          (size_t)nc * sizeof(IrParam));
    fn->param_cap = nc;
  }
  fn->params[fn->nparams++] = p;
}

static void build_global_data(IrModule *mod, const AstObj *obj) {
  if (obj->is_string_lit) {
    IrString *s = (IrString *)arena_alloc(sizeof(IrString));
    s->label = obj->name;
    s->escaped = obj->raw_str_escaped;
    s->raw_bytes = obj->init_buf;
    s->raw_len = obj->ty->size;
    if (!mod->strings_head) mod->strings_head = mod->strings_tail = s;
    else {
      mod->strings_tail->next = s;
      mod->strings_tail = s;
    }
    return;
  }
  if (obj->is_extern && !obj->has_init) return;

  IrGlobal *g = (IrGlobal *)arena_alloc(sizeof(IrGlobal));
  g->name = obj->name;
  g->size = obj->ty->size > 0 ? obj->ty->size : 1;
  g->align = obj->align > 0 ? obj->align : 1;
  if (g->align < 8 && g->size >= 8) g->align = 8;
  g->is_static = obj->is_static;
  g->has_init = obj->has_init;

  if (obj->has_init) {
    PtrVec items;
    memset(&items, 0, sizeof(items));
    int n = g->size;
    int i = 0;
    while (i < n) {
      const RelocItem *rel = NULL;
      for (const RelocItem *r = obj->relocs; r; r = r->next) {
        if (r->offset == i) {
          rel = r;
          break;
        }
      }
      if (rel) {
        IrDataItem *d = (IrDataItem *)arena_alloc(sizeof(IrDataItem));
        d->kind = DATA_SYM;
        d->size = 8;
        d->sym = rel->sym;
        d->val = rel->addend;
        pvec_push(&items, d);
        i += 8;
        continue;
      }
      int j = i;
      while (j < n && obj->init_buf[j] == 0) {
        bool has_r = false;
        for (const RelocItem *r = obj->relocs; r; r = r->next) {
          if (r->offset == j) {
            has_r = true;
            break;
          }
        }
        if (has_r) break;
        j++;
      }
      if (j - i >= 8) {
        IrDataItem *d = (IrDataItem *)arena_alloc(sizeof(IrDataItem));
        d->kind = DATA_ZERO;
        d->size = j - i;
        pvec_push(&items, d);
        i = j;
        continue;
      }
      IrDataItem *d = (IrDataItem *)arena_alloc(sizeof(IrDataItem));
      d->kind = DATA_INT;
      d->size = 1;
      d->val = obj->init_buf[i++];
      pvec_push(&items, d);
    }
    g->nitems = items.len;
    g->items = (IrDataItem *)arena_alloc((size_t)(items.len + 1) * sizeof(IrDataItem));
    for (int k = 0; k < items.len; ++k) g->items[k] = *(IrDataItem *)items.items[k];
  }

  if (!mod->globals_head) mod->globals_head = mod->globals_tail = g;
  else {
    mod->globals_tail->next = g;
    mod->globals_tail = g;
  }
}

static void lower_function(GenCtx *g, AstObj *fobj) {
  Type *fty = fobj->ty;
  Type *ret_ty = fty->return_ty;
  bool struct_ret = ty_is_struct_like(ret_ty);
  StructClass rc = struct_ret ? classify_struct(g, ret_ty) : classify_int_chunks(NULL);

  IrFunc *fn = ir_find_func(g->mod, fobj->name);
  if (!fn) {
    fn = ir_create_func(g->mod, fobj->name,
                        (ret_ty->kind == TY_VOID && !(struct_ret && rc.memory)) ? IRT_VOID : IRT_I64,
                        !fobj->is_definition);
  }
  fn->ret_type = (ret_ty->kind == TY_VOID && !(struct_ret && rc.memory)) ? IRT_VOID : IRT_I64;
  fn->ret_float = ty_is_flonum(ret_ty);
  fn->ret2 = 0;
  fn->is_variadic = fty->is_variadic;
  fn->is_static = fobj->is_static;
  fn->is_inline = fobj->is_inline;
  if (struct_ret && !rc.memory) {
    fn->ret_float = rc.sse[0];
    fn->ret2 = (rc.n == 2) ? (rc.sse[1] ? 2 : 1) : 0;
  }
  if (!fobj->is_definition) return;

  fn->is_decl = false;
  fn->nparams = 0;
  fn->blocks_head = fn->blocks_tail = NULL;
  fn->nblocks = 0;
  fn->next_vreg = 0;
  fn->next_block_id = 0;

  g->fn = fn;
  g->ret_ty = ret_ty;
  g->sret_ptr = op_none();
  g->nbreak = 0;
  g->ncont = 0;
  strmap_init(&g->goto_labels);

  IrBlock *entry = ir_create_block(fn, "entry");
  g->bb = entry;

  int gp_used = 0, fp_used = 0;
  if (struct_ret && rc.memory) {
    IrParam sp;
    memset(&sp, 0, sizeof(sp));
    sp.name = str_intern(".sret");
    sp.vreg = ir_alloc_vreg(fn);
    sp.type = IRT_PTR;
    append_param(fn, sp);
    g->sret_ptr = op_vreg(sp.vreg);
    gp_used = 1;
  }

  for (AstObj *pv = fobj->params; pv; pv = pv->next) {
    Type *pt = pv->ty;
    if (ty_is_struct_like(pt)) {
      int st_sz = pt->size;
      if (g->rv64 && st_sz > 16) {
        IrParam ip;
        memset(&ip, 0, sizeof(ip));
        ip.name = pv->name;
        ip.vreg = ir_alloc_vreg(fn);
        ip.type = IRT_PTR;
        append_param(fn, ip);
        pv->ir_direct_ptr = true;
        pv->ir_ptr_vreg = ip.vreg;
        gp_used++;
        continue;
      }
      StructClass c = classify_struct(g, pt);
      int need_g = 0, need_f = 0;
      for (int k = 0; k < c.n; ++k) {
        if (c.sse[k]) need_f++;
        else need_g++;
      }
      bool in_regs = !c.memory && (gp_used + need_g <= (g->rv64 ? 8 : 6)) && (fp_used + need_f <= 8);
      IrOperand slot = emit_obj_slot(g, pt, pv->align);
      pv->ir_alloca_vreg = slot.vreg;
      if (in_regs) {
        for (int k = 0; k < c.n; ++k) {
          IrParam ip;
          memset(&ip, 0, sizeof(ip));
          ip.name = str_intern(arena_fmt("%s.%d", pv->name, k));
          ip.vreg = ir_alloc_vreg(fn);
          ip.type = IRT_I64;
          ip.is_float = c.sse[k];
          append_param(fn, ip);
          store_chunk(g, slot, c.off[k], op_vreg(ip.vreg), c.sz[k]);
        }
        gp_used += need_g;
        fp_used += need_f;
      } else {
        int nchunks = (st_sz + 7) / 8;
        for (int k = 0; k < nchunks; ++k) {
          int csz = (st_sz - k * 8) < 8 ? (st_sz - k * 8) : 8;
          IrParam ip;
          memset(&ip, 0, sizeof(ip));
          ip.name = str_intern(arena_fmt("%s.%d", pv->name, k));
          ip.vreg = ir_alloc_vreg(fn);
          ip.type = IRT_I64;
          ip.on_stack = !g->rv64;
          append_param(fn, ip);
          store_chunk(g, slot, k * 8, op_vreg(ip.vreg), csz);
        }
        if (g->rv64) gp_used += nchunks;
      }
      continue;
    }

    IrParam ip;
    memset(&ip, 0, sizeof(ip));
    ip.name = pv->name;
    ip.vreg = ir_alloc_vreg(fn);
    ip.type = (pt->kind == TY_PTR) ? IRT_PTR : IRT_I64;
    ip.is_float = ty_is_flonum(pt) && (!g->rv64 || fp_used < 8);
    if (!ip.is_float && pt->kind != TY_PTR && (pt->size == 1 || pt->size == 2 || pt->size == 4)) {
      ip.ext_width = pt->size;
      ip.ext_unsigned = pt->is_unsigned;
    }
    append_param(fn, ip);
    if (ip.is_float) fp_used++;
    else gp_used++;

    IrOperand slot = emit_obj_slot(g, pt, pv->align);
    pv->ir_alloca_vreg = slot.vreg;
    IrOperand val = op_vreg(ip.vreg);
    if (ty_is_float32(pt)) val = emit_unop(g, IR_F32UNPACK, val, false);
    if (g->rv64 && ty_is_integer(pt) && ip.ext_unsigned && ip.ext_width == 4) {
      val = normalize_int(g, val, pt);
    }
    LVal lv = {slot, pt, 0, 0};
    store_lval(g, &lv, val);
  }

  gen_stmt(g, fobj->body);

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (!ir_block_terminated(bb)) {
      IrInst *ret = ir_inst_new(IR_RET);
      if (fn->ret_type != IRT_VOID) {
        ret->nargs = 1;
        ret->args[0] = ty_is_flonum(ret_ty) ? op_fimm(0.0) : op_imm(0);
      }
      ir_append_inst(bb, ret);
    }
  }
  ir_rebuild_cfg(fn);
}

IrModule *irgen_module(AstObj *tu, bool is_rv64) {
  GenCtx g;
  memset(&g, 0, sizeof(g));
  g.mod = ir_module_new();
  g.mod->is_rv64 = is_rv64;
  g.rv64 = is_rv64;

  /* First pass: register function prototypes & global data */
  for (AstObj *obj = tu; obj; obj = obj->next) {
    if (obj->is_function) {
      if (!obj->is_definition) lower_function(&g, obj);
    } else {
      build_global_data(g.mod, obj);
    }
  }
  /* Second pass: lower function definitions */
  for (AstObj *obj = tu; obj; obj = obj->next) {
    if (obj->is_function && obj->is_definition) lower_function(&g, obj);
  }
  return g.mod;
}
