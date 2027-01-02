#include "cc98.h"

typedef struct DomInfo DomInfo;
struct DomInfo {
  int nblocks;
  IrBlock **bbarr;
  IrBlock **rpo;
  int nrpo;
  int *rpo_num;
  int *idom;
  IntVec *children;
  uint64_t *df_bv;
  int words;
};

void dom_build(IrFunc *fn, DomInfo *d);
bool dom_dominates(const DomInfo *d, int a_id, int b_id);

bool pass_simplify_cfg(IrFunc *fn);
bool pass_sroa(IrFunc *fn);
bool pass_mem2reg(IrFunc *fn);
bool pass_const_fold_dce(IrFunc *fn);
IrOperand opt_try_fold_inst(const IrInst *in);
bool opt_is_side_effecting(IrOp op);
bool pass_sccp(IrFunc *fn);
bool pass_mem_opt(IrFunc *fn);
bool pass_gvn(IrFunc *fn);
bool pass_if_convert(IrFunc *fn);
bool pass_tre(IrFunc *fn);
bool pass_inline(IrModule *mod, int max_insts, bool allow_self, int max_self_unrolls);
bool pass_global_dce(IrModule *mod, bool inline_only);

void pass_phi_elim(IrFunc *fn);
void pass_copy_coalesce(IrFunc *fn);
void pass_thread_jumps(IrFunc *fn);
void pass_block_layout(IrFunc *fn);

/* =========================================================================
 * 1. LICM (Loop-Invariant Code Motion, Pure Call & Global Base Hoisting)
 * ========================================================================= */
static bool is_licm_hoistable(IrOp op) {
  switch (op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_AND: case IR_OR: case IR_XOR:
    case IR_SHL: case IR_ASHR: case IR_LSHR:
    case IR_NEG: case IR_NOT: case IR_LNOT:
    case IR_ICMP: case IR_GEP:
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: case IR_FNEG:
    case IR_SITOFP: case IR_UITOFP: case IR_F32ROUND:
      return true;
    default:
      return false;
  }
}

static void analyze_pure_funcs(IrModule *mod, StrMap *safe_any, StrMap *pure_with_div) {
  strmap_init(safe_any);
  strmap_init(pure_with_div);
  bool grew = true;
  while (grew) {
    grew = false;
    for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
      if (fn->is_decl || fn->ret2 != 0) continue;
      if (strmap_has(pure_with_div, fn->name)) continue;
      bool pure = true;
      bool has_trap_or_loop = false;
      DomInfo d;
      dom_build(fn, &d);
      for (IrBlock *bb = fn->blocks_head; bb && pure; bb = bb->next) {
        for (int s = 0; s < bb->nsuccs; ++s) {
          if (dom_dominates(&d, bb->succs[s]->id, bb->id)) has_trap_or_loop = true;
        }
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->op == IR_STORE || in->op == IR_LOAD || in->op == IR_ALLOCA ||
              in->op == IR_DYNALLOCA || in->op == IR_VASTART) {
            pure = false;
            break;
          }
          if (in->op == IR_SDIV || in->op == IR_SREM || in->op == IR_UDIV || in->op == IR_UREM) {
            IrOperand div_rhs = ir_inst_arg(in, 1);
            if (!(div_rhs.kind == OP_IMM && div_rhs.imm != 0)) has_trap_or_loop = true;
          }
          if (in->op == IR_CALL) {
            if (in->indirect || !in->callee || !strmap_has(pure_with_div, in->callee)) {
              pure = false;
              break;
            }
            if (!strmap_has(safe_any, in->callee)) has_trap_or_loop = true;
          }
        }
      }
      if (pure) {
        strmap_put(pure_with_div, fn->name, (void *)1);
        if (!has_trap_or_loop) strmap_put(safe_any, fn->name, (void *)1);
        grew = true;
      }
    }
  }
}

static IrInst *first_proven_body_call(IrBlock *header, IrBlock *preheader) {
  if (!header->tail || header->tail->op != IR_CONDBR || !header->tail->prev) return NULL;
  IrInst *term = header->tail;
  IrInst *cmp = term->prev;
  if (cmp->op != IR_ICMP || ir_inst_arg(term, 0).kind != OP_VREG ||
      ir_inst_arg(term, 0).vreg != cmp->result)
    return NULL;

  IrInst test_cmp = *cmp;
  for (IrInst *p = header->head; p != cmp; p = p->next) {
    if (p->op != IR_PHI) return NULL;
    for (int i = 0; i < 2; ++i) {
      if (test_cmp.args[i].kind == OP_VREG && test_cmp.args[i].vreg == p->result) {
        for (int k = 0; k < p->nphi; ++k) {
          if (p->phi_in[k].block == preheader && p->phi_in[k].val.kind == OP_IMM) {
            test_cmp.args[i] = p->phi_in[k].val;
          }
        }
      }
    }
  }
  IrOperand folded = opt_try_fold_inst(&test_cmp);
  if (folded.kind != OP_IMM) return NULL;
  IrBlock *body = folded.imm != 0 ? term->target_true : term->target_false;
  if (!body || body == header || !body->head) return NULL;
  return body->head->op == IR_CALL ? body->head : NULL;
}

static bool is_licm_readonly_libc(const char *c) {
  return strcmp(c, "strcmp") == 0 || strcmp(c, "strncmp") == 0 || strcmp(c, "memcmp") == 0 ||
         strcmp(c, "strlen") == 0 || strcmp(c, "strchr") == 0 || strcmp(c, "strrchr") == 0;
}

static void licm_decompose_ptr(IrOperand p, IrInst **def_of, int nv, IrOperand *out_base,
                               int64_t *out_off, bool *out_has_off) {
  int64_t off = 0;
  bool has_off = true;
  int guard = 0;
  while (p.kind == OP_VREG && p.vreg >= 0 && p.vreg < nv && def_of[p.vreg] &&
         def_of[p.vreg]->op == IR_GEP && guard++ < 16) {
    IrInst *g = def_of[p.vreg];
    IrOperand idx = ir_inst_arg(g, 1);
    if (idx.kind == OP_IMM) off += idx.imm * g->gep_stride;
    else has_off = false;
    p = ir_inst_arg(g, 0);
  }
  *out_base = p;
  *out_off = off;
  *out_has_off = has_off;
}

static bool licm_no_alias(IrOperand b1, int64_t o1, bool h1, int w1, IrOperand b2, int64_t o2,
                          bool h2, int w2, const bool *is_alloca_v, const bool *alloca_esc,
                          int nv) {
  if (op_same(b1, b2)) {
    if (h1 && h2 && (o1 + w1 <= o2 || o2 + w2 <= o1)) return true;
    return false;
  }
  bool a1 = (b1.kind == OP_VREG && b1.vreg >= 0 && b1.vreg < nv && is_alloca_v[b1.vreg]);
  bool a2 = (b2.kind == OP_VREG && b2.vreg >= 0 && b2.vreg < nv && is_alloca_v[b2.vreg]);
  if (a1 && a2) return b1.vreg != b2.vreg;
  if (b1.kind == OP_GLOBAL && b2.kind == OP_GLOBAL) return !op_same(b1, b2);
  if ((a1 && b2.kind == OP_GLOBAL) || (a2 && b1.kind == OP_GLOBAL)) return true;
  if (a1 && !alloca_esc[b1.vreg]) return true;
  if (a2 && !alloca_esc[b2.vreg]) return true;
  return false;
}

