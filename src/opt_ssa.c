#include "cc98.h"

/* Shared internal header prototypes between opt_ssa.c and opt_loop.c */
typedef struct DomInfo DomInfo;
struct DomInfo {
  int nblocks;
  IrBlock **bbarr;  /* id -> IrBlock* */
  IrBlock **rpo;    /* rpo_idx -> IrBlock* */
  int nrpo;
  int *rpo_num;     /* bb->id -> rpo index (-1 if unreachable) */
  int *idom;        /* bb->id -> idom bb->id (-1 if unreachable) */
  IntVec *children; /* bb->id -> list of child bb->id in dom tree */
  uint64_t *df_bv;  /* dominance frontier bitset: nblocks * words */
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

void pass_phi_elim(IrFunc *fn);
void pass_copy_coalesce(IrFunc *fn);
void pass_thread_jumps(IrFunc *fn);
void pass_block_layout(IrFunc *fn);

/* =========================================================================
 * 1. Cooper-Harvey-Kennedy Dominator Tree & Dominance Frontier
 * ========================================================================= */
static void dfs_rpo(IrBlock *bb, bool *vis, IrBlock **post, int *npost) {
  vis[bb->id] = true;
  for (int i = 0; i < bb->nsuccs; ++i) {
    IrBlock *s = bb->succs[i];
    if (!vis[s->id]) dfs_rpo(s, vis, post, npost);
  }
  post[(*npost)++] = bb;
}

static int intersect_dom(const DomInfo *d, int b1, int b2) {
  int f1 = b1, f2 = b2;
  while (f1 != f2) {
    while (d->rpo_num[f1] > d->rpo_num[f2]) f1 = d->idom[f1];
    while (d->rpo_num[f2] > d->rpo_num[f1]) f2 = d->idom[f2];
  }
  return f1;
}

void dom_build(IrFunc *fn, DomInfo *d) {
  ir_rebuild_cfg(fn);
  int nb = fn->nblocks;
  memset(d, 0, sizeof(*d));
  d->nblocks = nb;
  d->words = (nb + 63) / 64;
  if (d->words < 1) d->words = 1;
  d->bbarr = (IrBlock **)arena_alloc((size_t)(nb + 1) * sizeof(IrBlock *));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) d->bbarr[bb->id] = bb;

  bool *vis = (bool *)arena_alloc((size_t)(nb + 1) * sizeof(bool));
  IrBlock **post = (IrBlock **)arena_alloc((size_t)(nb + 1) * sizeof(IrBlock *));
  int npost = 0;
  if (fn->blocks_head) dfs_rpo(fn->blocks_head, vis, post, &npost);

  d->nrpo = npost;
  d->rpo = (IrBlock **)arena_alloc((size_t)(npost + 1) * sizeof(IrBlock *));
  d->rpo_num = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
  d->idom = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
  for (int i = 0; i < nb; ++i) {
    d->rpo_num[i] = -1;
    d->idom[i] = -1;
  }
  for (int i = 0; i < npost; ++i) {
    IrBlock *bb = post[npost - 1 - i];
    d->rpo[i] = bb;
    d->rpo_num[bb->id] = i;
  }
  if (npost == 0) return;

  int entry_id = d->rpo[0]->id;
  d->idom[entry_id] = entry_id;
  bool changed = true;
  while (changed) {
    changed = false;
    for (int ri = 1; ri < npost; ++ri) {
      IrBlock *bb = d->rpo[ri];
      int new_idom = -1;
      for (int p = 0; p < bb->npreds; ++p) {
        int pid = bb->preds[p]->id;
        if (d->idom[pid] < 0) continue;
        new_idom = (new_idom < 0) ? pid : intersect_dom(d, pid, new_idom);
      }
      if (new_idom >= 0 && d->idom[bb->id] != new_idom) {
        d->idom[bb->id] = new_idom;
        changed = true;
      }
    }
  }

  d->children = (IntVec *)arena_alloc((size_t)(nb + 1) * sizeof(IntVec));
  for (int ri = 1; ri < npost; ++ri) {
    int bid = d->rpo[ri]->id;
    int p = d->idom[bid];
    if (p >= 0 && p != bid) ivec_push(&d->children[p], bid);
  }

  d->df_bv = (uint64_t *)arena_alloc((size_t)(nb * d->words + 1) * sizeof(uint64_t));
  for (int ri = 0; ri < npost; ++ri) {
    IrBlock *bb = d->rpo[ri];
    if (bb->npreds < 2) continue;
    for (int p = 0; p < bb->npreds; ++p) {
      int runner = bb->preds[p]->id;
      if (d->idom[runner] < 0) continue;
      while (runner != d->idom[bb->id]) {
        d->df_bv[(size_t)runner * (size_t)d->words + (size_t)(bb->id >> 6)] |=
            (1ULL << (bb->id & 63));
        runner = d->idom[runner];
      }
    }
  }
}

bool dom_dominates(const DomInfo *d, int a_id, int b_id) {
  if (a_id < 0 || b_id < 0 || d->idom[a_id] < 0 || d->idom[b_id] < 0) return false;
  int cur = b_id;
  while (cur != a_id) {
    int p = d->idom[cur];
    if (p == cur || p < 0) return false;
    cur = p;
  }
  return true;
}

/* =========================================================================
 * 2. SimplifyCFG Pass
 * ========================================================================= */
static void remove_phi_pred(IrBlock *succ, IrBlock *dead_pred) {
  for (IrInst *in = succ->head; in && in->op == IR_PHI; in = in->next) {
    int w = 0;
    for (int i = 0; i < in->nphi; ++i) {
      if (in->phi_in[i].block != dead_pred) in->phi_in[w++] = in->phi_in[i];
    }
    in->nphi = w;
  }
}

static bool succ_has_phi_from(const IrBlock *succ, const IrBlock *pred) {
  for (const IrInst *in = succ->head; in && in->op == IR_PHI; in = in->next) {
    for (int i = 0; i < in->nphi; ++i) {
      if (in->phi_in[i].block == pred) return true;
    }
  }
  return false;
}

bool pass_simplify_cfg(IrFunc *fn) {
  if (!fn->blocks_head) return false;
  bool any_changed = false;
  bool iter = true;

  while (iter) {
    iter = false;
    ir_rebuild_cfg(fn);

    /* 1. Constant CondBr / identical CondBr targets / constant Switch */
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      IrInst *term = bb->tail;
      if (!term) continue;
      if (term->op == IR_CONDBR) {
        IrOperand c = ir_inst_arg(term, 0);
        if (term->target_true == term->target_false) {
          term->op = IR_BR;
          term->nargs = 0;
          term->target_false = NULL;
          iter = true;
        } else if (c.kind == OP_IMM) {
          IrBlock *taken = c.imm != 0 ? term->target_true : term->target_false;
          IrBlock *untaken = c.imm != 0 ? term->target_false : term->target_true;
          if (untaken != taken) remove_phi_pred(untaken, bb);
          term->op = IR_BR;
          term->nargs = 0;
          term->target_true = taken;
          term->target_false = NULL;
          iter = true;
        }
      } else if (term->op == IR_SWITCH) {
        IrOperand c = ir_inst_arg(term, 0);
        if (c.kind == OP_IMM) {
          IrBlock *taken = term->sw_default;
          for (int i = 0; i < term->nsw; ++i) {
            if (term->sw_cases[i].val == c.imm) {
              taken = term->sw_cases[i].target;
              break;
            }
          }
          if (term->sw_default != taken) remove_phi_pred(term->sw_default, bb);
          for (int i = 0; i < term->nsw; ++i) {
            if (term->sw_cases[i].target != taken) remove_phi_pred(term->sw_cases[i].target, bb);
          }
          term->op = IR_BR;
          term->nargs = 0;
          term->target_true = taken;
          term->nsw = 0;
          term->sw_default = NULL;
          iter = true;
        }
      }
    }

    /* 2. Remove unreachable blocks (except entry) */
    ir_rebuild_cfg(fn);
    bool *reach = (bool *)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(bool));
    IrBlock **q = (IrBlock **)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(IrBlock *));
    int qh = 0, qt = 0;
    reach[fn->blocks_head->id] = true;
    q[qt++] = fn->blocks_head;
    while (qh < qt) {
      IrBlock *cur = q[qh++];
      for (int i = 0; i < cur->nsuccs; ++i) {
        IrBlock *s = cur->succs[i];
        if (!reach[s->id]) {
          reach[s->id] = true;
          q[qt++] = s;
        }
      }
    }
    IrBlock *prev_bb = fn->blocks_head;
    for (IrBlock *bb = prev_bb->next; bb;) {
      if (!reach[bb->id]) {
        for (int i = 0; i < bb->nsuccs; ++i) remove_phi_pred(bb->succs[i], bb);
        prev_bb->next = bb->next;
        if (fn->blocks_tail == bb) fn->blocks_tail = prev_bb;
        bb = prev_bb->next;
        iter = true;
      } else {
        prev_bb = bb;
        bb = bb->next;
      }
    }
    ir_rebuild_cfg(fn);

    /* 3. Merge block B into unique predecessor P when P ends with `Br B` and B has no Phis */
    for (IrBlock *p = fn->blocks_head; p; p = p->next) {
      if (!p->tail || p->tail->op != IR_BR) continue;
      IrBlock *b = p->tail->target_true;
      if (!b || b == p || b == fn->blocks_head || b->npreds != 1) continue;
      if (b->head && b->head->op == IR_PHI) continue;

      /* Update Phis in B's successors: incoming block B -> P */
      for (int i = 0; i < b->nsuccs; ++i) {
        IrBlock *s = b->succs[i];
        for (IrInst *phi = s->head; phi && phi->op == IR_PHI; phi = phi->next) {
          for (int k = 0; k < phi->nphi; ++k) {
            if (phi->phi_in[k].block == b) phi->phi_in[k].block = p;
          }
        }
      }

      /* Splice B's instructions onto P (after removing P's trailing Br) */
      ir_remove_inst(p, p->tail);
      for (IrInst *in = b->head; in;) {
        IrInst *nxt = in->next;
        ir_append_inst(p, in);
        in = nxt;
      }
      b->head = b->tail = NULL;

      /* Unlink B from block list */
      IrBlock *w = fn->blocks_head;
      while (w && w->next != b) w = w->next;
      if (w) {
        w->next = b->next;
        if (fn->blocks_tail == b) fn->blocks_tail = w;
      }
      ir_rebuild_cfg(fn);
      iter = true;
      break;
    }

    /* 4. Thread trivial empty jump blocks (`B: br S`, no Phis in B, S has no conflicting Phi) */
    if (!iter) {
      for (IrBlock *b = fn->blocks_head->next; b; b = b->next) {
        if (b->head != b->tail || !b->tail || b->tail->op != IR_BR) continue;
        IrBlock *s = b->tail->target_true;
        if (!s || s == b) continue;
        /* Only thread if S has NO Phi nodes at all (avoids multi-edge Phi collisions) */
        if (s->head && s->head->op == IR_PHI) continue;
        bool redirected = false;
        for (int pi = 0; pi < b->npreds; ++pi) {
          IrBlock *p = b->preds[pi];
          IrInst *pt = p->tail;
          if (!pt) continue;
          if (pt->op == IR_BR && pt->target_true == b) {
            pt->target_true = s;
            redirected = true;
          } else if (pt->op == IR_CONDBR) {
            if (pt->target_true == b) { pt->target_true = s; redirected = true; }
            if (pt->target_false == b) { pt->target_false = s; redirected = true; }
          } else if (pt->op == IR_SWITCH) {
            if (pt->sw_default == b) { pt->sw_default = s; redirected = true; }
            for (int ci = 0; ci < pt->nsw; ++ci) {
              if (pt->sw_cases[ci].target == b) { pt->sw_cases[ci].target = s; redirected = true; }
            }
          }
        }
        if (redirected) {
          (void)succ_has_phi_from;
          iter = true;
          break;
        }
      }
    }

    any_changed = any_changed || iter;
  }
  ir_rebuild_cfg(fn);
  return any_changed;
}

/* =========================================================================
 * 3. SROA (Scalar Replacement of Aggregates) & Pruned Mem2Reg
 * ========================================================================= */
typedef struct FieldSlot FieldSlot;
struct FieldSlot {
  int off;
  int width;
  bool fp32;
  int new_vreg;
};

typedef struct AllocaSroa AllocaSroa;
struct AllocaSroa {
  bool is_cand;
  bool bad;
  int total_bytes;
  FieldSlot *fields;
  int nfields;
  int fcap;
  IntVec wide_store_offs;
  IntVec wide_load_offs;
};

static void sroa_record_access(AllocaSroa *as, int off, int width, bool fp32) {
  if (off < 0 || off + width > as->total_bytes) {
    as->bad = true;
    return;
  }
  for (int i = 0; i < as->nfields; ++i) {
    if (as->fields[i].off == off) {
      if (as->fields[i].width != width || as->fields[i].fp32 != fp32) as->bad = true;
      return;
    }
  }
  if (as->nfields >= as->fcap) {
    int nc = as->fcap == 0 ? 4 : as->fcap * 2;
    as->fields = (FieldSlot *)arena_realloc(as->fields, (size_t)as->fcap * sizeof(FieldSlot),
                                            (size_t)nc * sizeof(FieldSlot));
    as->fcap = nc;
  }
  as->fields[as->nfields].off = off;
  as->fields[as->nfields].width = width;
  as->fields[as->nfields].fp32 = fp32;
  as->fields[as->nfields].new_vreg = -1;
  as->nfields++;
}

bool pass_sroa(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return false;
  int nv = fn->next_vreg;
  AllocaSroa *info = (AllocaSroa *)arena_alloc((size_t)nv * sizeof(AllocaSroa));
  int *deriv_base = (int *)arena_alloc((size_t)nv * sizeof(int));
  int *deriv_off = (int *)arena_alloc((size_t)nv * sizeof(int));
  for (int i = 0; i < nv; ++i) deriv_base[i] = -1;

  int ncand = 0;
  for (IrInst *in = fn->blocks_head->head; in; in = in->next) {
    if (in->op == IR_ALLOCA && in->result >= 0 && in->alloc_slots > 0) {
      info[in->result].is_cand = true;
      info[in->result].total_bytes = in->alloc_slots * 8;
      deriv_base[in->result] = in->result;
      deriv_off[in->result] = 0;
      ncand++;
    }
  }
  if (ncand == 0) return false;

  bool grew = true;
  while (grew) {
    grew = false;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_GEP && in->result >= 0 && deriv_base[in->result] < 0) {
          IrOperand b = ir_inst_arg(in, 0), idx = ir_inst_arg(in, 1);
          if (b.kind == OP_VREG && idx.kind == OP_IMM && deriv_base[b.vreg] >= 0) {
            deriv_base[in->result] = deriv_base[b.vreg];
            deriv_off[in->result] = deriv_off[b.vreg] + (int)(idx.imm * in->gep_stride);
            grew = true;
          }
        }
      }
    }
  }

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA) continue;
      if (in->op == IR_GEP && in->result >= 0 && deriv_base[in->result] >= 0) continue;
      if (in->op == IR_LOAD && !in->mem_volatile) {
        IrOperand p = ir_inst_arg(in, 0);
        if (p.kind == OP_VREG && deriv_base[p.vreg] >= 0) {
          AllocaSroa *as = &info[deriv_base[p.vreg]];
          int off = deriv_off[p.vreg];
          if (in->mem_width == 8 && !in->mem_float32 && off >= 0 && off + 8 <= as->total_bytes &&
              (off & 7) == 0) {
            ivec_push(&as->wide_load_offs, off);
          } else {
            sroa_record_access(as, off, in->mem_width, in->mem_float32);
          }
          continue;
        }
      }
      if (in->op == IR_STORE && !in->mem_volatile) {
        IrOperand val = ir_inst_arg(in, 0), p = ir_inst_arg(in, 1);
        if (val.kind == OP_VREG && deriv_base[val.vreg] >= 0) info[deriv_base[val.vreg]].bad = true;
        if (p.kind == OP_VREG && deriv_base[p.vreg] >= 0) {
          AllocaSroa *as = &info[deriv_base[p.vreg]];
          int off = deriv_off[p.vreg];
          if (in->mem_width == 8 && !in->mem_float32 && off >= 0 && off + 8 <= as->total_bytes &&
              (off & 7) == 0) {
            ivec_push(&as->wide_store_offs, off);
          } else {
            sroa_record_access(as, off, in->mem_width, in->mem_float32);
          }
          continue;
        }
      }
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && deriv_base[a.vreg] >= 0) info[deriv_base[a.vreg]].bad = true;
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && deriv_base[a.vreg] >= 0) info[deriv_base[a.vreg]].bad = true;
        }
      }
    }
  }

  bool any_split = false;
  for (int v = 0; v < nv; ++v) {
    AllocaSroa *as = &info[v];
    if (!as->is_cand || as->bad) continue;
    for (int wi = 0; wi < as->wide_store_offs.len && !as->bad; ++wi) {
      int c_off = (int)as->wide_store_offs.items[wi];
      bool has_sub = false;
      for (int i = 0; i < as->nfields; ++i) {
        int fo = as->fields[i].off, fw = as->fields[i].width;
        if (fo < c_off + 8 && fo + fw > c_off) {
          has_sub = true;
          if (fo < c_off || fo + fw > c_off + 8 || as->fields[i].fp32) {
            as->bad = true;
            break;
          }
        }
      }
      if (!has_sub && !as->bad) sroa_record_access(as, c_off, 8, false);
    }
    for (int wi = 0; wi < as->wide_load_offs.len && !as->bad; ++wi) {
      int c_off = (int)as->wide_load_offs.items[wi];
      bool has_sub = false;
      bool exact8 = false;
      uint8_t cov = 0;
      for (int i = 0; i < as->nfields; ++i) {
        int fo = as->fields[i].off, fw = as->fields[i].width;
        if (fo == c_off && fw == 8 && !as->fields[i].fp32) {
          exact8 = true;
          break;
        }
        if (fo < c_off + 8 && fo + fw > c_off) {
          has_sub = true;
          if (fo < c_off || fo + fw > c_off + 8 || as->fields[i].fp32 ||
              !(fw == 1 || fw == 2 || fw == 4)) {
            as->bad = true;
            break;
          }
          uint8_t fm = (uint8_t)(((1u << fw) - 1u) << (fo - c_off));
          if (cov & fm) {
            as->bad = true;
            break;
          }
          cov |= fm;
        }
      }
      if (exact8) continue;
      if (!has_sub && !as->bad) {
        sroa_record_access(as, c_off, 8, false);
      } else if (has_sub && cov != 0xffu) {
        as->bad = true;
      }
    }
    if (as->bad || as->nfields == 0) continue;
    if (as->nfields == 1 && as->fields[0].off == 0 && as->fields[0].width == 8 &&
        as->total_bytes == 8)
      continue;

    /* Sort fields ascending by offset and check no overlaps */
    for (int i = 1; i < as->nfields; ++i) {
      FieldSlot key = as->fields[i];
      int j = i - 1;
      while (j >= 0 && as->fields[j].off > key.off) {
        as->fields[j + 1] = as->fields[j];
        j--;
      }
      as->fields[j + 1] = key;
    }
    bool overlap = false;
    for (int i = 1; i < as->nfields; ++i) {
      if (as->fields[i - 1].off + as->fields[i - 1].width > as->fields[i].off) {
        overlap = true;
        break;
      }
    }
    if (overlap) continue;

    for (int i = 0; i < as->nfields; ++i) {
      IrInst *na = ir_inst_new(IR_ALLOCA);
      na->type = IRT_PTR;
      na->result = ir_alloc_vreg(fn);
      na->alloc_slots = 1;
      na->alloc_align = 8;
      ir_insert_before(fn->blocks_head, fn->blocks_head->head, na);
      as->fields[i].new_vreg = na->result;
    }
    any_split = true;
  }

  if (!any_split) return false;

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in;) {
      IrInst *nxt = in->next;
      if (in->op == IR_LOAD && in->args[0].kind == OP_VREG && in->args[0].vreg < nv) {
        int pv = in->args[0].vreg;
        int base = deriv_base[pv];
        if (base >= 0 && info[base].nfields > 0 && info[base].fields[0].new_vreg >= 0) {
          AllocaSroa *as = &info[base];
          int off = deriv_off[pv];
          bool exact = false;
          for (int i = 0; i < as->nfields; ++i) {
            if (as->fields[i].off == off && as->fields[i].width == in->mem_width) {
              in->args[0] = op_vreg(as->fields[i].new_vreg);
              exact = true;
              break;
            }
          }
          if (!exact && in->mem_width == 8 && !in->mem_float32) {
            IrOperand acc = op_none();
            for (int i = 0; i < as->nfields; ++i) {
              int fo = as->fields[i].off, fw = as->fields[i].width;
              if (fo >= off && fo + fw <= off + 8) {
                IrInst *ld = ir_inst_new(IR_LOAD);
                ld->type = IRT_I64;
                ld->result = ir_alloc_vreg(fn);
                ld->nargs = 1;
                ld->args[0] = op_vreg(as->fields[i].new_vreg);
                ld->mem_width = fw;
                ld->mem_unsigned = true;
                ir_insert_before(bb, in, ld);
                IrOperand part = op_vreg(ld->result);
                int shift = (fo - off) * 8;
                if (shift > 0) {
                  IrInst *sh = ir_inst_new(IR_SHL);
                  sh->type = IRT_I64;
                  sh->result = ir_alloc_vreg(fn);
                  sh->nargs = 2;
                  sh->args[0] = part;
                  sh->args[1] = op_imm(shift);
                  ir_insert_before(bb, in, sh);
                  part = op_vreg(sh->result);
                }
                if (acc.kind == OP_NONE) {
                  acc = part;
                } else {
                  IrInst *ori = ir_inst_new(IR_OR);
                  ori->type = IRT_I64;
                  ori->result = ir_alloc_vreg(fn);
                  ori->nargs = 2;
                  ori->args[0] = acc;
                  ori->args[1] = part;
                  ir_insert_before(bb, in, ori);
                  acc = op_vreg(ori->result);
                }
              }
            }
            if (acc.kind != OP_NONE) {
              in->op = IR_COPY;
              in->nargs = 1;
              in->args[0] = acc;
              in->mem_width = 0;
              in->mem_unsigned = false;
            }
          }
        }
      } else if (in->op == IR_STORE && in->args[1].kind == OP_VREG && in->args[1].vreg < nv) {
        int pv = in->args[1].vreg;
        int base = deriv_base[pv];
        if (base >= 0 && info[base].nfields > 0 && info[base].fields[0].new_vreg >= 0) {
          AllocaSroa *as = &info[base];
          int off = deriv_off[pv];
          bool exact = false;
          for (int i = 0; i < as->nfields; ++i) {
            if (as->fields[i].off == off && as->fields[i].width == in->mem_width) {
              in->args[1] = op_vreg(as->fields[i].new_vreg);
              exact = true;
              break;
            }
          }
          if (!exact && in->mem_width == 8 && !in->mem_float32) {
            IrOperand val = ir_inst_arg(in, 0);
            for (int i = 0; i < as->nfields; ++i) {
              int fo = as->fields[i].off, fw = as->fields[i].width;
              if (fo >= off && fo + fw <= off + 8) {
                int shift = (fo - off) * 8;
                IrOperand fval = val;
                if (val.kind == OP_IMM) {
                  fval = op_imm((int64_t)((uint64_t)val.imm >> shift));
                } else if (shift > 0) {
                  IrInst *sh = ir_inst_new(IR_LSHR);
                  sh->type = IRT_I64;
                  sh->result = ir_alloc_vreg(fn);
                  sh->nargs = 2;
                  sh->args[0] = val;
                  sh->args[1] = op_imm(shift);
                  ir_insert_before(bb, in, sh);
                  fval = op_vreg(sh->result);
                }
                IrInst *nst = ir_inst_new(IR_STORE);
                nst->nargs = 2;
                nst->args[0] = fval;
                nst->args[1] = op_vreg(as->fields[i].new_vreg);
                nst->mem_width = fw;
                ir_insert_before(bb, in, nst);
              }
            }
            ir_remove_inst(bb, in);
          }
        }
      }
      in = nxt;
    }
  }
  return true;
}

