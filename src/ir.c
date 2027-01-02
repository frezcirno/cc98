#include "cc98.h"

IrOperand op_none(void) {
  IrOperand o;
  o.kind = OP_NONE;
  o.vreg = -1;
  o.imm = 0;
  return o;
}

IrOperand op_vreg(int v) {
  IrOperand o;
  o.kind = OP_VREG;
  o.vreg = v;
  o.imm = 0;
  return o;
}

IrOperand op_imm(int64_t v) {
  IrOperand o;
  o.kind = OP_IMM;
  o.vreg = 0;
  o.imm = v;
  return o;
}

IrOperand op_fimm(double d) {
  int64_t bits = 0;
  memcpy(&bits, &d, sizeof(bits));
  return op_imm(bits);
}

IrOperand op_global(const char *name) {
  IrOperand o;
  o.kind = OP_GLOBAL;
  o.vreg = 0;
  o.global_name = name;
  return o;
}

bool op_same(IrOperand a, IrOperand b) {
  if (a.kind != b.kind) return false;
  if (a.kind == OP_VREG) return a.vreg == b.vreg;
  if (a.kind == OP_IMM) return a.imm == b.imm;
  if (a.kind == OP_GLOBAL)
    return a.global_name == b.global_name || strcmp(a.global_name, b.global_name) == 0;
  return true;
}

IrModule *ir_module_new(void) {
  IrModule *m = (IrModule *)arena_alloc(sizeof(IrModule));
  strmap_init(&m->func_map);
  return m;
}

IrFunc *ir_find_func(IrModule *m, const char *name) {
  if (!m || !name) return NULL;
  return (IrFunc *)strmap_get(&m->func_map, name);
}

IrFunc *ir_create_func(IrModule *m, const char *name, IrType ret_ty, bool is_decl) {
  IrFunc *f = (IrFunc *)arena_alloc(sizeof(IrFunc));
  f->name = str_intern(name);
  f->ret_type = ret_ty;
  f->is_decl = is_decl;
  if (!m->funcs_head) {
    m->funcs_head = m->funcs_tail = f;
  } else {
    m->funcs_tail->next = f;
    m->funcs_tail = f;
  }
  strmap_put(&m->func_map, f->name, f);
  return f;
}

int ir_alloc_vreg(IrFunc *fn) { return fn->next_vreg++; }

IrBlock *ir_create_block(IrFunc *fn, const char *prefix) {
  IrBlock *bb = (IrBlock *)arena_alloc(sizeof(IrBlock));
  bb->id = fn->nblocks++;
  if (strcmp(prefix, "entry") == 0 && fn->next_block_id == 0) {
    bb->name = str_intern("entry");
    fn->next_block_id++;
  } else {
    bb->name = str_intern(arena_fmt("%s.%d", prefix, fn->next_block_id++));
  }
  if (!fn->blocks_head) {
    fn->blocks_head = fn->blocks_tail = bb;
  } else {
    fn->blocks_tail->next = bb;
    fn->blocks_tail = bb;
  }
  return bb;
}

bool ir_inst_is_term(IrOp op) {
  return op == IR_BR || op == IR_CONDBR || op == IR_SWITCH || op == IR_RET;
}

bool ir_op_is_vec(IrOp op) {
  return op >= IR_VZERO128 && op <= IR_VPSLLD_IMM;
}

bool ir_block_terminated(const IrBlock *bb) {
  return bb && bb->tail && ir_inst_is_term(bb->tail->op);
}

IrInst *ir_inst_new(IrOp op) {
  IrInst *in = (IrInst *)arena_alloc(sizeof(IrInst));
  in->op = op;
  in->result = -1;
  in->alloc_slots = 1;
  in->alloc_align = 8;
  in->gep_stride = 8;
  in->mem_width = 8;
  return in;
}

IrOperand ir_inst_arg(const IrInst *in, int idx) {
  if (idx < 0 || idx >= in->nargs) return op_none();
  return in->call_args ? in->call_args[idx] : in->args[idx];
}

void ir_inst_set_arg(IrInst *in, int idx, IrOperand op) {
  if (in->call_args) in->call_args[idx] = op;
  else in->args[idx] = op;
}

void ir_append_inst(IrBlock *bb, IrInst *in) {
  in->parent = bb;
  in->prev = bb->tail;
  in->next = NULL;
  if (!bb->head) bb->head = bb->tail = in;
  else {
    bb->tail->next = in;
    bb->tail = in;
  }
}