static bool pass_licm_fn(IrFunc *fn, const StrMap *safe_calls, const StrMap *pure_calls) {
  if (!fn->blocks_head) return false;
  DomInfo dom;
  dom_build(fn, &dom);
  int nb = dom.nblocks;
  int nv = fn->next_vreg;
  bool any_changed = false;

  IrInst **def_of = NULL;
  bool *is_alloca_v = NULL;
  bool *alloca_esc = NULL;

  for (int ti = 0; ti < dom.nrpo; ++ti) {
    IrBlock *tail = dom.rpo[ti];
    for (int si = 0; si < tail->nsuccs; ++si) {
      IrBlock *header = tail->succs[si];
      if (!dom_dominates(&dom, header->id, tail->id)) continue;

      if (!def_of) {
        def_of = (IrInst **)arena_alloc((size_t)(nv + 64) * sizeof(IrInst *));
        is_alloca_v = (bool *)arena_alloc((size_t)(nv + 64) * sizeof(bool));
        alloca_esc = (bool *)arena_alloc((size_t)(nv + 64) * sizeof(bool));
        for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
          for (IrInst *in = bb->head; in; in = in->next) {
            if (in->result >= 0 && in->result < nv) {
              def_of[in->result] = in;
              if (in->op == IR_ALLOCA) is_alloca_v[in->result] = true;
            }
          }
        }
        for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
          for (IrInst *in = bb->head; in; in = in->next) {
            if (in->op == IR_GEP) continue;
            for (int i = 0; i < in->nargs; ++i) {
              IrOperand a = ir_inst_arg(in, i);
              bool ok_ptr = (in->op == IR_LOAD && i == 0) || (in->op == IR_STORE && i == 1);
              if (!ok_ptr && a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) {
                IrOperand base; int64_t dummy_o; bool dummy_h;
                licm_decompose_ptr(a, def_of, nv, &base, &dummy_o, &dummy_h);
                if (base.kind == OP_VREG && base.vreg >= 0 && base.vreg < nv && is_alloca_v[base.vreg])
                  alloca_esc[base.vreg] = true;
              }
            }
            if (in->op == IR_PHI) {
              for (int i = 0; i < in->nphi; ++i) {
                IrOperand a = in->phi_in[i].val;
                if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) {
                  IrOperand base; int64_t dummy_o; bool dummy_h;
                  licm_decompose_ptr(a, def_of, nv, &base, &dummy_o, &dummy_h);
                  if (base.kind == OP_VREG && base.vreg >= 0 && base.vreg < nv && is_alloca_v[base.vreg])
                    alloca_esc[base.vreg] = true;
                }
              }
            }
          }
        }
      }

      bool *in_loop = (bool *)arena_alloc((size_t)nb * sizeof(bool));
      int *q = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
      int qh = 0, qt = 0;
      in_loop[header->id] = true;
      if (!in_loop[tail->id]) {
        in_loop[tail->id] = true;
        q[qt++] = tail->id;
      }
      while (qh < qt) {
        IrBlock *cur = dom.bbarr[q[qh++]];
        for (int pi = 0; pi < cur->npreds; ++pi) {
          IrBlock *p = cur->preds[pi];
          if (dom.rpo_num[p->id] >= 0 && !in_loop[p->id]) {
            in_loop[p->id] = true;
            q[qt++] = p->id;
          }
        }
      }

      IrBlock *preheader = NULL;
      int out_preds = 0;
      for (int pi = 0; pi < header->npreds; ++pi) {
        if (!in_loop[header->preds[pi]->id]) {
          out_preds++;
          preheader = header->preds[pi];
        }
      }
      if (out_preds != 1 || !preheader || !preheader->tail || preheader->tail->op != IR_BR) continue;

      bool *loop_def = (bool *)arena_alloc((size_t)(nv + 64) * sizeof(bool));
      bool loop_clobber_call = false;
      PtrVec loop_stores;
      memset(&loop_stores, 0, sizeof(loop_stores));
      for (int ri = 0; ri < dom.nrpo; ++ri) {
        IrBlock *bb = dom.rpo[ri];
        if (!in_loop[bb->id]) continue;
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->result >= 0 && in->result < nv) loop_def[in->result] = true;
          if (in->op == IR_VASTART || (in->op == IR_LOAD && in->mem_volatile))
            loop_clobber_call = true;
          if (in->op == IR_STORE) {
            if (in->mem_volatile) loop_clobber_call = true;
            else pvec_push(&loop_stores, in);
          }
          if (in->op == IR_CALL) {
            if (in->indirect || !in->callee ||
                (!strmap_has(safe_calls, in->callee) && !strmap_has(pure_calls, in->callee) &&
                 !is_licm_readonly_libc(in->callee))) {
              loop_clobber_call = true;
            }
          }
        }
      }

      IrInst *proven_call = first_proven_body_call(header, preheader);
      bool hoisted = true;
      while (hoisted) {
        hoisted = false;
        for (int ri = 0; ri < dom.nrpo; ++ri) {
          IrBlock *bb = dom.rpo[ri];
          if (!in_loop[bb->id]) continue;
          for (IrInst *in = bb->head; in;) {
            IrInst *nxt = in->next;
            bool ok = is_licm_hoistable(in->op);
            if (in->op == IR_CALL && !in->indirect && in->ret2 == 0 && in->callee) {
              ok = strmap_has(safe_calls, in->callee) ||
                   (in == proven_call && strmap_has(pure_calls, in->callee));
            }
            if (in->op == IR_LOAD && bb == header && !in->mem_volatile && !loop_clobber_call) {
              IrOperand lp = ir_inst_arg(in, 0);
              if (!(lp.kind == OP_VREG && lp.vreg >= 0 && lp.vreg < nv && loop_def[lp.vreg])) {
                IrOperand lb; int64_t lo; bool lh;
                licm_decompose_ptr(lp, def_of, nv, &lb, &lo, &lh);
                bool alias_free = true;
                for (int si2 = 0; si2 < loop_stores.len; ++si2) {
                  IrInst *st = (IrInst *)loop_stores.items[si2];
                  IrOperand sb2; int64_t so; bool sh;
                  licm_decompose_ptr(ir_inst_arg(st, 1), def_of, nv, &sb2, &so, &sh);
                  if (!licm_no_alias(lb, lo, lh, in->mem_width, sb2, so, sh, st->mem_width,
                                     is_alloca_v, alloca_esc, nv)) {
                    alias_free = false;
                    break;
                  }
                }
                if (alias_free) ok = true;
              }
            }
            if (ok && in->result >= 0) {
              bool inv = true;
              for (int i = 0; i < in->nargs; ++i) {
                IrOperand a = ir_inst_arg(in, i);
                if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv && loop_def[a.vreg]) {
                  inv = false;
                  break;
                }
              }
              if (inv) {
                if (in->result < nv) loop_def[in->result] = false;
                ir_remove_inst(bb, in);
                ir_insert_before(preheader, preheader->tail, in);
                hoisted = true;
                any_changed = true;
              }
            }
            in = nxt;
          }
        }
      }
    }
  }
  return any_changed;
}

static bool pass_licm_module(IrModule *mod) {
  StrMap safe_calls, pure_calls;
  analyze_pure_funcs(mod, &safe_calls, &pure_calls);
  bool any = false;
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (!fn->is_decl && pass_licm_fn(fn, &safe_calls, &pure_calls)) any = true;
  }
  return any;
}

/* =========================================================================
 * 2. LoopRotate (while-header -> preheader guard + rotated do-while body)
 * ========================================================================= */