typedef struct M2RCtx M2RCtx;
struct M2RCtx {
  IrFunc *fn;
  DomInfo dom;
  int nslots;
  int *slot_vregs;      /* idx -> alloca vreg */
  int *vreg_to_slot;    /* alloca vreg -> idx (-1 if not promotable) */
  int *slot_width;      /* idx -> uniform access width (1/2/4/8) */
  bool *slot_unsigned;
  bool *slot_fp32;
  IrInst **phi_grid;    /* [bb_id * nslots + slot_idx] -> Phi IrInst* */
  IrOperand *cur_val;   /* [slot_idx] -> current SSA value on dom-tree stack */
  int *vreg_remap;      /* load result vreg -> replacement IrOperand */
  IrOperand *remap_ops;
  bool *has_remap;
};

static IrOperand m2r_coerce_stored(M2RCtx *c, IrBlock *bb, IrInst *pos, int sidx, IrOperand val) {
  int w = c->slot_width[sidx];
  if (c->slot_fp32[sidx]) {
    IrInst *r = ir_inst_new(IR_F32ROUND);
    r->type = IRT_I64;
    r->result = ir_alloc_vreg(c->fn);
    r->nargs = 1;
    r->args[0] = val;
    ir_insert_before(bb, pos, r);
    return op_vreg(r->result);
  }
  if (w == 8) return val;
  int bits = w * 8;
  if (val.kind == OP_IMM) {
    uint64_t u = (uint64_t)val.imm;
    if (c->slot_unsigned[sidx]) return op_imm((int64_t)(u & ((1ULL << bits) - 1ULL)));
    int sh = 64 - bits;
    return op_imm((int64_t)((int64_t)(u << sh) >> sh));
  }
  if (c->slot_unsigned[sidx]) {
    IrInst *an = ir_inst_new(IR_AND);
    an->type = IRT_I64;
    an->result = ir_alloc_vreg(c->fn);
    an->nargs = 2;
    an->args[0] = val;
    an->args[1] = op_imm((int64_t)((1ULL << bits) - 1ULL));
    ir_insert_before(bb, pos, an);
    return op_vreg(an->result);
  }
  IrInst *sh1 = ir_inst_new(IR_SHL);
  sh1->type = IRT_I64;
  sh1->result = ir_alloc_vreg(c->fn);
  sh1->nargs = 2;
  sh1->args[0] = val;
  sh1->args[1] = op_imm(64 - bits);
  ir_insert_before(bb, pos, sh1);
  IrInst *sh2 = ir_inst_new(IR_ASHR);
  sh2->type = IRT_I64;
  sh2->result = ir_alloc_vreg(c->fn);
  sh2->nargs = 2;
  sh2->args[0] = op_vreg(sh1->result);
  sh2->args[1] = op_imm(64 - bits);
  ir_insert_before(bb, pos, sh2);
  return op_vreg(sh2->result);
}

static IrOperand m2r_resolve(const M2RCtx *c, IrOperand op) {
  while (op.kind == OP_VREG && op.vreg < c->fn->next_vreg && c->has_remap[op.vreg]) {
    op = c->remap_ops[op.vreg];
  }
  return op;
}

static void m2r_rename_dfs(M2RCtx *c, int bb_id) {
  IrBlock *bb = c->dom.bbarr[bb_id];
  IrOperand *saved = (IrOperand *)arena_alloc((size_t)c->nslots * sizeof(IrOperand));
  memcpy(saved, c->cur_val, (size_t)c->nslots * sizeof(IrOperand));

  for (int s = 0; s < c->nslots; ++s) {
    IrInst *phi = c->phi_grid[bb_id * c->nslots + s];
    if (phi) c->cur_val[s] = op_vreg(phi->result);
  }

  for (IrInst *in = bb->head; in;) {
    IrInst *nxt = in->next;
    for (int i = 0; i < in->nargs; ++i) {
      ir_inst_set_arg(in, i, m2r_resolve(c, ir_inst_arg(in, i)));
    }
    if (in->op == IR_LOAD && !in->mem_volatile && in->args[0].kind == OP_VREG) {
      int pv = in->args[0].vreg;
      int sidx = (pv < c->fn->next_vreg) ? c->vreg_to_slot[pv] : -1;
      if (sidx >= 0) {
        if (in->result >= c->fn->next_vreg) { /* safety */ }
        c->has_remap[in->result] = true;
        c->remap_ops[in->result] = c->cur_val[sidx];
        ir_remove_inst(bb, in);
        in = nxt;
        continue;
      }
    } else if (in->op == IR_STORE && !in->mem_volatile && in->args[1].kind == OP_VREG) {
      int pv = in->args[1].vreg;
      int sidx = (pv < c->fn->next_vreg) ? c->vreg_to_slot[pv] : -1;
      if (sidx >= 0) {
        IrOperand coerced = m2r_coerce_stored(c, bb, in, sidx, m2r_resolve(c, in->args[0]));
        c->cur_val[sidx] = coerced;
        ir_remove_inst(bb, in);
        in = nxt;
        continue;
      }
    }
    in = nxt;
  }

  for (int i = 0; i < bb->nsuccs; ++i) {
    IrBlock *succ = bb->succs[i];
    for (int s = 0; s < c->nslots; ++s) {
      IrInst *phi = c->phi_grid[succ->id * c->nslots + s];
      if (phi) ir_phi_add(phi, c->cur_val[s], bb);
    }
  }

  for (int i = 0; i < c->dom.children[bb_id].len; ++i) {
    m2r_rename_dfs(c, (int)c->dom.children[bb_id].items[i]);
  }

  memcpy(c->cur_val, saved, (size_t)c->nslots * sizeof(IrOperand));
}

bool pass_mem2reg(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return false;
  int orig_nv = fn->next_vreg;

  bool *cand = (bool *)arena_alloc((size_t)orig_nv * sizeof(bool));
  int *width = (int *)arena_alloc((size_t)orig_nv * sizeof(int));
  bool *uns = (bool *)arena_alloc((size_t)orig_nv * sizeof(bool));
  bool *fp32 = (bool *)arena_alloc((size_t)orig_nv * sizeof(bool));

  for (IrInst *in = fn->blocks_head->head; in; in = in->next) {
    if (in->op == IR_ALLOCA && in->result >= 0 && in->alloc_slots == 1) {
      cand[in->result] = true;
    }
  }

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA) continue;
      if (in->op == IR_LOAD) {
        IrOperand p = ir_inst_arg(in, 0);
        if (p.kind == OP_VREG && p.vreg < orig_nv && cand[p.vreg]) {
          if (in->mem_volatile || (width[p.vreg] != 0 &&
                                   (width[p.vreg] != in->mem_width || fp32[p.vreg] != in->mem_float32 ||
                                    (in->mem_width < 8 && uns[p.vreg] != in->mem_unsigned)))) {
            cand[p.vreg] = false;
          } else {
            width[p.vreg] = in->mem_width;
            uns[p.vreg] = in->mem_unsigned;
            fp32[p.vreg] = in->mem_float32;
          }
          continue;
        }
      }
      if (in->op == IR_STORE) {
        IrOperand v = ir_inst_arg(in, 0), p = ir_inst_arg(in, 1);
        if (v.kind == OP_VREG && v.vreg < orig_nv) cand[v.vreg] = false;
        if (p.kind == OP_VREG && p.vreg < orig_nv && cand[p.vreg]) {
          if (in->mem_volatile ||
              (width[p.vreg] != 0 && (width[p.vreg] != in->mem_width || fp32[p.vreg] != in->mem_float32))) {
            cand[p.vreg] = false;
          } else if (width[p.vreg] == 0) {
            width[p.vreg] = in->mem_width;
            fp32[p.vreg] = in->mem_float32;
          }
          continue;
        }
      }
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg < orig_nv) cand[a.vreg] = false;
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && a.vreg < orig_nv) cand[a.vreg] = false;
        }
      }
    }
  }

  M2RCtx c;
  memset(&c, 0, sizeof(c));
  c.fn = fn;
  dom_build(fn, &c.dom);
  int nb = c.dom.nblocks;

  c.vreg_to_slot = (int *)arena_alloc((size_t)(orig_nv + 4096) * sizeof(int));
  for (int i = 0; i < orig_nv + 4096; ++i) c.vreg_to_slot[i] = -1;
  c.slot_vregs = (int *)arena_alloc((size_t)(orig_nv + 1) * sizeof(int));
  c.slot_width = (int *)arena_alloc((size_t)(orig_nv + 1) * sizeof(int));
  c.slot_unsigned = (bool *)arena_alloc((size_t)(orig_nv + 1) * sizeof(bool));
  c.slot_fp32 = (bool *)arena_alloc((size_t)(orig_nv + 1) * sizeof(bool));

  for (int v = 0; v < orig_nv; ++v) {
    if (!cand[v]) continue;
    int s = c.nslots++;
    c.slot_vregs[s] = v;
    c.vreg_to_slot[v] = s;
    c.slot_width[s] = width[v] > 0 ? width[v] : 8;
    c.slot_unsigned[s] = uns[v];
    c.slot_fp32[s] = fp32[v];
  }
  if (c.nslots == 0) return false;

  c.phi_grid = (IrInst **)arena_alloc((size_t)(nb * c.nslots + 1) * sizeof(IrInst *));

  /* Pruned SSA: compute per-slot live-in blocks + iterated dominance frontier */
  for (int s = 0; s < c.nslots; ++s) {
    int av = c.slot_vregs[s];
    bool *use_b = (bool *)arena_alloc((size_t)nb * sizeof(bool));
    bool *def_b = (bool *)arena_alloc((size_t)nb * sizeof(bool));
    bool *live_in = (bool *)arena_alloc((size_t)nb * sizeof(bool));

    for (int ri = 0; ri < c.dom.nrpo; ++ri) {
      IrBlock *bb = c.dom.rpo[ri];
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_LOAD && in->args[0].kind == OP_VREG && in->args[0].vreg == av) {
          if (!def_b[bb->id]) use_b[bb->id] = true;
        } else if (in->op == IR_STORE && in->args[1].kind == OP_VREG && in->args[1].vreg == av) {
          def_b[bb->id] = true;
        }
      }
    }

    int *lq = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
    int lqh = 0, lqt = 0;
    for (int b = 0; b < nb; ++b) {
      if (use_b[b]) {
        live_in[b] = true;
        lq[lqt++] = b;
      }
    }
    while (lqh < lqt) {
      int bid = lq[lqh++];
      IrBlock *bb = c.dom.bbarr[bid];
      for (int p = 0; p < bb->npreds; ++p) {
        int pid = bb->preds[p]->id;
        if (c.dom.rpo_num[pid] >= 0 && !def_b[pid] && !live_in[pid]) {
          live_in[pid] = true;
          lq[lqt++] = pid;
        }
      }
    }

    bool *has_phi = (bool *)arena_alloc((size_t)nb * sizeof(bool));
    bool *in_work = (bool *)arena_alloc((size_t)nb * sizeof(bool));
    int *wq = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
    int wqh = 0, wqt = 0;
    for (int b = 0; b < nb; ++b) {
      if (def_b[b] && c.dom.rpo_num[b] >= 0) {
        in_work[b] = true;
        wq[wqt++] = b;
      }
    }
    while (wqh < wqt) {
      int x = wq[wqh++];
      uint64_t *df = c.dom.df_bv + (size_t)x * (size_t)c.dom.words;
      for (int y = 0; y < nb; ++y) {
        if (!(df[y >> 6] & (1ULL << (y & 63)))) continue;
        if (!has_phi[y] && live_in[y]) {
          has_phi[y] = true;
          IrInst *phi = ir_inst_new(IR_PHI);
          phi->type = IRT_I64;
          phi->result = ir_alloc_vreg(fn);
          ir_insert_before(c.dom.bbarr[y], c.dom.bbarr[y]->head, phi);
          c.phi_grid[y * c.nslots + s] = phi;
          if (!in_work[y]) {
            in_work[y] = true;
            wq[wqt++] = y;
          }
        }
      }
    }
  }

  int max_v = fn->next_vreg + (orig_nv * 4) + 256;
  c.remap_ops = (IrOperand *)arena_alloc((size_t)max_v * sizeof(IrOperand));
  c.has_remap = (bool *)arena_alloc((size_t)max_v * sizeof(bool));
  if (max_v > orig_nv + 4096) {
    int *nv2s = (int *)arena_alloc((size_t)max_v * sizeof(int));
    for (int i = 0; i < max_v; ++i) nv2s[i] = (i < orig_nv) ? c.vreg_to_slot[i] : -1;
    c.vreg_to_slot = nv2s;
  }

  c.cur_val = (IrOperand *)arena_alloc((size_t)c.nslots * sizeof(IrOperand));
  for (int s = 0; s < c.nslots; ++s) c.cur_val[s] = op_imm(0);

  m2r_rename_dfs(&c, fn->blocks_head->id);

  /* Finalize remaps across all instructions and remove promoted allocas */
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in;) {
      IrInst *nxt = in->next;
      if (in->op == IR_ALLOCA && in->result >= 0 && in->result < orig_nv && cand[in->result]) {
        ir_remove_inst(bb, in);
        in = nxt;
        continue;
      }
      for (int i = 0; i < in->nargs; ++i) {
        ir_inst_set_arg(in, i, m2r_resolve(&c, ir_inst_arg(in, i)));
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          in->phi_in[i].val = m2r_resolve(&c, in->phi_in[i].val);
        }
      }
      in = nxt;
    }
  }
  return true;
}

/* =========================================================================
 * 4. ConstFoldDCE, SCCP, MemOpt, GVN & IfConvert
 * ========================================================================= */
bool opt_is_side_effecting(IrOp op) {
  return op == IR_VASTART || op == IR_DYNALLOCA || op == IR_STORE || op == IR_VSTORE128 ||
         op == IR_CALL || op == IR_BR || op == IR_CONDBR || op == IR_SWITCH || op == IR_RET;
}