void ir_insert_before(IrBlock *bb, IrInst *pos, IrInst *in) {
  if (!pos) {
    ir_append_inst(bb, in);
    return;
  }
  in->parent = bb;
  in->next = pos;
  in->prev = pos->prev;
  if (pos->prev) pos->prev->next = in;
  else bb->head = in;
  pos->prev = in;
}

void ir_remove_inst(IrBlock *bb, IrInst *in) {
  if (in->prev) in->prev->next = in->next;
  else bb->head = in->next;
  if (in->next) in->next->prev = in->prev;
  else bb->tail = in->prev;
  in->prev = in->next = NULL;
  in->parent = NULL;
}

void ir_phi_add(IrInst *phi, IrOperand val, IrBlock *pred) {
  for (int i = 0; i < phi->nphi; ++i) {
    if (phi->phi_in[i].block == pred) {
      phi->phi_in[i].val = val;
      return;
    }
  }
  if (phi->nphi >= phi->phi_cap) {
    int nc = phi->phi_cap == 0 ? 4 : phi->phi_cap * 2;
    phi->phi_in = (PhiIn *)arena_realloc(phi->phi_in, (size_t)phi->phi_cap * sizeof(PhiIn),
                                         (size_t)nc * sizeof(PhiIn));
    phi->phi_cap = nc;
  }
  phi->phi_in[phi->nphi].val = val;
  phi->phi_in[phi->nphi].block = pred;
  phi->nphi++;
}

static void add_block_edge(IrBlock *from, IrBlock *to) {
  if (!from || !to) return;
  for (int i = 0; i < from->nsuccs; ++i) {
    if (from->succs[i] == to) return;
  }
  if (from->nsuccs >= from->succ_cap) {
    int nc = from->succ_cap == 0 ? 4 : from->succ_cap * 2;
    from->succs = (IrBlock **)arena_realloc(from->succs, (size_t)from->succ_cap * sizeof(IrBlock *),
                                            (size_t)nc * sizeof(IrBlock *));
    from->succ_cap = nc;
  }
  from->succs[from->nsuccs++] = to;

  if (to->npreds >= to->pred_cap) {
    int nc = to->pred_cap == 0 ? 4 : to->pred_cap * 2;
    to->preds = (IrBlock **)arena_realloc(to->preds, (size_t)to->pred_cap * sizeof(IrBlock *),
                                          (size_t)nc * sizeof(IrBlock *));
    to->pred_cap = nc;
  }
  to->preds[to->npreds++] = from;
}

void ir_rebuild_cfg(IrFunc *fn) {
  int idx = 0;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    bb->id = idx++;
    bb->npreds = 0;
    bb->nsuccs = 0;
  }
  fn->nblocks = idx;

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    IrInst *term = bb->tail;
    if (!term) continue;
    if (term->op == IR_BR) {
      add_block_edge(bb, term->target_true);
    } else if (term->op == IR_CONDBR) {
      add_block_edge(bb, term->target_true);
      add_block_edge(bb, term->target_false);
    } else if (term->op == IR_SWITCH) {
      add_block_edge(bb, term->sw_default);
      for (int i = 0; i < term->nsw; ++i) {
        add_block_edge(bb, term->sw_cases[i].target);
      }
    }
  }
}

size_t ir_count_module_insts(const IrModule *m) {
  size_t cnt = 0;
  for (const IrFunc *fn = m->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    for (const IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (const IrInst *in = bb->head; in; in = in->next) cnt++;
    }
  }
  return cnt;
}

/* =========================================================================
 * Textual IR Printer, Graphviz CFG Exporter & Structural Verifier
 * ========================================================================= */