static bool pass_loop_rotate(IrFunc *fn) {
  if (!fn->blocks_head) return false;
  bool any_changed = false;
  bool changed = true;

  while (changed) {
    changed = false;
    DomInfo dom;
    dom_build(fn, &dom);

    for (int ti = 0; ti < dom.nrpo; ++ti) {
      IrBlock *latch = dom.rpo[ti];
      if (!latch->tail || latch->tail->op != IR_BR) continue;
      IrBlock *hdr = latch->tail->target_true;
      if (!hdr || hdr == latch || hdr->npreds != 2 || !dom_dominates(&dom, hdr->id, latch->id))
        continue;
      if (!hdr->tail || hdr->tail->op != IR_CONDBR) continue;

      /* Collect natural loop blocks */
      bool *in_loop = (bool *)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(bool));
      IrBlock **q = (IrBlock **)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(IrBlock *));
      int qh = 0, qt = 0;
      in_loop[hdr->id] = true;
      in_loop[latch->id] = true;
      q[qt++] = latch;
      while (qh < qt) {
        IrBlock *cur = q[qh++];
        for (int i = 0; i < cur->npreds; ++i) {
          IrBlock *p = cur->preds[i];
          if (!in_loop[p->id]) {
            in_loop[p->id] = true;
            q[qt++] = p;
          }
        }
      }

      IrBlock *pre = (hdr->preds[0] == latch) ? hdr->preds[1] : hdr->preds[0];
      if (!pre || in_loop[pre->id] || !pre->tail || pre->tail->op != IR_BR ||
          pre->tail->target_true != hdr)
        continue;

      IrBlock *body = hdr->tail->target_true;
      IrBlock *exit_bb = hdr->tail->target_false;
      if (!body || !exit_bb || !in_loop[body->id] || in_loop[exit_bb->id]) continue;
      if (!dom_dominates(&dom, hdr->id, body->id)) continue;
      if (body == hdr || body->npreds != 1) continue;

      /* Header must contain ONLY: Phi* + optional single ICmp + CondBr */
      IrInst *cmp = NULL;
      bool ok = true;
      for (IrInst *in = hdr->head; in != hdr->tail; in = in->next) {
        if (in->op == IR_PHI) {
          if (cmp != NULL) {
            ok = false;
            break;
          }
        } else if (in->op == IR_ICMP && cmp == NULL && in->next == hdr->tail) {
          cmp = in;
        } else {
          ok = false;
          break;
        }
      }
      if (!ok) continue;
      if (cmp) {
        IrOperand tc = ir_inst_arg(hdr->tail, 0);
        if (tc.kind != OP_VREG || tc.vreg != cmp->result) continue;
        for (IrBlock *bb = fn->blocks_head; bb && ok; bb = bb->next) {
          for (IrInst *in = bb->head; in && ok; in = in->next) {
            if (in == cmp || in == hdr->tail) continue;
            for (int i = 0; i < in->nargs; ++i) {
              IrOperand a = ir_inst_arg(in, i);
              if (a.kind == OP_VREG && a.vreg == cmp->result) ok = false;
            }
            if (in->op == IR_PHI) {
              for (int i = 0; i < in->nphi; ++i) {
                IrOperand a = in->phi_in[i].val;
                if (a.kind == OP_VREG && a.vreg == cmp->result) ok = false;
              }
            }
          }
        }
        if (!ok) continue;
      }

      bool shared_exit = (exit_bb->npreds != 1 || exit_bb->preds[0] != hdr);
      if (shared_exit && fn->nblocks > 128) continue;

      int nv = fn->next_vreg + 16;
      IrOperand *pre_map = (IrOperand *)arena_alloc((size_t)nv * sizeof(IrOperand));
      IrOperand *lat_map = (IrOperand *)arena_alloc((size_t)nv * sizeof(IrOperand));
      bool *is_hdr_phi = (bool *)arena_alloc((size_t)nv * sizeof(bool));
      bool *mapped = (bool *)arena_alloc((size_t)nv * sizeof(bool));

      for (IrInst *phi = hdr->head; phi && phi->op == IR_PHI; phi = phi->next) {
        is_hdr_phi[phi->result] = true;
        mapped[phi->result] = true;
        for (int k = 0; k < phi->nphi; ++k) {
          if (phi->phi_in[k].block == pre) pre_map[phi->result] = phi->phi_in[k].val;
          else if (phi->phi_in[k].block == latch) lat_map[phi->result] = phi->phi_in[k].val;
        }
      }

      /* Verify all uses of header Phis outside `body`-dominated blocks are dominated by `exit_bb` */
      for (IrBlock *bb = fn->blocks_head; bb && ok; bb = bb->next) {
        if (bb == hdr || bb->id >= dom.nblocks || dom.rpo_num[bb->id] < 0) continue;
        bool body_dom_bb = dom_dominates(&dom, body->id, bb->id);
        for (IrInst *in = bb->head; in && ok; in = in->next) {
          if (in->op == IR_PHI) {
            for (int i = 0; i < in->nphi; ++i) {
              IrOperand a = in->phi_in[i].val;
              IrBlock *pred = in->phi_in[i].block;
              if (a.kind == OP_VREG && a.vreg < nv && is_hdr_phi[a.vreg] && pred != hdr) {
                if (pred->id >= dom.nblocks || dom.rpo_num[pred->id] < 0 ||
                    (!dom_dominates(&dom, body->id, pred->id) &&
                     (shared_exit || !dom_dominates(&dom, exit_bb->id, pred->id)))) {
                  ok = false;
                }
              }
            }
          } else if (!body_dom_bb) {
            for (int i = 0; i < in->nargs; ++i) {
              IrOperand a = ir_inst_arg(in, i);
              if (a.kind == OP_VREG && a.vreg < nv && is_hdr_phi[a.vreg]) {
                if (shared_exit || !dom_dominates(&dom, exit_bb->id, bb->id)) ok = false;
              }
            }
          }
        }
      }
      if (!ok) continue;

      if (shared_exit) {
        IrBlock *old_exit = exit_bb;
        IrBlock *ded_exit = ir_create_block(fn, "rot.exit");
        IrInst *ebr = ir_inst_new(IR_BR);
        ebr->target_true = old_exit;
        ir_append_inst(ded_exit, ebr);
        hdr->tail->target_false = ded_exit;
        for (IrInst *ep = old_exit->head; ep && ep->op == IR_PHI; ep = ep->next) {
          for (int k = 0; k < ep->nphi; ++k) {
            if (ep->phi_in[k].block == hdr) ep->phi_in[k].block = ded_exit;
          }
        }
        dom_build(fn, &dom);
        exit_bb = ded_exit;
      }

      IrBlock *loop_pre = ir_create_block(fn, "rot.pre");
      IrInst *lp_br = ir_inst_new(IR_BR);
      lp_br->target_true = body;
      ir_append_inst(loop_pre, lp_br);

      /* Clone header's non-Phi condition into `pre` and `latch` */
      for (IrInst *in = hdr->head; in != hdr->tail; in = in->next) {
        if (in->op == IR_PHI) continue;
        IrInst *cp1 = (IrInst *)arena_alloc(sizeof(IrInst));
        *cp1 = *in;
        cp1->prev = cp1->next = NULL;
        cp1->result = ir_alloc_vreg(fn);
        for (int i = 0; i < cp1->nargs; ++i) {
          IrOperand a = cp1->args[i];
          if (a.kind == OP_VREG && a.vreg < nv && mapped[a.vreg]) cp1->args[i] = pre_map[a.vreg];
        }
        if (in->result < nv) {
          mapped[in->result] = true;
          pre_map[in->result] = op_vreg(cp1->result);
        }
        ir_insert_before(pre, pre->tail, cp1);
      }
      IrOperand pre_cond = ir_inst_arg(hdr->tail, 0);
      if (pre_cond.kind == OP_VREG && pre_cond.vreg < nv && mapped[pre_cond.vreg])
        pre_cond = pre_map[pre_cond.vreg];
      pre->tail->op = IR_CONDBR;
      pre->tail->nargs = 1;
      pre->tail->args[0] = pre_cond;
      pre->tail->target_true = loop_pre;
      pre->tail->target_false = exit_bb;

      /* Move Phis from `hdr` to top of `body` (with incoming `[pre_val, loop_pre], [lat_val, latch]`) */
      IrInst *body_first = body->head;
      for (IrInst *phi = hdr->head; phi && phi->op == IR_PHI;) {
        IrInst *nxt = phi->next;
        ir_remove_inst(hdr, phi);
        phi->nphi = 0;
        ir_phi_add(phi, pre_map[phi->result], loop_pre);
        ir_phi_add(phi, lat_map[phi->result], latch);
        ir_insert_before(body, body_first, phi);
        phi = nxt;
      }

      /* Clone header's non-Phi condition at end of `latch` using `lat_map` */
      for (IrInst *in = hdr->head; in != hdr->tail; in = in->next) {
        IrInst *cp2 = (IrInst *)arena_alloc(sizeof(IrInst));
        *cp2 = *in;
        cp2->prev = cp2->next = NULL;
        cp2->result = ir_alloc_vreg(fn);
        for (int i = 0; i < cp2->nargs; ++i) {
          IrOperand a = cp2->args[i];
          if (a.kind == OP_VREG && a.vreg < nv && mapped[a.vreg]) cp2->args[i] = lat_map[a.vreg];
        }
        if (in->result < nv) lat_map[in->result] = op_vreg(cp2->result);
        ir_insert_before(latch, latch->tail, cp2);
      }
      IrOperand lat_cond = ir_inst_arg(hdr->tail, 0);
      if (lat_cond.kind == OP_VREG && lat_cond.vreg < nv && mapped[lat_cond.vreg])
        lat_cond = lat_map[lat_cond.vreg];
      latch->tail->op = IR_CONDBR;
      latch->tail->nargs = 1;
      latch->tail->args[0] = lat_cond;
      latch->tail->target_true = body;
      latch->tail->target_false = exit_bb;

      /* Create exit Phis if any header Phi vreg is used in `exit_bb`-dominated blocks */
      for (IrInst *phi = body->head; phi && phi->op == IR_PHI; phi = phi->next) {
        int pv = phi->result;
        bool used_outside = false;
        for (IrBlock *bb = fn->blocks_head; bb && !used_outside; bb = bb->next) {
          if (bb == hdr || bb->id >= dom.nblocks || dom.rpo_num[bb->id] < 0) continue;
          bool body_dom_bb = dom_dominates(&dom, body->id, bb->id);
          for (IrInst *in = bb->head; in; in = in->next) {
            if (in->op == IR_PHI) {
              for (int i = 0; i < in->nphi; ++i) {
                IrBlock *pred = in->phi_in[i].block;
                if (in->phi_in[i].val.kind == OP_VREG && in->phi_in[i].val.vreg == pv &&
                    pred->id < dom.nblocks && dom.rpo_num[pred->id] >= 0 &&
                    !dom_dominates(&dom, body->id, pred->id)) {
                  used_outside = true;
                }
              }
            } else if (!body_dom_bb) {
              for (int i = 0; i < in->nargs; ++i) {
                IrOperand a = ir_inst_arg(in, i);
                if (a.kind == OP_VREG && a.vreg == pv) used_outside = true;
              }
            }
          }
        }
        if (used_outside) {
          IrInst *ephi = ir_inst_new(IR_PHI);
          ephi->type = phi->type;
          ephi->result = ir_alloc_vreg(fn);
          ir_phi_add(ephi, pre_map[pv], pre);
          ir_phi_add(ephi, lat_map[pv], latch);
          ir_insert_before(exit_bb, exit_bb->head, ephi);
          for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
            if (bb == hdr || bb->id >= dom.nblocks || dom.rpo_num[bb->id] < 0) continue;
            bool body_dom_bb = dom_dominates(&dom, body->id, bb->id);
            for (IrInst *in = bb->head; in; in = in->next) {
              if (in == ephi) continue;
              if (in->op == IR_PHI) {
                for (int i = 0; i < in->nphi; ++i) {
                  IrBlock *pred = in->phi_in[i].block;
                  if (in->phi_in[i].val.kind == OP_VREG && in->phi_in[i].val.vreg == pv &&
                      pred->id < dom.nblocks && dom.rpo_num[pred->id] >= 0 &&
                      !dom_dominates(&dom, body->id, pred->id)) {
                    in->phi_in[i].val = op_vreg(ephi->result);
                  }
                }
              } else if (!body_dom_bb) {
                for (int i = 0; i < in->nargs; ++i) {
                  IrOperand a = ir_inst_arg(in, i);
                  if (a.kind == OP_VREG && a.vreg == pv) ir_inst_set_arg(in, i, op_vreg(ephi->result));
                }
              }
            }
          }
        }
      }

      ir_rebuild_cfg(fn);
      pass_simplify_cfg(fn);
      changed = true;
      any_changed = true;
      break;
    }
  }
  return any_changed;
}