IrOperand opt_try_fold_inst(const IrInst *in) {
  if (in->op == IR_COPY) return ir_inst_arg(in, 0);

  if (in->op == IR_PHI && in->nphi > 0) {
    IrOperand first = op_none();
    for (int i = 0; i < in->nphi; ++i) {
      IrOperand v = in->phi_in[i].val;
      if (v.kind == OP_VREG && v.vreg == in->result) continue;
      if (first.kind == OP_NONE) first = v;
      else if (!op_same(first, v)) return op_none();
    }
    return first;
  }

  if (in->op == IR_SELECT && in->nargs == 3) {
    IrOperand c = ir_inst_arg(in, 0), t = ir_inst_arg(in, 1), f = ir_inst_arg(in, 2);
    if (c.kind == OP_IMM) return c.imm != 0 ? t : f;
    if (op_same(t, f)) return t;
    return op_none();
  }

  if (in->nargs == 1) {
    IrOperand a = ir_inst_arg(in, 0);
    if (a.kind == OP_IMM) {
      switch (in->op) {
        case IR_NEG: return op_imm((int64_t)(-(uint64_t)a.imm));
        case IR_NOT: return op_imm(~a.imm);
        case IR_LNOT: return op_imm(a.imm == 0 ? 1 : 0);
        case IR_FNEG: {
          double d = 0.0;
          memcpy(&d, &a.imm, 8);
          d = -d;
          return op_fimm(d);
        }
        case IR_SITOFP: {
          double d = in->fp32 ? (double)(float)a.imm : (double)a.imm;
          return op_fimm(d);
        }
        case IR_UITOFP: {
          double d = in->fp32 ? (double)(float)(uint64_t)a.imm : (double)(uint64_t)a.imm;
          return op_fimm(d);
        }
        case IR_FPTOSI: {
          double d = 0.0;
          memcpy(&d, &a.imm, 8);
          return op_imm((int64_t)d);
        }
        case IR_F32ROUND: {
          double d = 0.0;
          memcpy(&d, &a.imm, 8);
          d = (double)(float)d;
          return op_fimm(d);
        }
        default: break;
      }
    }
    return op_none();
  }

  if (in->nargs == 2) {
    IrOperand a = ir_inst_arg(in, 0), b = ir_inst_arg(in, 1);
    if (a.kind == OP_IMM && b.kind == OP_IMM) {
      int64_t x = a.imm, y = b.imm;
      switch (in->op) {
        case IR_ADD: return op_imm((int64_t)((uint64_t)x + (uint64_t)y));
        case IR_SUB: return op_imm((int64_t)((uint64_t)x - (uint64_t)y));
        case IR_MUL: return op_imm((int64_t)((uint64_t)x * (uint64_t)y));
        case IR_SDIV:
          if (y == 0 || (x == INT64_MIN && y == -1)) return op_none();
          return op_imm(x / y);
        case IR_SREM:
          if (y == 0 || (x == INT64_MIN && y == -1)) return op_none();
          return op_imm(x % y);
        case IR_UDIV:
          if (y == 0) return op_none();
          return op_imm((int64_t)((uint64_t)x / (uint64_t)y));
        case IR_UREM:
          if (y == 0) return op_none();
          return op_imm((int64_t)((uint64_t)x % (uint64_t)y));
        case IR_AND: return op_imm(x & y);
        case IR_OR: return op_imm(x | y);
        case IR_XOR: return op_imm(x ^ y);
        case IR_SHL: return op_imm((int64_t)((uint64_t)x << (y & 63)));
        case IR_ASHR: return op_imm(x >> (y & 63));
        case IR_LSHR: return op_imm((int64_t)((uint64_t)x >> (y & 63)));
        case IR_ICMP: {
          bool r = false;
          switch (in->pred) {
            case ICMP_EQ: r = (x == y); break;
            case ICMP_NE: r = (x != y); break;
            case ICMP_LT: r = (x < y); break;
            case ICMP_LE: r = (x <= y); break;
            case ICMP_GT: r = (x > y); break;
            case ICMP_GE: r = (x >= y); break;
            case ICMP_ULT: r = ((uint64_t)x < (uint64_t)y); break;
            case ICMP_ULE: r = ((uint64_t)x <= (uint64_t)y); break;
            case ICMP_UGT: r = ((uint64_t)x > (uint64_t)y); break;
            case ICMP_UGE: r = ((uint64_t)x >= (uint64_t)y); break;
          }
          return op_imm(r ? 1 : 0);
        }
        case IR_FADD:
        case IR_FSUB:
        case IR_FMUL:
        case IR_FDIV:
        case IR_FCMP: {
          double dx = 0.0, dy = 0.0;
          memcpy(&dx, &x, 8);
          memcpy(&dy, &y, 8);
          if (in->op == IR_FCMP) {
            bool r = false;
            switch (in->pred) {
              case ICMP_EQ: r = (dx == dy); break;
              case ICMP_NE: r = (dx != dy); break;
              case ICMP_LT: case ICMP_ULT: r = (dx < dy); break;
              case ICMP_LE: case ICMP_ULE: r = (dx <= dy); break;
              case ICMP_GT: case ICMP_UGT: r = (dx > dy); break;
              case ICMP_GE: case ICMP_UGE: r = (dx >= dy); break;
            }
            return op_imm(r ? 1 : 0);
          }
          double dr = (in->op == IR_FADD) ? (dx + dy)
                      : (in->op == IR_FSUB) ? (dx - dy)
                      : (in->op == IR_FMUL) ? (dx * dy)
                                            : (dx / dy);
          if (in->fp32) dr = (double)(float)dr;
          return op_fimm(dr);
        }
        default: break;
      }
    }

    /* Algebraic identities */
    if (in->op == IR_ADD) {
      if (b.kind == OP_IMM && b.imm == 0) return a;
      if (a.kind == OP_IMM && a.imm == 0) return b;
    } else if (in->op == IR_SUB) {
      if (b.kind == OP_IMM && b.imm == 0) return a;
      if (op_same(a, b)) return op_imm(0);
    } else if (in->op == IR_MUL) {
      if ((b.kind == OP_IMM && b.imm == 0) || (a.kind == OP_IMM && a.imm == 0)) return op_imm(0);
      if (b.kind == OP_IMM && b.imm == 1) return a;
      if (a.kind == OP_IMM && a.imm == 1) return b;
    } else if (in->op == IR_SDIV || in->op == IR_UDIV) {
      if (b.kind == OP_IMM && b.imm == 1) return a;
    } else if (in->op == IR_SREM || in->op == IR_UREM) {
      if (b.kind == OP_IMM && b.imm == 1) return op_imm(0);
    } else if (in->op == IR_AND) {
      if ((b.kind == OP_IMM && b.imm == 0) || (a.kind == OP_IMM && a.imm == 0)) return op_imm(0);
      if (b.kind == OP_IMM && b.imm == -1) return a;
      if (a.kind == OP_IMM && a.imm == -1) return b;
      if (op_same(a, b)) return a;
    } else if (in->op == IR_OR) {
      if (b.kind == OP_IMM && b.imm == 0) return a;
      if (a.kind == OP_IMM && a.imm == 0) return b;
      if (op_same(a, b)) return a;
    } else if (in->op == IR_XOR) {
      if (b.kind == OP_IMM && b.imm == 0) return a;
      if (a.kind == OP_IMM && a.imm == 0) return b;
      if (op_same(a, b)) return op_imm(0);
    } else if (in->op == IR_SHL || in->op == IR_ASHR || in->op == IR_LSHR) {
      if (b.kind == OP_IMM && (b.imm & 63) == 0) return a;
    } else if (in->op == IR_GEP) {
      if (b.kind == OP_IMM && b.imm == 0) return a;
    } else if (in->op == IR_ICMP && op_same(a, b)) {
      if (in->pred == ICMP_EQ || in->pred == ICMP_LE || in->pred == ICMP_GE ||
          in->pred == ICMP_ULE || in->pred == ICMP_UGE)
        return op_imm(1);
      return op_imm(0);
    }
  }
  return op_none();
}

static IrCmpPred invert_icmp_pred(IrCmpPred p) {
  switch (p) {
    case ICMP_EQ: return ICMP_NE;
    case ICMP_NE: return ICMP_EQ;
    case ICMP_LT: return ICMP_GE;
    case ICMP_LE: return ICMP_GT;
    case ICMP_GT: return ICMP_LE;
    case ICMP_GE: return ICMP_LT;
    case ICMP_ULT: return ICMP_UGE;
    case ICMP_ULE: return ICMP_UGT;
    case ICMP_UGT: return ICMP_ULE;
    case ICMP_UGE: return ICMP_ULT;
  }
  return ICMP_NE;
}

static IrCmpPred swap_icmp_pred(IrCmpPred p) {
  switch (p) {
    case ICMP_EQ: return ICMP_EQ;
    case ICMP_NE: return ICMP_NE;
    case ICMP_LT: return ICMP_GT;
    case ICMP_LE: return ICMP_GE;
    case ICMP_GT: return ICMP_LT;
    case ICMP_GE: return ICMP_LE;
    case ICMP_ULT: return ICMP_UGT;
    case ICMP_ULE: return ICMP_UGE;
    case ICMP_UGT: return ICMP_ULT;
    case ICMP_UGE: return ICMP_ULE;
  }
  return p;
}

static bool is_bool_01_def(const IrInst *d) {
  if (!d) return false;
  if (d->op == IR_ICMP || d->op == IR_FCMP || d->op == IR_LNOT) return true;
  if (d->op == IR_AND && d->args[1].kind == OP_IMM && (d->args[1].imm == 1)) return true;
  if (d->op == IR_SELECT && d->args[1].kind == OP_IMM && d->args[2].kind == OP_IMM &&
      (d->args[1].imm == 0 || d->args[1].imm == 1) && (d->args[2].imm == 0 || d->args[2].imm == 1))
    return true;
  return false;
}

static int imm_ubits(int64_t x) {
  if (x < 0) return 64;
  uint64_t u = (uint64_t)x;
  int b = 0;
  while (u != 0) {
    u >>= 1;
    b++;
  }
  return b;
}

static int imm_sbits(int64_t x) {
  int ub = (x < 0) ? imm_ubits((int64_t)(~(uint64_t)x)) : imm_ubits(x);
  return ub >= 63 ? 64 : (ub + 1);
}

static int op_ubits_of(IrOperand op, int nv, const uint8_t *ubits) {
  if (op.kind == OP_IMM) return imm_ubits(op.imm);
  if (op.kind == OP_VREG && op.vreg >= 0 && op.vreg < nv) return (int)ubits[op.vreg];
  return 64;
}

static int op_sbits_of(IrOperand op, int nv, const uint8_t *sbits) {
  if (op.kind == OP_IMM) return imm_sbits(op.imm);
  if (op.kind == OP_VREG && op.vreg >= 0 && op.vreg < nv) return (int)sbits[op.vreg];
  return 64;
}

static int widen_bits_step(int b) {
  if (b <= 1) return 1;
  if (b <= 8) return 8;
  if (b <= 16) return 16;
  if (b <= 32) return 32;
  return 64;
}

static int widen_ubits_step(int b) {
  if (b <= 0) return 0;
  if (b <= 1) return 1;
  if (b <= 8) return 8;
  if (b <= 16) return 16;
  if (b <= 32) return 32;
  return 64;
}

static void compute_known_bits(const IrFunc *fn, int nv, const int *ndefs, IrInst *const *def_inst,
                               uint8_t *sbits, uint8_t *ubits) {
  (void)def_inst;
  for (int v = 0; v <= nv; ++v) {
    sbits[v] = 64;
    ubits[v] = 64;
  }
  int gp_i = 0, fp_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    bool in_reg = !p->on_stack && (p->is_float ? (fp_i++ < 8) : (gp_i++ < 6));
    if (in_reg && !p->is_float && p->ext_width > 0 && p->vreg >= 0 && p->vreg < nv &&
        ndefs[p->vreg] == 0) {
      int b = p->ext_width * 8;
      if (p->ext_unsigned) {
        ubits[p->vreg] = (uint8_t)b;
        sbits[p->vreg] = (uint8_t)(b + 1);
      } else {
        sbits[p->vreg] = (uint8_t)b;
      }
    }
  }

  /* Optimistic greatest-fixpoint initialization on all single-def SSA nodes (`ndefs[v] == 1`),
   * widened to `{0/1, 8, 16, 32, 64}` on Phi updates so multi-Phi loops converge in <= 5 passes. */
  for (int v = 0; v < nv; ++v) {
    if (ndefs[v] == 1) {
      sbits[v] = 1;
      ubits[v] = 0;
    }
  }

  bool changed = true;
  int iter_cnt = 0;
  while (changed) {
    changed = false;
    iter_cnt++;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        int v = in->result;
        if (v < 0 || v >= nv || ndefs[v] != 1) continue;
        int sb = 64, ub = 64;
        switch (in->op) {
          case IR_COPY:
            sb = op_sbits_of(in->args[0], nv, sbits);
            ub = op_ubits_of(in->args[0], nv, ubits);
            break;
          case IR_LOAD:
            if (!in->mem_volatile && !in->mem_float32 && in->mem_width < 8) {
              int b = in->mem_width * 8;
              if (in->mem_unsigned) { ub = b; sb = b + 1; }
              else sb = b;
            }
            break;
          case IR_ICMP:
          case IR_FCMP:
          case IR_LNOT:
            ub = 1;
            sb = 2;
            break;
          case IR_CALL:
            if (!in->ret_float) {
              switch (in->ret_ext) {
                case 1: sb = 8; break;
                case 2: ub = 8; sb = 9; break;
                case 3: sb = 16; break;
                case 4: ub = 16; sb = 17; break;
                case 5: sb = 32; break;
                case 6: ub = 32; sb = 33; break;
                default: break;
              }
            }
            break;
          case IR_ASHR:
            if (in->args[1].kind == OP_IMM) {
              int s = (int)(in->args[1].imm & 63);
              if (s > 0) sb = 64 - s;
              int u0 = op_ubits_of(in->args[0], nv, ubits);
              if (u0 < 64) {
                ub = (u0 > s) ? (u0 - s) : 0;
                if (ub + 1 < sb) sb = ub + 1;
              }
              int s0 = op_sbits_of(in->args[0], nv, sbits);
              if (s0 < 64) {
                int ns = (s0 > s) ? (s0 - s) : 1;
                if (ns < sb) sb = ns;
              }
            }
            break;
          case IR_LSHR:
            if (in->args[1].kind == OP_IMM) {
              int s = (int)(in->args[1].imm & 63);
              if (s > 0) {
                ub = 64 - s;
                sb = (ub + 1 < 64) ? (ub + 1) : 64;
              }
              int u0 = op_ubits_of(in->args[0], nv, ubits);
              if (u0 < 64) {
                int nu = (u0 > s) ? (u0 - s) : 0;
                if (nu < ub) ub = nu;
                if (ub + 1 < sb) sb = ub + 1;
              }
            }
            break;
          case IR_SHL:
            if (in->args[1].kind == OP_IMM) {
              int s = (int)(in->args[1].imm & 63);
              int u0 = op_ubits_of(in->args[0], nv, ubits);
              if (u0 + s < 64) ub = u0 + s;
              int s0 = op_sbits_of(in->args[0], nv, sbits);
              if (s0 + s <= 64) sb = s0 + s;
              if (ub < 64 && ub + 1 < sb) sb = ub + 1;
            }
            break;
          case IR_AND: {
            int u0 = op_ubits_of(in->args[0], nv, ubits), u1 = op_ubits_of(in->args[1], nv, ubits);
            ub = u0 < u1 ? u0 : u1;
            int s0 = op_sbits_of(in->args[0], nv, sbits), s1 = op_sbits_of(in->args[1], nv, sbits);
            sb = s0 > s1 ? s0 : s1;
            if (ub < 64 && ub + 1 < sb) sb = ub + 1;
            break;
          }
          case IR_OR:
          case IR_XOR: {
            int u0 = op_ubits_of(in->args[0], nv, ubits), u1 = op_ubits_of(in->args[1], nv, ubits);
            ub = u0 > u1 ? u0 : u1;
            int s0 = op_sbits_of(in->args[0], nv, sbits), s1 = op_sbits_of(in->args[1], nv, sbits);
            sb = s0 > s1 ? s0 : s1;
            if (ub < 64 && ub + 1 < sb) sb = ub + 1;
            break;
          }
          case IR_NOT:
            sb = op_sbits_of(in->args[0], nv, sbits);
            break;
          case IR_SELECT: {
            int u1 = op_ubits_of(in->args[1], nv, ubits), u2 = op_ubits_of(in->args[2], nv, ubits);
            ub = u1 > u2 ? u1 : u2;
            int s1 = op_sbits_of(in->args[1], nv, sbits), s2 = op_sbits_of(in->args[2], nv, sbits);
            sb = s1 > s2 ? s1 : s2;
            break;
          }
          case IR_ADD:
          case IR_SUB: {
            int s0 = op_sbits_of(in->args[0], nv, sbits), s1 = op_sbits_of(in->args[1], nv, sbits);
            int ms = s0 > s1 ? s0 : s1;
            if (ms < 64) sb = ms + 1;
            if (in->op == IR_ADD) {
              int u0 = op_ubits_of(in->args[0], nv, ubits), u1 = op_ubits_of(in->args[1], nv, ubits);
              int mu = u0 > u1 ? u0 : u1;
              if (mu < 63) {
                ub = mu + 1;
                if (ub + 1 < sb) sb = ub + 1;
              }
            }
            break;
          }
          case IR_NEG: {
            int s0 = op_sbits_of(in->args[0], nv, sbits);
            if (s0 < 64) sb = s0 + 1;
            break;
          }
          case IR_MUL: {
            int s0 = op_sbits_of(in->args[0], nv, sbits), s1 = op_sbits_of(in->args[1], nv, sbits);
            if (s0 + s1 <= 64) sb = s0 + s1;
            int u0 = op_ubits_of(in->args[0], nv, ubits), u1 = op_ubits_of(in->args[1], nv, ubits);
            if (u0 + u1 < 64) {
              ub = u0 + u1;
              if (ub + 1 < sb) sb = ub + 1;
            }
            break;
          }
          case IR_UREM: {
            int u0 = op_ubits_of(in->args[0], nv, ubits), u1 = op_ubits_of(in->args[1], nv, ubits);
            ub = u0 < u1 ? u0 : u1;
            if (ub < 64) sb = ub + 1;
            break;
          }
          case IR_UDIV:
            ub = op_ubits_of(in->args[0], nv, ubits);
            if (ub < 64) sb = ub + 1;
            break;
          case IR_SREM: {
            sb = op_sbits_of(in->args[0], nv, sbits);
            if (in->args[1].kind == OP_IMM && in->args[1].imm != 0 && in->args[1].imm != INT64_MIN) {
              int64_t d = in->args[1].imm < 0 ? -in->args[1].imm : in->args[1].imm;
              int ds = (d == 1) ? 1 : imm_sbits(d - 1);
              if (ds < sb) sb = ds;
            }
            break;
          }
          case IR_SDIV: {
            int s0 = op_sbits_of(in->args[0], nv, sbits);
            if (in->args[1].kind == OP_IMM && in->args[1].imm != 0 && in->args[1].imm != -1) sb = s0;
            else if (s0 < 64) sb = s0 + 1;
            break;
          }
          case IR_PHI:
            if (in->nphi > 0) {
              int mu = 0, ms = 1;
              for (int k = 0; k < in->nphi; ++k) {
                IrOperand pv = in->phi_in[k].val;
                int pu = op_ubits_of(pv, nv, ubits);
                int ps = op_sbits_of(pv, nv, sbits);
                if (pu > mu) mu = pu;
                if (ps > ms) ms = ps;
              }
              if (iter_cnt >= 2) {
                if (ms > (int)sbits[v]) ms = widen_bits_step(ms);
                if (mu > (int)ubits[v]) mu = widen_ubits_step(mu);
              }
              if (iter_cnt > 6) {
                if (ms > (int)sbits[v]) ms = 64;
                if (mu > (int)ubits[v]) mu = 64;
              }
              ub = mu;
              sb = ms;
            }
            break;
          default:
            break;
        }
        if (sb > (int)sbits[v]) {
          sbits[v] = (uint8_t)sb;
          changed = true;
        }
        if (ub > (int)ubits[v]) {
          ubits[v] = (uint8_t)ub;
          changed = true;
        }
      }
    }
  }
}

/* Backward greatest-fixpoint demanded-bits analysis: marks single-def SSA vregs whose upper 32
 * bits (`[32..63]`) are never observed along any execution path in `fn`. */
