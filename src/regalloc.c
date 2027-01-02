#include "cc98.h"

typedef struct SpanPair SpanPair;
struct SpanPair {
  int first;
  int last;
};

typedef struct VRegRange VRegRange;
struct VRegRange {
  LiveIv iv;
  SpanPair *spans;
  int nspans;
  int span_cap;
  const IrInst **calls;
  int ncalls;
  int call_cap;
  int hint;
  unsigned int fp_kinds; /* bit 0 = f32, bit 1 = f64 */
  bool has_fp_op;
  double references;
  double call_cost;
  double call_saves;
  int length;
};

static void range_add_span(VRegRange *r, int first, int last) {
  if (r->nspans >= r->span_cap) {
    int nc = r->span_cap == 0 ? 4 : r->span_cap * 2;
    r->spans = (SpanPair *)arena_realloc(r->spans, (size_t)r->span_cap * sizeof(SpanPair),
                                         (size_t)nc * sizeof(SpanPair));
    r->span_cap = nc;
  }
  r->spans[r->nspans].first = first;
  r->spans[r->nspans].last = last;
  r->nspans++;
  r->length += (last - first + 1);
  int is = (first + 1) / 2 - 1;
  int ie = (last + 1) / 2 - 1;
  if (is < r->iv.start) r->iv.start = is;
  if (ie > r->iv.end) r->iv.end = ie;
}

static void range_add_call(VRegRange *r, const IrInst *call) {
  if (r->ncalls >= r->call_cap) {
    int nc = r->call_cap == 0 ? 4 : r->call_cap * 2;
    r->calls = (const IrInst **)arena_realloc(r->calls, (size_t)r->call_cap * sizeof(IrInst *),
                                              (size_t)nc * sizeof(IrInst *));
    r->call_cap = nc;
  }
  r->calls[r->ncalls++] = call;
}

static int ctz32_u(uint32_t x) {
  int n = 0;
  while ((x & 1u) == 0u) {
    x >>= 1;
    n++;
  }
  return n;
}