/* =========================================================================
 * 3. LoopIdiom (Byte-fill memset recognition), IVSR & -O3 LoopUnroll
 * ========================================================================= */
static bool pass_loop_idiom(IrModule *mod, IrFunc *fn) {
  if (!fn->blocks_head || strcmp(fn->name, "memset") == 0) return false;
  ir_rebuild_cfg(fn);
  bool changed = false;

  for (IrBlock *L = fn->blocks_head; L; L = L->next) {
    /* Match rotated single-block byte-fill loop:
     * i = phi [0, pre], [i_next, L]
     * p = gep base, i, 1
     * store i8 c, p
     * i_next = add i, 1
     * cmp = icmp lt/ult/ne i_next, N
     * condbr cmp, L, exit */
    if (L->npreds != 2 || !L->tail || L->tail->op != IR_CONDBR) continue;
    IrBlock *pre = NULL;
    bool self_edge = false;
    for (int i = 0; i < 2; ++i) {
      if (L->preds[i] == L) self_edge = true;
      else pre = L->preds[i];
    }
    if (!self_edge || !pre || !pre->tail || pre->tail->op != IR_BR) continue;
    if (L->tail->target_true != L || L->tail->target_false == L) continue;
    IrBlock *exit_bb = L->tail->target_false;
    if (exit_bb->head && exit_bb->head->op == IR_PHI) continue;

    if (!L->head || L->head->op != IR_PHI || (L->head->next && L->head->next->op == IR_PHI))
      continue;
    IrInst *phi = L->head;
    IrInst *gep = phi->next;
    IrInst *st = gep ? gep->next : NULL;
    IrInst *add = st ? st->next : NULL;
    IrInst *cmp = add ? add->next : NULL;
    if (!cmp || cmp->next != L->tail) continue;

    if (gep->op != IR_GEP || gep->gep_stride != 1 || st->op != IR_STORE || st->mem_volatile ||
        st->mem_width != 1 || add->op != IR_ADD || cmp->op != IR_ICMP)
      continue;

    IrOperand pre_iv = op_none(), back_iv = op_none();
    for (int k = 0; k < phi->nphi; ++k) {
      if (phi->phi_in[k].block == pre) pre_iv = phi->phi_in[k].val;
      else if (phi->phi_in[k].block == L) back_iv = phi->phi_in[k].val;
    }
    if (pre_iv.kind != OP_IMM || pre_iv.imm != 0 || back_iv.kind != OP_VREG ||
        back_iv.vreg != add->result)
      continue;
    if (ir_inst_arg(add, 0).kind != OP_VREG || ir_inst_arg(add, 0).vreg != phi->result ||
        ir_inst_arg(add, 1).kind != OP_IMM || ir_inst_arg(add, 1).imm != 1)
      continue;
    if (ir_inst_arg(gep, 1).kind != OP_VREG || ir_inst_arg(gep, 1).vreg != phi->result) continue;
    if (ir_inst_arg(st, 1).kind != OP_VREG || ir_inst_arg(st, 1).vreg != gep->result) continue;
    IrOperand fill_val = ir_inst_arg(st, 0);
    if (fill_val.kind == OP_VREG &&
        (fill_val.vreg == phi->result || fill_val.vreg == gep->result || fill_val.vreg == add->result))
      continue;
    IrOperand base_ptr = ir_inst_arg(gep, 0);
    if (base_ptr.kind == OP_VREG && base_ptr.vreg == phi->result) continue;

    if (ir_inst_arg(cmp, 0).kind != OP_VREG || ir_inst_arg(cmp, 0).vreg != add->result) continue;
    bool is_inc_le = (cmp->pred == ICMP_LE || cmp->pred == ICMP_ULE);
    if (cmp->pred != ICMP_LT && cmp->pred != ICMP_ULT && cmp->pred != ICMP_NE && !is_inc_le)
      continue;
    IrOperand bound = ir_inst_arg(cmp, 1);
    if (is_inc_le) {
      if (bound.kind != OP_IMM || bound.imm < 0 || bound.imm == INT64_MAX) continue;
      bound = op_imm(bound.imm + 1);
    } else {
      if (bound.kind == OP_IMM && bound.imm <= 0) continue;
    }
    if (bound.kind == OP_VREG && (bound.vreg == phi->result || bound.vreg == add->result)) continue;

    /* Ensure no instruction inside L is used outside L */
    bool outside = false;
    for (IrBlock *ob = fn->blocks_head; ob && !outside; ob = ob->next) {
      if (ob == L) continue;
      for (IrInst *in = ob->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          if (a.kind == OP_VREG &&
              (a.vreg == phi->result || a.vreg == gep->result || a.vreg == add->result ||
               a.vreg == cmp->result))
            outside = true;
        }
      }
    }
    if (outside) continue;

    if (!ir_find_func(mod, "memset")) {
      ir_create_func(mod, "memset", IRT_I64, true);
    }

    L->head = L->tail = NULL;
    IrInst *call = ir_inst_new(IR_CALL);
    call->type = IRT_I64;
    call->result = ir_alloc_vreg(fn);
    call->callee = str_intern("memset");
    call->nargs = 3;
    call->call_args = (IrOperand *)arena_alloc(3 * sizeof(IrOperand));
    call->call_args[0] = base_ptr;
    call->call_args[1] = fill_val;
    call->call_args[2] = bound;
    call->ncall_meta = 3;
    call->arg_float = (bool *)arena_alloc(3 * sizeof(bool));
    call->arg_stack = (bool *)arena_alloc(3 * sizeof(bool));
    ir_append_inst(L, call);

    IrInst *br = ir_inst_new(IR_BR);
    br->target_true = exit_bb;
    ir_append_inst(L, br);
    ir_rebuild_cfg(fn);
    changed = true;
  }
  return changed;
}