static void compute_only_low32(const IrFunc *fn, int nv, const int *ndefs, bool *only_low32) {
  for (int v = 0; v <= nv; ++v) {
    only_low32[v] = (v < nv && ndefs[v] == 1);
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->tail; in; in = in->prev) {
        bool res_low32 = (in->result >= 0 && in->result < nv && only_low32[in->result]);
#define NEED64(opnd)                                                                  \
  do {                                                                                \
    IrOperand _o = (opnd);                                                            \
    if (_o.kind == OP_VREG && _o.vreg >= 0 && _o.vreg < nv && only_low32[_o.vreg]) {  \
      only_low32[_o.vreg] = false;                                                    \
      changed = true;                                                                 \
    }                                                                                 \
  } while (0)

        switch (in->op) {
          case IR_STORE:
            NEED64(in->args[1]);
            if (in->mem_volatile || in->mem_float32 || in->mem_width > 4) NEED64(in->args[0]);
            break;
          case IR_VBCAST32:
            /* Broadcasts only the low 32 bits of args[0] */
            break;
          case IR_AND:
            if (in->args[1].kind == OP_IMM && in->args[1].imm >= 0 &&
                in->args[1].imm <= 0xffffffffLL) {
              /* Mask clears bits [32..63], so args[0] only needs low 32 bits */
            } else if (!res_low32) {
              NEED64(in->args[0]);
              NEED64(in->args[1]);
            }
            break;
          case IR_SHL:
            if (in->args[1].kind == OP_IMM && (in->args[1].imm & 63) >= 32) {
              /* Shift >= 32 discards upper 32 bits of args[0] */
            } else if (in->args[1].kind == OP_IMM && res_low32) {
              /* Low 32 bits of `x << k` only depend on low 32 bits of `x` */
            } else {
              NEED64(in->args[0]);
              NEED64(in->args[1]);
            }
            break;
          case IR_ADD:
          case IR_SUB:
          case IR_MUL:
          case IR_OR:
          case IR_XOR:
            if (!res_low32) {
              NEED64(in->args[0]);
              NEED64(in->args[1]);
            }
            break;
          case IR_NEG:
          case IR_NOT:
          case IR_COPY:
            if (!res_low32) NEED64(in->args[0]);
            break;
          case IR_SELECT:
            NEED64(in->args[0]);
            if (!res_low32) {
              NEED64(in->args[1]);
              NEED64(in->args[2]);
            }
            break;
          case IR_PHI:
            if (!res_low32) {
              for (int k = 0; k < in->nphi; ++k) NEED64(in->phi_in[k].val);
            }
            break;
          default:
            if (in->call_args) {
              for (int i = 0; i < in->nargs; ++i) NEED64(in->call_args[i]);
            } else {
              for (int i = 0; i < in->nargs; ++i) NEED64(in->args[i]);
            }
            break;
        }
#undef NEED64
      }
    }
  }
}

/* Strip an outer narrow extension (`ashr/lshr(shl(u, k), k)` or `and(u, mask)`) when only the low
 * `req_bits` of `op` are demanded by the consumer. */
static IrOperand strip_low_bits_ext(IrOperand op, int req_bits, int nv, const int *ndefs,
                                    IrInst *const *def_inst) {
  if (req_bits <= 0 || req_bits >= 64 || op.kind != OP_VREG || op.vreg < 0 || op.vreg >= nv ||
      ndefs[op.vreg] != 1)
    return op;
  const IrInst *d = def_inst[op.vreg];
  if (!d) return op;
  if ((d->op == IR_ASHR || d->op == IR_LSHR) && d->args[1].kind == OP_IMM &&
      d->args[0].kind == OP_VREG && d->args[0].vreg >= 0 && d->args[0].vreg < nv &&
      ndefs[d->args[0].vreg] == 1) {
    int k = (int)(d->args[1].imm & 63);
    const IrInst *sh = def_inst[d->args[0].vreg];
    if (sh && sh->op == IR_SHL && sh->args[1].kind == OP_IMM &&
        (int)(sh->args[1].imm & 63) == k && (64 - k) >= req_bits) {
      return sh->args[0];
    }
  }
  if (d->op == IR_AND && d->args[1].kind == OP_IMM) {
    uint64_t req_mask = (1ULL << req_bits) - 1ULL;
    if (((uint64_t)d->args[1].imm & req_mask) == req_mask) return d->args[0];
  }
  return op;
}

/* Exact non-overflow check for bounded 32-bit counting loop induction variables:
 * `%i = phi [init_imm, pre], [sext32(add(%i, step_imm)), latch]` where `latch`'s back-edge
 * condition mathematically bounds `%i + step_imm` within `[INT32_MIN, INT32_MAX]`. */
static bool is_bounded_i32_iv_sext(const IrInst *sext_in, const IrInst *add_in, int nv,
                                   const int *ndefs, IrInst *const *def_inst,
                                   const uint8_t *sbits) {
  if (!sext_in || !add_in || add_in->op != IR_ADD || add_in->args[1].kind != OP_IMM) return false;
  if (add_in->args[0].kind != OP_VREG) return false;
  int phi_v = add_in->args[0].vreg;
  if (phi_v < 0 || phi_v >= nv || ndefs[phi_v] != 1) return false;
  const IrInst *phi = def_inst[phi_v];
  if (!phi || phi->op != IR_PHI || phi->nphi != 2) return false;
  IrBlock *hdr = phi->parent;
  IrBlock *latch = sext_in->parent;
  if (!hdr || !latch || hdr->npreds != 2 || add_in->parent != latch) return false;

  IrOperand init_op = op_none();
  bool found_latch = false;
  for (int k = 0; k < 2; ++k) {
    if (phi->phi_in[k].block == latch && phi->phi_in[k].val.kind == OP_VREG &&
        phi->phi_in[k].val.vreg == sext_in->result) {
      found_latch = true;
    } else if (phi->phi_in[k].block != latch) {
      init_op = phi->phi_in[k].val;
    }
  }
  if (!found_latch || init_op.kind != OP_IMM) return false;
  int64_t init = init_op.imm;
  int64_t step = add_in->args[1].imm;
  if (init < -2147483648LL || init > 2147483647LL || step == 0) return false;

  const IrInst *term = latch->tail;
  if (!term || term->op != IR_CONDBR || term->args[0].kind != OP_VREG) return false;
  int cv = term->args[0].vreg;
  if (cv < 0 || cv >= nv || ndefs[cv] != 1) return false;
  const IrInst *cmp = def_inst[cv];
  if (!cmp || cmp->op != IR_ICMP || cmp->parent != latch) return false;

  IrCmpPred pred = cmp->pred;
  if (term->target_true == hdr && term->target_false != hdr) {
    /* pred holds on back-edge */
  } else if (term->target_false == hdr && term->target_true != hdr) {
    pred = invert_icmp_pred(pred);
  } else {
    return false;
  }

  IrOperand lhs = cmp->args[0], rhs = cmp->args[1];
  if (rhs.kind == OP_VREG && rhs.vreg == sext_in->result) {
    IrOperand tmp = lhs;
    lhs = rhs;
    rhs = tmp;
    pred = swap_icmp_pred(pred);
  }
  if (lhs.kind != OP_VREG || lhs.vreg != sext_in->result) return false;

  if (step > 0 && step <= 1073741823LL) {
    if (init > 2147483647LL - step) return false;
    if (pred == ICMP_LT) {
      if (step == 1 && op_sbits_of(rhs, nv, sbits) <= 32) return true;
      if (rhs.kind == OP_IMM && rhs.imm <= 2147483647LL - step + 1) return true;
    } else if (pred == ICMP_LE) {
      if (rhs.kind == OP_IMM && rhs.imm <= 2147483647LL - step) return true;
    } else if (pred == ICMP_NE) {
      if (step == 1 && rhs.kind == OP_IMM && init < rhs.imm && rhs.imm <= 2147483647LL) return true;
    }
  } else if (step < 0 && step >= -1073741823LL) {
    if (init < -2147483648LL - step) return false;
    if (pred == ICMP_GT) {
      if (step == -1 && op_sbits_of(rhs, nv, sbits) <= 32) return true;
      if (rhs.kind == OP_IMM && rhs.imm >= -2147483648LL - step - 1) return true;
    } else if (pred == ICMP_GE) {
      if (rhs.kind == OP_IMM && rhs.imm >= -2147483648LL - step) return true;
    } else if (pred == ICMP_NE) {
      if (step == -1 && rhs.kind == OP_IMM && init > rhs.imm && rhs.imm >= -2147483648LL)
        return true;
    }
  }
  return false;
}

bool pass_const_fold_dce(IrFunc *fn) {
  if (!fn->blocks_head) return false;
  bool cfg_ready = false;
  bool any_changed = false;
  bool iter = true;
  bool need_bits = true;

  while (iter) {
    iter = false;
    int nv = fn->next_vreg;
    bool *has_rep = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
    IrOperand *reps = (IrOperand *)arena_alloc((size_t)(nv + 1) * sizeof(IrOperand));
    IrInst **def_inst = (IrInst **)arena_alloc((size_t)(nv + 1) * sizeof(IrInst *));
    int *ndefs = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
    int *pre_uses = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
    uint8_t *sbits = (uint8_t *)arena_alloc((size_t)(nv + 1) * sizeof(uint8_t));
    uint8_t *ubits = (uint8_t *)arena_alloc((size_t)(nv + 1) * sizeof(uint8_t));
    bool *only_low32 = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
    bool has_narrow_cand = false;
    bool has_low32_cand = false;

    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->result >= 0 && in->result < nv) {
          ndefs[in->result]++;
          def_inst[in->result] = in;
        }
        if ((in->op == IR_ASHR && in->args[1].kind == OP_IMM) ||
            (in->op == IR_AND && in->args[1].kind == OP_IMM && in->args[1].imm > 0)) {
          has_narrow_cand = true;
          if ((in->op == IR_ASHR && (in->args[1].imm & 63) == 32) ||
              (in->op == IR_AND && in->args[1].imm == 0xffffffffLL)) {
            has_low32_cand = true;
          }
        }
        if (in->call_args) {
          for (int i = 0; i < in->nargs; ++i) {
            IrOperand a = in->call_args[i];
            if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) pre_uses[a.vreg]++;
          }
        } else {
          for (int i = 0; i < in->nargs; ++i) {
            IrOperand a = in->args[i];
            if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) pre_uses[a.vreg]++;
          }
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) pre_uses[a.vreg]++;
          }
        }
      }
    }
    if (need_bits && has_narrow_cand) {
      compute_known_bits(fn, nv, ndefs, def_inst, sbits, ubits);
      if (has_low32_cand) compute_only_low32(fn, nv, ndefs, only_low32);
    } else {
      for (int v = 0; v <= nv; ++v) sbits[v] = ubits[v] = 64;
    }
    need_bits = false;

    bool used_known_bits = false;
    bool used_only_low32 = false;

    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) {
            a = reps[a.vreg];
            iter = true;
          }
          ir_inst_set_arg(in, i, a);
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) {
              a = reps[a.vreg];
              iter = true;
            }
            in->phi_in[i].val = a;
          }
        }

        /* Canonicalize `imm <op> vreg` on ICmp/commutatives so imm sits on RHS */
        if (in->op == IR_ICMP && in->args[0].kind == OP_IMM && in->args[1].kind == OP_VREG) {
          IrOperand t = in->args[0];
          in->args[0] = in->args[1];
          in->args[1] = t;
          in->pred = swap_icmp_pred(in->pred);
          iter = true;
        } else if ((in->op == IR_ADD || in->op == IR_MUL || in->op == IR_AND || in->op == IR_OR ||
                    in->op == IR_XOR) &&
                   in->args[0].kind == OP_IMM && in->args[1].kind == OP_VREG) {
          IrOperand t = in->args[0];
          in->args[0] = in->args[1];
          in->args[1] = t;
          iter = true;
        }

        /* Redundant narrow sign/zero-extension pruning & demanded-low-bits operand stripping.
         * Note: forward `sbits`/`ubits` pruning relies on clean upper bits while backward
         * `only_low32` pruning leaves dirty upper bits, so never fire both in the same sweep
         * without recomputing dataflow in the next iteration. */
        if (in->op == IR_ASHR && in->args[0].kind == OP_VREG && in->args[1].kind == OP_IMM) {
          int k = (int)(in->args[1].imm & 63);
          int sv = in->args[0].vreg;
          if ((k == 32 || k == 48 || k == 56) && sv >= 0 && sv < nv && ndefs[sv] == 1) {
            IrInst *sh = def_inst[sv];
            if (sh && sh->op == IR_SHL && sh->args[1].kind == OP_IMM &&
                (int)(sh->args[1].imm & 63) == k) {
              int bits = 64 - k;
              IrOperand src = sh->args[0];
              while (src.kind == OP_VREG && src.vreg < nv && has_rep[src.vreg]) src = reps[src.vreg];
              if (!used_only_low32 && op_sbits_of(src, nv, sbits) <= bits) {
                has_rep[in->result] = true;
                reps[in->result] = src;
                used_known_bits = true;
                iter = true;
                need_bits = true;
                continue;
              }
              if (!used_known_bits && k == 32 && in->result >= 0 && in->result < nv &&
                  only_low32[in->result]) {
                has_rep[in->result] = true;
                reps[in->result] = src;
                used_only_low32 = true;
                iter = true;
                need_bits = true;
                continue;
              }
              if (src.kind == OP_VREG && src.vreg >= 0 && src.vreg < nv && ndefs[src.vreg] == 1) {
                IrInst *alu = def_inst[src.vreg];
                if (!used_only_low32 && k == 32) {
                  if (!cfg_ready) {
                    ir_rebuild_cfg(fn);
                    cfg_ready = true;
                  }
                  if (is_bounded_i32_iv_sext(in, alu, nv, ndefs, def_inst, sbits)) {
                    has_rep[in->result] = true;
                    reps[in->result] = src;
                    used_known_bits = true;
                    iter = true;
                    need_bits = true;
                    continue;
                  }
                }
                if (alu && pre_uses[sv] == 1 && pre_uses[src.vreg] == 1 &&
                    (alu->op == IR_ADD || alu->op == IR_SUB || alu->op == IR_MUL ||
                     alu->op == IR_NEG)) {
                  for (int j = 0; j < alu->nargs; ++j) {
                    IrOperand nj = strip_low_bits_ext(alu->args[j], bits, nv, ndefs, def_inst);
                    if (!op_same(nj, alu->args[j])) {
                      alu->args[j] = nj;
                      iter = true;
                    }
                  }
                }
              }
            }
          }
        } else if (in->op == IR_AND && in->args[1].kind == OP_IMM && in->args[1].imm > 0) {
          int64_t m = in->args[1].imm;
          int mb = imm_ubits(m);
          if (!used_only_low32 && (m & (m + 1)) == 0 && op_ubits_of(in->args[0], nv, ubits) <= mb) {
            has_rep[in->result] = true;
            reps[in->result] = in->args[0];
            used_known_bits = true;
            iter = true;
            need_bits = true;
            continue;
          }
          if (!used_known_bits && m == 0xffffffffLL && in->result >= 0 && in->result < nv &&
              only_low32[in->result]) {
            has_rep[in->result] = true;
            reps[in->result] = in->args[0];
            used_only_low32 = true;
            iter = true;
            need_bits = true;
            continue;
          }
          if (mb >= 1 && mb <= 32) {
            IrOperand ns = strip_low_bits_ext(in->args[0], mb, nv, ndefs, def_inst);
            if (!op_same(ns, in->args[0])) {
              in->args[0] = ns;
              iter = true;
            } else if (in->args[0].kind == OP_VREG && in->args[0].vreg >= 0 &&
                       in->args[0].vreg < nv && ndefs[in->args[0].vreg] == 1 &&
                       pre_uses[in->args[0].vreg] == 1) {
              IrInst *alu = def_inst[in->args[0].vreg];
              if (alu && (alu->op == IR_ADD || alu->op == IR_SUB || alu->op == IR_MUL ||
                          alu->op == IR_NEG)) {
                for (int j = 0; j < alu->nargs; ++j) {
                  IrOperand nj = strip_low_bits_ext(alu->args[j], mb, nv, ndefs, def_inst);
                  if (!op_same(nj, alu->args[j])) {
                    alu->args[j] = nj;
                    iter = true;
                  }
                }
              }
            }
          }
        } else if (in->op == IR_STORE && !in->mem_volatile && !in->mem_float32 &&
                   in->mem_width < 8) {
          IrOperand nv0 = strip_low_bits_ext(in->args[0], in->mem_width * 8, nv, ndefs, def_inst);
          if (!op_same(nv0, in->args[0])) {
            in->args[0] = nv0;
            iter = true;
          }
        }

        /* InstCombine: boolean comparison chains, chained ADD/GEP constants, CondBr(icmp x, 0) */
        if (in->op == IR_ICMP && in->args[0].kind == OP_VREG && in->args[1].kind == OP_IMM) {
          IrInst *d = (in->args[0].vreg < nv) ? def_inst[in->args[0].vreg] : NULL;
          int64_t c = in->args[1].imm;
          if (is_bool_01_def(d)) {
            if ((in->pred == ICMP_NE && c == 0) || (in->pred == ICMP_EQ && c == 1) ||
                ((in->pred == ICMP_GT || in->pred == ICMP_UGT) && c == 0)) {
              has_rep[in->result] = true;
              reps[in->result] = in->args[0];
              iter = true;
              continue;
            }
            if (((in->pred == ICMP_EQ && c == 0) || (in->pred == ICMP_NE && c == 1)) &&
                d->op == IR_ICMP) {
              in->pred = invert_icmp_pred(d->pred);
              in->args[0] = d->args[0];
              in->args[1] = d->args[1];
              iter = true;
            }
          }
        } else if (in->op == IR_ADD && in->args[0].kind == OP_VREG && in->args[1].kind == OP_IMM) {
          IrInst *d = (in->args[0].vreg < nv) ? def_inst[in->args[0].vreg] : NULL;
          if (d && d->op == IR_ADD && d->args[1].kind == OP_IMM) {
            in->args[0] = d->args[0];
            in->args[1] = op_imm((int64_t)((uint64_t)d->args[1].imm + (uint64_t)in->args[1].imm));
            iter = true;
          }
        } else if (in->op == IR_GEP && in->args[0].kind == OP_VREG && in->args[1].kind == OP_IMM) {
          IrInst *d = (in->args[0].vreg < nv) ? def_inst[in->args[0].vreg] : NULL;
          if (d && d->op == IR_GEP && d->args[1].kind == OP_IMM) {
            int64_t off = d->args[1].imm * d->gep_stride + in->args[1].imm * in->gep_stride;
            in->args[0] = d->args[0];
            in->args[1] = op_imm(off);
            in->gep_stride = 1;
            iter = true;
          }
        } else if (in->op == IR_CONDBR && in->args[0].kind == OP_VREG) {
          IrInst *d = (in->args[0].vreg < nv) ? def_inst[in->args[0].vreg] : NULL;
          if (d && d->op == IR_ICMP && d->args[1].kind == OP_IMM && d->args[1].imm == 0) {
            if (d->pred == ICMP_NE) {
              in->args[0] = d->args[0];
              iter = true;
            } else if (d->pred == ICMP_EQ) {
              in->args[0] = d->args[0];
              IrBlock *tmp = in->target_true;
              in->target_true = in->target_false;
              in->target_false = tmp;
              iter = true;
            }
          }
        }

        if (in->result >= 0) {
          IrOperand folded = opt_try_fold_inst(in);
          if (folded.kind != OP_NONE) {
            has_rep[in->result] = true;
            reps[in->result] = folded;
            iter = true;
          }
        }
      }
    }

    int *uses = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) {
            a = reps[a.vreg];
            iter = true;
          }
          ir_inst_set_arg(in, i, a);
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) uses[a.vreg]++;
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) {
              a = reps[a.vreg];
              iter = true;
            }
            in->phi_in[i].val = a;
            if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) uses[a.vreg]++;
          }
        }
      }
    }

    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in;) {
        IrInst *nxt = in->next;
        if (in->op == IR_CALL && in->result >= 0 && uses[in->result] == 0 && in->ret2 == 0) {
          in->result = -1;
          in->type = IRT_VOID;
          iter = true;
        } else if (!in->mem_volatile && !opt_is_side_effecting(in->op) && in->result >= 0 &&
                   uses[in->result] == 0) {
          ir_remove_inst(bb, in);
          iter = true;
        }
        in = nxt;
      }
    }
    any_changed = any_changed || iter;
  }
  return any_changed;
}