static const char *op_name(IrOp op) {
  switch (op) {
    case IR_ALLOCA: return "alloca";
    case IR_DYNALLOCA: return "dynalloca";
    case IR_LOAD: return "load";
    case IR_STORE: return "store";
    case IR_GEP: return "gep";
    case IR_ADD: return "add";
    case IR_SUB: return "sub";
    case IR_MUL: return "mul";
    case IR_SDIV: return "sdiv";
    case IR_SREM: return "srem";
    case IR_UDIV: return "udiv";
    case IR_UREM: return "urem";
    case IR_AND: return "and";
    case IR_OR: return "or";
    case IR_XOR: return "xor";
    case IR_SHL: return "shl";
    case IR_ASHR: return "ashr";
    case IR_LSHR: return "lshr";
    case IR_NEG: return "neg";
    case IR_NOT: return "not";
    case IR_LNOT: return "lnot";
    case IR_FADD: return "fadd";
    case IR_FSUB: return "fsub";
    case IR_FMUL: return "fmul";
    case IR_FDIV: return "fdiv";
    case IR_FNEG: return "fneg";
    case IR_SITOFP: return "sitofp";
    case IR_UITOFP: return "uitofp";
    case IR_FPTOSI: return "fptosi";
    case IR_FPTOUI: return "fptoui";
    case IR_F32ROUND: return "f32.round";
    case IR_F32PACK: return "f32.pack";
    case IR_F32UNPACK: return "f32.unpack";
    case IR_ICMP: return "icmp";
    case IR_FCMP: return "fcmp";
    case IR_SELECT: return "select";
    case IR_BR: return "br";
    case IR_CONDBR: return "condbr";
    case IR_SWITCH: return "switch";
    case IR_RET: return "ret";
    case IR_CALL: return "call";
    case IR_CALLRET2: return "callret2";
    case IR_VASTART: return "va_start";
    case IR_PHI: return "phi";
    case IR_COPY: return "copy";
    case IR_VZERO128: return "vzero128";
    case IR_VBCAST32: return "vbcast32";
    case IR_VLOAD128: return "vload128";
    case IR_VSTORE128: return "vstore128";
    case IR_VADD32: return "vadd32";
    case IR_VSUB32: return "vsub32";
    case IR_VMUL32: return "vmul32";
    case IR_VPAND128: return "vpand128";
    case IR_VPOR128: return "vpor128";
    case IR_VPXOR128: return "vpxor128";
    case IR_VPSLLD_IMM: return "vpslld";
  }
  return "unk";
}

static const char *pred_name(IrCmpPred p) {
  switch (p) {
    case ICMP_EQ: return "eq";
    case ICMP_NE: return "ne";
    case ICMP_LT: return "lt";
    case ICMP_LE: return "le";
    case ICMP_GT: return "gt";
    case ICMP_GE: return "ge";
    case ICMP_ULT: return "ult";
    case ICMP_ULE: return "ule";
    case ICMP_UGT: return "ugt";
    case ICMP_UGE: return "uge";
  }
  return "eq";
}

static void print_operand(IrOperand o, StrBuf *sb) {
  if (o.kind == OP_VREG) sb_printf(sb, "%%%d", o.vreg);
  else if (o.kind == OP_IMM) sb_printf(sb, "%lld", (long long)o.imm);
  else if (o.kind == OP_GLOBAL) sb_printf(sb, "@%s", o.global_name);
  else sb_puts(sb, "undef");
}