/* IVSR: Collapse `gep(gep(base, c1, s1), idx, s2)` and `mul(iv, stride)` into scaled Gep */
static bool pass_ivsr(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return false;
  int nv = fn->next_vreg;
  IrInst **def_of = (IrInst **)arena_alloc((size_t)nv * sizeof(IrInst *));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->result >= 0 && in->result < nv) def_of[in->result] = in;
    }
  }
  bool changed = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op != IR_GEP) continue;
      IrOperand b = ir_inst_arg(in, 0), idx = ir_inst_arg(in, 1);
      /* `gep(base, mul(k, C), 1)` -> `gep(base, k, C)` when C in {2, 4, 8} */
      if (in->gep_stride == 1 && idx.kind == OP_VREG && idx.vreg < nv && def_of[idx.vreg]) {
        IrInst *d = def_of[idx.vreg];
        if (d->op == IR_MUL && ir_inst_arg(d, 1).kind == OP_IMM) {
          int64_t c = ir_inst_arg(d, 1).imm;
          if (c == 2 || c == 4 || c == 8) {
            in->args[1] = ir_inst_arg(d, 0);
            in->gep_stride = (int)c;
            changed = true;
          }
        }
      }
      /* `gep(gep(base, imm1, s1), imm2, s2)` -> `gep(base, imm1*s1 + imm2*s2, 1)` */
      if (b.kind == OP_VREG && b.vreg < nv && def_of[b.vreg] && idx.kind == OP_IMM) {
        IrInst *db = def_of[b.vreg];
        if (db->op == IR_GEP && ir_inst_arg(db, 1).kind == OP_IMM) {
          int64_t total = ir_inst_arg(db, 1).imm * db->gep_stride + idx.imm * in->gep_stride;
          in->args[0] = ir_inst_arg(db, 0);
          in->args[1] = op_imm(total);
          in->gep_stride = 1;
          changed = true;
        }
      }
    }
  }
  return changed;
}

/* LoopUnroll (-O3): Constant-trip rotated single-block inner loop unrolling */
static IrOperand remap_unroll_op(IrOperand op, const bool *mapped, const IrOperand *map, int cap) {
  if (op.kind == OP_VREG && op.vreg >= 0 && op.vreg < cap && mapped[op.vreg]) {
    return map[op.vreg];
  }
  return op;
}