/* SCCP: Sparse Conditional Constant Propagation */
enum { LAT_TOP = 0, LAT_CONST = 1, LAT_BOT = 2 };

typedef struct LatVal LatVal;
struct LatVal {
  int state;
  int64_t val;
};

typedef struct SccpCtx SccpCtx;
struct SccpCtx {
  IrFunc *fn;
  int nb;
  int nv;
  IrBlock **bbarr;
  LatVal *lat;
  bool *exec_bb;
  bool *exec_edge; /* [from_id * nb + to_id] */
  int *cfg_q;
  int cfg_h, cfg_t, cfg_cap;
  int *ssa_q;
  int ssa_h, ssa_t, ssa_cap;
  PtrVec *users; /* vreg -> IrInst* list */
};

static void sccp_push_edge(SccpCtx *c, IrBlock *from, IrBlock *to) {
  if (!to) return;
  int idx = from->id * c->nb + to->id;
  if (c->exec_edge[idx]) return;
  c->exec_edge[idx] = true;
  if (c->cfg_t >= c->cfg_cap) {
    int nc = c->cfg_cap * 2;
    c->cfg_q = (int *)arena_realloc(c->cfg_q, (size_t)c->cfg_cap * sizeof(int),
                                    (size_t)nc * sizeof(int));
    c->cfg_cap = nc;
  }
  c->cfg_q[c->cfg_t++] = to->id;
}

static void sccp_update(SccpCtx *c, int v, LatVal nl) {
  if (v < 0 || v >= c->nv || nl.state == LAT_TOP) return;
  LatVal cur = c->lat[v];
  if (cur.state == LAT_BOT) return;
  if (cur.state == LAT_CONST && nl.state == LAT_CONST) {
    if (cur.val == nl.val) return;
    nl.state = LAT_BOT;
  }
  c->lat[v] = nl;
  if (c->ssa_t >= c->ssa_cap) {
    int nc = c->ssa_cap * 2;
    c->ssa_q = (int *)arena_realloc(c->ssa_q, (size_t)c->ssa_cap * sizeof(int),
                                    (size_t)nc * sizeof(int));
    c->ssa_cap = nc;
  }
  c->ssa_q[c->ssa_t++] = v;
}

static LatVal sccp_get(const SccpCtx *c, IrOperand op) {
  if (op.kind == OP_IMM) { LatVal l = {LAT_CONST, op.imm}; return l; }
  if (op.kind == OP_VREG && op.vreg >= 0 && op.vreg < c->nv) return c->lat[op.vreg];
  LatVal b = {LAT_BOT, 0};
  return b;
}

static void sccp_eval_inst(SccpCtx *c, IrInst *in) {
  IrBlock *bb = in->parent;
  if (!bb || !c->exec_bb[bb->id]) return;

  if (in->op == IR_PHI) {
    LatVal m = {LAT_TOP, 0};
    for (int i = 0; i < in->nphi; ++i) {
      IrBlock *pb = in->phi_in[i].block;
      if (!c->exec_edge[pb->id * c->nb + bb->id]) continue;
      LatVal vl = sccp_get(c, in->phi_in[i].val);
      if (vl.state == LAT_TOP) continue;
      if (vl.state == LAT_BOT) { m.state = LAT_BOT; break; }
      if (m.state == LAT_TOP) m = vl;
      else if (m.val != vl.val) { m.state = LAT_BOT; break; }
    }
    sccp_update(c, in->result, m);
    return;
  }
  if (in->op == IR_BR) {
    sccp_push_edge(c, bb, in->target_true);
    return;
  }
  if (in->op == IR_CONDBR) {
    LatVal cl = sccp_get(c, ir_inst_arg(in, 0));
    if (cl.state == LAT_CONST) {
      sccp_push_edge(c, bb, cl.val != 0 ? in->target_true : in->target_false);
    } else if (cl.state == LAT_BOT) {
      sccp_push_edge(c, bb, in->target_true);
      sccp_push_edge(c, bb, in->target_false);
    }
    return;
  }
  if (in->op == IR_SWITCH) {
    LatVal cl = sccp_get(c, ir_inst_arg(in, 0));
    if (cl.state == LAT_CONST) {
      IrBlock *t = in->sw_default;
      for (int i = 0; i < in->nsw; ++i) {
        if (in->sw_cases[i].val == cl.val) { t = in->sw_cases[i].target; break; }
      }
      sccp_push_edge(c, bb, t);
    } else if (cl.state == LAT_BOT) {
      sccp_push_edge(c, bb, in->sw_default);
      for (int i = 0; i < in->nsw; ++i) sccp_push_edge(c, bb, in->sw_cases[i].target);
    }
    return;
  }
  if (in->result < 0) return;

  if (in->op == IR_ALLOCA || in->op == IR_DYNALLOCA || in->op == IR_LOAD || in->op == IR_CALL ||
      in->op == IR_CALLRET2 || in->op == IR_GEP) {
    LatVal b = {LAT_BOT, 0};
    sccp_update(c, in->result, b);
    return;
  }

  /* Try folding if all operands are LAT_CONST (with short-circuit for Mul by 0 / Select) */
  if (in->op == IR_SELECT && in->nargs == 3) {
    LatVal cl = sccp_get(c, ir_inst_arg(in, 0));
    if (cl.state == LAT_TOP) return;
    if (cl.state == LAT_CONST) {
      sccp_update(c, in->result, sccp_get(c, ir_inst_arg(in, cl.val != 0 ? 1 : 2)));
      return;
    }
    LatVal tl = sccp_get(c, ir_inst_arg(in, 1)), fl = sccp_get(c, ir_inst_arg(in, 2));
    if (tl.state == LAT_CONST && fl.state == LAT_CONST && tl.val == fl.val) {
      sccp_update(c, in->result, tl);
    } else if (tl.state != LAT_TOP && fl.state != LAT_TOP) {
      LatVal b = {LAT_BOT, 0};
      sccp_update(c, in->result, b);
    }
    return;
  }

  if (in->op == IR_MUL && in->nargs == 2) {
    LatVal a = sccp_get(c, ir_inst_arg(in, 0)), b = sccp_get(c, ir_inst_arg(in, 1));
    if ((a.state == LAT_CONST && a.val == 0) || (b.state == LAT_CONST && b.val == 0)) {
      LatVal z = {LAT_CONST, 0};
      sccp_update(c, in->result, z);
      return;
    }
  }

  bool any_bot = false, any_top = false;
  IrInst temp = *in;
  temp.call_args = NULL;
  for (int i = 0; i < in->nargs && i < 4; ++i) {
    LatVal al = sccp_get(c, ir_inst_arg(in, i));
    if (al.state == LAT_BOT) any_bot = true;
    else if (al.state == LAT_TOP) any_top = true;
    else temp.args[i] = op_imm(al.val);
  }
  if (any_bot || in->nargs > 4) {
    LatVal b = {LAT_BOT, 0};
    sccp_update(c, in->result, b);
    return;
  }
  if (any_top) return;

  IrOperand folded = opt_try_fold_inst(&temp);
  if (folded.kind == OP_IMM) {
    LatVal k = {LAT_CONST, folded.imm};
    sccp_update(c, in->result, k);
  } else {
    LatVal b = {LAT_BOT, 0};
    sccp_update(c, in->result, b);
  }
}

bool pass_sccp(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return false;
  ir_rebuild_cfg(fn);
  SccpCtx c;
  memset(&c, 0, sizeof(c));
  c.fn = fn;
  c.nb = fn->nblocks;
  c.nv = fn->next_vreg;
  c.bbarr = (IrBlock **)arena_alloc((size_t)c.nb * sizeof(IrBlock *));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) c.bbarr[bb->id] = bb;
  c.lat = (LatVal *)arena_alloc((size_t)c.nv * sizeof(LatVal));
  for (int i = 0; i < fn->nparams; ++i) c.lat[fn->params[i].vreg].state = LAT_BOT;
  c.exec_bb = (bool *)arena_alloc((size_t)c.nb * sizeof(bool));
  c.exec_edge = (bool *)arena_alloc((size_t)(c.nb * c.nb + 1) * sizeof(bool));
  c.cfg_cap = c.nb * 4 + 16;
  c.cfg_q = (int *)arena_alloc((size_t)c.cfg_cap * sizeof(int));
  c.ssa_cap = c.nv * 4 + 16;
  c.ssa_q = (int *)arena_alloc((size_t)c.ssa_cap * sizeof(int));
  c.users = (PtrVec *)arena_alloc((size_t)c.nv * sizeof(PtrVec));

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < c.nv) pvec_push(&c.users[a.vreg], in);
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < c.nv) pvec_push(&c.users[a.vreg], in);
        }
      }
    }
  }

  c.exec_bb[fn->blocks_head->id] = true;
  for (IrInst *in = fn->blocks_head->head; in; in = in->next) sccp_eval_inst(&c, in);

  while (c.cfg_h < c.cfg_t || c.ssa_h < c.ssa_t) {
    while (c.cfg_h < c.cfg_t) {
      IrBlock *to = c.bbarr[c.cfg_q[c.cfg_h++]];
      bool first = !c.exec_bb[to->id];
      c.exec_bb[to->id] = true;
      for (IrInst *in = to->head; in; in = in->next) {
        if (in->op == IR_PHI) sccp_eval_inst(&c, in);
        else if (first) sccp_eval_inst(&c, in);
        else break;
      }
    }
    while (c.ssa_h < c.ssa_t) {
      int v = c.ssa_q[c.ssa_h++];
      for (int i = 0; i < c.users[v].len; ++i) {
        sccp_eval_inst(&c, (IrInst *)c.users[v].items[i]);
      }
    }
  }

  bool changed = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (!c.exec_bb[bb->id]) continue;
    for (IrInst *in = bb->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < c.nv && c.lat[a.vreg].state == LAT_CONST) {
          ir_inst_set_arg(in, i, op_imm(c.lat[a.vreg].val));
          changed = true;
        }
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < c.nv && c.lat[a.vreg].state == LAT_CONST) {
            in->phi_in[i].val = op_imm(c.lat[a.vreg].val);
            changed = true;
          }
        }
      }
    }
  }
  return changed;
}

/* Block-Local Store-to-Load / Load-to-Load Forwarding & Dead Store Elimination */
typedef struct MemEntry MemEntry;
struct MemEntry {
  IrOperand ptr;
  IrOperand val;
  int width;
  bool is_uns;
  bool fp32;
  bool from_load;
  IrInst *store_inst;
};

static bool is_readonly_libc_call(const IrInst *in) {
  if (in->op != IR_CALL || in->indirect || !in->callee) return false;
  const char *c = in->callee;
  return strcmp(c, "strcmp") == 0 || strcmp(c, "strncmp") == 0 || strcmp(c, "memcmp") == 0 ||
         strcmp(c, "strlen") == 0 || strcmp(c, "strchr") == 0 || strcmp(c, "strrchr") == 0;
}

bool pass_mem_opt(IrFunc *fn) {
  if (!fn->blocks_head) return false;
  bool changed = false;
  int nv = fn->next_vreg;
  bool *has_rep = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  IrOperand *reps = (IrOperand *)arena_alloc((size_t)(nv + 1) * sizeof(IrOperand));

  DomInfo dom;
  dom_build(fn, &dom);
  typedef struct {
    MemEntry entries[24];
    int n;
  } SavedCache;
  SavedCache *out_caches = (SavedCache *)arena_alloc((size_t)(dom.nblocks + 1) * sizeof(SavedCache));

  for (int ri = 0; ri < dom.nrpo; ++ri) {
    IrBlock *bb = dom.rpo[ri];
    MemEntry cache[24];
    int ncache = 0;
    if (bb->npreds == 1) {
      IrBlock *pred = bb->preds[0];
      if (pred->id < dom.nblocks && out_caches[pred->id].n > 0) {
        ncache = out_caches[pred->id].n;
        for (int k = 0; k < ncache; ++k) {
          cache[k] = out_caches[pred->id].entries[k];
          cache[k].store_inst = NULL; /* never DSE across basic blocks */
        }
      }
    }
    for (IrInst *in = bb->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) a = reps[a.vreg];
        ir_inst_set_arg(in, i, a);
      }
      if (in->mem_volatile || in->op == IR_VASTART) {
        ncache = 0;
        continue;
      }
      if (in->op == IR_CALL) {
        if (is_readonly_libc_call(in)) {
          for (int i = 0; i < ncache; ++i) cache[i].store_inst = NULL;
        } else {
          ncache = 0;
        }
        continue;
      }
      if (in->op == IR_LOAD) {
        IrOperand p = ir_inst_arg(in, 0);
        bool hit = false;
        for (int i = ncache - 1; i >= 0; --i) {
          if (op_same(cache[i].ptr, p)) {
            hit = true;
            bool can_fwd = cache[i].width == in->mem_width && cache[i].fp32 == in->mem_float32 &&
                           ((cache[i].from_load && cache[i].is_uns == in->mem_unsigned) ||
                            in->mem_width == 8 || in->mem_float32);
            if (can_fwd) {
              has_rep[in->result] = true;
              reps[in->result] = cache[i].val;
              changed = true;
            }
            cache[i].store_inst = NULL; /* load observed this store, cannot DSE */
            break;
          }
          /* Conservative alias: cannot DSE prior stores if an unknown load occurs */
          cache[i].store_inst = NULL;
        }
        if (!hit && ncache < 24) {
          cache[ncache].ptr = p;
          cache[ncache].val = op_vreg(in->result);
          cache[ncache].width = in->mem_width;
          cache[ncache].is_uns = in->mem_unsigned;
          cache[ncache].fp32 = in->mem_float32;
          cache[ncache].from_load = true;
          cache[ncache].store_inst = NULL;
          ncache++;
        }
      } else if (in->op == IR_STORE) {
        IrOperand v = ir_inst_arg(in, 0), p = ir_inst_arg(in, 1);
        bool updated = false;
        for (int i = 0; i < ncache; ++i) {
          if (op_same(cache[i].ptr, p)) {
            if (cache[i].store_inst && cache[i].width <= in->mem_width) {
              ir_remove_inst(bb, cache[i].store_inst);
              changed = true;
            }
            cache[i].val = v;
            cache[i].width = in->mem_width;
            cache[i].is_uns = false;
            cache[i].fp32 = in->mem_float32;
            cache[i].from_load = false;
            cache[i].store_inst = in;
            updated = true;
          } else {
            /* Different pointer could alias unless both are distinct globals */
            bool disjoint = false;
            if (cache[i].ptr.kind == OP_GLOBAL && p.kind == OP_GLOBAL &&
                strcmp(cache[i].ptr.global_name, p.global_name) != 0) {
              disjoint = true;
            }
            if (!disjoint) {
              cache[i] = cache[--ncache];
              i--;
            }
          }
        }
        if (!updated && ncache < 24) {
          cache[ncache].ptr = p;
          cache[ncache].val = v;
          cache[ncache].width = in->mem_width;
          cache[ncache].is_uns = false;
          cache[ncache].fp32 = in->mem_float32;
          cache[ncache].from_load = false;
          cache[ncache].store_inst = in;
          ncache++;
        }
      }
    }
    if (bb->id < dom.nblocks) {
      out_caches[bb->id].n = ncache;
      for (int k = 0; k < ncache; ++k) out_caches[bb->id].entries[k] = cache[k];
    }
  }

  if (changed) {
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) a = reps[a.vreg];
          ir_inst_set_arg(in, i, a);
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            while (a.kind == OP_VREG && a.vreg < nv && has_rep[a.vreg]) a = reps[a.vreg];
            in->phi_in[i].val = a;
          }
        }
      }
    }
  }
  return changed;
}

/* Dominator-Scoped GVN */
typedef struct GvnCtx GvnCtx;
struct GvnCtx {
  IrFunc *fn;
  DomInfo dom;
  StrMap *scopes;
  int depth;
  int cap;
  bool *has_rep;
  IrOperand *reps;
  bool changed;
};

static bool is_gvn_pure(IrOp op) {
  switch (op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_AND: case IR_OR: case IR_XOR:
    case IR_SHL: case IR_ASHR: case IR_LSHR:
    case IR_NEG: case IR_NOT: case IR_LNOT:
    case IR_ICMP: case IR_GEP:
      return true;
    default:
      return false;
  }
}

static bool is_gvn_comm(const IrInst *in) {
  if (in->op == IR_ADD || in->op == IR_MUL || in->op == IR_AND || in->op == IR_OR || in->op == IR_XOR)
    return true;
  if (in->op == IR_ICMP && (in->pred == ICMP_EQ || in->pred == ICMP_NE)) return true;
  return false;
}

static const char *fmt_gvn_op(IrOperand o) {
  if (o.kind == OP_VREG) return arena_fmt("v%d", o.vreg);
  if (o.kind == OP_IMM) return arena_fmt("i%lld", (long long)o.imm);
  if (o.kind == OP_GLOBAL) return arena_fmt("g%s", o.global_name);
  return "n";
}

static void gvn_dfs(GvnCtx *c, int bid) {
  if (c->depth >= c->cap) {
    int nc = c->cap == 0 ? 16 : c->cap * 2;
    c->scopes = (StrMap *)arena_realloc(c->scopes, (size_t)c->cap * sizeof(StrMap),
                                        (size_t)nc * sizeof(StrMap));
    c->cap = nc;
  }
  strmap_init(&c->scopes[c->depth++]);

  IrBlock *bb = c->dom.bbarr[bid];
  for (IrInst *in = bb->head; in; in = in->next) {
    for (int i = 0; i < in->nargs; ++i) {
      IrOperand a = ir_inst_arg(in, i);
      while (a.kind == OP_VREG && c->has_rep[a.vreg]) a = c->reps[a.vreg];
      ir_inst_set_arg(in, i, a);
    }
    if (in->op == IR_PHI) {
      for (int i = 0; i < in->nphi; ++i) {
        IrOperand a = in->phi_in[i].val;
        while (a.kind == OP_VREG && c->has_rep[a.vreg]) a = c->reps[a.vreg];
        in->phi_in[i].val = a;
      }
    }
    if (!is_gvn_pure(in->op) || in->result < 0) continue;

    const char *s0 = in->nargs >= 1 ? fmt_gvn_op(ir_inst_arg(in, 0)) : "";
    const char *s1 = in->nargs >= 2 ? fmt_gvn_op(ir_inst_arg(in, 1)) : "";
    if (in->nargs == 2 && is_gvn_comm(in) && strcmp(s0, s1) > 0) {
      const char *t = s0; s0 = s1; s1 = t;
    }
    const char *key = str_intern(arena_fmt("%d:%d:%d(%s,%s)", (int)in->op, (int)in->pred,
                                           in->gep_stride, s0, s1));
    int found_v = -1;
    for (int d = c->depth - 1; d >= 0; --d) {
      void *val = strmap_get(&c->scopes[d], key);
      if (val) {
        found_v = (int)(intptr_t)val - 1;
        break;
      }
    }
    if (found_v >= 0) {
      c->has_rep[in->result] = true;
      c->reps[in->result] = op_vreg(found_v);
      c->changed = true;
    } else {
      strmap_put(&c->scopes[c->depth - 1], key, (void *)(intptr_t)(in->result + 1));
    }
  }

  for (int i = 0; i < c->dom.children[bid].len; ++i) {
    gvn_dfs(c, (int)c->dom.children[bid].items[i]);
  }
  c->depth--;
}