RegAlloc regalloc_run(IrFunc *fn, int num_caller, int num_callee, int num_fp, const bool *skip_vreg,
                      const bool *is_remat) {
  RegAlloc res;
  memset(&res, 0, sizeof(res));
  int nv = fn->next_vreg;
  res.nvregs = nv;
  res.reg_of = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
  res.is_spilled = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  for (int i = 0; i <= nv; ++i) res.reg_of[i] = -1;
  if (!fn->blocks_head || nv == 0) return res;

  ir_rebuild_cfg(fn);
  int nblocks = fn->nblocks;
  IrBlock **bbarr = (IrBlock **)arena_alloc((size_t)nblocks * sizeof(IrBlock *));
  int *bb_start = (int *)arena_alloc((size_t)nblocks * sizeof(int));
  int *bb_end = (int *)arena_alloc((size_t)nblocks * sizeof(int));
  bool *is_alloca = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  bool *is_vec = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  if (skip_vreg) {
    for (int v = 0; v < nv; ++v) {
      if (skip_vreg[v]) is_alloca[v] = true;
    }
  }

  int cur_pos = 0;
  int bi = 0;
  bool any_vec = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next, ++bi) {
    bbarr[bi] = bb;
    bb_start[bi] = cur_pos;
    for (IrInst *in = bb->head; in; in = in->next) {
      in->uid = cur_pos++;
      if (in->op == IR_ALLOCA && in->result >= 0) is_alloca[in->result] = true;
      if (ir_op_is_vec(in->op)) {
        any_vec = true;
        if (in->result >= 0 && in->result < nv) is_vec[in->result] = true;
        if (in->op == IR_VSTORE128 || in->op == IR_VPSLLD_IMM) {
          if (in->args[0].kind == OP_VREG && in->args[0].vreg >= 0 && in->args[0].vreg < nv)
            is_vec[in->args[0].vreg] = true;
        } else if (in->op >= IR_VADD32 && in->op <= IR_VPXOR128) {
          for (int k = 0; k < 2; ++k) {
            if (in->args[k].kind == OP_VREG && in->args[k].vreg >= 0 && in->args[k].vreg < nv)
              is_vec[in->args[k].vreg] = true;
          }
        }
      }
    }
    bb_end[bi] = cur_pos > bb_start[bi] ? cur_pos - 1 : cur_pos;
  }
  if (any_vec) {
    bool vchg = true;
    while (vchg) {
      vchg = false;
      for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
        for (IrInst *in = bb->head; in; in = in->next) {
          if (in->op == IR_COPY && in->result >= 0 && in->result < nv &&
              in->args[0].kind == OP_VREG && in->args[0].vreg >= 0 && in->args[0].vreg < nv) {
            int dv = in->result, sv = in->args[0].vreg;
            if (is_vec[dv] != is_vec[sv]) {
              is_vec[dv] = is_vec[sv] = true;
              vchg = true;
            }
          }
        }
      }
    }
  }

  /* Dense bitsets for backward liveness */
  int words = (nv + 63) / 64;
  if (words < 1) words = 1;
  uint64_t *use_bv = (uint64_t *)arena_alloc((size_t)(nblocks * words) * sizeof(uint64_t));
  uint64_t *def_bv = (uint64_t *)arena_alloc((size_t)(nblocks * words) * sizeof(uint64_t));
  uint64_t *in_bv = (uint64_t *)arena_alloc((size_t)(nblocks * words) * sizeof(uint64_t));
  uint64_t *out_bv = (uint64_t *)arena_alloc((size_t)(nblocks * words) * sizeof(uint64_t));

  for (int b = 0; b < nblocks; ++b) {
    uint64_t *u = use_bv + (size_t)b * (size_t)words;
    uint64_t *d = def_bv + (size_t)b * (size_t)words;
    for (IrInst *in = bbarr[b]->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && !is_alloca[a.vreg]) {
          int w = a.vreg >> 6, bit = a.vreg & 63;
          if (!(d[w] & (1ULL << bit))) u[w] |= (1ULL << bit);
        }
      }
      if (in->result >= 0 && !is_alloca[in->result]) {
        d[in->result >> 6] |= (1ULL << (in->result & 63));
      }
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (int b = nblocks - 1; b >= 0; --b) {
      uint64_t *u = use_bv + (size_t)b * (size_t)words;
      uint64_t *d = def_bv + (size_t)b * (size_t)words;
      uint64_t *lin = in_bv + (size_t)b * (size_t)words;
      uint64_t *lout = out_bv + (size_t)b * (size_t)words;
      IrBlock *bb = bbarr[b];
      for (int w = 0; w < words; ++w) {
        uint64_t no = 0;
        for (int s = 0; s < bb->nsuccs; ++s) {
          int sid = bb->succs[s]->id;
          no |= in_bv[(size_t)sid * (size_t)words + (size_t)w];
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

  /* Build segmented ranges & loop weights */
  VRegRange *ranges = (VRegRange *)arena_alloc((size_t)nv * sizeof(VRegRange));
  for (int v = 0; v < nv; ++v) {
    ranges[v].iv.vreg = v;
    ranges[v].iv.start = INT_MAX;
    ranges[v].iv.end = -1;
    ranges[v].hint = -1;
    ranges[v].fp_kinds = 3u;
  }
  int *abi_hint = (int *)arena_alloc((size_t)nv * sizeof(int));
  for (int v = 0; v < nv; ++v) abi_hint[v] = -1;
  int gp_p = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    int pv = p->vreg;
    if (pv >= 0 && pv < nv && !is_alloca[pv]) {
      range_add_span(&ranges[pv], 0, 0);
      ranges[pv].fp_kinds = 0u;
    }
    if (p->on_stack || p->is_float) continue;
    int gi = gp_p++;
    if (num_caller == 6 && num_callee == 5 && pv >= 0 && pv < nv) {
      if (gi == 0) abi_hint[pv] = 5;      /* %rdi */
      else if (gi == 1) abi_hint[pv] = 4; /* %rsi */
      else if (gi == 4) abi_hint[pv] = 2; /* %r8  */
      else if (gi == 5) abi_hint[pv] = 3; /* %r9  */
    }
  }

  int *depth_delta = (int *)arena_alloc((size_t)(cur_pos + 3) * sizeof(int));
  for (int b = 0; b < nblocks; ++b) {
    IrBlock *bb = bbarr[b];
    for (int s = 0; s < bb->nsuccs; ++s) {
      int sid = bb->succs[s]->id;
      if (bb_start[sid] <= bb_start[b]) {
        depth_delta[bb_start[sid]]++;
        depth_delta[bb_end[b] + 1]--;
      }
    }
  }

  int *last_slot = (int *)arena_alloc((size_t)nv * sizeof(int));
  int *active_list = (int *)arena_alloc((size_t)nv * sizeof(int));
  for (int v = 0; v < nv; ++v) last_slot[v] = -1;

  const TuneConfig *tune = get_tune_config();
  int depth = 0;
  int total_calls = 0;
  for (int b = 0; b < nblocks; ++b) {
    int start = bb_start[b], end = bb_end[b];
    depth += depth_delta[start];
    int clamped = depth < 0 ? 0 : (depth > 3 ? 3 : depth);
    int weight = 1 << (tune->loop_shift * clamped);

    int nact = 0;
    uint64_t *lout = out_bv + (size_t)b * (size_t)words;
    for (int w = 0; w < words; ++w) {
      uint64_t bits = lout[w];
      while (bits) {
        int bit = 0;
        uint64_t tmp = bits;
        while ((tmp & 1ULL) == 0ULL) {
          tmp >>= 1;
          bit++;
        }
        int v = (w << 6) + bit;
        if (v < nv) {
          last_slot[v] = 2 * end + 2;
          active_list[nact++] = v;
        }
        bits &= bits - 1ULL;
      }
    }

    int pos = end;
    for (IrInst *in = bbarr[b]->tail; in; in = in->prev, --pos) {
      bool arith = (in->op == IR_FADD || in->op == IR_FSUB || in->op == IR_FMUL || in->op == IR_FDIV);
      bool is_fneg = (in->op == IR_FNEG);
      bool is_fcmp = (in->op == IR_FCMP);
      bool is_itof = (in->op == IR_SITOFP || in->op == IR_UITOFP);
      bool is_ftoi = (in->op == IR_FPTOSI || in->op == IR_FPTOUI);
      unsigned int def_fp = arith ? (in->fp32 ? 1u : 2u)
                            : is_fneg ? 2u
                            : is_itof ? (in->fp32 ? 1u : 2u)
                                      : 0u;
      unsigned int use_fp = arith ? (in->fp32 ? 1u : 2u)
                            : (is_fneg || is_fcmp || is_ftoi) ? 2u
                                                              : 0u;
      unsigned int mem_fp = in->mem_float32 ? 1u : (in->mem_width == 8 ? 2u : 0u);
      bool fp_comp = arith || is_fneg || is_fcmp || is_itof || is_ftoi;

      int d = in->result;
      if (d >= 0 && d < nv && !is_alloca[d]) {
        int write_s = 2 * pos + 2;
        int end_s = (last_slot[d] >= 0) ? last_slot[d] : write_s;
        range_add_span(&ranges[d], write_s, end_s);
        ranges[d].references += weight;
        ranges[d].fp_kinds &= (in->op == IR_LOAD ? mem_fp : def_fp);
        if (arith || is_fneg || is_itof) ranges[d].has_fp_op = true;
        if (last_slot[d] >= 0) {
          last_slot[d] = -1;
          for (int k = 0; k < nact; ++k) {
            if (active_list[k] == d) {
              active_list[k] = active_list[--nact];
              break;
            }
          }
        }
      }

      if (in->op == IR_CALL) {
        total_calls++;
        double save_freq = (clamped > 0) ? (double)weight
                           : (b == 0)    ? 1.5
                           : (bbarr[b]->npreds == 1) ? 0.35
                                                     : 0.75;
        for (int k = 0; k < nact; ++k) {
          int lv = active_list[k];
          range_add_call(&ranges[lv], in);
          ranges[lv].call_cost += tune->call_mult * weight;
          ranges[lv].call_saves += save_freq;
        }
      }

      for (int i = 0; i < in->nargs; ++i) {
        IrOperand arg = ir_inst_arg(in, i);
        if (arg.kind != OP_VREG || arg.vreg < 0 || arg.vreg >= nv || is_alloca[arg.vreg]) continue;
        int av = arg.vreg;
        if (last_slot[av] < 0) {
          last_slot[av] = 2 * pos + 1;
          active_list[nact++] = av;
        }
        ranges[av].references += weight;
        bool stored_val = (in->op == IR_STORE && i == 0);
        ranges[av].fp_kinds &= (stored_val ? mem_fp : use_fp);
        if (fp_comp) ranges[av].has_fp_op = true;
        if (in->op == IR_COPY && d >= 0 && d < nv) {
          ranges[av].hint = d;
          ranges[d].hint = av;
        }
      }
    }

    /* Sort active_list ascending (O(N log N) deterministic merge sort via scratch) */
    if (nact > 1) {
      int *tmp = (int *)arena_alloc((size_t)nact * sizeof(int));
      for (int width = 1; width < nact; width *= 2) {
        for (int i = 0; i < nact; i += 2 * width) {
          int l = i, m = (i + width < nact) ? (i + width) : nact;
          int r = (i + 2 * width < nact) ? (i + 2 * width) : nact;
          int p1 = l, p2 = m, w = l;
          while (p1 < m && p2 < r) {
            tmp[w++] = (active_list[p1] <= active_list[p2]) ? active_list[p1++] : active_list[p2++];
          }
          while (p1 < m) tmp[w++] = active_list[p1++];
          while (p2 < r) tmp[w++] = active_list[p2++];
        }
        memcpy(active_list, tmp, (size_t)nact * sizeof(int));
      }
    }
    for (int k = 0; k < nact; ++k) {
      int lv = active_list[k];
      range_add_span(&ranges[lv], 2 * start + 1, last_slot[lv]);
      last_slot[lv] = -1;
    }
  }

  /* Sort active vregs by descending (references^2 / length), tie-break ascending vreg ID */
  int *order = (int *)arena_alloc((size_t)nv * sizeof(int));
  double *scores = (double *)arena_alloc((size_t)nv * sizeof(double));
  int norder = 0;
  for (int v = 0; v < nv; ++v) {
    if (ranges[v].nspans == 0) continue;
    ranges[v].iv.vreg = v;
    ranges[v].iv.crosses_call = (ranges[v].ncalls > 0);
    ranges[v].iv.segments = ranges[v].nspans;
    double ref = ranges[v].references;
    double len = ranges[v].length > 0 ? (double)ranges[v].length : 1.0;
    double sc = (ref * ref) / len;
    if (tune->score_mode == 1) sc = ref / len;
    else if (tune->score_mode == 2) sc = (ref * ref) / (len + 8.0);
    else if (tune->score_mode == 3) sc = (ref * ref * ref) / len;
    else if (tune->score_mode == 4) sc = ref;
    if (is_remat && is_remat[v]) sc *= 0.25;
    scores[v] = sc;
    ranges[v].iv.spill_cost = scores[v];
    order[norder++] = v;
  }

  /* Deterministic O(N log N) bottom-up merge sort by descending score, ascending vreg */
  if (norder > 1) {
    int *tmp = (int *)arena_alloc((size_t)norder * sizeof(int));
    for (int width = 1; width < norder; width *= 2) {
      for (int i = 0; i < norder; i += 2 * width) {
        int l = i, m = (i + width < norder) ? (i + width) : norder;
        int r = (i + 2 * width < norder) ? (i + 2 * width) : norder;
        int p1 = l, p2 = m, w = l;
        while (p1 < m && p2 < r) {
          int v1 = order[p1], v2 = order[p2];
          bool take1 = (scores[v1] > scores[v2]) || (scores[v1] == scores[v2] && v1 < v2);
          tmp[w++] = take1 ? order[p1++] : order[p2++];
        }
        while (p1 < m) tmp[w++] = order[p1++];
        while (p2 < r) tmp[w++] = order[p2++];
      }
      memcpy(order, tmp, (size_t)norder * sizeof(int));
    }
  }

  int num_gpr = num_caller + num_callee;
  uint32_t gpr_mask = (1u << num_gpr) - 1u;
  uint32_t fp_mask = num_fp > 0 ? (((1u << num_fp) - 1u) << num_gpr) : 0u;
  uint32_t caller_mask = (1u << num_caller) - 1u;
  uint32_t *occupied = (uint32_t *)arena_alloc((size_t)(2 * cur_pos + 4) * sizeof(uint32_t));

  res.save_sites = (SaveSite *)arena_alloc((size_t)(total_calls + 1) * sizeof(SaveSite));
  res.nsave_sites = 0;
  res.intervals = (LiveIv *)arena_alloc((size_t)(norder + 1) * sizeof(LiveIv));
  res.nintervals = norder;

  for (int oi = 0; oi < norder; ++oi) {
    int v = order[oi];
    VRegRange *r = &ranges[v];
    res.intervals[oi] = r->iv;

    bool prefer_fp = (num_fp > 0 && r->fp_kinds != 0u && r->has_fp_op && !r->iv.crosses_call);
    uint32_t free_m = is_vec[v] ? (r->iv.crosses_call ? 0u : fp_mask)
                                : (prefer_fp ? (gpr_mask | fp_mask) : gpr_mask);
    for (int s = 0; s < r->nspans && free_m; ++s) {
      int a = r->spans[s].first, b = r->spans[s].last;
      for (int k = a; k <= b && free_m; ++k) free_m &= ~occupied[k];
    }
    if (free_m & fp_mask) free_m &= fp_mask;
    if (r->iv.crosses_call) {
      uint32_t open_callee = free_m & ~caller_mask & res.used_callee_mask;
      uint32_t new_callee = free_m & ~caller_mask & ~res.used_callee_mask;
      uint32_t free_caller = free_m & caller_mask;
      if (is_remat && is_remat[v]) {
        free_m &= ~caller_mask;
      } else if (open_callee != 0) {
        free_m = open_callee;
      } else if (new_callee != 0 && free_caller != 0) {
        double caller_dyn = 2.0 * r->call_saves;
        double callee_dyn =
            2.0 + ((abi_hint[v] >= 0 && (free_caller & (1u << abi_hint[v]))) ? 1.0 : 0.0);
        if (caller_dyn < callee_dyn && r->ncalls <= 3) free_m = free_caller;
        else free_m = new_callee;
      } else if (new_callee != 0) {
        free_m = new_callee;
      } else if (r->references <= r->call_cost) {
        free_m = 0;
      }
    }
    if (!free_m) {
      res.is_spilled[v] = true;
      continue;
    }
    int reg = ctz32_u(free_m);
    if (abi_hint[v] >= 0 && (free_m & (1u << abi_hint[v]))) {
      reg = abi_hint[v];
    } else if (r->hint >= 0 && r->hint < nv && res.reg_of[r->hint] >= 0) {
      int hr = res.reg_of[r->hint];
      if (free_m & (1u << hr)) reg = hr;
    }
    uint32_t rbit = 1u << reg;
    for (int s = 0; s < r->nspans; ++s) {
      for (int k = r->spans[s].first; k <= r->spans[s].last; ++k) occupied[k] |= rbit;
    }
    res.reg_of[v] = reg;
    if (reg >= num_gpr) continue;
    if (reg >= num_caller) {
      res.used_callee_mask |= rbit;
    } else if (r->iv.crosses_call) {
      res.call_save_mask |= rbit;
      for (int c = 0; c < r->ncalls; ++c) {
        const IrInst *ci = r->calls[c];
        bool found = false;
        for (int si = 0; si < res.nsave_sites; ++si) {
          if (res.save_sites[si].call_inst == ci) {
            res.save_sites[si].mask |= rbit;
            found = true;
            break;
          }
        }
        if (!found) {
          res.save_sites[res.nsave_sites].call_inst = ci;
          res.save_sites[res.nsave_sites].mask = rbit;
          res.nsave_sites++;
        }
      }
    }
  }

  /* Deterministic O(N log N) merge sort intervals by start position, then vreg */
  if (res.nintervals > 1) {
    int ni = res.nintervals;
    LiveIv *tmp = (LiveIv *)arena_alloc((size_t)ni * sizeof(LiveIv));
    for (int width = 1; width < ni; width *= 2) {
      for (int i = 0; i < ni; i += 2 * width) {
        int l = i, m = (i + width < ni) ? (i + width) : ni;
        int r = (i + 2 * width < ni) ? (i + 2 * width) : ni;
        int p1 = l, p2 = m, w = l;
        while (p1 < m && p2 < r) {
          LiveIv a = res.intervals[p1], b = res.intervals[p2];
          bool take1 = (a.start < b.start) || (a.start == b.start && a.vreg < b.vreg);
          tmp[w++] = take1 ? res.intervals[p1++] : res.intervals[p2++];
        }
        while (p1 < m) tmp[w++] = res.intervals[p1++];
        while (p2 < r) tmp[w++] = res.intervals[p2++];
      }
      memcpy(res.intervals, tmp, (size_t)ni * sizeof(LiveIv));
    }
  }

  return res;
}

uint32_t regalloc_call_mask(const RegAlloc *ra, const IrInst *call_inst) {
  for (int i = 0; i < ra->nsave_sites; ++i) {
    if (ra->save_sites[i].call_inst == call_inst) return ra->save_sites[i].mask;
  }
  return 0;
}

void regalloc_dump(const IrFunc *fn, const RegAlloc *ra, const char *const *reg_names) {
  int in_regs = 0, spilled = 0, callee_cnt = 0;
  for (int v = 0; v < ra->nvregs; ++v) {
    if (ra->reg_of[v] >= 0) in_regs++;
    else if (ra->is_spilled[v]) spilled++;
  }
  for (uint32_t m = ra->used_callee_mask; m; m &= m - 1u) callee_cnt++;
  fprintf(stderr, "=== RegAlloc @%s (%d in regs, %d spilled, %d callee-saved) ===\n", fn->name,
          in_regs, spilled, callee_cnt);
  for (int i = 0; i < ra->nintervals; ++i) {
    const LiveIv *iv = &ra->intervals[i];
    int r = ra->reg_of[iv->vreg];
    fprintf(stderr, "  %%%d [%d, %d] (%d segments)%s -> %s\n", iv->vreg, iv->start, iv->end,
            iv->segments, iv->crosses_call ? " (crosses-call)" : "",
            r >= 0 ? reg_names[r] : "SPILL");
  }
}