static bool pass_loop_unroll(IrFunc *fn) {
  if (!fn->blocks_head || !fn->blocks_head->next) return false;
  ir_rebuild_cfg(fn);
  bool any_changed = false;

  for (IrBlock *L = fn->blocks_head; L; L = L->next) {
    if (L->npreds != 2 || !L->tail || L->tail->op != IR_CONDBR || !L->tail->prev) continue;
    IrBlock *pre = NULL;
    bool self_edge = false;
    for (int i = 0; i < 2; ++i) {
      if (L->preds[i] == L) self_edge = true;
      else pre = L->preds[i];
    }
    if (!self_edge || !pre || !pre->tail || pre->tail->op != IR_BR || pre->tail->target_true != L)
      continue;

    IrInst *term = L->tail;
    IrInst *cmp = term->prev;
    if (cmp->op != IR_ICMP || ir_inst_arg(term, 0).kind != OP_VREG ||
        ir_inst_arg(term, 0).vreg != cmp->result)
      continue;
    if (term->target_true != L || term->target_false == L) continue;
    IrBlock *exit_bb = term->target_false;

    IrInst *phis[16];
    int nphis = 0;
    IrInst *body[24];
    int nbody = 0;
    bool ok = true;
    bool in_phis = true;
    int orig_nv = fn->next_vreg;
    bool *def_in_L = (bool *)arena_alloc((size_t)(orig_nv + 1) * sizeof(bool));
    IrInst **inst_of = (IrInst **)arena_alloc((size_t)(orig_nv + 1) * sizeof(IrInst *));

    for (IrInst *in = L->head; in && in != term; in = in->next) {
      if (in->op == IR_PHI) {
        if (!in_phis || in->nphi != 2 || in->result < 0 || nphis >= 16) { ok = false; break; }
        phis[nphis++] = in;
      } else {
        in_phis = false;
        if (in == cmp) {
          if (in->next != term) { ok = false; break; }
        } else {
          if (in->op == IR_CALL || in->op == IR_CALLRET2 || in->op == IR_ALLOCA ||
              in->op == IR_DYNALLOCA || in->op == IR_VASTART || ir_inst_is_term(in->op) ||
              nbody >= 16) {
            ok = false;
            break;
          }
          body[nbody++] = in;
        }
      }
      if (in->result >= 0 && in->result < orig_nv) {
        def_in_L[in->result] = true;
        inst_of[in->result] = in;
      }
    }
    if (!ok || nphis == 0 || nbody == 0) continue;

    /* Check outside uses only occur in exit_bb Phis (and never cmp->result) */
    for (IrBlock *ob = fn->blocks_head; ob && ok; ob = ob->next) {
      if (ob == L) continue;
      for (IrInst *in = ob->head; in && ok; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          if (a.kind == OP_VREG && a.vreg < orig_nv && def_in_L[a.vreg]) ok = false;
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            if (a.kind == OP_VREG && a.vreg < orig_nv && def_in_L[a.vreg]) {
              if (ob != exit_bb || in->phi_in[i].block != L || a.vreg == cmp->result) ok = false;
            }
          }
        }
      }
    }
    for (int bi = 0; bi < nbody && ok; ++bi) {
      for (int i = 0; i < body[bi]->nargs; ++i) {
        IrOperand a = ir_inst_arg(body[bi], i);
        if (a.kind == OP_VREG && a.vreg == cmp->result) ok = false;
      }
    }
    if (!ok) continue;

    /* Match counting IV: cmp(LT/LE/NE, iv_next, bound_imm) */
    if (ir_inst_arg(cmp, 0).kind != OP_VREG || ir_inst_arg(cmp, 1).kind != OP_IMM) continue;
    if (cmp->pred != ICMP_LT && cmp->pred != ICMP_LE && cmp->pred != ICMP_NE) continue;
    int iv_next_v = ir_inst_arg(cmp, 0).vreg;
    int64_t bound = ir_inst_arg(cmp, 1).imm;
    if (iv_next_v >= orig_nv || !inst_of[iv_next_v] || inst_of[iv_next_v]->op != IR_ADD) continue;
    IrInst *add_in = inst_of[iv_next_v];
    if (ir_inst_arg(add_in, 0).kind != OP_VREG || ir_inst_arg(add_in, 1).kind != OP_IMM ||
        ir_inst_arg(add_in, 1).imm <= 0)
      continue;
    int64_t step = ir_inst_arg(add_in, 1).imm;

    IrInst *iv_phi = NULL;
    int64_t init_val = 0;
    for (int pi = 0; pi < nphis; ++pi) {
      if (phis[pi]->result != ir_inst_arg(add_in, 0).vreg) continue;
      IrOperand po = op_none(), bo = op_none();
      for (int k = 0; k < 2; ++k) {
        if (phis[pi]->phi_in[k].block == pre) po = phis[pi]->phi_in[k].val;
        else if (phis[pi]->phi_in[k].block == L) bo = phis[pi]->phi_in[k].val;
      }
      if (po.kind == OP_IMM && bo.kind == OP_VREG && bo.vreg == iv_next_v) {
        iv_phi = phis[pi];
        init_val = po.imm;
      }
      break;
    }
    if (!iv_phi) continue;

    int64_t trips = 0;
    if (cmp->pred == ICMP_LT) {
      trips = (init_val + step >= bound) ? 1 : (1 + (bound - 1 - init_val) / step);
    } else if (cmp->pred == ICMP_LE) {
      trips = (init_val + step > bound) ? 1 : (1 + (bound - init_val) / step);
    } else {
      if (bound <= init_val || (bound - init_val) % step != 0) continue;
      trips = (bound - init_val) / step;
    }
    if (trips < 2 || trips > 1024) continue;

    int factor = 1;
    if (trips <= 16 && trips * nbody <= 64) factor = (int)trips;
    else if (trips % 4 == 0 && 4 * nbody <= 48) factor = 4;
    else if (trips % 2 == 0 && 2 * nbody <= 32) factor = 2;
    if (factor <= 1) continue;

    bool full = (factor == (int)trips);
    IrOperand pre_op[16], latch_op[16];
    for (int pi = 0; pi < nphis; ++pi) {
      for (int k = 0; k < 2; ++k) {
        if (phis[pi]->phi_in[k].block == pre) pre_op[pi] = phis[pi]->phi_in[k].val;
        else if (phis[pi]->phi_in[k].block == L) latch_op[pi] = phis[pi]->phi_in[k].val;
      }
    }

    /* Snapshot body templates & detach old non-Phi instructions from L */
    IrInst *tmpl[24];
    for (int bi = 0; bi < nbody; ++bi) {
      tmpl[bi] = (IrInst *)arena_alloc(sizeof(IrInst));
      *tmpl[bi] = *body[bi];
    }
    IrInst orig_cmp = *cmp;

    if (full) {
      L->head = L->tail = NULL;
    } else {
      phis[nphis - 1]->next = NULL;
      L->tail = phis[nphis - 1];
    }

    int map_cap = orig_nv + 16;
    bool *env_m = (bool *)arena_alloc((size_t)map_cap * sizeof(bool));
    IrOperand *env_v = (IrOperand *)arena_alloc((size_t)map_cap * sizeof(IrOperand));
    bool *last_m = (bool *)arena_alloc((size_t)map_cap * sizeof(bool));
    IrOperand *last_v = (IrOperand *)arena_alloc((size_t)map_cap * sizeof(IrOperand));

    if (full) {
      for (int pi = 0; pi < nphis; ++pi) {
        env_m[phis[pi]->result] = true;
        env_v[phis[pi]->result] = pre_op[pi];
      }
    }

    int final_cmp_v = -1;
    for (int rep = 0; rep < factor; ++rep) {
      bool *it_m = (bool *)arena_alloc((size_t)map_cap * sizeof(bool));
      IrOperand *it_v = (IrOperand *)arena_alloc((size_t)map_cap * sizeof(IrOperand));
      memcpy(it_m, env_m, (size_t)map_cap * sizeof(bool));
      memcpy(it_v, env_v, (size_t)map_cap * sizeof(IrOperand));

      for (int bi = 0; bi < nbody; ++bi) {
        IrInst *c = (IrInst *)arena_alloc(sizeof(IrInst));
        *c = *tmpl[bi];
        c->prev = c->next = NULL;
        for (int i = 0; i < c->nargs; ++i) {
          c->args[i] = remap_unroll_op(c->args[i], it_m, it_v, map_cap);
        }
        if (c->result >= 0) {
          int nr = (rep == 0 && !full) ? c->result : ir_alloc_vreg(fn);
          it_m[tmpl[bi]->result] = true;
          it_v[tmpl[bi]->result] = op_vreg(nr);
          c->result = nr;
        }
        ir_append_inst(L, c);
      }

      if (rep + 1 == factor && !full) {
        IrInst *cc = (IrInst *)arena_alloc(sizeof(IrInst));
        *cc = orig_cmp;
        cc->prev = cc->next = NULL;
        for (int i = 0; i < cc->nargs; ++i) {
          cc->args[i] = remap_unroll_op(cc->args[i], it_m, it_v, map_cap);
        }
        final_cmp_v = ir_alloc_vreg(fn);
        cc->result = final_cmp_v;
        ir_append_inst(L, cc);
      }

      if (rep + 1 == factor) {
        memcpy(last_m, it_m, (size_t)map_cap * sizeof(bool));
        memcpy(last_v, it_v, (size_t)map_cap * sizeof(IrOperand));
      }

      bool *nx_m = (bool *)arena_alloc((size_t)map_cap * sizeof(bool));
      IrOperand *nx_v = (IrOperand *)arena_alloc((size_t)map_cap * sizeof(IrOperand));
      memcpy(nx_m, it_m, (size_t)map_cap * sizeof(bool));
      memcpy(nx_v, it_v, (size_t)map_cap * sizeof(IrOperand));
      for (int pi = 0; pi < nphis; ++pi) {
        nx_m[phis[pi]->result] = true;
        nx_v[phis[pi]->result] = remap_unroll_op(latch_op[pi], it_m, it_v, map_cap);
      }
      env_m = nx_m;
      env_v = nx_v;
    }

    for (IrInst *ep = exit_bb->head; ep && ep->op == IR_PHI; ep = ep->next) {
      for (int k = 0; k < ep->nphi; ++k) {
        if (ep->phi_in[k].block == L) {
          ep->phi_in[k].val = remap_unroll_op(ep->phi_in[k].val, last_m, last_v, map_cap);
        }
      }
    }

    if (full) {
      IrInst *br = ir_inst_new(IR_BR);
      br->target_true = exit_bb;
      ir_append_inst(L, br);
      ir_rebuild_cfg(fn);
    } else {
      for (int pi = 0; pi < nphis; ++pi) {
        for (int k = 0; k < 2; ++k) {
          if (phis[pi]->phi_in[k].block == L) phis[pi]->phi_in[k].val = env_v[phis[pi]->result];
        }
      }
      IrInst *cbr = ir_inst_new(IR_CONDBR);
      cbr->nargs = 1;
      cbr->args[0] = op_vreg(final_cmp_v);
      cbr->target_true = L;
      cbr->target_false = exit_bb;
      ir_append_inst(L, cbr);
    }
    any_changed = true;
  }
  return any_changed;
}

/* =========================================================================
 * 4. Optimization Pipeline Orchestrator (-O1 / -O2 / -O3 + Verifier + JSON/Stats)
 * ========================================================================= */