bool pass_gvn(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return false;
  GvnCtx c;
  memset(&c, 0, sizeof(c));
  c.fn = fn;
  dom_build(fn, &c.dom);
  int nv = fn->next_vreg;
  c.has_rep = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  c.reps = (IrOperand *)arena_alloc((size_t)(nv + 1) * sizeof(IrOperand));

  gvn_dfs(&c, fn->blocks_head->id);
  if (c.changed) {
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          while (a.kind == OP_VREG && c.has_rep[a.vreg]) a = c.reps[a.vreg];
          ir_inst_set_arg(in, i, a);
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            while (a.kind == OP_VREG && c.has_rep[a.vreg]) a = c.reps[a.vreg];
            in->phi_in[i].val = a;
          }
        }
      }
    }
  }
  return c.changed;
}

/* IfConvert: Triangle / Diamond CondBr -> branchless Select */
static bool is_safe_speculate(const IrInst *in) {
  switch (in->op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_AND: case IR_OR: case IR_XOR:
    case IR_SHL: case IR_ASHR: case IR_LSHR:
    case IR_NEG: case IR_NOT: case IR_LNOT:
    case IR_ICMP: case IR_SELECT: case IR_COPY:
      return true;
    default:
      return false;
  }
}

bool pass_if_convert(IrFunc *fn) {
  if (!fn->blocks_head) return false;
  ir_rebuild_cfg(fn);
  bool changed = false;

  for (IrBlock *h = fn->blocks_head; h; h = h->next) {
    if (!h->tail || h->tail->op != IR_CONDBR) continue;
    IrOperand cond = ir_inst_arg(h->tail, 0);
    IrBlock *t_bb = h->tail->target_true;
    IrBlock *f_bb = h->tail->target_false;
    if (!t_bb || !f_bb || t_bb == f_bb || t_bb == h || f_bb == h) continue;

    /* Triangle (`h -> t_bb -> join`, `h -> join`) or Diamond (`h -> t_bb -> join`, `h -> f_bb -> join`) */
    IrBlock *join = NULL;
    IrBlock *arm1 = NULL, *arm2 = NULL;
    bool inv_cond = false;

    if (t_bb->npreds == 1 && t_bb->tail && t_bb->tail->op == IR_BR && t_bb->tail->target_true == f_bb &&
        f_bb->npreds == 2) {
      arm1 = t_bb; join = f_bb;
    } else if (f_bb->npreds == 1 && f_bb->tail && f_bb->tail->op == IR_BR &&
               f_bb->tail->target_true == t_bb && t_bb->npreds == 2) {
      arm1 = f_bb; join = t_bb; inv_cond = true;
    } else if (t_bb->npreds == 1 && f_bb->npreds == 1 && t_bb->tail && f_bb->tail &&
               t_bb->tail->op == IR_BR && f_bb->tail->op == IR_BR &&
               t_bb->tail->target_true == f_bb->tail->target_true &&
               t_bb->tail->target_true->npreds == 2) {
      arm1 = t_bb; arm2 = f_bb; join = t_bb->tail->target_true;
    } else {
      continue;
    }

    /* Check join has exactly 1 or 2 Phis, and arms have <= 3 pure instructions */
    int nphis = 0;
    for (IrInst *in = join->head; in && in->op == IR_PHI; in = in->next) nphis++;
    if (nphis < 1 || nphis > 2) continue;

    int max_arm = get_tune_config()->ifconv_max;
    bool ok = true;
    int cnt1 = 0, cnt2 = 0;
    for (IrInst *in = arm1->head; in && in != arm1->tail; in = in->next) {
      if (in->op == IR_PHI || !is_safe_speculate(in)) { ok = false; break; }
      if ((in->op == IR_SHL || in->op == IR_ASHR) && in->args[1].kind == OP_IMM) continue;
      if (++cnt1 > max_arm) { ok = false; break; }
    }
    if (arm2 && ok) {
      for (IrInst *in = arm2->head; in && in != arm2->tail; in = in->next) {
        if (in->op == IR_PHI || !is_safe_speculate(in)) { ok = false; break; }
        if ((in->op == IR_SHL || in->op == IR_ASHR) && in->args[1].kind == OP_IMM) continue;
        if (++cnt2 > max_arm) { ok = false; break; }
      }
    }
    if (!ok) continue;

    /* Hoist arm instructions before h->tail */
    IrInst *hterm = h->tail;
    for (IrInst *in = arm1->head; in && in != arm1->tail;) {
      IrInst *nxt = in->next;
      ir_remove_inst(arm1, in);
      ir_insert_before(h, hterm, in);
      in = nxt;
    }
    if (arm2) {
      for (IrInst *in = arm2->head; in && in != arm2->tail;) {
        IrInst *nxt = in->next;
        ir_remove_inst(arm2, in);
        ir_insert_before(h, hterm, in);
        in = nxt;
      }
    }

    /* Replace join's Phis with Select instructions in h */
    IrBlock *true_pred = inv_cond ? (arm2 ? arm2 : h) : arm1;
    IrBlock *false_pred = inv_cond ? arm1 : (arm2 ? arm2 : h);
    for (IrInst *phi = join->head; phi && phi->op == IR_PHI;) {
      IrInst *nxt = phi->next;
      IrOperand tv = op_imm(0), fv = op_imm(0);
      for (int i = 0; i < phi->nphi; ++i) {
        if (phi->phi_in[i].block == true_pred) tv = phi->phi_in[i].val;
        else if (phi->phi_in[i].block == false_pred) fv = phi->phi_in[i].val;
      }
      ir_remove_inst(join, phi);
      phi->op = IR_SELECT;
      phi->nphi = 0;
      phi->nargs = 3;
      phi->args[0] = cond;
      phi->args[1] = tv;
      phi->args[2] = fv;
      ir_insert_before(h, hterm, phi);
      phi = nxt;
    }

    hterm->op = IR_BR;
    hterm->nargs = 0;
    hterm->target_true = join;
    hterm->target_false = NULL;
    ir_rebuild_cfg(fn);
    changed = true;
  }
  return changed;
}

/* =========================================================================
 * 5. Tail-Recursion Elimination (TRE, including additive accumulator!) & Inliner
 * ========================================================================= */
bool pass_tre(IrFunc *fn) {
  if (!fn->blocks_head || fn->is_variadic || fn->ret2 != 0) return false;
  /* Disallow functions that take address of stack / have allocas */
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA || in->op == IR_DYNALLOCA || in->op == IR_VASTART) return false;
    }
  }

  /* Scan for direct self tail-calls `c = call @self(...); ret c` or `c = call @self(...); s = add c, x; ret s` */
  bool found = false;
  bool needs_acc = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    IrInst *ret = bb->tail;
    if (!ret || ret->op != IR_RET || !ret->prev) continue;
    IrInst *p1 = ret->prev;
    if (p1->op == IR_CALL && !p1->indirect && p1->callee && strcmp(p1->callee, fn->name) == 0 &&
        p1->nargs == fn->nparams) {
      if (ret->nargs == 0 || (ret->nargs == 1 && ir_inst_arg(ret, 0).kind == OP_VREG &&
                              ir_inst_arg(ret, 0).vreg == p1->result)) {
        found = true;
      }
    } else if (!fn->ret_float && fn->ret_type == IRT_I64 && p1->op == IR_ADD && p1->prev &&
               ret->nargs == 1 && ir_inst_arg(ret, 0).kind == OP_VREG &&
               ir_inst_arg(ret, 0).vreg == p1->result) {
      IrInst *p2 = p1->prev;
      if (p2->op == IR_CALL && !p2->indirect && p2->callee && strcmp(p2->callee, fn->name) == 0 &&
          p2->nargs == fn->nparams) {
        IrOperand a0 = ir_inst_arg(p1, 0), a1 = ir_inst_arg(p1, 1);
        if ((a0.kind == OP_VREG && a0.vreg == p2->result && !(a1.kind == OP_VREG && a1.vreg == p2->result)) ||
            (a1.kind == OP_VREG && a1.vreg == p2->result && !(a0.kind == OP_VREG && a0.vreg == p2->result))) {
          found = true;
          needs_acc = true;
        }
      }
    }
  }
  if (!found) return false;

  /* Split old entry into preheader -> loop_header with Phis for each param (+ optional acc Phi) */
  IrBlock *old_entry = fn->blocks_head;
  IrBlock *header = (IrBlock *)arena_alloc(sizeof(IrBlock));
  header->name = str_intern("tre.hdr");
  header->next = old_entry->next;
  old_entry->next = header;
  if (fn->blocks_tail == old_entry) fn->blocks_tail = header;

  /* Move all instructions from old_entry into header */
  header->head = old_entry->head;
  header->tail = old_entry->tail;
  for (IrInst *in = header->head; in; in = in->next) in->parent = header;
  old_entry->head = old_entry->tail = NULL;

  IrInst *ebr = ir_inst_new(IR_BR);
  ebr->target_true = header;
  ir_append_inst(old_entry, ebr);

  int orig_nv = fn->next_vreg;
  IrInst **param_phis = (IrInst **)arena_alloc((size_t)(fn->nparams + 1) * sizeof(IrInst *));
  int *param_map = (int *)arena_alloc((size_t)(orig_nv + 1) * sizeof(int));
  for (int i = 0; i <= orig_nv; ++i) param_map[i] = -1;

  for (int i = 0; i < fn->nparams; ++i) {
    IrInst *phi = ir_inst_new(IR_PHI);
    phi->type = fn->params[i].type;
    phi->result = ir_alloc_vreg(fn);
    ir_phi_add(phi, op_vreg(fn->params[i].vreg), old_entry);
    ir_insert_before(header, header->head, phi);
    param_phis[i] = phi;
    param_map[fn->params[i].vreg] = phi->result;
  }

  IrInst *acc_phi = NULL;
  if (needs_acc) {
    acc_phi = ir_inst_new(IR_PHI);
    acc_phi->type = IRT_I64;
    acc_phi->result = ir_alloc_vreg(fn);
    ir_phi_add(acc_phi, op_imm(0), old_entry);
    ir_insert_before(header, header->head, acc_phi);
  }

  /* Remap uses of parameter vregs inside header..end to param_phis */
  for (IrBlock *bb = header; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_PHI && bb == header) continue;
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg < orig_nv && param_map[a.vreg] >= 0) {
          ir_inst_set_arg(in, i, op_vreg(param_map[a.vreg]));
        }
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && a.vreg < orig_nv && param_map[a.vreg] >= 0) {
            in->phi_in[i].val = op_vreg(param_map[a.vreg]);
          }
        }
      }
    }
  }

  /* Rewrite tail calls to jump back to header (and add acc_phi to non-tail returns!) */
  for (IrBlock *bb = header; bb; bb = bb->next) {
    IrInst *ret = bb->tail;
    if (!ret || ret->op != IR_RET) continue;

    IrInst *p1 = ret->prev;
    if (p1 && p1->op == IR_CALL && !p1->indirect && p1->callee &&
        strcmp(p1->callee, fn->name) == 0 && p1->nargs == fn->nparams &&
        (ret->nargs == 0 || (ret->nargs == 1 && ir_inst_arg(ret, 0).kind == OP_VREG &&
                             ir_inst_arg(ret, 0).vreg == p1->result))) {
      for (int i = 0; i < fn->nparams; ++i) {
        ir_phi_add(param_phis[i], ir_inst_arg(p1, i), bb);
      }
      if (acc_phi) ir_phi_add(acc_phi, op_vreg(acc_phi->result), bb);
      ir_remove_inst(bb, p1);
      ret->op = IR_BR;
      ret->nargs = 0;
      ret->target_true = header;
      continue;
    }

    if (acc_phi && p1 && p1->op == IR_ADD && p1->prev && ret->nargs == 1 &&
        ir_inst_arg(ret, 0).kind == OP_VREG && ir_inst_arg(ret, 0).vreg == p1->result) {
      IrInst *p2 = p1->prev;
      if (p2->op == IR_CALL && !p2->indirect && p2->callee && strcmp(p2->callee, fn->name) == 0 &&
          p2->nargs == fn->nparams) {
        IrOperand a0 = ir_inst_arg(p1, 0), a1 = ir_inst_arg(p1, 1);
        IrOperand extra = op_none();
        if (a0.kind == OP_VREG && a0.vreg == p2->result && !(a1.kind == OP_VREG && a1.vreg == p2->result))
          extra = a1;
        else if (a1.kind == OP_VREG && a1.vreg == p2->result && !(a0.kind == OP_VREG && a0.vreg == p2->result))
          extra = a0;
        if (extra.kind != OP_NONE) {
          for (int i = 0; i < fn->nparams; ++i) ir_phi_add(param_phis[i], ir_inst_arg(p2, i), bb);
          ir_remove_inst(bb, p2);
          p1->args[0] = op_vreg(acc_phi->result);
          p1->args[1] = extra;
          ir_phi_add(acc_phi, op_vreg(p1->result), bb);
          ret->op = IR_BR;
          ret->nargs = 0;
          ret->target_true = header;
          continue;
        }
      }
    }

    /* Non-recursive base return: add accumulator if present */
    if (acc_phi && ret->nargs == 1) {
      IrInst *sum = ir_inst_new(IR_ADD);
      sum->type = IRT_I64;
      sum->result = ir_alloc_vreg(fn);
      sum->nargs = 2;
      sum->args[0] = ir_inst_arg(ret, 0);
      sum->args[1] = op_vreg(acc_phi->result);
      ir_insert_before(bb, ret, sum);
      ret->args[0] = op_vreg(sum->result);
    }
  }

  ir_rebuild_cfg(fn);
  return true;
}

static int count_func_insts(const IrFunc *fn) {
  int cnt = 0;
  for (const IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (const IrInst *in = bb->head; in; in = in->next) cnt++;
  }
  return cnt;
}

static bool can_inline_callee(const IrFunc *caller, const IrFunc *callee, int nargs, int eff_max,
                              bool is_self, int *out_cnt, bool *out_trivial_leaf) {
  if (!callee || callee->is_decl || callee->is_variadic) return false;
  if (is_self && callee->ret2 != 0) return false;
  if (!is_self && strcmp(callee->name, caller->name) == 0) return false;
  if (strcmp(callee->name, "main") == 0) return false;
  if (strncmp(callee->name, "diag_", 5) == 0 || strncmp(callee->name, "print_usage", 11) == 0)
    return false;
  if (!callee->blocks_head || callee->nparams != nargs) return false;
  int lim = (!is_self && callee->is_inline && eff_max < 48) ? 48 : eff_max;
  int cnt = 0;
  for (const IrBlock *bb = callee->blocks_head; bb; bb = bb->next) {
    for (const IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_DYNALLOCA || in->op == IR_VASTART) return false;
      if (!is_self && in->op == IR_CALL && !in->indirect && in->callee &&
          strcmp(in->callee, callee->name) == 0) {
        return false;
      }
      cnt++;
    }
  }
  if (out_cnt) *out_cnt = cnt;
  if (out_trivial_leaf) *out_trivial_leaf = (!callee->blocks_head->next && cnt <= 10);
  return cnt <= lim;
}

static IrFunc *clone_func_snapshot(const IrFunc *src) {
  IrFunc *snap = (IrFunc *)arena_alloc(sizeof(IrFunc));
  *snap = *src;
  snap->blocks_head = snap->blocks_tail = NULL;
  snap->nblocks = 0;
  IrBlock **bmap = (IrBlock **)arena_alloc((size_t)(src->nblocks + 1) * sizeof(IrBlock *));
  int idx = 0;
  for (const IrBlock *bb = src->blocks_head; bb; bb = bb->next, ++idx) {
    IrBlock *nb = (IrBlock *)arena_alloc(sizeof(IrBlock));
    nb->id = idx;
    nb->name = bb->name;
    if (!snap->blocks_head) snap->blocks_head = snap->blocks_tail = nb;
    else { snap->blocks_tail->next = nb; snap->blocks_tail = nb; }
    bmap[bb->id] = nb;
  }
  snap->nblocks = idx;
  for (const IrBlock *bb = src->blocks_head; bb; bb = bb->next) {
    IrBlock *dst = bmap[bb->id];
    for (const IrInst *in = bb->head; in; in = in->next) {
      IrInst *c = (IrInst *)arena_alloc(sizeof(IrInst));
      *c = *in;
      c->prev = c->next = NULL;
      if (in->call_args) {
        c->call_args = (IrOperand *)arena_alloc((size_t)(in->nargs + 1) * sizeof(IrOperand));
        memcpy(c->call_args, in->call_args, (size_t)in->nargs * sizeof(IrOperand));
      }
      if (in->nphi > 0) {
        c->phi_in = (PhiIn *)arena_alloc((size_t)in->nphi * sizeof(PhiIn));
        c->phi_cap = in->nphi;
        for (int k = 0; k < in->nphi; ++k) {
          c->phi_in[k].val = in->phi_in[k].val;
          c->phi_in[k].block = bmap[in->phi_in[k].block->id];
        }
      }
      if (in->nsw > 0) {
        c->sw_cases = (IrSwitchCase *)arena_alloc((size_t)in->nsw * sizeof(IrSwitchCase));
        for (int k = 0; k < in->nsw; ++k) {
          c->sw_cases[k].val = in->sw_cases[k].val;
          c->sw_cases[k].target = bmap[in->sw_cases[k].target->id];
        }
      }
      if (c->target_true) c->target_true = bmap[c->target_true->id];
      if (c->target_false) c->target_false = bmap[c->target_false->id];
      if (c->sw_default) c->sw_default = bmap[c->sw_default->id];
      ir_append_inst(dst, c);
    }
  }
  return snap;
}

static IrOperand emit_inline_narrow_coerce(IrFunc *fn, IrBlock *bb, IrInst *before, IrOperand val,
                                           int width, bool is_unsigned) {
  if (width <= 0 || width >= 8) return val;
  int bits = width * 8;
  if (val.kind == OP_IMM) {
    uint64_t u = (uint64_t)val.imm;
    if (is_unsigned) return op_imm((int64_t)(u & ((1ULL << bits) - 1ULL)));
    int sh = 64 - bits;
    return op_imm((int64_t)((int64_t)(u << sh) >> sh));
  }
  if (is_unsigned) {
    IrInst *an = ir_inst_new(IR_AND);
    an->type = IRT_I64;
    an->result = ir_alloc_vreg(fn);
    an->nargs = 2;
    an->args[0] = val;
    an->args[1] = op_imm((int64_t)((1ULL << bits) - 1ULL));
    if (before) ir_insert_before(bb, before, an);
    else ir_append_inst(bb, an);
    return op_vreg(an->result);
  }
  IrInst *sh1 = ir_inst_new(IR_SHL);
  sh1->type = IRT_I64;
  sh1->result = ir_alloc_vreg(fn);
  sh1->nargs = 2;
  sh1->args[0] = val;
  sh1->args[1] = op_imm(64 - bits);
  if (before) ir_insert_before(bb, before, sh1);
  else ir_append_inst(bb, sh1);
  IrInst *sh2 = ir_inst_new(IR_ASHR);
  sh2->type = IRT_I64;
  sh2->result = ir_alloc_vreg(fn);
  sh2->nargs = 2;
  sh2->args[0] = op_vreg(sh1->result);
  sh2->args[1] = op_imm(64 - bits);
  if (before) ir_insert_before(bb, before, sh2);
  else ir_append_inst(bb, sh2);
  return op_vreg(sh2->result);
}

