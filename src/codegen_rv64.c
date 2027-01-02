#include "cc98.h"

#define RV_NUM_CALLER 4
#define RV_NUM_CALLEE 11
#define RV_NUM_ALL    15

static const char *const k_rv_regs[RV_NUM_ALL] = {
    "t3", "t4", "t5", "t6", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11"};

typedef struct RVCtx RVCtx;
struct RVCtx {
  const IrFunc *fn;
  RegAlloc ra;
  int *alloca_off;
  int *spill_off;
  int call_save_off[RV_NUM_CALLER];
  int saved_regs[RV_NUM_CALLEE];
  int nsaved_regs;
  int frame_size;
  int vararg_off;
  int num_gp_params;
  int ret2_save_off;
  int ra_off;
  int s0_off;
  int saved_base_off;
  bool frameless;
  bool has_dyn_alloca;
};

static bool fits_rv_imm12(int64_t v) { return v >= -2048 && v <= 2047; }

static void rv_adjust_sp(int delta, StrBuf *os) {
  if (delta == 0) return;
  if (fits_rv_imm12(delta)) sb_printf(os, "  addi sp, sp, %d\n", delta);
  else sb_printf(os, "  li t2, %d\n  add sp, sp, t2\n", delta);
}

static void rv_addr_fp(const char *rd, int pos_below_s0, StrBuf *os) {
  int off = -pos_below_s0;
  if (fits_rv_imm12(off)) sb_printf(os, "  addi %s, s0, %d\n", rd, off);
  else sb_printf(os, "  li %s, %d\n  add %s, s0, %s\n", rd, off, rd, rd);
}

static void rv_store_fp(const char *rs, int pos_below_s0, StrBuf *os) {
  int off = -pos_below_s0;
  if (fits_rv_imm12(off)) sb_printf(os, "  sd %s, %d(s0)\n", rs, off);
  else sb_printf(os, "  li t2, %d\n  add t2, s0, t2\n  sd %s, 0(t2)\n", off, rs);
}

static void rv_load_fp(const char *rd, int pos_below_s0, StrBuf *os) {
  int off = -pos_below_s0;
  if (fits_rv_imm12(off)) sb_printf(os, "  ld %s, %d(s0)\n", rd, off);
  else sb_printf(os, "  li t2, %d\n  add t2, s0, t2\n  ld %s, 0(t2)\n", off, rd);
}

static const char *rv_phys_vreg(const RVCtx *c, int v) {
  if (v < 0 || v >= c->ra.nvregs || c->alloca_off[v] != 0) return NULL;
  int r = c->ra.reg_of[v];
  return r >= 0 ? k_rv_regs[r] : NULL;
}

static const char *rv_phys_op(const RVCtx *c, IrOperand op) {
  return op.kind == OP_VREG ? rv_phys_vreg(c, op.vreg) : NULL;
}

static void rv_load_op(const RVCtx *c, IrOperand op, const char *rd, StrBuf *os) {
  if (op.kind == OP_IMM) {
    sb_printf(os, "  li %s, %lld\n", rd, (long long)op.imm);
  } else if (op.kind == OP_GLOBAL) {
    sb_printf(os, "  lla %s, %s\n", rd, op.global_name);
  } else if (op.kind == OP_VREG) {
    if (c->alloca_off[op.vreg] != 0) {
      rv_addr_fp(rd, c->alloca_off[op.vreg], os);
    } else {
      int r = c->ra.reg_of[op.vreg];
      if (r >= 0) {
        if (strcmp(k_rv_regs[r], rd) != 0) sb_printf(os, "  mv %s, %s\n", rd, k_rv_regs[r]);
      } else {
        rv_load_fp(rd, c->spill_off[op.vreg], os);
      }
    }
  }
}

static void rv_store_vreg(const RVCtx *c, int v, const char *rs, StrBuf *os) {
  if (v < 0 || v >= c->ra.nvregs) return;
  int r = c->ra.reg_of[v];
  if (r >= 0) {
    if (strcmp(k_rv_regs[r], rs) != 0) sb_printf(os, "  mv %s, %s\n", k_rv_regs[r], rs);
  } else if (c->spill_off[v] != 0) {
    rv_store_fp(rs, c->spill_off[v], os);
  }
}

static const char *rv_resolve_dst(const RVCtx *c, int v) {
  const char *p = rv_phys_vreg(c, v);
  return p ? p : "t0";
}

static void rv_finish_dst(const RVCtx *c, int v, const char *rd, StrBuf *os) {
  if (!rv_phys_vreg(c, v)) rv_store_vreg(c, v, rd, os);
}

static void rv_emit_bin(const RVCtx *c, const char *op, const char *opi, const IrInst *in,
                        StrBuf *os) {
  IrOperand a0 = ir_inst_arg(in, 0), a1 = ir_inst_arg(in, 1);
  const char *rd = rv_resolve_dst(c, in->result);
  const char *r0 = rv_phys_op(c, a0);
  if (!r0) {
    rv_load_op(c, a0, "t0", os);
    r0 = "t0";
  }
  if (opi && a1.kind == OP_IMM && fits_rv_imm12(a1.imm)) {
    sb_printf(os, "  %s %s, %s, %lld\n", opi, rd, r0, (long long)a1.imm);
  } else {
    const char *r1 = rv_phys_op(c, a1);
    if (!r1) {
      rv_load_op(c, a1, "t1", os);
      r1 = "t1";
    }
    sb_printf(os, "  %s %s, %s, %s\n", op, rd, r0, r1);
  }
  rv_finish_dst(c, in->result, rd, os);
}

static void rv_emit_inst(RVCtx *c, const IrInst *in, const IrBlock *next_bb, StrBuf *os) {
  IrOperand a0 = ir_inst_arg(in, 0), a1 = ir_inst_arg(in, 1);
  switch (in->op) {
    case IR_ALLOCA:
      break;
    case IR_DYNALLOCA: {
      rv_load_op(c, a0, "t0", os);
      sb_puts(os, "  addi t0, t0, 15\n  andi t0, t0, -16\n  sub sp, sp, t0\n");
      rv_store_vreg(c, in->result, "sp", os);
      break;
    }
    case IR_LOAD: {
      rv_load_op(c, a0, "t1", os);
      const char *rd = rv_resolve_dst(c, in->result);
      if (in->mem_float32) {
        sb_printf(os, "  flw ft0, 0(t1)\n  fcvt.d.s ft0, ft0\n  fmv.x.d %s, ft0\n", rd);
      } else if (in->mem_width == 1) {
        sb_printf(os, "  %s %s, 0(t1)\n", in->mem_unsigned ? "lbu" : "lb", rd);
      } else if (in->mem_width == 2) {
        sb_printf(os, "  %s %s, 0(t1)\n", in->mem_unsigned ? "lhu" : "lh", rd);
      } else if (in->mem_width == 4) {
        sb_printf(os, "  %s %s, 0(t1)\n", in->mem_unsigned ? "lwu" : "lw", rd);
      } else {
        sb_printf(os, "  ld %s, 0(t1)\n", rd);
      }
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_STORE: {
      rv_load_op(c, a0, "t0", os);
      rv_load_op(c, a1, "t1", os);
      if (in->mem_float32) {
        sb_puts(os, "  fmv.d.x ft0, t0\n  fcvt.s.d ft0, ft0\n  fsw ft0, 0(t1)\n");
      } else if (in->mem_width == 1) sb_puts(os, "  sb t0, 0(t1)\n");
      else if (in->mem_width == 2) sb_puts(os, "  sh t0, 0(t1)\n");
      else if (in->mem_width == 4) sb_puts(os, "  sw t0, 0(t1)\n");
      else sb_puts(os, "  sd t0, 0(t1)\n");
      break;
    }
    case IR_GEP: {
      const char *rd = rv_resolve_dst(c, in->result);
      rv_load_op(c, a0, "t0", os);
      if (a1.kind == OP_IMM && fits_rv_imm12(a1.imm * in->gep_stride)) {
        sb_printf(os, "  addi %s, t0, %lld\n", rd, (long long)(a1.imm * in->gep_stride));
      } else {
        rv_load_op(c, a1, "t1", os);
        if (in->gep_stride > 1) {
          sb_printf(os, "  li t2, %d\n  mul t1, t1, t2\n", in->gep_stride);
        }
        sb_printf(os, "  add %s, t0, t1\n", rd);
      }
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_ADD: rv_emit_bin(c, "add", "addi", in, os); break;
    case IR_SUB: {
      if (a1.kind == OP_IMM && fits_rv_imm12(-a1.imm)) {
        const char *rd = rv_resolve_dst(c, in->result);
        rv_load_op(c, a0, "t0", os);
        sb_printf(os, "  addi %s, t0, %lld\n", rd, (long long)(-a1.imm));
        rv_finish_dst(c, in->result, rd, os);
      } else {
        rv_emit_bin(c, "sub", NULL, in, os);
      }
      break;
    }
    case IR_MUL: rv_emit_bin(c, "mul", NULL, in, os); break;
    case IR_SDIV: rv_emit_bin(c, "div", NULL, in, os); break;
    case IR_SREM: rv_emit_bin(c, "rem", NULL, in, os); break;
    case IR_UDIV: rv_emit_bin(c, "divu", NULL, in, os); break;
    case IR_UREM: rv_emit_bin(c, "remu", NULL, in, os); break;
    case IR_AND: rv_emit_bin(c, "and", "andi", in, os); break;
    case IR_OR: rv_emit_bin(c, "or", "ori", in, os); break;
    case IR_XOR: rv_emit_bin(c, "xor", "xori", in, os); break;
    case IR_SHL:
    case IR_ASHR:
    case IR_LSHR: {
      const char *sop = in->op == IR_SHL ? "sll" : (in->op == IR_LSHR ? "srl" : "sra");
      const char *sopi = in->op == IR_SHL ? "slli" : (in->op == IR_LSHR ? "srli" : "srai");
      const char *rd = rv_resolve_dst(c, in->result);
      rv_load_op(c, a0, "t0", os);
      if (a1.kind == OP_IMM) {
        sb_printf(os, "  %s %s, t0, %lld\n", sopi, rd, (long long)(a1.imm & 63));
      } else {
        rv_load_op(c, a1, "t1", os);
        sb_printf(os, "  %s %s, t0, t1\n", sop, rd);
      }
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_NEG: {
      const char *rd = rv_resolve_dst(c, in->result);
      rv_load_op(c, a0, "t0", os);
      sb_printf(os, "  neg %s, t0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_NOT: {
      const char *rd = rv_resolve_dst(c, in->result);
      rv_load_op(c, a0, "t0", os);
      sb_printf(os, "  not %s, t0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_LNOT: {
      const char *rd = rv_resolve_dst(c, in->result);
      rv_load_op(c, a0, "t0", os);
      sb_printf(os, "  seqz %s, t0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_FADD:
    case IR_FSUB:
    case IR_FMUL:
    case IR_FDIV: {
      rv_load_op(c, a0, "t0", os);
      rv_load_op(c, a1, "t1", os);
      sb_puts(os, "  fmv.d.x ft0, t0\n  fmv.d.x ft1, t1\n");
      const char *stem = in->op == IR_FADD ? "fadd" : in->op == IR_FSUB ? "fsub" : in->op == IR_FMUL ? "fmul" : "fdiv";
      if (in->fp32) {
        sb_printf(os, "  fcvt.s.d ft0, ft0\n  fcvt.s.d ft1, ft1\n  %s.s ft0, ft0, ft1\n  fcvt.d.s ft0, ft0\n", stem);
      } else {
        sb_printf(os, "  %s.d ft0, ft0, ft1\n", stem);
      }
      const char *rd = rv_resolve_dst(c, in->result);
      sb_printf(os, "  fmv.x.d %s, ft0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_FNEG: {
      rv_load_op(c, a0, "t0", os);
      const char *rd = rv_resolve_dst(c, in->result);
      sb_printf(os, "  fmv.d.x ft0, t0\n  fneg.d ft0, ft0\n  fmv.x.d %s, ft0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_SITOFP:
    case IR_UITOFP: {
      rv_load_op(c, a0, "t0", os);
      sb_printf(os, "  fcvt.%s.%s ft0, t0\n", in->fp32 ? "s" : "d", in->op == IR_UITOFP ? "lu" : "l");
      if (in->fp32) sb_puts(os, "  fcvt.d.s ft0, ft0\n");
      const char *rd = rv_resolve_dst(c, in->result);
      sb_printf(os, "  fmv.x.d %s, ft0\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_FPTOSI:
    case IR_FPTOUI: {
      rv_load_op(c, a0, "t0", os);
      const char *rd = rv_resolve_dst(c, in->result);
      sb_printf(os, "  fmv.d.x ft0, t0\n  fcvt.%s.d %s, ft0, rtz\n", in->op == IR_FPTOUI ? "lu" : "l", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_F32ROUND:
    case IR_F32PACK:
    case IR_F32UNPACK: {
      rv_load_op(c, a0, "t0", os);
      sb_puts(os, in->op == IR_F32UNPACK ? "  fmv.w.x ft0, t0\n" : "  fmv.d.x ft0, t0\n");
      if (in->op != IR_F32UNPACK) sb_puts(os, "  fcvt.s.d ft0, ft0\n");
      if (in->op != IR_F32PACK) sb_puts(os, "  fcvt.d.s ft0, ft0\n");
      sb_puts(os, "  fmv.x.d t0, ft0\n");
      rv_store_vreg(c, in->result, "t0", os);
      break;
    }
    case IR_FCMP: {
      rv_load_op(c, a0, "t0", os);
      rv_load_op(c, a1, "t1", os);
      sb_puts(os, "  fmv.d.x ft0, t0\n  fmv.d.x ft1, t1\n");
      const char *rd = rv_resolve_dst(c, in->result);
      switch (in->pred) {
        case ICMP_EQ: sb_printf(os, "  feq.d %s, ft0, ft1\n", rd); break;
        case ICMP_NE: sb_printf(os, "  feq.d %s, ft0, ft1\n  xori %s, %s, 1\n", rd, rd, rd); break;
        case ICMP_LT:
        case ICMP_ULT: sb_printf(os, "  flt.d %s, ft0, ft1\n", rd); break;
        case ICMP_LE:
        case ICMP_ULE: sb_printf(os, "  fle.d %s, ft0, ft1\n", rd); break;
        case ICMP_GT:
        case ICMP_UGT: sb_printf(os, "  flt.d %s, ft1, ft0\n", rd); break;
        case ICMP_GE:
        case ICMP_UGE: sb_printf(os, "  fle.d %s, ft1, ft0\n", rd); break;
      }
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_ICMP: {
      rv_load_op(c, a0, "t0", os);
      rv_load_op(c, a1, "t1", os);
      const char *rd = rv_resolve_dst(c, in->result);
      switch (in->pred) {
        case ICMP_EQ: sb_printf(os, "  sub %s, t0, t1\n  seqz %s, %s\n", rd, rd, rd); break;
        case ICMP_NE: sb_printf(os, "  sub %s, t0, t1\n  snez %s, %s\n", rd, rd, rd); break;
        case ICMP_LT: sb_printf(os, "  slt %s, t0, t1\n", rd); break;
        case ICMP_GT: sb_printf(os, "  slt %s, t1, t0\n", rd); break;
        case ICMP_LE: sb_printf(os, "  slt %s, t1, t0\n  xori %s, %s, 1\n", rd, rd, rd); break;
        case ICMP_GE: sb_printf(os, "  slt %s, t0, t1\n  xori %s, %s, 1\n", rd, rd, rd); break;
        case ICMP_ULT: sb_printf(os, "  sltu %s, t0, t1\n", rd); break;
        case ICMP_UGT: sb_printf(os, "  sltu %s, t1, t0\n", rd); break;
        case ICMP_ULE: sb_printf(os, "  sltu %s, t1, t0\n  xori %s, %s, 1\n", rd, rd, rd); break;
        case ICMP_UGE: sb_printf(os, "  sltu %s, t0, t1\n  xori %s, %s, 1\n", rd, rd, rd); break;
      }
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_SELECT: {
      IrOperand a2 = ir_inst_arg(in, 2);
      rv_load_op(c, a0, "t0", os);
      rv_load_op(c, a1, "t1", os);
      rv_load_op(c, a2, "t2", os);
      const char *rd = rv_resolve_dst(c, in->result);
      sb_printf(os, "  snez t0, t0\n  neg t0, t0\n  xor t1, t1, t2\n  and t1, t1, t0\n  xor %s, t2, t1\n", rd);
      rv_finish_dst(c, in->result, rd, os);
      break;
    }
    case IR_COPY: {
      const char *dp = rv_phys_vreg(c, in->result);
      if (dp) rv_load_op(c, a0, dp, os);
      else {
        rv_load_op(c, a0, "t0", os);
        rv_store_vreg(c, in->result, "t0", os);
      }
      break;
    }
    case IR_BR:
      if (in->target_true != next_bb) sb_printf(os, "  j .L%s_%s\n", c->fn->name, in->target_true->name);
      break;
    case IR_CONDBR: {
      rv_load_op(c, a0, "t0", os);
      if (in->target_true == next_bb && in->target_false != next_bb) {
        sb_printf(os, "  beqz t0, .L%s_%s\n", c->fn->name, in->target_false->name);
      } else {
        sb_printf(os, "  bnez t0, .L%s_%s\n", c->fn->name, in->target_true->name);
        if (in->target_false != next_bb) sb_printf(os, "  j .L%s_%s\n", c->fn->name, in->target_false->name);
      }
      break;
    }
    case IR_SWITCH: {
      rv_load_op(c, a0, "t0", os);
      for (int i = 0; i < in->nsw; ++i) {
        sb_printf(os, "  li t1, %lld\n  beq t0, t1, .L%s_%s\n", (long long)in->sw_cases[i].val,
                  c->fn->name, in->sw_cases[i].target->name);
      }
      sb_printf(os, "  j .L%s_%s\n", c->fn->name, in->sw_default->name);
      break;
    }
    case IR_RET: {
      if (c->fn->ret2 != 0 && in->nargs >= 2) {
        bool f0 = c->fn->ret_float, f1 = (c->fn->ret2 == 2);
        if (!f0 && !f1) {
          rv_load_op(c, a0, "a0", os);
          rv_load_op(c, a1, "a1", os);
        } else if (f0 && f1) {
          rv_load_op(c, a0, "t0", os);
          sb_puts(os, "  fmv.d.x fa0, t0\n");
          rv_load_op(c, a1, "t0", os);
          sb_puts(os, "  fmv.d.x fa1, t0\n");
        } else if (!f0 && f1) {
          rv_load_op(c, a1, "t0", os);
          sb_puts(os, "  fmv.d.x fa0, t0\n");
          rv_load_op(c, a0, "a0", os);
        } else {
          rv_load_op(c, a0, "t0", os);
          sb_puts(os, "  fmv.d.x fa0, t0\n");
          rv_load_op(c, a1, "a0", os);
        }
      } else if (in->nargs >= 1) {
        if (c->fn->ret_float) {
          rv_load_op(c, a0, "t0", os);
          sb_puts(os, "  fmv.d.x fa0, t0\n");
        } else {
          rv_load_op(c, a0, "a0", os);
        }
      }
      if (!c->frameless) {
        for (int i = 0; i < c->nsaved_regs; ++i) {
          rv_load_fp(k_rv_regs[c->saved_regs[i]], c->saved_base_off + i * 8, os);
        }
        sb_puts(os, "  mv sp, s0\n");
        rv_load_fp("ra", c->ra_off, os);
        rv_load_fp("s0", c->s0_off, os);
      }
      sb_puts(os, "  ret\n");
      break;
    }
    case IR_VASTART: {
      rv_load_op(c, a0, "t0", os);
      int start_off = c->vararg_off - 8 * c->num_gp_params;
      rv_addr_fp("t1", start_off, os);
      sb_puts(os, "  sd t1, 0(t0)\n");
      break;
    }
    case IR_CALLRET2: {
      rv_load_fp("t0", c->ret2_save_off, os);
      rv_store_vreg(c, in->result, "t0", os);
      break;
    }
    case IR_CALL: {
      uint32_t mask = regalloc_call_mask(&c->ra, in);
      for (int r = 0; r < RV_NUM_CALLER; ++r) {
        if (mask & (1u << r)) rv_store_fp(k_rv_regs[r], c->call_save_off[r], os);
      }
      static const char *const aregs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
      static const char *const fregs[8] = {"fa0", "fa1", "fa2", "fa3", "fa4", "fa5", "fa6", "fa7"};
      int first = in->indirect ? 1 : 0;
      int gp_i[10], fp_i[10];
      int *stk_i = (int *)arena_alloc((size_t)(in->nargs + 1) * sizeof(int));
      int ngp = 0, nfp = 0, nstk = 0;
      for (int i = first; i < in->nargs; ++i) {
        int ai = i - first;
        bool is_f = (ai < in->ncall_meta) && in->arg_float[ai];
        bool f_stk = (ai < in->ncall_meta) && in->arg_stack[ai];
        if (f_stk) stk_i[nstk++] = i;
        else if (is_f && nfp < 8) fp_i[nfp++] = i;
        else if (!is_f && ngp < 8) gp_i[ngp++] = i;
        else stk_i[nstk++] = i;
      }
      int stk_bytes = ((nstk * 8 + 15) / 16) * 16;
      if (stk_bytes > 0) {
        rv_adjust_sp(-stk_bytes, os);
        for (int s = 0; s < nstk; ++s) {
          rv_load_op(c, ir_inst_arg(in, stk_i[s]), "t0", os);
          sb_printf(os, "  sd t0, %d(sp)\n", s * 8);
        }
      }
      for (int i = 0; i < ngp; ++i) rv_load_op(c, ir_inst_arg(in, gp_i[i]), aregs[i], os);
      for (int i = 0; i < nfp; ++i) {
        rv_load_op(c, ir_inst_arg(in, fp_i[i]), "t0", os);
        sb_printf(os, "  fmv.d.x %s, t0\n", fregs[i]);
      }
      if (in->indirect) {
        rv_load_op(c, ir_inst_arg(in, 0), "t1", os);
        sb_puts(os, "  jalr ra, t1, 0\n");
      } else {
        sb_printf(os, "  call %s\n", in->callee);
      }
      if (stk_bytes > 0) rv_adjust_sp(stk_bytes, os);

      if (in->ret2 == 1) {
        rv_store_fp(in->ret_float ? "a0" : "a1", c->ret2_save_off, os);
      } else if (in->ret2 == 2) {
        sb_printf(os, "  fmv.x.d t0, %s\n", in->ret_float ? "fa1" : "fa0");
        rv_store_fp("t0", c->ret2_save_off, os);
      }

      if (in->result >= 0) {
        if (in->ret_float) {
          sb_puts(os, "  fmv.x.d a0, fa0\n");
        } else {
          switch (in->ret_ext) {
            case 1: sb_puts(os, "  slli a0, a0, 56\n  srai a0, a0, 56\n"); break;
            case 2: sb_puts(os, "  andi a0, a0, 255\n"); break;
            case 3: sb_puts(os, "  slli a0, a0, 48\n  srai a0, a0, 48\n"); break;
            case 4: sb_puts(os, "  slli a0, a0, 48\n  srli a0, a0, 48\n"); break;
            case 5: sb_puts(os, "  sext.w a0, a0\n"); break;
            case 6: sb_puts(os, "  slli a0, a0, 32\n  srli a0, a0, 32\n"); break;
            default: break;
          }
        }
        rv_store_vreg(c, in->result, "a0", os);
      }
      for (int r = 0; r < RV_NUM_CALLER; ++r) {
        if (mask & (1u << r)) rv_load_fp(k_rv_regs[r], c->call_save_off[r], os);
      }
      break;
    }
    case IR_PHI:
    case IR_VZERO128:
    case IR_VBCAST32:
    case IR_VLOAD128:
    case IR_VSTORE128:
    case IR_VADD32:
    case IR_VSUB32:
    case IR_VMUL32:
    case IR_VPAND128:
    case IR_VPOR128:
    case IR_VPXOR128:
    case IR_VPSLLD_IMM:
      break;
  }
}

void emit_rv64_module(IrModule *mod, StrBuf *out, bool dump_ra, PtrVec *out_json_ra) {
  sb_puts(out, ".option nopic\n");
  if (mod->strings_head) {
    sb_puts(out, ".section .rodata\n");
    for (IrString *s = mod->strings_head; s; s = s->next) {
      sb_printf(out, "%s:\n  .asciz %s\n", s->label, s->escaped);
    }
    sb_putc(out, '\n');
  }
  if (mod->globals_head) {
    for (IrGlobal *g = mod->globals_head; g; g = g->next) {
      sb_puts(out, g->has_init ? ".section .data\n" : ".section .bss\n");
      if (!g->is_static) sb_printf(out, ".globl %s\n", g->name);
      sb_printf(out, ".balign %d\n.type %s, @object\n.size %s, %d\n%s:\n", g->align, g->name,
                g->name, g->size, g->name);
      if (!g->has_init) {
        sb_printf(out, "  .zero %d\n", g->size);
      } else {
        int emitted = 0;
        for (int i = 0; i < g->nitems; ++i) {
          const IrDataItem *d = &g->items[i];
          if (d->kind == DATA_INT) {
            const char *dir = d->size == 1 ? ".byte" : d->size == 2 ? ".half" : d->size == 4 ? ".word" : ".dword";
            sb_printf(out, "  %s %lld\n", dir, (long long)d->val);
          } else if (d->kind == DATA_SYM) {
            if (d->val > 0) sb_printf(out, "  .dword %s+%lld\n", d->sym, (long long)d->val);
            else if (d->val < 0) sb_printf(out, "  .dword %s%lld\n", d->sym, (long long)d->val);
            else sb_printf(out, "  .dword %s\n", d->sym);
          } else {
            sb_printf(out, "  .zero %d\n", d->size);
          }
          emitted += d->size;
        }
        if (emitted < g->size) sb_printf(out, "  .zero %d\n", g->size - emitted);
      }
    }
    sb_putc(out, '\n');
  }

  sb_puts(out, ".section .text\n.align 2\n");
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    RVCtx c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.ra = regalloc_run(fn, RV_NUM_CALLER, RV_NUM_CALLEE, 0, NULL, NULL);
    if (dump_ra) regalloc_dump(fn, &c.ra, k_rv_regs);

    for (int r = RV_NUM_CALLER; r < RV_NUM_ALL; ++r) {
      if (c.ra.used_callee_mask & (1u << r)) c.saved_regs[c.nsaved_regs++] = r;
    }

    c.vararg_off = fn->is_variadic ? 64 : 0;
    for (int i = 0; i < fn->nparams; ++i) {
      if (!fn->params[i].is_float) c.num_gp_params++;
    }
    c.ra_off = c.vararg_off + 8;
    c.s0_off = c.vararg_off + 16;
    c.saved_base_off = c.vararg_off + 24;
    int local_top = c.s0_off + c.nsaved_regs * 8;

    bool has_call = false, has_ret2 = false, any_alloca = false, any_spill = false;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_CALL) {
          has_call = true;
          if (in->ret2 != 0) has_ret2 = true;
        }
        if (in->op == IR_CALLRET2) has_ret2 = true;
        if (in->op == IR_DYNALLOCA) c.has_dyn_alloca = true;
      }
    }
    if (has_ret2) {
      local_top += 8;
      c.ret2_save_off = local_top;
    }
    for (int r = 0; r < RV_NUM_CALLER; ++r) {
      if (c.ra.call_save_mask & (1u << r)) {
        local_top += 8;
        c.call_save_off[r] = local_top;
      }
    }
    c.alloca_off = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
    c.spill_off = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
    for (int i = 0; i < fn->nparams; ++i) {
      int pv = fn->params[i].vreg;
      if (c.ra.reg_of[pv] < 0 && c.spill_off[pv] == 0) {
        local_top += 8;
        c.spill_off[pv] = local_top;
        any_spill = true;
      }
    }
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *in = bb->head; in; in = in->next) {
        if (in->op == IR_ALLOCA) {
          if (c.alloca_off[in->result] == 0) {
            int bytes = in->alloc_slots * 8;
            int al = in->alloc_align >= 8 ? in->alloc_align : 8;
            local_top = (local_top + bytes + al - 1) & ~(al - 1);
            c.alloca_off[in->result] = local_top;
            any_alloca = true;
          }
        } else if (in->result >= 0 && c.ra.reg_of[in->result] < 0 && c.spill_off[in->result] == 0) {
          local_top += 8;
          c.spill_off[in->result] = local_top;
          any_spill = true;
        }
      }
    }

    c.frame_size = ((local_top + 15) / 16) * 16;
    c.frameless = !has_call && !c.has_dyn_alloca && !fn->is_variadic && c.nsaved_regs == 0 &&
                  !any_alloca && !any_spill && fn->nparams <= 8;

    if (!fn->is_static) sb_printf(out, ".globl %s\n", fn->name);
    sb_printf(out, ".type %s, @function\n%s:\n", fn->name, fn->name);
    if (!c.frameless) {
      rv_adjust_sp(-c.frame_size, out);
      if (fits_rv_imm12(c.frame_size)) sb_printf(out, "  addi t0, sp, %d\n", c.frame_size);
      else sb_printf(out, "  li t0, %d\n  add t0, sp, t0\n", c.frame_size);
      if (fn->is_variadic) {
        static const char *const vr[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
        for (int i = 0; i < 8; ++i) sb_printf(out, "  sd %s, %d(t0)\n", vr[i], -64 + i * 8);
      }
      sb_printf(out, "  sd ra, %d(t0)\n  sd s0, %d(t0)\n  mv s0, t0\n", -c.ra_off, -c.s0_off);
      for (int i = 0; i < c.nsaved_regs; ++i) {
        rv_store_fp(k_rv_regs[c.saved_regs[i]], c.saved_base_off + i * 8, out);
      }
    }

    static const char *const aregs[8] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7"};
    static const char *const fregs[8] = {"fa0", "fa1", "fa2", "fa3", "fa4", "fa5", "fa6", "fa7"};
    int gp_i = 0, fp_i = 0, stk_i = 0;
    for (int i = 0; i < fn->nparams; ++i) {
      const IrParam *p = &fn->params[i];
      if (!p->on_stack && p->is_float && fp_i < 8) {
        sb_printf(out, "  fmv.x.d t0, %s\n", fregs[fp_i++]);
        rv_store_vreg(&c, p->vreg, "t0", out);
      } else if (!p->on_stack && !p->is_float && gp_i < 8) {
        rv_store_vreg(&c, p->vreg, aregs[gp_i++], out);
      } else {
        sb_printf(out, "  ld t0, %d(s0)\n", stk_i++ * 8);
        rv_store_vreg(&c, p->vreg, "t0", out);
      }
    }

    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      sb_printf(out, ".L%s_%s:\n", fn->name, bb->name);
      for (IrInst *in = bb->head; in; in = in->next) {
        rv_emit_inst(&c, in, bb->next, out);
      }
    }
    sb_putc(out, '\n');

    if (out_json_ra) {
      StrBuf jb;
      sb_init(&jb);
      int in_r = 0, sp_r = 0;
      for (int v = 0; v < c.ra.nvregs; ++v) {
        if (c.ra.reg_of[v] >= 0) in_r++;
        else if (c.ra.is_spilled[v]) sp_r++;
      }
      sb_printf(&jb, "    {\"name\": \"%s\", \"numRegs\": %d, \"inRegs\": %d, \"spilled\": %d, \"intervals\": [\n",
                fn->name, RV_NUM_ALL, in_r, sp_r);
      for (int i = 0; i < c.ra.nintervals; ++i) {
        const LiveIv *iv = &c.ra.intervals[i];
        int r = c.ra.reg_of[iv->vreg];
        sb_printf(&jb,
                  "      {\"vreg\": %d, \"start\": %d, \"end\": %d, \"segments\": %d, "
                  "\"crossesCall\": %s, \"reg\": \"%s\"}%s\n",
                  iv->vreg, iv->start, iv->end, iv->segments, iv->crosses_call ? "true" : "false",
                  r >= 0 ? k_rv_regs[r] : "SPILL", (i + 1 < c.ra.nintervals) ? "," : "");
      }
      sb_puts(&jb, "    ]}");
      pvec_push(out_json_ra, arena_strndup(jb.data, jb.len));
      sb_free(&jb);
    }
  }
}