static bool is_pass_disabled(const char *pname) {
  const char *env = getenv("CC98_DISABLE_PASSES");
  if (!env || !env[0]) return false;
  size_t n = strlen(pname);
  const char *p = env;
  while (*p) {
    while (*p == ',' || *p == ' ') p++;
    const char *e = p;
    while (*e && *e != ',' && *e != ' ') e++;
    if ((size_t)(e - p) == n && strncmp(p, pname, n) == 0) return true;
    p = e;
  }
  return false;
}

typedef bool (*FnPassPtr)(IrFunc *fn);

static bool run_fn_pass_step(IrModule *mod, const char *name, FnPassPtr fn_pass,
                             bool print_after_all, bool pass_stats, bool capture_snaps,
                             PtrVec *out_records) {
  if (is_pass_disabled(name)) return true;
  bool need_cnt = pass_stats || capture_snaps;
  size_t before = need_cnt ? ir_count_module_insts(mod) : 0;
  bool changed = false;
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (!fn->is_decl && fn_pass(fn)) changed = true;
  }
  if (changed && !ir_verify_module(mod)) {
    fprintf(stderr, "IR verification failed after pass '%s'\n", name);
    return false;
  }
  size_t after = need_cnt ? ir_count_module_insts(mod) : 0;
  if (print_after_all) {
    StrBuf sb;
    sb_init(&sb);
    ir_print_module(mod, &sb);
    fprintf(stderr, "*** IR Dump After %s ***\n%s\n", name, sb.data);
    sb_free(&sb);
  }
  if (pass_stats) {
    fprintf(stderr, "  %s: %zu -> %zu insts%s\n", name, before, after,
            changed ? " (changed)" : "");
  }
  if (capture_snaps && out_records) {
    PassRec *r = (PassRec *)arena_alloc(sizeof(PassRec));
    r->name = name;
    r->before_insts = before;
    r->after_insts = after;
    r->changed = changed;
    StrBuf sb;
    sb_init(&sb);
    ir_print_module(mod, &sb);
    r->ir_snap = arena_strndup(sb.data, sb.len);
    sb_free(&sb);
    pvec_push(out_records, r);
  }
  return true;
}

static bool run_mod_pass_step(IrModule *mod, const char *name, int kind, int arg1, bool arg2,
                              int arg3, bool print_after_all, bool pass_stats, bool capture_snaps,
                              PtrVec *out_records) {
  if (is_pass_disabled(name)) return true;
  bool need_cnt = pass_stats || capture_snaps;
  size_t before = need_cnt ? ir_count_module_insts(mod) : 0;
  bool changed = false;
  if (kind == 1) {
    changed = pass_licm_module(mod);
  } else if (kind == 2) {
    changed = pass_inline(mod, arg1, arg2, arg3);
    if (changed) pass_global_dce(mod, false);
  } else if (kind == 3) {
    for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
      if (!fn->is_decl && pass_loop_idiom(mod, fn)) changed = true;
    }
  } else if (kind == 4) {
    changed = pass_global_dce(mod, false);
  }
  if (changed && !ir_verify_module(mod)) {
    fprintf(stderr, "IR verification failed after pass '%s'\n", name);
    return false;
  }
  size_t after = need_cnt ? ir_count_module_insts(mod) : 0;
  if (print_after_all) {
    StrBuf sb;
    sb_init(&sb);
    ir_print_module(mod, &sb);
    fprintf(stderr, "*** IR Dump After %s ***\n%s\n", name, sb.data);
    sb_free(&sb);
  }
  if (pass_stats) {
    fprintf(stderr, "  %s: %zu -> %zu insts%s\n", name, before, after,
            changed ? " (changed)" : "");
  }
  if (capture_snaps && out_records) {
    PassRec *r = (PassRec *)arena_alloc(sizeof(PassRec));
    r->name = name;
    r->before_insts = before;
    r->after_insts = after;
    r->changed = changed;
    StrBuf sb;
    sb_init(&sb);
    ir_print_module(mod, &sb);
    r->ir_snap = arena_strndup(sb.data, sb.len);
    sb_free(&sb);
    pvec_push(out_records, r);
  }
  return true;
}

bool run_opt_pipeline(IrModule *mod, int opt_level, bool print_after_all, bool pass_stats,
                      bool capture_snaps, PtrVec *out_records) {
  if (opt_level < 1) return true;
  if (pass_stats) fprintf(stderr, "=== Pass Statistics (-O%d) ===\n", opt_level);

#define FN_STEP(nm, fn) \
  if (!run_fn_pass_step(mod, nm, fn, print_after_all, pass_stats, capture_snaps, out_records)) \
    return false
#define MOD_STEP(nm, k, a1, a2, a3) \
  if (!run_mod_pass_step(mod, nm, k, a1, a2, a3, print_after_all, pass_stats, capture_snaps, out_records)) \
    return false

  const TuneConfig *tune = get_tune_config();

  FN_STEP("simplify-cfg", pass_simplify_cfg);
  FN_STEP("sroa", pass_sroa);
  FN_STEP("mem2reg", pass_mem2reg);
  FN_STEP("const-fold-dce", pass_const_fold_dce);
  FN_STEP("simplify-cfg", pass_simplify_cfg);

  if (opt_level >= 2) {
    if (tune->early_sccp) {
      FN_STEP("sccp", pass_sccp);
      FN_STEP("const-fold-dce", pass_const_fold_dce);
      FN_STEP("simplify-cfg", pass_simplify_cfg);
    }
    if (tune->tre_o2) {
      FN_STEP("tre", pass_tre);
    }
    MOD_STEP("licm", 1, 0, false, 0);
    MOD_STEP("inline", 2, tune->inline_o2, false, 0);
    FN_STEP("sroa", pass_sroa);
    FN_STEP("mem2reg", pass_mem2reg);
    FN_STEP("sccp", pass_sccp);
    FN_STEP("const-fold-dce", pass_const_fold_dce);
    FN_STEP("simplify-cfg", pass_simplify_cfg);
    FN_STEP("mem-opt", pass_mem_opt);
    FN_STEP("gvn", pass_gvn);
    MOD_STEP("licm", 1, 0, false, 0);
    FN_STEP("loop-rotate", pass_loop_rotate);
    FN_STEP("if-convert", pass_if_convert);
    FN_STEP("sccp", pass_sccp);
    FN_STEP("const-fold-dce", pass_const_fold_dce);
    FN_STEP("simplify-cfg", pass_simplify_cfg);
    MOD_STEP("loop-idiom", 3, 0, false, 0);
    FN_STEP("ivsr", pass_ivsr);
    if (tune->post_gvn) {
      FN_STEP("mem-opt", pass_mem_opt);
      FN_STEP("gvn", pass_gvn);
    }
    FN_STEP("const-fold-dce", pass_const_fold_dce);
    FN_STEP("simplify-cfg", pass_simplify_cfg);
  }

  if (opt_level >= 3) {
    FN_STEP("tre", pass_tre);
    MOD_STEP("inline", 2, tune->inline_o3, true, 2);
    FN_STEP("sroa", pass_sroa);
    FN_STEP("mem2reg", pass_mem2reg);
    FN_STEP("sccp", pass_sccp);
    FN_STEP("const-fold-dce", pass_const_fold_dce);
    FN_STEP("simplify-cfg", pass_simplify_cfg);
    FN_STEP("loop-rotate", pass_loop_rotate);
    FN_STEP("ivsr", pass_ivsr);
    FN_STEP("loop-unroll", pass_loop_unroll);
    FN_STEP("gvn", pass_gvn);
    FN_STEP("if-convert", pass_if_convert);
    FN_STEP("const-fold-dce", pass_const_fold_dce);
    FN_STEP("simplify-cfg", pass_simplify_cfg);
  }

#undef FN_STEP
#undef MOD_STEP
  return true;
}

/* Post-SSA call-free loop optimization:
 * 1. Hoist variable-index global base addresses (`leaq sym(%rip), %reg`) to loop preheaders after
 *    constant folding is done (so `const-fold-dce` cannot fold them back into the loop).
 * 2. Split read-only loop-invariant vregs around call-free loops in functions that contain calls
 *    elsewhere, giving hot inner loops free caller-saved registers without spilling or saving. */