static void inline_one_call(IrFunc *caller, IrBlock *call_bb, IrInst *call_in, const IrFunc *callee) {
  ir_rebuild_cfg(caller);
  int call_res = call_in->result;
  int call_ret_ext = call_in->ret_float ? 0 : call_in->ret_ext;
  IrInst *ret2_in = (callee->ret2 != 0 && call_in->next && call_in->next->op == IR_CALLRET2)
                        ? call_in->next
                        : NULL;
  int call_res2 = ret2_in ? ret2_in->result : -1;
  if (ret2_in) ir_remove_inst(call_bb, ret2_in);

  /* 1. Split call_bb after call_in into after_bb */
  IrBlock *after_bb = ir_create_block(caller, "inl.cont");
  for (IrInst *in = call_in->next; in;) {
    IrInst *nxt = in->next;
    ir_remove_inst(call_bb, in);
    ir_append_inst(after_bb, in);
    in = nxt;
  }
  /* Update Phis in call_bb's old successors (now after_bb's successors): pred call_bb -> after_bb */
  for (int s = 0; s < call_bb->nsuccs; ++s) {
    IrBlock *succ = call_bb->succs[s];
    for (IrInst *phi = succ->head; phi && phi->op == IR_PHI; phi = phi->next) {
      for (int k = 0; k < phi->nphi; ++k) {
        if (phi->phi_in[k].block == call_bb) phi->phi_in[k].block = after_bb;
      }
    }
  }

  /* 2. Map callee params -> call args (preserving narrow integer ABI coercions), and allocate fresh vregs & blocks */
  int cnv = callee->next_vreg;
  IrOperand *vmap = (IrOperand *)arena_alloc((size_t)(cnv + 1) * sizeof(IrOperand));
  for (int i = 0; i < callee->nparams; ++i) {
    IrOperand arg = ir_inst_arg(call_in, i);
    const IrParam *cp = &callee->params[i];
    if (!cp->is_float && !cp->on_stack && cp->ext_width > 0) {
      arg = emit_inline_narrow_coerce(caller, call_bb, call_in, arg, cp->ext_width, cp->ext_unsigned);
    }
    vmap[cp->vreg] = arg;
  }
  ir_remove_inst(call_bb, call_in);

  int cnb = 0;
  for (const IrBlock *bb = callee->blocks_head; bb; bb = bb->next) {
    if (bb->id + 1 > cnb) cnb = bb->id + 1;
  }
  IrBlock **bmap = (IrBlock **)arena_alloc((size_t)(cnb + 1) * sizeof(IrBlock *));
  for (const IrBlock *bb = callee->blocks_head; bb; bb = bb->next) {
    bmap[bb->id] = ir_create_block(caller, "inl.b");
    for (const IrInst *in = bb->head; in; in = in->next) {
      if (in->result >= 0) vmap[in->result] = op_vreg(ir_alloc_vreg(caller));
    }
  }

  /* Branch from call_bb to cloned callee entry */
  IrInst *enter_br = ir_inst_new(IR_BR);
  enter_br->target_true = bmap[callee->blocks_head->id];
  ir_append_inst(call_bb, enter_br);

  IrInst *ret_phi = NULL;
  if (call_res >= 0) {
    ret_phi = ir_inst_new(IR_PHI);
    ret_phi->type = IRT_I64;
    ret_phi->result = call_res;
    ir_insert_before(after_bb, after_bb->head, ret_phi);
  }
  IrInst *ret_phi2 = NULL;
  if (call_res2 >= 0) {
    ret_phi2 = ir_inst_new(IR_PHI);
    ret_phi2->type = IRT_I64;
    ret_phi2->result = call_res2;
    ir_insert_before(after_bb, after_bb->head, ret_phi2);
  }

  /* 3. Clone instructions (hoisting Allocas to caller's entry block!) */
  for (const IrBlock *bb = callee->blocks_head; bb; bb = bb->next) {
    IrBlock *dst = bmap[bb->id];
    for (const IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA) {
        IrInst *al = ir_inst_new(IR_ALLOCA);
        al->type = IRT_PTR;
        al->result = vmap[in->result].vreg;
        al->alloc_slots = in->alloc_slots;
        al->alloc_align = in->alloc_align;
        ir_insert_before(caller->blocks_head, caller->blocks_head->head, al);
        continue;
      }
      if (in->op == IR_RET) {
        if (ret_phi) {
          IrOperand rv = in->nargs >= 1 ? ir_inst_arg(in, 0) : op_imm(0);
          if (rv.kind == OP_VREG && rv.vreg < cnv) rv = vmap[rv.vreg];
          if (call_ret_ext >= 1 && call_ret_ext <= 6) {
            int rw = (call_ret_ext <= 2) ? 1 : (call_ret_ext <= 4 ? 2 : 4);
            bool ru = (call_ret_ext & 1) == 0;
            rv = emit_inline_narrow_coerce(caller, dst, NULL, rv, rw, ru);
          }
          ir_phi_add(ret_phi, rv, dst);
        }
        if (ret_phi2) {
          IrOperand rv2 = in->nargs >= 2 ? ir_inst_arg(in, 1) : op_imm(0);
          if (rv2.kind == OP_VREG && rv2.vreg < cnv) rv2 = vmap[rv2.vreg];
          ir_phi_add(ret_phi2, rv2, dst);
        }
        IrInst *rbr = ir_inst_new(IR_BR);
        rbr->target_true = after_bb;
        ir_append_inst(dst, rbr);
        continue;
      }
      IrInst *c = (IrInst *)arena_alloc(sizeof(IrInst));
      *c = *in;
      c->prev = c->next = NULL;
      if (c->result >= 0) c->result = vmap[in->result].vreg;
      if (in->call_args) {
        c->call_args = (IrOperand *)arena_alloc((size_t)(in->nargs + 1) * sizeof(IrOperand));
        for (int k = 0; k < in->nargs; ++k) {
          IrOperand a = in->call_args[k];
          if (a.kind == OP_VREG && a.vreg < cnv) a = vmap[a.vreg];
          c->call_args[k] = a;
        }
      } else {
        for (int k = 0; k < in->nargs; ++k) {
          IrOperand a = in->args[k];
          if (a.kind == OP_VREG && a.vreg < cnv) a = vmap[a.vreg];
          c->args[k] = a;
        }
      }
      if (in->nphi > 0) {
        c->phi_in = (PhiIn *)arena_alloc((size_t)in->nphi * sizeof(PhiIn));
        c->phi_cap = in->nphi;
        for (int k = 0; k < in->nphi; ++k) {
          IrOperand a = in->phi_in[k].val;
          if (a.kind == OP_VREG && a.vreg < cnv) a = vmap[a.vreg];
          c->phi_in[k].val = a;
          c->phi_in[k].block = bmap[in->phi_in[k].block->id];
        }
      }
      if (in->nsw > 0) {
        c->sw_cases = (IrSwitchCase *)arena_alloc((size_t)in->nsw * sizeof(IrSwitchCase));
        for (int k = 0; k < in->nsw; ++k) {
          c->sw_cases[k].val = in->sw_cases[k].val;
          c->sw_cases[k].target = bmap[in->sw_cases[k].target->id];
        }
      }
      if (c->target_true) c->target_true = bmap[c->target_true->id];
      if (c->target_false) c->target_false = bmap[c->target_false->id];
      if (c->sw_default) c->sw_default = bmap[c->sw_default->id];
      ir_append_inst(dst, c);
    }
  }
  ir_rebuild_cfg(caller);
}

bool pass_inline(IrModule *mod, int max_insts, bool allow_self, int max_self_unrolls) {
  bool any_changed = false;

  /* Pre-count module-wide direct calls and address-taken functions for single-caller static inlining */
  StrMap call_cnt_map, addr_taken_map;
  strmap_init(&call_cnt_map);
  strmap_init(&addr_taken_map);
  for (IrGlobal *g = mod->globals_head; g; g = g->next) {
    for (int i = 0; i < g->nitems; ++i) {
      if (g->items[i].kind == DATA_SYM && g->items[i].sym)
        strmap_put(&addr_taken_map, g->items[i].sym, (void *)1);
    }
  }
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_CALL && !in->indirect && in->callee) {
          intptr_t cur = (intptr_t)strmap_get(&call_cnt_map, in->callee);
          strmap_put(&call_cnt_map, in->callee, (void *)(cur + 1));
        }
        for (int i = 0; i < in->nargs; ++i) {
          IrOperand a = ir_inst_arg(in, i);
          if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] != '.')
            strmap_put(&addr_taken_map, a.global_name, (void *)1);
        }
        if (in->op == IR_PHI) {
          for (int i = 0; i < in->nphi; ++i) {
            IrOperand a = in->phi_in[i].val;
            if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] != '.')
              strmap_put(&addr_taken_map, a.global_name, (void *)1);
          }
        }
      }
    }
  }

  for (IrFunc *caller = mod->funcs_head; caller; caller = caller->next) {
    if (caller->is_decl) continue;

    /* Optional -O3 self-recursive unrolling (e.g. fib(n-1) + fib(n-2)) */
    if (allow_self && strcmp(caller->name, "main") != 0) {
      int self_calls = 0;
      for (IrBlock *bb = caller->blocks_head; bb; bb = bb->next) {
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->op == IR_CALL && !in->indirect && in->callee &&
              strcmp(in->callee, caller->name) == 0)
            self_calls++;
        }
      }
      if (self_calls > 0 &&
          can_inline_callee(caller, caller, caller->nparams, 32, true, NULL, NULL)) {
        for (int u = 0; u < max_self_unrolls; ++u) {
          ir_rebuild_cfg(caller);
          IrFunc *snap = clone_func_snapshot(caller);
          bool did = false;
          for (IrBlock *bb = caller->blocks_head; bb && !did; bb = bb->next) {
            for (IrInst *in = bb->head; in; in = in->next) {
              if (in->op == IR_CALL && !in->indirect && in->callee &&
                  strcmp(in->callee, caller->name) == 0 && in->nargs == snap->nparams) {
                inline_one_call(caller, bb, in, snap);
                did = true;
                any_changed = true;
                break;
              }
            }
          }
          if (!did) break;
        }
        continue;
      }
    }

    int caller_insts = count_func_insts(caller);
    int budget = get_tune_config()->inline_budget;
    int leaf_budget = 24;
    int single_budget = 8;

    /* Identify blocks inside natural loops of `caller` once per caller */
    bool *in_loop_bb = NULL;
    int loop_nb = 0;
    if (caller->blocks_head && caller->blocks_head->next) {
      DomInfo cdom;
      dom_build(caller, &cdom);
      loop_nb = cdom.nblocks;
      in_loop_bb = (bool *)arena_alloc((size_t)(loop_nb + 1) * sizeof(bool));
      int *lq = (int *)arena_alloc((size_t)(loop_nb + 1) * sizeof(int));
      for (int ti = 0; ti < cdom.nrpo; ++ti) {
        IrBlock *t = cdom.rpo[ti];
        for (int si = 0; si < t->nsuccs; ++si) {
          IrBlock *h = t->succs[si];
          if (!dom_dominates(&cdom, h->id, t->id)) continue;
          int qh = 0, qt = 0;
          in_loop_bb[h->id] = true;
          if (!in_loop_bb[t->id]) {
            in_loop_bb[t->id] = true;
            lq[qt++] = t->id;
          }
          while (qh < qt) {
            IrBlock *cur = cdom.bbarr[lq[qh++]];
            for (int pi = 0; pi < cur->npreds; ++pi) {
              IrBlock *p = cur->preds[pi];
              if (cdom.rpo_num[p->id] >= 0 && !in_loop_bb[p->id]) {
                in_loop_bb[p->id] = true;
                lq[qt++] = p->id;
              }
            }
          }
        }
      }
    }

    bool changed = true;
    while (changed) {
      changed = false;

      for (IrBlock *bb = caller->blocks_head; bb && !changed; bb = bb->next) {
        bool hot_site = (in_loop_bb && bb->id >= 0 && bb->id < loop_nb && in_loop_bb[bb->id]);
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->op != IR_CALL || in->indirect || !in->callee) continue;
          IrFunc *callee = ir_find_func(mod, in->callee);
          if (!callee || callee->is_decl) continue;
          intptr_t ccnt = (intptr_t)strmap_get(&call_cnt_map, callee->name);
          bool single_static = callee->is_static && ccnt == 1 &&
                               !strmap_has(&addr_taken_map, callee->name);

          int eff_max = max_insts;
          if (single_static && caller_insts < 550) {
            eff_max = 64;
          } else if (hot_site && caller_insts < 550) {
            int hot_lim = (callee->is_static && ccnt <= 5) ? 36 : 24;
            if (eff_max < hot_lim) eff_max = hot_lim;
          }

          int callee_cnt = 0;
          bool trivial_leaf = false;
          if (!can_inline_callee(caller, callee, in->nargs, eff_max, false, &callee_cnt,
                                 &trivial_leaf))
            continue;

          if (single_static) {
            if (single_budget <= 0 || caller_insts + callee_cnt > 620) continue;
            single_budget--;
            strmap_put(&call_cnt_map, callee->name, (void *)0);
          } else if (trivial_leaf || callee->is_inline) {
            if (leaf_budget <= 0) continue;
            leaf_budget--;
          } else {
            if (budget <= 0) {
              if (!(hot_site && leaf_budget > 0 && callee_cnt <= 40)) continue;
              leaf_budget -= 4;
            } else {
              budget--;
            }
          }

          for (const IrBlock *cbb = callee->blocks_head; cbb; cbb = cbb->next) {
            for (const IrInst *cin = cbb->head; cin; cin = cin->next) {
              if (cin->op == IR_CALL && !cin->indirect && cin->callee) {
                intptr_t sc = (intptr_t)strmap_get(&call_cnt_map, cin->callee);
                strmap_put(&call_cnt_map, cin->callee, (void *)(sc + 1));
              }
            }
          }
          strmap_put(&call_cnt_map, callee->name, (void *)(ccnt > 0 ? (ccnt - 1) : 0));

          ir_rebuild_cfg(callee);
          inline_one_call(caller, bb, in, callee);
          caller_insts += callee_cnt;
          changed = true;
          any_changed = true;
          break;
        }
      }
    }
  }
  return any_changed;
}

/* Eliminate unreferenced `static` functions (or `static inline` only at -O0) and dead .rodata strings */
bool pass_global_dce(IrModule *mod, bool inline_only) {
  if (!mod) return false;
  StrMap live_fn;
  strmap_init(&live_fn);
  PtrVec work;
  memset(&work, 0, sizeof(work));

  bool has_static_cand = false;
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    if (!fn->is_static || (inline_only && !fn->is_inline)) {
      strmap_put(&live_fn, fn->name, (void *)1);
      pvec_push(&work, fn);
    } else {
      has_static_cand = true;
    }
  }
  bool changed = false;
  if (has_static_cand) {
    for (IrGlobal *g = mod->globals_head; g; g = g->next) {
      for (int i = 0; i < g->nitems; ++i) {
        if (g->items[i].kind == DATA_SYM && g->items[i].sym) {
          IrFunc *tf = ir_find_func(mod, g->items[i].sym);
          if (tf && !tf->is_decl && !strmap_has(&live_fn, tf->name)) {
            strmap_put(&live_fn, tf->name, (void *)1);
            pvec_push(&work, tf);
          }
        }
      }
    }

    for (int wi = 0; wi < work.len; ++wi) {
      IrFunc *fn = (IrFunc *)work.items[wi];
      for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->op == IR_CALL && !in->indirect && in->callee) {
            IrFunc *tf = ir_find_func(mod, in->callee);
            if (tf && !tf->is_decl && !strmap_has(&live_fn, tf->name)) {
              strmap_put(&live_fn, tf->name, (void *)1);
              pvec_push(&work, tf);
            }
          }
          for (int i = 0; i < in->nargs; ++i) {
            IrOperand a = ir_inst_arg(in, i);
            if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] != '.') {
              IrFunc *tf = ir_find_func(mod, a.global_name);
              if (tf && !tf->is_decl && !strmap_has(&live_fn, tf->name)) {
                strmap_put(&live_fn, tf->name, (void *)1);
                pvec_push(&work, tf);
              }
            }
          }
          if (in->op == IR_PHI) {
            for (int i = 0; i < in->nphi; ++i) {
              IrOperand a = in->phi_in[i].val;
              if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] != '.') {
                IrFunc *tf = ir_find_func(mod, a.global_name);
                if (tf && !tf->is_decl && !strmap_has(&live_fn, tf->name)) {
                  strmap_put(&live_fn, tf->name, (void *)1);
                  pvec_push(&work, tf);
                }
              }
            }
          }
        }
      }
    }

    IrFunc *fhead = NULL, *ftail = NULL;
    for (IrFunc *fn = mod->funcs_head; fn;) {
      IrFunc *nxt = fn->next;
      if (!fn->is_decl && !strmap_has(&live_fn, fn->name)) {
        strmap_del(&mod->func_map, fn->name);
        changed = true;
        fn = nxt;
        continue;
      }
      fn->next = NULL;
      if (!fhead) fhead = ftail = fn;
      else { ftail->next = fn; ftail = fn; }
      fn = nxt;
    }
    mod->funcs_head = fhead;
    mod->funcs_tail = ftail;
  }

  if (!inline_only && mod->strings_head) {
    StrMap live_sym;
    strmap_init(&live_sym);
    for (IrGlobal *g = mod->globals_head; g; g = g->next) {
      for (int i = 0; i < g->nitems; ++i) {
        if (g->items[i].kind == DATA_SYM && g->items[i].sym && g->items[i].sym[0] == '.')
          strmap_put(&live_sym, g->items[i].sym, (void *)1);
      }
    }
    for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
      if (fn->is_decl) continue;
      for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
        for (IrInst *in = bb->head; in; in = in->next) {
          for (int i = 0; i < in->nargs; ++i) {
            IrOperand a = ir_inst_arg(in, i);
            if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] == '.')
              strmap_put(&live_sym, a.global_name, (void *)1);
          }
          if (in->op == IR_PHI) {
            for (int i = 0; i < in->nphi; ++i) {
              IrOperand a = in->phi_in[i].val;
              if (a.kind == OP_GLOBAL && a.global_name && a.global_name[0] == '.')
                strmap_put(&live_sym, a.global_name, (void *)1);
            }
          }
        }
      }
    }
    IrString *shead = NULL, *stail = NULL;
    for (IrString *s = mod->strings_head; s;) {
      IrString *nxt = s->next;
      if (!strmap_has(&live_sym, s->label)) {
        changed = true;
        s = nxt;
        continue;
      }
      s->next = NULL;
      if (!shead) shead = stail = s;
      else { stail->next = s; stail = s; }
      s = nxt;
    }
    mod->strings_head = shead;
    mod->strings_tail = stail;
  }
  return changed;
}

/* =========================================================================
 * 6. Post-SSA Lowering: PhiElim (Cycle-Safe + Critical Edge Split), CopyCoalesce, BlockLayout
 * ========================================================================= */
typedef struct CopyPair CopyPair;
struct CopyPair {
  int dst;
  IrOperand src;
  bool done;
};

static void emit_sequentialized_copies(IrFunc *fn, IrBlock *pred, CopyPair *cps, int ncps) {
  int rem = ncps;
  while (rem > 0) {
    int ready = -1;
    for (int i = 0; i < ncps; ++i) {
      if (cps[i].done) continue;
      if (cps[i].src.kind == OP_VREG && cps[i].src.vreg == cps[i].dst) {
        cps[i].done = true;
        rem--;
        ready = -2;
        break;
      }
      bool needed = false;
      for (int j = 0; j < ncps; ++j) {
        if (i != j && !cps[j].done && cps[j].src.kind == OP_VREG && cps[j].src.vreg == cps[i].dst) {
          needed = true;
          break;
        }
      }
      if (!needed) {
        ready = i;
        break;
      }
    }
    if (ready == -2) continue;
    if (ready >= 0) {
      IrInst *cp = ir_inst_new(IR_COPY);
      cp->type = IRT_I64;
      cp->result = cps[ready].dst;
      cp->nargs = 1;
      cp->args[0] = cps[ready].src;
      ir_insert_before(pred, pred->tail, cp);
      cps[ready].done = true;
      rem--;
    } else {
      /* Break cycle via fresh temporary vreg */
      int cyc = -1;
      for (int i = 0; i < ncps; ++i) {
        if (!cps[i].done) { cyc = i; break; }
      }
      int tmp_v = ir_alloc_vreg(fn);
      int cdst = cps[cyc].dst;
      IrInst *save = ir_inst_new(IR_COPY);
      save->type = IRT_I64;
      save->result = tmp_v;
      save->nargs = 1;
      save->args[0] = op_vreg(cdst);
      ir_insert_before(pred, pred->tail, save);
      for (int j = 0; j < ncps; ++j) {
        if (!cps[j].done && cps[j].src.kind == OP_VREG && cps[j].src.vreg == cdst) {
          cps[j].src = op_vreg(tmp_v);
        }
      }
    }
  }
}