void ir_print_inst(const IrInst *in, StrBuf *sb) {
  if (in->result >= 0) sb_printf(sb, "%%%d = ", in->result);
  sb_puts(sb, op_name(in->op));
  if (in->op == IR_ALLOCA) {
    sb_printf(sb, " i64, %d", in->alloc_slots);
    if (in->alloc_align > 8) sb_printf(sb, ", align %d", in->alloc_align);
    return;
  }
  if (in->op == IR_LOAD) {
    if (in->mem_volatile) sb_puts(sb, " volatile");
    if (in->mem_float32) sb_puts(sb, " f32");
    else if (in->mem_width != 8) sb_printf(sb, " %s%d", in->mem_unsigned ? "u" : "i", in->mem_width * 8);
    sb_putc(sb, ' ');
    print_operand(ir_inst_arg(in, 0), sb);
    return;
  }
  if (in->op == IR_STORE) {
    if (in->mem_volatile) sb_puts(sb, " volatile");
    if (in->mem_float32) sb_puts(sb, " f32");
    else if (in->mem_width != 8) sb_printf(sb, " i%d", in->mem_width * 8);
    sb_putc(sb, ' ');
    print_operand(ir_inst_arg(in, 0), sb);
    sb_puts(sb, ", ");
    print_operand(ir_inst_arg(in, 1), sb);
    return;
  }
  if (in->op == IR_GEP) {
    sb_putc(sb, ' ');
    print_operand(ir_inst_arg(in, 0), sb);
    sb_puts(sb, ", ");
    print_operand(ir_inst_arg(in, 1), sb);
    sb_printf(sb, ", %d", in->gep_stride);
    return;
  }
  if (in->op == IR_ICMP || in->op == IR_FCMP) {
    sb_printf(sb, " %s ", pred_name(in->pred));
    print_operand(ir_inst_arg(in, 0), sb);
    sb_puts(sb, ", ");
    print_operand(ir_inst_arg(in, 1), sb);
    return;
  }
  if (in->op == IR_BR) {
    sb_printf(sb, " %%%s", in->target_true ? in->target_true->name : "null");
    return;
  }
  if (in->op == IR_CONDBR) {
    sb_putc(sb, ' ');
    print_operand(ir_inst_arg(in, 0), sb);
    sb_printf(sb, ", %%%s, %%%s", in->target_true ? in->target_true->name : "null",
              in->target_false ? in->target_false->name : "null");
    return;
  }
  if (in->op == IR_SWITCH) {
    sb_putc(sb, ' ');
    print_operand(ir_inst_arg(in, 0), sb);
    sb_printf(sb, ", default %%%s [", in->sw_default ? in->sw_default->name : "null");
    for (int i = 0; i < in->nsw; ++i) {
      if (i > 0) sb_puts(sb, ", ");
      sb_printf(sb, "%lld -> %%%s", (long long)in->sw_cases[i].val, in->sw_cases[i].target->name);
    }
    sb_putc(sb, ']');
    return;
  }
  if (in->op == IR_RET) {
    if (in->nargs == 0) {
      sb_puts(sb, " void");
    } else {
      for (int i = 0; i < in->nargs; ++i) {
        sb_puts(sb, i == 0 ? " " : ", ");
        print_operand(ir_inst_arg(in, i), sb);
      }
    }
    return;
  }
  if (in->op == IR_CALL) {
    int first = 0;
    if (in->indirect) {
      sb_puts(sb, " *");
      print_operand(ir_inst_arg(in, 0), sb);
      first = 1;
    } else {
      sb_printf(sb, " @%s", in->callee ? in->callee : "");
    }
    sb_putc(sb, '(');
    for (int i = first; i < in->nargs; ++i) {
      if (i > first) sb_puts(sb, ", ");
      print_operand(ir_inst_arg(in, i), sb);
    }
    sb_putc(sb, ')');
    return;
  }
  if (in->op == IR_PHI) {
    sb_putc(sb, ' ');
    for (int i = 0; i < in->nphi; ++i) {
      if (i > 0) sb_puts(sb, ", ");
      sb_putc(sb, '[');
      print_operand(in->phi_in[i].val, sb);
      sb_printf(sb, ", %%%s]", in->phi_in[i].block->name);
    }
    return;
  }
  if (in->fp32) sb_puts(sb, " f32");
  for (int i = 0; i < in->nargs; ++i) {
    sb_puts(sb, i == 0 ? " " : ", ");
    print_operand(ir_inst_arg(in, i), sb);
  }
}

void ir_print_func(const IrFunc *fn, StrBuf *sb) {
  const char *rty = (fn->ret_type == IRT_VOID) ? "void" : "i64";
  if (fn->is_decl) {
    sb_printf(sb, "declare %s @%s()\n", rty, fn->name);
    return;
  }
  sb_printf(sb, "define %s @%s(", rty, fn->name);
  for (int i = 0; i < fn->nparams; ++i) {
    if (i > 0) sb_puts(sb, ", ");
    sb_printf(sb, "%s %%%d", fn->params[i].type == IRT_PTR ? "ptr" : "i64", fn->params[i].vreg);
  }
  sb_puts(sb, ") {\n");
  for (const IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    sb_printf(sb, "%s:", bb->name);
    if (bb->npreds > 0) {
      sb_puts(sb, "   ; preds = ");
      for (int i = 0; i < bb->npreds; ++i) {
        if (i > 0) sb_puts(sb, ", ");
        sb_printf(sb, "%%%s", bb->preds[i]->name);
      }
    }
    sb_putc(sb, '\n');
    for (const IrInst *in = bb->head; in; in = in->next) {
      sb_puts(sb, "  ");
      ir_print_inst(in, sb);
      sb_putc(sb, '\n');
    }
  }
  sb_puts(sb, "}\n");
}

void ir_print_module(const IrModule *m, StrBuf *sb) {
  for (const IrGlobal *g = m->globals_head; g; g = g->next) {
    sb_printf(sb, "@%s = global [size %d, align %d]\n", g->name, g->size, g->align);
  }
  for (const IrFunc *fn = m->funcs_head; fn; fn = fn->next) {
    ir_print_func(fn, sb);
  }
}