static void pass_post_ssa_loop_opt(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return;
  DomInfo dom;
  dom_build(fn, &dom);
  int nb = dom.nblocks;
  int nv = fn->next_vreg;
  if (nb <= 1) return;

  int total_calls = 0;
  int init_cap = nv + 128;
  bool *is_alloca_v = (bool *)arena_alloc((size_t)init_cap * sizeof(bool));
  int *total_refs = (int *)arena_alloc((size_t)init_cap * sizeof(int));
  for (int i = 0; i < fn->nparams; ++i) {
    int pv = fn->params[i].vreg;
    if (pv >= 0 && pv < init_cap) total_refs[pv]++;
  }
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_CALL) total_calls++;
      if (in->result >= 0 && in->result < init_cap) {
        total_refs[in->result]++;
        if (in->op == IR_ALLOCA) is_alloca_v[in->result] = true;
      }
      if (in->call_args) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = in->call_args[i];
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < init_cap) total_refs[a.vreg]++;
        }
      } else {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = in->args[i];
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < init_cap) total_refs[a.vreg]++;
        }
      }
    }
  }

  /* Scan headers in ascending RPO order (outermost call-free loops first) */
  int *loop_bbs = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
  for (int hi = 0; hi < dom.nrpo; ++hi) {
    IrBlock *header = dom.rpo[hi];
    bool has_backedge = false;
    for (int pi = 0; pi < header->npreds; ++pi) {
      IrBlock *p = header->preds[pi];
      if (dom.rpo_num[p->id] >= 0 && dom_dominates(&dom, header->id, p->id)) {
        has_backedge = true;
        break;
      }
    }
    if (!has_backedge) continue;

    bool *in_loop = (bool *)arena_alloc((size_t)nb * sizeof(bool));
    int qh = 0, qt = 0, nlbb = 0;
    bool irreducible = false;
    in_loop[header->id] = true;
    loop_bbs[nlbb++] = header->id;
    for (int pi = 0; pi < header->npreds; ++pi) {
      IrBlock *p = header->preds[pi];
      if (dom.rpo_num[p->id] >= 0 && dom_dominates(&dom, header->id, p->id) && !in_loop[p->id]) {
        in_loop[p->id] = true;
        loop_bbs[nlbb++] = p->id;
      }
    }
    qh = 1;
    qt = nlbb;
    while (qh < qt && !irreducible) {
      IrBlock *cur = dom.bbarr[loop_bbs[qh++]];
      for (int pi = 0; pi < cur->npreds; ++pi) {
        IrBlock *p = cur->preds[pi];
        if (dom.rpo_num[p->id] < 0) continue;
        if (!dom_dominates(&dom, header->id, p->id)) {
          irreducible = true;
          break;
        }
        if (!in_loop[p->id]) {
          in_loop[p->id] = true;
          loop_bbs[nlbb++] = p->id;
          qt = nlbb;
        }
      }
    }
    if (irreducible) continue;

    IrBlock *preheader = NULL;
    int out_preds = 0;
    for (int pi = 0; pi < header->npreds; ++pi) {
      if (!in_loop[header->preds[pi]->id]) {
        out_preds++;
        preheader = header->preds[pi];
      }
    }
    if (out_preds != 1 || !preheader || !preheader->tail || preheader->tail->op != IR_BR) continue;

    /* Quick scan strictly over `loop_bbs` (rejecting call-containing loops immediately) */
    bool loop_has_call = false;
    const char *gnames[2] = {NULL, NULL};
    int ngnames = 0;
    bool too_many_globals = false;
    for (int li = 0; li < nlbb && !loop_has_call; ++li) {
      IrBlock *bb = dom.bbarr[loop_bbs[li]];
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_CALL || in->op == IR_DYNALLOCA) {
          loop_has_call = true;
          break;
        }
        if (in->op == IR_GEP && in->args[0].kind == OP_GLOBAL && in->args[1].kind != OP_IMM) {
          const char *gn = in->args[0].global_name;
          bool seen = false;
          for (int k = 0; k < ngnames; ++k) {
            if (strcmp(gnames[k], gn) == 0) {
              seen = true;
              break;
            }
          }
          if (!seen) {
            if (ngnames < 2) gnames[ngnames++] = gn;
            else too_many_globals = true;
          }
        }
      }
    }
    if (loop_has_call) continue;

    /* 1. Hoist up to 2 variable-index global bases out of this call-free loop */
    if (!too_many_globals && ngnames > 0) {
      for (int k = 0; k < ngnames; ++k) {
        IrInst *mat = ir_inst_new(IR_COPY);
        mat->type = IRT_PTR;
        mat->result = ir_alloc_vreg(fn);
        mat->nargs = 1;
        mat->args[0] = op_global(gnames[k]);
        ir_insert_before(preheader, preheader->tail, mat);
        for (int li = 0; li < nlbb; ++li) {
          IrBlock *bb = dom.bbarr[loop_bbs[li]];
          for (IrInst *in = bb->head; in; in = in->next) {
            if (in->op == IR_GEP && in->args[0].kind == OP_GLOBAL && in->args[1].kind != OP_IMM &&
                strcmp(in->args[0].global_name, gnames[k]) == 0) {
              in->args[0] = op_vreg(mat->result);
            }
          }
        }
      }
    }

    /* 2. Split top read-only invariant vregs around call-free loop when fn has calls elsewhere */
    if (total_calls > 0 && nv >= 12) {
      bool *loop_def = (bool *)arena_alloc((size_t)nv * sizeof(bool));
      int *loop_uses = (int *)arena_alloc((size_t)nv * sizeof(int));
      for (int li = 0; li < nlbb; ++li) {
        IrBlock *bb = dom.bbarr[loop_bbs[li]];
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->result >= 0 && in->result < nv) loop_def[in->result] = true;
          for (int i = 0; i < in->nargs; ++i) {
            IrOperand a = in->args[i];
            if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) loop_uses[a.vreg]++;
          }
        }
      }
      int nsplit = 0;
      while (nsplit < 3) {
        int best_v = -1, best_u = 1;
        for (int v = 0; v < nv; ++v) {
          if (loop_def[v] || is_alloca_v[v] || total_refs[v] <= loop_uses[v]) continue;
          if (loop_uses[v] > best_u) {
            best_u = loop_uses[v];
            best_v = v;
          }
        }
        if (best_v < 0) break;
        total_refs[best_v] -= loop_uses[best_v] - 1;
        loop_uses[best_v] = 0;
        IrInst *cp = ir_inst_new(IR_COPY);
        cp->type = IRT_I64;
        cp->result = ir_alloc_vreg(fn);
        cp->nargs = 1;
        cp->args[0] = op_vreg(best_v);
        ir_insert_before(preheader, preheader->tail, cp);
        for (int li = 0; li < nlbb; ++li) {
          IrBlock *bb = dom.bbarr[loop_bbs[li]];
          for (IrInst *in = bb->head; in; in = in->next) {
            for (int i = 0; i < in->nargs; ++i) {
              if (in->args[i].kind == OP_VREG && in->args[i].vreg == best_v) {
                in->args[i] = op_vreg(cp->result);
              }
            }
          }
        }
        nsplit++;
      }
    }
  }
}

void run_post_ssa_passes(IrModule *mod, int opt_level) {
  if (opt_level == 0) pass_global_dce(mod, true);
  else pass_global_dce(mod, false);
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    pass_phi_elim(fn);
    if (opt_level >= 1 && !is_pass_disabled("copy-coalesce")) pass_copy_coalesce(fn);
    if (opt_level >= 2) pass_post_ssa_loop_opt(fn);
    if (opt_level >= 1) pass_thread_jumps(fn);
    if (opt_level >= 2 && !is_pass_disabled("block-layout")) pass_block_layout(fn);
    ir_rebuild_cfg(fn);
  }
}