void pass_phi_elim(IrFunc *fn) {
  if (!fn->blocks_head) return;
  ir_rebuild_cfg(fn);

  /* 1. Split critical edges into blocks that start with Phi nodes */
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (!bb->head || bb->head->op != IR_PHI || bb->npreds <= 1) continue;
    for (int p = 0; p < bb->npreds; ++p) {
      IrBlock *pred = bb->preds[p];
      if (pred->nsuccs <= 1) continue;
      IrBlock *crit = ir_create_block(fn, "phi.crit");
      IrInst *br = ir_inst_new(IR_BR);
      br->target_true = bb;
      ir_append_inst(crit, br);

      IrInst *pt = pred->tail;
      if (pt->op == IR_CONDBR) {
        if (pt->target_true == bb) pt->target_true = crit;
        else if (pt->target_false == bb) pt->target_false = crit;
      } else if (pt->op == IR_SWITCH) {
        if (pt->sw_default == bb) pt->sw_default = crit;
        for (int ci = 0; ci < pt->nsw; ++ci) {
          if (pt->sw_cases[ci].target == bb) pt->sw_cases[ci].target = crit;
        }
      }
      for (IrInst *phi = bb->head; phi && phi->op == IR_PHI; phi = phi->next) {
        for (int k = 0; k < phi->nphi; ++k) {
          if (phi->phi_in[k].block == pred) {
            phi->phi_in[k].block = crit;
            break;
          }
        }
      }
    }
  }
  ir_rebuild_cfg(fn);

  /* 2. Lower Phi nodes per block into parallel copies at end of each predecessor */
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (!bb->head || bb->head->op != IR_PHI) continue;
    int nphis = 0;
    for (IrInst *phi = bb->head; phi && phi->op == IR_PHI; phi = phi->next) nphis++;
    CopyPair *cps = (CopyPair *)arena_alloc((size_t)(nphis + 1) * sizeof(CopyPair));

    for (int p = 0; p < bb->npreds; ++p) {
      IrBlock *pred = bb->preds[p];
      int n = 0;
      for (IrInst *phi = bb->head; phi && phi->op == IR_PHI; phi = phi->next) {
        for (int k = 0; k < phi->nphi; ++k) {
          if (phi->phi_in[k].block == pred) {
            cps[n].dst = phi->result;
            cps[n].src = phi->phi_in[k].val;
            cps[n].done = false;
            n++;
            break;
          }
        }
      }
      emit_sequentialized_copies(fn, pred, cps, n);
    }

    while (bb->head && bb->head->op == IR_PHI) {
      ir_remove_inst(bb, bb->head);
    }
  }
  ir_rebuild_cfg(fn);
}

/* CopyCoalesce: Copy-endpoint-only interference check */
static int uf_find(int *uf, int x) {
  int r = x;
  while (uf[r] != r) r = uf[r];
  while (uf[x] != r) {
    int p = uf[x];
    uf[x] = r;
    x = p;
  }
  return r;
}

void pass_copy_coalesce(IrFunc *fn) {
  if (!fn->blocks_head || fn->next_vreg == 0) return;
  ir_rebuild_cfg(fn);
  int nv = fn->next_vreg;
  int nb = fn->nblocks;

  bool *is_endpt = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  bool *is_alloca = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  int nend = 0;

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA && in->result >= 0) is_alloca[in->result] = true;
    }
  }
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_COPY && in->result >= 0 && in->args[0].kind == OP_VREG) {
        int d = in->result, s = in->args[0].vreg;
        if (d >= 0 && s >= 0 && !is_alloca[d] && !is_alloca[s]) {
          if (!is_endpt[d]) { is_endpt[d] = true; nend++; }
          if (!is_endpt[s]) { is_endpt[s] = true; nend++; }
        }
      }
    }
  }
  if (nend == 0 || nend > 1024) return; /* Cap interference bitset size on huge functions */

  int *ep_idx = (int *)arena_alloc((size_t)nv * sizeof(int));
  int *idx_to_v = (int *)arena_alloc((size_t)nend * sizeof(int));
  int cur_e = 0;
  for (int v = 0; v < nv; ++v) {
    if (is_endpt[v]) {
      ep_idx[v] = cur_e;
      idx_to_v[cur_e++] = v;
    } else {
      ep_idx[v] = -1;
    }
  }

  /* Backward liveness restricted strictly to copy endpoints (`nend` bits!) */
  int words = (nend + 63) / 64;
  if (words < 1) words = 1;
  IrBlock **bbarr = (IrBlock **)arena_alloc((size_t)nb * sizeof(IrBlock *));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) bbarr[bb->id] = bb;

  uint64_t *use_bv = (uint64_t *)arena_alloc((size_t)(nb * words) * sizeof(uint64_t));
  uint64_t *def_bv = (uint64_t *)arena_alloc((size_t)(nb * words) * sizeof(uint64_t));
  uint64_t *in_bv = (uint64_t *)arena_alloc((size_t)(nb * words) * sizeof(uint64_t));
  uint64_t *out_bv = (uint64_t *)arena_alloc((size_t)(nb * words) * sizeof(uint64_t));

  for (int b = 0; b < nb; ++b) {
    uint64_t *u = use_bv + (size_t)b * (size_t)words;
    uint64_t *d = def_bv + (size_t)b * (size_t)words;
    for (IrInst *in = bbarr[b]->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && ep_idx[a.vreg] >= 0) {
          int ei = ep_idx[a.vreg];
          if (!(d[ei >> 6] & (1ULL << (ei & 63)))) u[ei >> 6] |= (1ULL << (ei & 63));
        }
      }
      if (in->result >= 0 && ep_idx[in->result] >= 0) {
        int ei = ep_idx[in->result];
        d[ei >> 6] |= (1ULL << (ei & 63));
      }
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (int b = nb - 1; b >= 0; --b) {
      uint64_t *u = use_bv + (size_t)b * (size_t)words;
      uint64_t *d = def_bv + (size_t)b * (size_t)words;
      uint64_t *lin = in_bv + (size_t)b * (size_t)words;
      uint64_t *lout = out_bv + (size_t)b * (size_t)words;
      for (int w = 0; w < words; ++w) {
        uint64_t no = 0;
        for (int s = 0; s < bbarr[b]->nsuccs; ++s) {
          no |= in_bv[(size_t)bbarr[b]->succs[s]->id * (size_t)words + (size_t)w];
        }
        uint64_t ni = u[w] | (no & ~d[w]);
        if (no != lout[w] || ni != lin[w]) {
          lout[w] = no;
          lin[w] = ni;
          changed = true;
        }
      }
    }
  }

  /* Build endpoint interference matrix `adj[nend * words]` */
  uint64_t *adj = (uint64_t *)arena_alloc((size_t)(nend * words) * sizeof(uint64_t));
  for (int i = 0; i < fn->nparams; ++i) {
    int e1 = ep_idx[fn->params[i].vreg];
    if (e1 < 0) continue;
    for (int j = i + 1; j < fn->nparams; ++j) {
      int e2 = ep_idx[fn->params[j].vreg];
      if (e2 >= 0) {
        adj[(size_t)e1 * (size_t)words + (size_t)(e2 >> 6)] |= (1ULL << (e2 & 63));
        adj[(size_t)e2 * (size_t)words + (size_t)(e1 >> 6)] |= (1ULL << (e1 & 63));
      }
    }
  }

  uint64_t *live = (uint64_t *)arena_alloc((size_t)words * sizeof(uint64_t));
  for (int b = 0; b < nb; ++b) {
    memcpy(live, out_bv + (size_t)b * (size_t)words, (size_t)words * sizeof(uint64_t));
    for (IrInst *in = bbarr[b]->tail; in; in = in->prev) {
      int de = (in->result >= 0) ? ep_idx[in->result] : -1;
      if (de >= 0) {
        int skip_e = (in->op == IR_COPY && in->args[0].kind == OP_VREG) ? ep_idx[in->args[0].vreg] : -1;
        for (int w = 0; w < words; ++w) {
          uint64_t m = live[w];
          if (skip_e >= 0 && (skip_e >> 6) == w) m &= ~(1ULL << (skip_e & 63));
          adj[(size_t)de * (size_t)words + (size_t)w] |= m;
          while (m) {
            int bit = 0;
            uint64_t t = m;
            while ((t & 1ULL) == 0ULL) { t >>= 1; bit++; }
            int le = (w << 6) + bit;
            adj[(size_t)le * (size_t)words + (size_t)(de >> 6)] |= (1ULL << (de & 63));
            m &= m - 1ULL;
          }
        }
        live[de >> 6] &= ~(1ULL << (de & 63));
      }
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && ep_idx[a.vreg] >= 0) {
          int ae = ep_idx[a.vreg];
          live[ae >> 6] |= (1ULL << (ae & 63));
        }
      }
    }
  }

  /* Greedily coalesce non-interfering Copy pairs */
  int *uf = (int *)arena_alloc((size_t)nend * sizeof(int));
  for (int i = 0; i < nend; ++i) uf[i] = i;

  bool any_merged = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op != IR_COPY || in->result < 0 || in->args[0].kind != OP_VREG) continue;
      int e1 = ep_idx[in->result], e2 = ep_idx[in->args[0].vreg];
      if (e1 < 0 || e2 < 0) continue;
      int r1 = uf_find(uf, e1), r2 = uf_find(uf, e2);
      if (r1 == r2) {
        any_merged = true;
        continue;
      }
      if (adj[(size_t)r1 * (size_t)words + (size_t)(r2 >> 6)] & (1ULL << (r2 & 63))) continue;
      /* Merge r1 into r2 (preserve param vreg as root if either is a param) */
      if (idx_to_v[r1] < idx_to_v[r2]) { int t = r1; r1 = r2; r2 = t; }
      uf[r1] = r2;
      for (int w = 0; w < words; ++w) {
        uint64_t m = adj[(size_t)r1 * (size_t)words + (size_t)w];
        adj[(size_t)r2 * (size_t)words + (size_t)w] |= m;
        while (m) {
          int bit = 0;
          uint64_t t = m;
          while ((t & 1ULL) == 0ULL) { t >>= 1; bit++; }
          int le = (w << 6) + bit;
          adj[(size_t)le * (size_t)words + (size_t)(r2 >> 6)] |= (1ULL << (r2 & 63));
          m &= m - 1ULL;
        }
      }
      any_merged = true;
    }
  }
  if (!any_merged) return;

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in;) {
      IrInst *nxt = in->next;
      if (in->result >= 0 && ep_idx[in->result] >= 0) {
        in->result = idx_to_v[uf_find(uf, ep_idx[in->result])];
      }
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && ep_idx[a.vreg] >= 0) {
          ir_inst_set_arg(in, i, op_vreg(idx_to_v[uf_find(uf, ep_idx[a.vreg])]));
        }
      }
      if (in->op == IR_COPY && in->args[0].kind == OP_VREG && in->args[0].vreg == in->result) {
        ir_remove_inst(bb, in);
      }
      in = nxt;
    }
  }
}

/* Post-SSA empty trampoline jump-threading (eliminates empty `phi.crit` blocks after CopyCoalesce) */
static IrBlock *resolve_empty_br_target(IrBlock *entry, IrBlock *t) {
  int hops = 0;
  while (t && t != entry && t->head && t->head == t->tail && t->head->op == IR_BR &&
         t->head->target_true && t->head->target_true != t && hops++ < 16) {
    t = t->head->target_true;
  }
  return t;
}

void pass_thread_jumps(IrFunc *fn) {
  if (!fn->blocks_head || !fn->blocks_head->next) return;
  IrBlock *entry = fn->blocks_head;
  bool any = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    IrInst *term = bb->tail;
    if (!term) continue;
    if (term->op == IR_BR) {
      IrBlock *nt = resolve_empty_br_target(entry, term->target_true);
      if (nt != term->target_true) {
        term->target_true = nt;
        any = true;
      }
    } else if (term->op == IR_CONDBR) {
      IrBlock *nt = resolve_empty_br_target(entry, term->target_true);
      IrBlock *nf = resolve_empty_br_target(entry, term->target_false);
      if (nt != term->target_true || nf != term->target_false) {
        term->target_true = nt;
        term->target_false = nf;
        any = true;
      }
      if (term->target_true == term->target_false) {
        term->op = IR_BR;
        term->nargs = 0;
        term->target_false = NULL;
        any = true;
      }
    } else if (term->op == IR_SWITCH) {
      IrBlock *nd = resolve_empty_br_target(entry, term->sw_default);
      if (nd != term->sw_default) {
        term->sw_default = nd;
        any = true;
      }
      for (int i = 0; i < term->nsw; ++i) {
        IrBlock *nc = resolve_empty_br_target(entry, term->sw_cases[i].target);
        if (nc != term->sw_cases[i].target) {
          term->sw_cases[i].target = nc;
          any = true;
        }
      }
    }
  }
  if (!any) return;
  ir_rebuild_cfg(fn);

  IrBlock head_dummy;
  head_dummy.next = NULL;
  IrBlock *tail_p = &head_dummy;
  for (IrBlock *bb = fn->blocks_head; bb;) {
    IrBlock *nxt = bb->next;
    if (bb != entry && bb->npreds == 0 && bb->head && bb->head == bb->tail &&
        bb->head->op == IR_BR) {
      bb = nxt;
      continue;
    }
    bb->next = NULL;
    tail_p->next = bb;
    tail_p = bb;
    bb = nxt;
  }
  fn->blocks_head = head_dummy.next;
  fn->blocks_tail = tail_p;
  ir_rebuild_cfg(fn);
}

/* BlockLayout: Loop-depth-aware greedy trace layout maximizing fallthrough edges and sinking
 * cold return/abort blocks to the end of the function. */
void pass_block_layout(IrFunc *fn) {
  if (!fn->blocks_head || !fn->blocks_head->next) return;
  DomInfo dom;
  dom_build(fn, &dom);
  int nb = dom.nblocks;
  if (nb <= 2) return;

  int *loop_depth = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));
  bool *is_cold = (bool *)arena_alloc((size_t)(nb + 1) * sizeof(bool));
  bool *placed = (bool *)arena_alloc((size_t)(nb + 1) * sizeof(bool));
  bool *in_l = (bool *)arena_alloc((size_t)(nb + 1) * sizeof(bool));
  int *lq = (int *)arena_alloc((size_t)(nb + 1) * sizeof(int));

  for (int ti = 0; ti < dom.nrpo; ++ti) {
    IrBlock *t = dom.rpo[ti];
    for (int si = 0; si < t->nsuccs; ++si) {
      IrBlock *h = t->succs[si];
      if (!dom_dominates(&dom, h->id, t->id)) continue;
      memset(in_l, 0, (size_t)nb * sizeof(bool));
      int qh = 0, qt = 0;
      in_l[h->id] = true;
      if (!in_l[t->id]) {
        in_l[t->id] = true;
        lq[qt++] = t->id;
      }
      while (qh < qt) {
        IrBlock *cur = dom.bbarr[lq[qh++]];
        for (int pi = 0; pi < cur->npreds; ++pi) {
          IrBlock *p = cur->preds[pi];
          if (dom.rpo_num[p->id] >= 0 && !in_l[p->id]) {
            in_l[p->id] = true;
            lq[qt++] = p->id;
          }
        }
      }
      for (int b = 0; b < nb; ++b) {
        if (in_l[b]) loop_depth[b]++;
      }
    }
  }

  IrBlock *entry = fn->blocks_head;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (bb != entry && bb->tail && bb->tail->op == IR_RET) {
      int cnt = 0;
      bool abort_call = false;
      for (IrInst *in = bb->head; in; in = in->next) {
        cnt++;
        if (in->op == IR_CALL && !in->indirect && in->callee &&
            (strcmp(in->callee, "abort") == 0 || strcmp(in->callee, "exit") == 0))
          abort_call = true;
      }
      if (abort_call || (cnt <= 2 && bb->npreds == 1)) is_cold[bb->id] = true;
    }
  }

  IrBlock **order = (IrBlock **)arena_alloc((size_t)(nb + 1) * sizeof(IrBlock *));
  int nord = 0;
  IrBlock *cur = entry;
  placed[cur->id] = true;
  order[nord++] = cur;

  while (nord < dom.nrpo) {
    /* 1. Try extending fallthrough trace from `cur` */
    IrBlock *best = NULL;
    int best_score = -1000000;
    int cur_d = loop_depth[cur->id];
    IrInst *term = cur->tail;
    if (term && (term->op == IR_BR || term->op == IR_CONDBR)) {
      IrBlock *cands[2] = {term->target_false, term->target_true};
      int ncand = (term->op == IR_CONDBR) ? 2 : 1;
      if (ncand == 1) cands[0] = term->target_true;
      for (int ci = 0; ci < ncand; ++ci) {
        IrBlock *s = cands[ci];
        if (!s || placed[s->id] || is_cold[s->id] || dom.rpo_num[s->id] < 0) continue;
        int sd = loop_depth[s->id];
        int sc = sd * 100;
        if (sd >= cur_d) sc += 500;
        if (s->npreds == 1) sc += 40;
        if (dom.rpo_num[s->id] > dom.rpo_num[cur->id]) sc += 20;
        if (ci == 0) sc += 5; /* slightly prefer target_false fallthrough on CondBr */
        if (sc > best_score) {
          best_score = sc;
          best = s;
        }
      }
    }

    /* 2. If trace ended, pick unplaced non-cold block keeping active inner loops contiguous */
    if (!best) {
      int best_rpo_sc = -1000000;
      for (int ri = 0; ri < dom.nrpo; ++ri) {
        IrBlock *b = dom.rpo[ri];
        if (placed[b->id] || is_cold[b->id]) continue;
        bool has_placed_pred = false;
        bool all_fwd_placed = true;
        for (int pi = 0; pi < b->npreds; ++pi) {
          IrBlock *p = b->preds[pi];
          if (placed[p->id]) has_placed_pred = true;
          else if (dom.rpo_num[p->id] >= 0 && dom.rpo_num[p->id] < dom.rpo_num[b->id])
            all_fwd_placed = false;
        }
        int sc = loop_depth[b->id] * 200 + (has_placed_pred ? 100 : 0) +
                 (all_fwd_placed ? 50 : 0) - ri;
        if (sc > best_rpo_sc) {
          best_rpo_sc = sc;
          best = b;
        }
      }
    }
    if (!best) break;
    placed[best->id] = true;
    order[nord++] = best;
    cur = best;
  }

  /* Append cold & any remaining blocks */
  for (int ri = 0; ri < dom.nrpo; ++ri) {
    IrBlock *b = dom.rpo[ri];
    if (!placed[b->id]) {
      placed[b->id] = true;
      order[nord++] = b;
    }
  }
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    if (!placed[bb->id]) {
      placed[bb->id] = true;
      order[nord++] = bb;
    }
  }

  for (int i = 0; i < nord; ++i) {
    order[i]->next = (i + 1 < nord) ? order[i + 1] : NULL;
  }
  fn->blocks_head = order[0];
  fn->blocks_tail = order[nord - 1];
  ir_rebuild_cfg(fn);
}