void ir_export_cfg(const IrModule *m, StrBuf *sb) {
  sb_puts(sb, "digraph cc98_cfg {\n  node [shape=record, fontname=\"monospace\"];\n");
  for (const IrFunc *fn = m->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    sb_printf(sb, "  subgraph cluster_%s {\n    label=\"@%s\";\n", fn->name, fn->name);
    for (const IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      sb_printf(sb, "    \"%s_%s\" [label=\"{%s|", fn->name, bb->name, bb->name);
      for (const IrInst *in = bb->head; in; in = in->next) {
        StrBuf tmp;
        sb_init(&tmp);
        ir_print_inst(in, &tmp);
        for (size_t i = 0; i < tmp.len; ++i) {
          char c = tmp.data[i];
          if (c == '"' || c == '<' || c == '>' || c == '{' || c == '}' || c == '|' || c == '\\')
            sb_putc(sb, '\\');
          sb_putc(sb, c);
        }
        sb_puts(sb, "\\l");
        sb_free(&tmp);
      }
      sb_puts(sb, "}\"];\n");
      const IrInst *term = bb->tail;
      if (!term) continue;
      if (term->op == IR_BR && term->target_true) {
        sb_printf(sb, "    \"%s_%s\" -> \"%s_%s\";\n", fn->name, bb->name, fn->name,
                  term->target_true->name);
      } else if (term->op == IR_CONDBR) {
        if (term->target_true)
          sb_printf(sb, "    \"%s_%s\" -> \"%s_%s\" [label=\"T\"];\n", fn->name, bb->name, fn->name,
                    term->target_true->name);
        if (term->target_false)
          sb_printf(sb, "    \"%s_%s\" -> \"%s_%s\" [label=\"F\"];\n", fn->name, bb->name, fn->name,
                    term->target_false->name);
      } else if (term->op == IR_SWITCH) {
        if (term->sw_default)
          sb_printf(sb, "    \"%s_%s\" -> \"%s_%s\" [label=\"def\"];\n", fn->name, bb->name,
                    fn->name, term->sw_default->name);
        for (int i = 0; i < term->nsw; ++i) {
          sb_printf(sb, "    \"%s_%s\" -> \"%s_%s\" [label=\"%lld\"];\n", fn->name, bb->name,
                    fn->name, term->sw_cases[i].target->name, (long long)term->sw_cases[i].val);
        }
      }
    }
    sb_puts(sb, "  }\n");
  }
  sb_puts(sb, "}\n");
}

bool ir_verify_module(IrModule *m) {
  for (IrFunc *fn = m->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    if (!fn->blocks_head) {
      fprintf(stderr, "IRVerify: function @%s has no entry block\n", fn->name);
      return false;
    }
    ir_rebuild_cfg(fn);
    bool *defined = (bool *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(bool));
    for (int i = 0; i < fn->nparams; ++i) {
      if (fn->params[i].vreg >= 0 && fn->params[i].vreg < fn->next_vreg)
        defined[fn->params[i].vreg] = true;
    }
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      if (!bb->head || !bb->tail || !ir_inst_is_term(bb->tail->op)) {
        fprintf(stderr, "IRVerify: block %%%s in @%s lacks valid terminator\n", bb->name, fn->name);
        return false;
      }
      bool seen_non_phi = false;
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in != bb->tail && ir_inst_is_term(in->op)) {
          fprintf(stderr, "IRVerify: interior terminator in %%%s (@%s)\n", bb->name, fn->name);
          return false;
        }
        if (in->op == IR_PHI) {
          if (seen_non_phi) {
            fprintf(stderr, "IRVerify: Phi after non-Phi in %%%s (@%s)\n", bb->name, fn->name);
            return false;
          }
          if (in->nphi != bb->npreds) {
            fprintf(stderr, "IRVerify: Phi incoming count (%d) != npreds (%d) in %%%s (@%s)\n",
                    in->nphi, bb->npreds, bb->name, fn->name);
            return false;
          }
        } else {
          seen_non_phi = true;
        }
        if (in->result >= 0 && in->result < fn->next_vreg) defined[in->result] = true;
      }
    }
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          if (a.kind == OP_VREG && (a.vreg < 0 || a.vreg >= fn->next_vreg || !defined[a.vreg])) {
            fprintf(stderr, "IRVerify: undefined vreg %%%d used in %%%s (@%s)\n", a.vreg, bb->name,
                    fn->name);
            return false;
          }
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            if (a.kind == OP_VREG && (a.vreg < 0 || a.vreg >= fn->next_vreg || !defined[a.vreg])) {
              fprintf(stderr, "IRVerify: undefined vreg %%%d in Phi of %%%s (@%s)\n", a.vreg,
                      bb->name, fn->name);
              return false;
            }
          }
        }
      }
    }
  }
  return true;
}
