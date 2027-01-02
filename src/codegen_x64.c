#include "cc98.h"

#define X64_NUM_CALLER 6
#define X64_NUM_CALLEE 5
#define X64_NUM_GPR    11
#define X64_NUM_FP     14
#define X64_NUM_ALL    25

static const char *const k_x64_regs[X64_NUM_ALL] = {
    "%r10",  "%r11",  "%r8",   "%r9",   "%rsi",  "%rdi",  "%rbx",  "%r12",  "%r13",
    "%r14",  "%r15",  "%xmm2", "%xmm3", "%xmm4", "%xmm5", "%xmm6", "%xmm7", "%xmm8",
    "%xmm9", "%xmm10","%xmm11","%xmm12","%xmm13","%xmm14","%xmm15"};

typedef struct X64Ctx X64Ctx;
struct X64Ctx {
  const IrFunc *fn;
  RegAlloc ra;
  StrMap defined_funcs;
  int *alloca_off;
  int *spill_off;
  int call_save_off[X64_NUM_CALLER];
  int saved_regs[X64_NUM_CALLEE];
  int nsaved_regs;
  int saved_bytes;
  int sub_bytes;
  int va_save_off;
  int ret2_save_off;
  int num_gp_params;
  int num_fp_params;
  int num_stack_params;
  bool frameless;
  bool has_dyn_alloca;
  int div_lbl_id;
  int jt_id;
  StrBuf jump_tables;
};

static bool fits_imm32(int64_t v) { return v >= -2147483648LL && v <= 2147483647LL; }

static bool is_pow2_pos(int64_t v, int *out_sh) {
  if (v <= 0 || (v & (v - 1)) != 0) return false;
  int s = 0;
  while ((v >> s) > 1) s++;
  *out_sh = s;
  return true;
}

static const char *cc_suffix(IrCmpPred p) {
  switch (p) {
    case ICMP_EQ: return "e";
    case ICMP_NE: return "ne";
    case ICMP_LT: return "l";
    case ICMP_LE: return "le";
    case ICMP_GT: return "g";
    case ICMP_GE: return "ge";
    case ICMP_ULT: return "b";
    case ICMP_ULE: return "be";
    case ICMP_UGT: return "a";
    case ICMP_UGE: return "ae";
  }
  return "e";
}

static IrCmpPred invert_pred(IrCmpPred p) {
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

static const char *phys_of_vreg(const X64Ctx *c, int v) {
  if (v < 0 || v >= c->ra.nvregs || c->alloca_off[v] != 0) return NULL;
  int r = c->ra.reg_of[v];
  return r >= 0 ? k_x64_regs[r] : NULL;
}

static const char *gpr_of_vreg(const X64Ctx *c, int v) {
  if (v < 0 || v >= c->ra.nvregs || c->alloca_off[v] != 0) return NULL;
  int r = c->ra.reg_of[v];
  return (r >= 0 && r < X64_NUM_GPR) ? k_x64_regs[r] : NULL;
}

static const char *fp_of_vreg(const X64Ctx *c, int v) {
  if (v < 0 || v >= c->ra.nvregs) return NULL;
  int r = c->ra.reg_of[v];
  return (r >= X64_NUM_GPR) ? k_x64_regs[r] : NULL;
}

static const char *gpr_of_op(const X64Ctx *c, IrOperand op) {
  if (op.kind != OP_VREG) return NULL;
  return gpr_of_vreg(c, op.vreg);
}

static const char *sub_reg_name(const char *r, int w);

static void load_op(const X64Ctx *c, IrOperand op, const char *reg, StrBuf *os) {
  if (op.kind == OP_IMM) {
    if (op.imm == 0) {
      const char *r32 = sub_reg_name(reg, 4);
      sb_printf(os, "  xorl %s, %s\n", r32, r32);
    } else if (op.imm > 0 && op.imm <= 2147483647LL) {
      sb_printf(os, "  movl $%lld, %s\n", (long long)op.imm, sub_reg_name(reg, 4));
    } else if (fits_imm32(op.imm)) {
      sb_printf(os, "  movq $%lld, %s\n", (long long)op.imm, reg);
    } else {
      sb_printf(os, "  movabsq $%lld, %s\n", (long long)op.imm, reg);
    }
  } else if (op.kind == OP_GLOBAL) {
    sb_printf(os, "  leaq %s(%%rip), %s\n", op.global_name, reg);
  } else if (op.kind == OP_VREG) {
    if (c->alloca_off[op.vreg] != 0) {
      sb_printf(os, "  leaq -%d(%%rbp), %s\n", c->alloca_off[op.vreg], reg);
    } else {
      int r = c->ra.reg_of[op.vreg];
      if (r >= 0) {
        if (strcmp(k_x64_regs[r], reg) != 0) sb_printf(os, "  movq %s, %s\n", k_x64_regs[r], reg);
      } else {
        sb_printf(os, "  movq -%d(%%rbp), %s\n", c->spill_off[op.vreg], reg);
      }
    }
  }
}

static void store_vreg(const X64Ctx *c, int v, const char *reg, StrBuf *os) {
  if (v < 0 || v >= c->ra.nvregs) return;
  int r = c->ra.reg_of[v];
  if (r >= 0) {
    if (strcmp(k_x64_regs[r], reg) != 0) sb_printf(os, "  movq %s, %s\n", reg, k_x64_regs[r]);
  } else if (c->spill_off[v] != 0) {
    sb_printf(os, "  movq %s, -%d(%%rbp)\n", reg, c->spill_off[v]);
  }
}

static const char *float_op_reg(const X64Ctx *c, IrOperand val, bool single, const char *scratch,
                                StrBuf *os) {
  if (val.kind == OP_VREG) {
    const char *fp = fp_of_vreg(c, val.vreg);
    if (fp) return fp;
  }
  if (single && val.kind == OP_IMM) {
    double d = 0.0;
    memcpy(&d, &val.imm, sizeof(d));
    float f = (float)d;
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    sb_printf(os, "  movl $%u, %%eax\n  movd %%eax, %s\n", bits, scratch);
  } else {
    load_op(c, val, "%rax", os);
    sb_printf(os, "  movq %%rax, %s\n", scratch);
    if (single) sb_printf(os, "  cvtsd2ss %s, %s\n", scratch, scratch);
  }
  return scratch;
}

typedef struct RegMove RegMove;
struct RegMove {
  const char *dst;
  const char *src;
  bool done;
};

static void emit_parallel_moves(RegMove *mvs, int nmvs, StrBuf *os) {
  int rem = nmvs;
  while (rem > 0) {
    int ready = -1;
    for (int i = 0; i < nmvs; ++i) {
      if (mvs[i].done) continue;
      bool needed = false;
      for (int j = 0; j < nmvs; ++j) {
        if (i != j && !mvs[j].done && strcmp(mvs[j].src, mvs[i].dst) == 0) {
          needed = true;
          break;
        }
      }
      if (!needed) {
        ready = i;
        break;
      }
    }
    if (ready >= 0) {
      if (strcmp(mvs[ready].src, mvs[ready].dst) != 0) {
        sb_printf(os, "  movq %s, %s\n", mvs[ready].src, mvs[ready].dst);
      }
      mvs[ready].done = true;
      rem--;
    } else {
      int cyc = -1;
      for (int i = 0; i < nmvs; ++i) {
        if (!mvs[i].done) {
          cyc = i;
          break;
        }
      }
      const char *cdst = mvs[cyc].dst;
      sb_printf(os, "  movq %s, %%rax\n", cdst);
      for (int j = 0; j < nmvs; ++j) {
        if (!mvs[j].done && strcmp(mvs[j].src, cdst) == 0) mvs[j].src = "%rax";
      }
    }
  }
}

static const char *sub_reg_name(const char *r, int w) {
  if (strcmp(r, "%r10") == 0) return w == 4 ? "%r10d" : (w == 2 ? "%r10w" : "%r10b");
  if (strcmp(r, "%r11") == 0) return w == 4 ? "%r11d" : (w == 2 ? "%r11w" : "%r11b");
  if (strcmp(r, "%r8") == 0) return w == 4 ? "%r8d" : (w == 2 ? "%r8w" : "%r8b");
  if (strcmp(r, "%r9") == 0) return w == 4 ? "%r9d" : (w == 2 ? "%r9w" : "%r9b");
  if (strcmp(r, "%rsi") == 0) return w == 4 ? "%esi" : (w == 2 ? "%si" : "%sil");
  if (strcmp(r, "%rdi") == 0) return w == 4 ? "%edi" : (w == 2 ? "%di" : "%dil");
  if (strcmp(r, "%rbx") == 0) return w == 4 ? "%ebx" : (w == 2 ? "%bx" : "%bl");
  if (strcmp(r, "%r12") == 0) return w == 4 ? "%r12d" : (w == 2 ? "%r12w" : "%r12b");
  if (strcmp(r, "%r13") == 0) return w == 4 ? "%r13d" : (w == 2 ? "%r13w" : "%r13b");
  if (strcmp(r, "%r14") == 0) return w == 4 ? "%r14d" : (w == 2 ? "%r14w" : "%r14b");
  if (strcmp(r, "%r15") == 0) return w == 4 ? "%r15d" : (w == 2 ? "%r15w" : "%r15b");
  if (strcmp(r, "%rax") == 0) return w == 4 ? "%eax" : (w == 2 ? "%ax" : "%al");
  if (strcmp(r, "%rcx") == 0) return w == 4 ? "%ecx" : (w == 2 ? "%cx" : "%cl");
  if (strcmp(r, "%rdx") == 0) return w == 4 ? "%edx" : (w == 2 ? "%dx" : "%dl");
  return r;
}

static void emit_load_from(const X64Ctx *c, const char *addr, const IrInst *ld, StrBuf *os) {
  const char *fp = fp_of_vreg(c, ld->result);
  if (fp) {
    sb_printf(os, "  %s %s, %s\n", ld->mem_float32 ? "movss" : "movsd", addr, fp);
    return;
  }
  const char *dst_p = gpr_of_vreg(c, ld->result);
  const char *dst = dst_p ? dst_p : "%rax";
  if (ld->mem_float32) {
    sb_printf(os, "  movss %s, %%xmm0\n  cvtss2sd %%xmm0, %%xmm0\n  movq %%xmm0, %s\n", addr, dst);
  } else if (ld->mem_width == 1) {
    if (ld->mem_unsigned) sb_printf(os, "  movzbl %s, %s\n", addr, sub_reg_name(dst, 4));
    else sb_printf(os, "  movsbq %s, %s\n", addr, dst);
  } else if (ld->mem_width == 2) {
    if (ld->mem_unsigned) sb_printf(os, "  movzwl %s, %s\n", addr, sub_reg_name(dst, 4));
    else sb_printf(os, "  movswq %s, %s\n", addr, dst);
  } else if (ld->mem_width == 4) {
    if (ld->mem_unsigned) {
      sb_printf(os, "  movl %s, %s\n", addr, sub_reg_name(dst, 4));
    } else {
      sb_printf(os, "  movslq %s, %s\n", addr, dst);
    }
  } else {
    sb_printf(os, "  movq %s, %s\n", addr, dst);
  }
  if (!dst_p) store_vreg(c, ld->result, dst, os);
}

static void emit_store_to(const X64Ctx *c, const char *addr, const IrInst *st, StrBuf *os) {
  IrOperand val = ir_inst_arg(st, 0);
  if (val.kind == OP_VREG) {
    const char *fp = fp_of_vreg(c, val.vreg);
    if (fp) {
      sb_printf(os, "  %s %s, %s\n", st->mem_float32 ? "movss" : "movsd", fp, addr);
      return;
    }
  }
  if (st->mem_float32) {
    load_op(c, val, "%rax", os);
    sb_printf(os, "  movq %%rax, %%xmm0\n  cvtsd2ss %%xmm0, %%xmm0\n  movss %%xmm0, %s\n", addr);
    return;
  }
  if (val.kind == OP_IMM && fits_imm32(val.imm)) {
    int64_t v = val.imm;
    if (st->mem_width == 1) sb_printf(os, "  movb $%lld, %s\n", (long long)(v & 0xff), addr);
    else if (st->mem_width == 2) sb_printf(os, "  movw $%lld, %s\n", (long long)(v & 0xffff), addr);
    else if (st->mem_width == 4) sb_printf(os, "  movl $%d, %s\n", (int32_t)v, addr);
    else sb_printf(os, "  movq $%lld, %s\n", (long long)v, addr);
    return;
  }
  const char *vr = gpr_of_op(c, val);
  if (!vr) {
    load_op(c, val, "%rax", os);
    vr = "%rax";
  }
  if (st->mem_width == 8) sb_printf(os, "  movq %s, %s\n", vr, addr);
  else if (st->mem_width == 1) sb_printf(os, "  movb %s, %s\n", sub_reg_name(vr, 1), addr);
  else if (st->mem_width == 2) sb_printf(os, "  movw %s, %s\n", sub_reg_name(vr, 2), addr);
  else sb_printf(os, "  movl %s, %s\n", sub_reg_name(vr, 4), addr);
}

static char *format_gep_mem(const X64Ctx *c, const IrInst *gep, const char *sbase, const char *sidx,
                            StrBuf *os) {
  IrOperand b_op = ir_inst_arg(gep, 0);
  IrOperand i_op = ir_inst_arg(gep, 1);
  if (b_op.kind == OP_GLOBAL && i_op.kind == OP_IMM && fits_imm32(i_op.imm * gep->gep_stride)) {
    int64_t off = i_op.imm * gep->gep_stride;
    if (off == 0) return arena_fmt("%s(%%rip)", b_op.global_name);
    if (off > 0) return arena_fmt("%s+%lld(%%rip)", b_op.global_name, (long long)off);
    return arena_fmt("%s%lld(%%rip)", b_op.global_name, (long long)off);
  }
  const char *base = gpr_of_op(c, b_op);
  if (!base) {
    load_op(c, b_op, sbase, os);
    base = sbase;
  }
  if (i_op.kind == OP_IMM && fits_imm32(i_op.imm * gep->gep_stride)) {
    int64_t off = i_op.imm * gep->gep_stride;
    return off == 0 ? arena_fmt("(%s)", base) : arena_fmt("%lld(%s)", (long long)off, base);
  }
  const char *idx = gpr_of_op(c, i_op);
  if (!idx) {
    load_op(c, i_op, sidx, os);
    idx = sidx;
  }
  return arena_fmt("(%s, %s, %d)", base, idx, gep->gep_stride);
}

static void emit_bin_x64(const X64Ctx *c, const char *mnem, const IrInst *in, bool comm,
                         StrBuf *os) {
  IrOperand a0 = ir_inst_arg(in, 0);
  IrOperand a1 = ir_inst_arg(in, 1);
  const char *dst_p = gpr_of_vreg(c, in->result);
  const char *p0 = gpr_of_op(c, a0);
  const char *p1 = gpr_of_op(c, a1);

  if (dst_p) {
    if (comm && p1 && strcmp(p1, dst_p) == 0 && (!p0 || strcmp(p0, dst_p) != 0)) {
      IrOperand tmp = a0; a0 = a1; a1 = tmp;
      const char *tp = p0; p0 = p1; p1 = tp;
    }
    if (p1 && strcmp(p1, dst_p) == 0 && (!p0 || strcmp(p0, dst_p) != 0)) {
      load_op(c, a1, "%rcx", os);
      load_op(c, a0, dst_p, os);
      sb_printf(os, "  %s %%rcx, %s\n", mnem, dst_p);
      return;
    }
    load_op(c, a0, dst_p, os);
    if (a1.kind == OP_IMM && fits_imm32(a1.imm)) {
      sb_printf(os, "  %s $%lld, %s\n", mnem, (long long)a1.imm, dst_p);
    } else if (p1) {
      sb_printf(os, "  %s %s, %s\n", mnem, p1, dst_p);
    } else {
      load_op(c, a1, "%rcx", os);
      sb_printf(os, "  %s %%rcx, %s\n", mnem, dst_p);
    }
    return;
  }

  load_op(c, a0, "%rax", os);
  if (a1.kind == OP_IMM && fits_imm32(a1.imm)) {
    sb_printf(os, "  %s $%lld, %%rax\n", mnem, (long long)a1.imm);
  } else if (p1) {
    sb_printf(os, "  %s %s, %%rax\n", mnem, p1);
  } else {
    load_op(c, a1, "%rcx", os);
    sb_printf(os, "  %s %%rcx, %%rax\n", mnem);
  }
  store_vreg(c, in->result, "%rax", os);
}

static void emit_inst_x64(X64Ctx *c, const IrInst *in, const IrBlock *next_bb, StrBuf *os) {
  IrOperand a0 = ir_inst_arg(in, 0);
  IrOperand a1 = ir_inst_arg(in, 1);

  switch (in->op) {
    case IR_ALLOCA:
      break;
    case IR_DYNALLOCA: {
      load_op(c, a0, "%rax", os);
      sb_puts(os, "  addq $15, %rax\n  andq $-16, %rax\n  subq %rax, %rsp\n");
      const char *dp = gpr_of_vreg(c, in->result);
      if (dp) sb_printf(os, "  movq %%rsp, %s\n", dp);
      else store_vreg(c, in->result, "%rsp", os);
      break;
    }
    case IR_LOAD: {
      if (a0.kind == OP_GLOBAL) {
        char *addr = arena_fmt("%s(%%rip)", a0.global_name);
        emit_load_from(c, addr, in, os);
      } else if (a0.kind == OP_VREG && c->alloca_off[a0.vreg] != 0) {
        char *addr = arena_fmt("-%d(%%rbp)", c->alloca_off[a0.vreg]);
        emit_load_from(c, addr, in, os);
      } else {
        const char *pr = gpr_of_op(c, a0);
        if (!pr) {
          load_op(c, a0, "%rcx", os);
          pr = "%rcx";
        }
        char *addr = arena_fmt("(%s)", pr);
        emit_load_from(c, addr, in, os);
      }
      break;
    }
    case IR_STORE: {
      if (a1.kind == OP_GLOBAL) {
        char *addr = arena_fmt("%s(%%rip)", a1.global_name);
        emit_store_to(c, addr, in, os);
      } else if (a1.kind == OP_VREG && c->alloca_off[a1.vreg] != 0) {
        char *addr = arena_fmt("-%d(%%rbp)", c->alloca_off[a1.vreg]);
        emit_store_to(c, addr, in, os);
      } else {
        const char *pr = gpr_of_op(c, a1);
        if (!pr) {
          load_op(c, a1, "%rcx", os);
          pr = "%rcx";
        }
        char *addr = arena_fmt("(%s)", pr);
        emit_store_to(c, addr, in, os);
      }
      break;
    }
    case IR_GEP: {
      const char *dp = gpr_of_vreg(c, in->result);
      const char *dst = dp ? dp : "%rax";
      const char *bp = gpr_of_op(c, a0);
      const char *ip = gpr_of_op(c, a1);
      if (a1.kind == OP_IMM && fits_imm32(a1.imm * in->gep_stride)) {
        int64_t off = a1.imm * in->gep_stride;
        if (bp) {
          if (off == 0) {
            if (strcmp(bp, dst) != 0) sb_printf(os, "  movq %s, %s\n", bp, dst);
          } else {
            sb_printf(os, "  leaq %lld(%s), %s\n", (long long)off, bp, dst);
          }
        } else if (a0.kind == OP_GLOBAL) {
          if (off == 0) sb_printf(os, "  leaq %s(%%rip), %s\n", a0.global_name, dst);
          else if (off > 0) sb_printf(os, "  leaq %s+%lld(%%rip), %s\n", a0.global_name, (long long)off, dst);
          else sb_printf(os, "  leaq %s%lld(%%rip), %s\n", a0.global_name, (long long)off, dst);
        } else {
          load_op(c, a0, dst, os);
          if (off != 0) sb_printf(os, "  addq $%lld, %s\n", (long long)off, dst);
        }
      } else if (bp && ip &&
                 (in->gep_stride == 1 || in->gep_stride == 2 || in->gep_stride == 4 ||
                  in->gep_stride == 8)) {
        sb_printf(os, "  leaq (%s, %s, %d), %s\n", bp, ip, in->gep_stride, dst);
      } else if (dp && bp && strcmp(dp, bp) != 0) {
        int sh = 0;
        if (ip && in->gep_stride > 1 && !is_pow2_pos(in->gep_stride, &sh)) {
          sb_printf(os, "  imulq $%d, %s, %s\n", in->gep_stride, ip, dp);
        } else {
          load_op(c, a1, dp, os);
          if (in->gep_stride > 1) {
            if (is_pow2_pos(in->gep_stride, &sh)) sb_printf(os, "  shlq $%d, %s\n", sh, dp);
            else sb_printf(os, "  imulq $%d, %s, %s\n", in->gep_stride, dp, dp);
          }
        }
        sb_printf(os, "  addq %s, %s\n", bp, dp);
      } else {
        int sh = 0;
        if (ip && in->gep_stride > 1 && !is_pow2_pos(in->gep_stride, &sh)) {
          sb_printf(os, "  imulq $%d, %s, %%rcx\n", in->gep_stride, ip);
        } else {
          load_op(c, a1, "%rcx", os);
          if (in->gep_stride > 1) {
            if (is_pow2_pos(in->gep_stride, &sh)) sb_printf(os, "  shlq $%d, %%rcx\n", sh);
            else sb_printf(os, "  imulq $%d, %%rcx, %%rcx\n", in->gep_stride);
          }
        }
        if (dp && bp && strcmp(dp, bp) == 0) {
          sb_printf(os, "  addq %%rcx, %s\n", dp);
        } else {
          load_op(c, a0, dst, os);
          sb_printf(os, "  addq %%rcx, %s\n", dst);
        }
      }
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_ADD: {
      const char *dp = gpr_of_vreg(c, in->result);
      const char *p0 = gpr_of_op(c, a0);
      const char *p1 = gpr_of_op(c, a1);
      if (dp && p0 && p1 && strcmp(dp, p0) != 0 && strcmp(dp, p1) != 0) {
        sb_printf(os, "  leaq (%s, %s), %s\n", p0, p1, dp);
        break;
      }
      if (dp && p0 && a1.kind == OP_IMM && fits_imm32(a1.imm) && strcmp(dp, p0) != 0) {
        sb_printf(os, "  leaq %lld(%s), %s\n", (long long)a1.imm, p0, dp);
        break;
      }
      emit_bin_x64(c, "addq", in, true, os);
      break;
    }
    case IR_SUB: {
      const char *dp = gpr_of_vreg(c, in->result);
      const char *p0 = gpr_of_op(c, a0);
      if (dp && p0 && a1.kind == OP_IMM && a1.imm != INT64_MIN && fits_imm32(-a1.imm) &&
          strcmp(dp, p0) != 0) {
        sb_printf(os, "  leaq %lld(%s), %s\n", (long long)(-a1.imm), p0, dp);
        break;
      }
      emit_bin_x64(c, "subq", in, false, os);
      break;
    }
    case IR_MUL: {
      int sh = 0;
      const char *dp = gpr_of_vreg(c, in->result);
      if (a1.kind == OP_IMM && is_pow2_pos(a1.imm, &sh)) {
        const char *t = dp ? dp : "%rax";
        load_op(c, a0, t, os);
        if (sh > 0) sb_printf(os, "  shlq $%d, %s\n", sh, t);
        if (!dp) store_vreg(c, in->result, t, os);
        break;
      }
      if (dp && a1.kind == OP_IMM && fits_imm32(a1.imm)) {
        const char *s = gpr_of_op(c, a0);
        if (!s) {
          load_op(c, a0, "%rax", os);
          s = "%rax";
        }
        sb_printf(os, "  imulq $%lld, %s, %s\n", (long long)a1.imm, s, dp);
        break;
      }
      emit_bin_x64(c, "imulq", in, true, os);
      break;
    }
    case IR_SDIV:
    case IR_SREM: {
      /* Guard INT64_MIN / -1 so hardware idivq never traps with SIGFPE */
      int id = c->div_lbl_id++;
      load_op(c, a1, "%rcx", os);
      load_op(c, a0, "%rax", os);
      if (in->op == IR_SREM) {
        sb_printf(os, "  xorl %%edx, %%edx\n  cmpq $-1, %%rcx\n  je .Lsdiv_done_%d\n", id);
        sb_printf(os, "  cqto\n  idivq %%rcx\n.Lsdiv_done_%d:\n", id);
        store_vreg(c, in->result, "%rdx", os);
      } else {
        sb_printf(os, "  cmpq $-1, %%rcx\n  jne .Lsdiv_go_%d\n  negq %%rax\n  jmp .Lsdiv_done_%d\n",
                  id, id);
        sb_printf(os, ".Lsdiv_go_%d:\n  cqto\n  idivq %%rcx\n.Lsdiv_done_%d:\n", id, id);
        store_vreg(c, in->result, "%rax", os);
      }
      break;
    }
    case IR_UDIV:
    case IR_UREM: {
      int sh = 0;
      if (a1.kind == OP_IMM && is_pow2_pos(a1.imm, &sh)) {
        const char *dp = gpr_of_vreg(c, in->result);
        const char *t = dp ? dp : "%rax";
        load_op(c, a0, t, os);
        if (in->op == IR_UDIV) {
          if (sh > 0) sb_printf(os, "  shrq $%d, %s\n", sh, t);
        } else {
          int64_t mask = a1.imm - 1;
          if (fits_imm32(mask)) sb_printf(os, "  andq $%lld, %s\n", (long long)mask, t);
          else {
            sb_printf(os, "  movabsq $%lld, %%rcx\n  andq %%rcx, %s\n", (long long)mask, t);
          }
        }
        if (!dp) store_vreg(c, in->result, t, os);
        break;
      }
      load_op(c, a1, "%rcx", os);
      load_op(c, a0, "%rax", os);
      sb_puts(os, "  xorl %edx, %edx\n  divq %rcx\n");
      store_vreg(c, in->result, in->op == IR_UDIV ? "%rax" : "%rdx", os);
      break;
    }
    case IR_AND: emit_bin_x64(c, "andq", in, true, os); break;
    case IR_OR: emit_bin_x64(c, "orq", in, true, os); break;
    case IR_XOR: emit_bin_x64(c, "xorq", in, true, os); break;
    case IR_SHL:
    case IR_ASHR:
    case IR_LSHR: {
      const char *sop = (in->op == IR_SHL) ? "salq" : (in->op == IR_LSHR ? "shrq" : "sarq");
      const char *dp = gpr_of_vreg(c, in->result);
      const char *t = dp ? dp : "%rax";
      if (a1.kind == OP_IMM) {
        load_op(c, a0, t, os);
        sb_printf(os, "  %s $%lld, %s\n", sop, (long long)(a1.imm & 63), t);
      } else {
        load_op(c, a1, "%rcx", os);
        load_op(c, a0, t, os);
        sb_printf(os, "  %s %%cl, %s\n", sop, t);
      }
      if (!dp) store_vreg(c, in->result, t, os);
      break;
    }
    case IR_NEG:
    case IR_NOT: {
      const char *dp = gpr_of_vreg(c, in->result);
      const char *t = dp ? dp : "%rax";
      load_op(c, a0, t, os);
      sb_printf(os, "  %s %s\n", in->op == IR_NEG ? "negq" : "notq", t);
      if (!dp) store_vreg(c, in->result, t, os);
      break;
    }
    case IR_LNOT: {
      const char *sr = gpr_of_op(c, a0);
      if (!sr) {
        load_op(c, a0, "%rax", os);
        sr = "%rax";
      }
      const char *dp = gpr_of_vreg(c, in->result);
      const char *dst = dp ? dp : "%rax";
      sb_printf(os, "  testq %s, %s\n  sete %%al\n  movzbq %%al, %s\n", sr, sr, dst);
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_FADD:
    case IR_FSUB:
    case IR_FMUL:
    case IR_FDIV: {
      const char *fop = in->op == IR_FADD   ? (in->fp32 ? "addss" : "addsd")
                        : in->op == IR_FSUB ? (in->fp32 ? "subss" : "subsd")
                        : in->op == IR_FMUL ? (in->fp32 ? "mulss" : "mulsd")
                                            : (in->fp32 ? "divss" : "divsd");
      const char *mov = in->fp32 ? "movss" : "movsd";
      const char *dst_fp = fp_of_vreg(c, in->result);
      const char *lhs = float_op_reg(c, a0, in->fp32, "%xmm0", os);
      const char *rhs = float_op_reg(c, a1, in->fp32, "%xmm1", os);
      if (dst_fp) {
        if (strcmp(rhs, dst_fp) == 0 && strcmp(lhs, dst_fp) != 0) {
          sb_printf(os, "  %s %s, %%xmm1\n", mov, rhs);
          rhs = "%xmm1";
        }
        if (strcmp(lhs, dst_fp) != 0) sb_printf(os, "  %s %s, %s\n", mov, lhs, dst_fp);
        sb_printf(os, "  %s %s, %s\n", fop, rhs, dst_fp);
      } else {
        if (strcmp(lhs, "%xmm0") != 0) sb_printf(os, "  %s %s, %%xmm0\n", mov, lhs);
        sb_printf(os, "  %s %s, %%xmm0\n", fop, rhs);
        if (in->fp32) sb_puts(os, "  cvtss2sd %xmm0, %xmm0\n");
        const char *dp = gpr_of_vreg(c, in->result);
        if (dp) sb_printf(os, "  movq %%xmm0, %s\n", dp);
        else {
          sb_puts(os, "  movq %xmm0, %rax\n");
          store_vreg(c, in->result, "%rax", os);
        }
      }
      break;
    }
    case IR_FNEG: {
      const char *src_fp = float_op_reg(c, a0, false, "%xmm0", os);
      const char *dst_fp = fp_of_vreg(c, in->result);
      sb_puts(os, "  movabsq $-9223372036854775808, %rcx\n  movq %rcx, %xmm1\n");
      if (dst_fp) {
        if (strcmp(src_fp, dst_fp) != 0) sb_printf(os, "  movsd %s, %s\n", src_fp, dst_fp);
        sb_printf(os, "  xorpd %%xmm1, %s\n", dst_fp);
      } else {
        if (strcmp(src_fp, "%xmm0") != 0) sb_printf(os, "  movsd %s, %%xmm0\n", src_fp);
        sb_puts(os, "  xorpd %xmm1, %xmm0\n");
        const char *dp = gpr_of_vreg(c, in->result);
        if (dp) sb_printf(os, "  movq %%xmm0, %s\n", dp);
        else {
          sb_puts(os, "  movq %xmm0, %rax\n");
          store_vreg(c, in->result, "%rax", os);
        }
      }
      break;
    }
    case IR_SITOFP: {
      load_op(c, a0, "%rax", os);
      const char *dst_fp = fp_of_vreg(c, in->result);
      if (dst_fp) {
        sb_printf(os, "  xorps %s, %s\n  %s %%rax, %s\n", dst_fp, dst_fp,
                  in->fp32 ? "cvtsi2ssq" : "cvtsi2sdq", dst_fp);
      } else {
        sb_puts(os, "  xorpd %xmm0, %xmm0\n");
        if (in->fp32) sb_puts(os, "  cvtsi2ssq %rax, %xmm0\n  cvtss2sd %xmm0, %xmm0\n");
        else sb_puts(os, "  cvtsi2sdq %rax, %xmm0\n");
        const char *dp = gpr_of_vreg(c, in->result);
        if (dp) sb_printf(os, "  movq %%xmm0, %s\n", dp);
        else {
          sb_puts(os, "  movq %xmm0, %rax\n");
          store_vreg(c, in->result, "%rax", os);
        }
      }
      break;
    }
    case IR_UITOFP: {
      int id = c->div_lbl_id++;
      load_op(c, a0, "%rax", os);
      const char *dst_fp = fp_of_vreg(c, in->result);
      const char *x = dst_fp ? dst_fp : "%xmm0";
      const char *cvt = in->fp32 ? "cvtsi2ssq" : "cvtsi2sdq";
      const char *add = in->fp32 ? "addss" : "addsd";
      sb_printf(os,
                "  xorps %s, %s\n  testq %%rax, %%rax\n  js .Lu2f_hi_%d\n"
                "  %s %%rax, %s\n  jmp .Lu2f_end_%d\n"
                ".Lu2f_hi_%d:\n  movq %%rax, %%rcx\n  shrq $1, %%rcx\n  andl $1, %%eax\n"
                "  orq %%rax, %%rcx\n  %s %%rcx, %s\n  %s %s, %s\n.Lu2f_end_%d:\n",
                x, x, id, cvt, x, id, id, cvt, x, add, x, x, id);
      if (!dst_fp) {
        if (in->fp32) sb_puts(os, "  cvtss2sd %xmm0, %xmm0\n");
        const char *dp = gpr_of_vreg(c, in->result);
        if (dp) sb_printf(os, "  movq %%xmm0, %s\n", dp);
        else {
          sb_puts(os, "  movq %xmm0, %rax\n");
          store_vreg(c, in->result, "%rax", os);
        }
      }
      break;
    }
    case IR_FPTOSI: {
      const char *src_fp = float_op_reg(c, a0, false, "%xmm0", os);
      const char *dp = gpr_of_vreg(c, in->result);
      const char *dst = dp ? dp : "%rax";
      sb_printf(os, "  cvttsd2siq %s, %s\n", src_fp, dst);
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_FPTOUI: {
      int id = c->div_lbl_id++;
      const char *src_fp = float_op_reg(c, a0, false, "%xmm0", os);
      if (strcmp(src_fp, "%xmm0") != 0) sb_printf(os, "  movsd %s, %%xmm0\n", src_fp);
      sb_printf(os,
                "  movabsq $4890909195324358656, %%rcx\n  movq %%rcx, %%xmm1\n"
                "  ucomisd %%xmm1, %%xmm0\n  jae .Lf2u_hi_%d\n"
                "  cvttsd2siq %%xmm0, %%rax\n  jmp .Lf2u_end_%d\n"
                ".Lf2u_hi_%d:\n  subsd %%xmm1, %%xmm0\n  cvttsd2siq %%xmm0, %%rax\n"
                "  movabsq $-9223372036854775808, %%rcx\n  xorq %%rcx, %%rax\n.Lf2u_end_%d:\n",
                id, id, id, id);
      store_vreg(c, in->result, "%rax", os);
      break;
    }
    case IR_F32ROUND:
    case IR_F32PACK:
    case IR_F32UNPACK: {
      load_op(c, a0, "%rax", os);
      if (in->op == IR_F32UNPACK) {
        sb_puts(os, "  movd %eax, %xmm0\n  cvtss2sd %xmm0, %xmm0\n  movq %xmm0, %rax\n");
      } else if (in->op == IR_F32PACK) {
        sb_puts(os, "  movq %rax, %xmm0\n  cvtsd2ss %xmm0, %xmm0\n  movd %xmm0, %eax\n");
      } else {
        sb_puts(os, "  movq %rax, %xmm0\n  cvtsd2ss %xmm0, %xmm0\n  cvtss2sd %xmm0, %xmm0\n  movq %xmm0, %rax\n");
      }
      store_vreg(c, in->result, "%rax", os);
      break;
    }
    case IR_FCMP: {
      const char *lhs = float_op_reg(c, a0, false, "%xmm0", os);
      const char *rhs = float_op_reg(c, a1, false, "%xmm1", os);
      const char *dp = gpr_of_vreg(c, in->result);
      const char *dst = dp ? dp : "%rax";
      if (in->pred == ICMP_EQ) {
        sb_printf(os, "  ucomisd %s, %s\n  sete %%al\n  setnp %%cl\n  andb %%cl, %%al\n  movzbq %%al, %s\n",
                  rhs, lhs, dst);
      } else if (in->pred == ICMP_NE) {
        sb_printf(os, "  ucomisd %s, %s\n  setne %%al\n  setp %%cl\n  orb %%cl, %%al\n  movzbq %%al, %s\n",
                  rhs, lhs, dst);
      } else if (in->pred == ICMP_LT || in->pred == ICMP_ULT) {
        sb_printf(os, "  ucomisd %s, %s\n  seta %%al\n  movzbq %%al, %s\n", lhs, rhs, dst);
      } else if (in->pred == ICMP_LE || in->pred == ICMP_ULE) {
        sb_printf(os, "  ucomisd %s, %s\n  setae %%al\n  movzbq %%al, %s\n", lhs, rhs, dst);
      } else if (in->pred == ICMP_GT || in->pred == ICMP_UGT) {
        sb_printf(os, "  ucomisd %s, %s\n  seta %%al\n  movzbq %%al, %s\n", rhs, lhs, dst);
      } else {
        sb_printf(os, "  ucomisd %s, %s\n  setae %%al\n  movzbq %%al, %s\n", rhs, lhs, dst);
      }
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_ICMP: {
      const char *lr = gpr_of_op(c, a0);
      if (!lr) {
        load_op(c, a0, "%rax", os);
        lr = "%rax";
      }
      if (a1.kind == OP_IMM && a1.imm == 0) {
        sb_printf(os, "  testq %s, %s\n", lr, lr);
      } else if (a1.kind == OP_IMM && fits_imm32(a1.imm)) {
        sb_printf(os, "  cmpq $%lld, %s\n", (long long)a1.imm, lr);
      } else {
        const char *rr = gpr_of_op(c, a1);
        if (!rr) {
          load_op(c, a1, "%rcx", os);
          rr = "%rcx";
        }
        sb_printf(os, "  cmpq %s, %s\n", rr, lr);
      }
      const char *dp = gpr_of_vreg(c, in->result);
      const char *dst = dp ? dp : "%rax";
      sb_printf(os, "  set%s %%al\n  movzbq %%al, %s\n", cc_suffix(in->pred), dst);
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_SELECT: {
      IrOperand a2 = ir_inst_arg(in, 2);
      load_op(c, a0, "%rdx", os);
      load_op(c, a2, "%rax", os);
      load_op(c, a1, "%rcx", os);
      sb_puts(os, "  testq %rdx, %rdx\n  cmovneq %rcx, %rax\n");
      store_vreg(c, in->result, "%rax", os);
      break;
    }
    case IR_COPY: {
      const char *dp = phys_of_vreg(c, in->result);
      if (dp && strncmp(dp, "%xmm", 4) != 0) {
        load_op(c, a0, dp, os);
      } else {
        load_op(c, a0, "%rax", os);
        store_vreg(c, in->result, "%rax", os);
      }
      break;
    }
    case IR_BR:
      if (in->target_true != next_bb) {
        sb_printf(os, "  jmp .L%s_%s\n", c->fn->name, in->target_true->name);
      }
      break;
    case IR_CONDBR: {
      const char *cr = gpr_of_op(c, a0);
      if (!cr) {
        load_op(c, a0, "%rax", os);
        cr = "%rax";
      }
      sb_printf(os, "  testq %s, %s\n", cr, cr);
      if (in->target_true == next_bb && in->target_false != next_bb) {
        sb_printf(os, "  je .L%s_%s\n", c->fn->name, in->target_false->name);
      } else {
        sb_printf(os, "  jne .L%s_%s\n", c->fn->name, in->target_true->name);
        if (in->target_false != next_bb) {
          sb_printf(os, "  jmp .L%s_%s\n", c->fn->name, in->target_false->name);
        }
      }
      break;
    }
    case IR_SWITCH: {
      int64_t min_c = in->sw_cases[0].val;
      int64_t max_c = min_c;
      for (int i = 1; i < in->nsw; ++i) {
        if (in->sw_cases[i].val < min_c) min_c = in->sw_cases[i].val;
        if (in->sw_cases[i].val > max_c) max_c = in->sw_cases[i].val;
      }
      int64_t range = max_c - min_c + 1;
      int jid = c->jt_id++;
      sb_printf(&c->jump_tables, ".Ljt_%d:\n", jid);
      for (int64_t v = min_c; v <= max_c; ++v) {
        const IrBlock *tb = in->sw_default;
        for (int i = 0; i < in->nsw; ++i) {
          if (in->sw_cases[i].val == v) {
            tb = in->sw_cases[i].target;
            break;
          }
        }
        sb_printf(&c->jump_tables, "  .long .L%s_%s - .Ljt_%d\n", c->fn->name, tb->name, jid);
      }
      load_op(c, a0, "%rax", os);
      if (min_c != 0) {
        if (fits_imm32(min_c)) sb_printf(os, "  subq $%lld, %%rax\n", (long long)min_c);
        else sb_printf(os, "  movabsq $%lld, %%rcx\n  subq %%rcx, %%rax\n", (long long)min_c);
      }
      sb_printf(os,
                "  cmpq $%lld, %%rax\n  jae .L%s_%s\n  leaq .Ljt_%d(%%rip), %%rcx\n"
                "  movslq (%%rcx, %%rax, 4), %%rdx\n  addq %%rcx, %%rdx\n  jmp *%%rdx\n",
                (long long)range, c->fn->name, in->sw_default->name, jid);
      break;
    }
    case IR_RET: {
      if (c->fn->ret2 != 0 && in->nargs >= 2) {
        bool f0 = c->fn->ret_float, f1 = (c->fn->ret2 == 2);
        if (!f0 && !f1) {
          load_op(c, a0, "%rax", os);
          load_op(c, a1, "%rdx", os);
        } else if (f0 && f1) {
          load_op(c, a0, "%rax", os);
          sb_puts(os, "  movq %rax, %xmm0\n");
          load_op(c, a1, "%rax", os);
          sb_puts(os, "  movq %rax, %xmm1\n");
        } else if (!f0 && f1) {
          load_op(c, a1, "%rcx", os);
          sb_puts(os, "  movq %rcx, %xmm0\n");
          load_op(c, a0, "%rax", os);
        } else {
          load_op(c, a0, "%rcx", os);
          sb_puts(os, "  movq %rcx, %xmm0\n");
          load_op(c, a1, "%rax", os);
        }
      } else if (in->nargs >= 1) {
        load_op(c, a0, "%rax", os);
        if (c->fn->ret_float) sb_puts(os, "  movq %rax, %xmm0\n");
      }
      if (!c->frameless) {
        if (c->saved_bytes > 0) {
          if (c->sub_bytes > 0 || c->has_dyn_alloca) {
            sb_printf(os, "  leaq -%d(%%rbp), %%rsp\n", c->saved_bytes);
          }
          for (int i = c->nsaved_regs - 1; i >= 0; --i) {
            sb_printf(os, "  popq %s\n", k_x64_regs[c->saved_regs[i]]);
          }
          sb_puts(os, "  popq %rbp\n");
        } else {
          sb_puts(os, "  leave\n");
        }
      }
      sb_puts(os, "  ret\n");
      break;
    }
    case IR_VASTART: {
      load_op(c, a0, "%rdx", os);
      sb_printf(os,
                "  movl $%d, (%%rdx)\n  movl $%d, 4(%%rdx)\n"
                "  leaq %d(%%rbp), %%rcx\n  movq %%rcx, 8(%%rdx)\n"
                "  leaq -%d(%%rbp), %%rcx\n  movq %%rcx, 16(%%rdx)\n",
                8 * c->num_gp_params, 48 + 16 * c->num_fp_params,
                16 + 8 * c->num_stack_params, c->va_save_off);
      break;
    }
    case IR_CALLRET2: {
      const char *fp = fp_of_vreg(c, in->result);
      const char *dp = gpr_of_vreg(c, in->result);
      if (fp) sb_printf(os, "  movsd -%d(%%rbp), %s\n", c->ret2_save_off, fp);
      else if (dp) sb_printf(os, "  movq -%d(%%rbp), %s\n", c->ret2_save_off, dp);
      else {
        sb_printf(os, "  movq -%d(%%rbp), %%rax\n", c->ret2_save_off);
        store_vreg(c, in->result, "%rax", os);
      }
      break;
    }
    case IR_CALL: {
      uint32_t mask = regalloc_call_mask(&c->ra, in);
      for (int r = 0; r < X64_NUM_CALLER; ++r) {
        if (mask & (1u << r)) sb_printf(os, "  movq %s, -%d(%%rbp)\n", k_x64_regs[r], c->call_save_off[r]);
      }

      int first = in->indirect ? 1 : 0;
      int gp_idxs[8], fp_idxs[10];
      int *stk_idxs = (int *)arena_alloc((size_t)(in->nargs + 1) * sizeof(int));
      int ngp = 0, nfp = 0, nstk = 0;
      for (int i = first; i < in->nargs; ++i) {
        int ai = i - first;
        bool is_f = (ai < in->ncall_meta) && in->arg_float[ai];
        bool f_stk = (ai < in->ncall_meta) && in->arg_stack[ai];
        if (f_stk) stk_idxs[nstk++] = i;
        else if (is_f) {
          if (nfp < 8) fp_idxs[nfp++] = i;
          else stk_idxs[nstk++] = i;
        } else {
          if (ngp < 6) gp_idxs[ngp++] = i;
          else stk_idxs[nstk++] = i;
        }
      }

      bool pad = (nstk % 2) != 0;
      if (pad) sb_puts(os, "  subq $8, %rsp\n");
      for (int i = nstk - 1; i >= 0; --i) {
        load_op(c, ir_inst_arg(in, stk_idxs[i]), "%rax", os);
        sb_puts(os, "  pushq %rax\n");
      }
      for (int i = 0; i < nfp; ++i) {
        load_op(c, ir_inst_arg(in, fp_idxs[i]), "%rax", os);
        sb_printf(os, "  movq %%rax, %%xmm%d\n", i);
      }

      static const char *const arg_regs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
      RegMove mvs[8];
      int nmvs = 0;
      int def_idx[8];
      const char *def_dst[8];
      int ndef = 0;

      for (int i = 0; i < ngp; ++i) {
        const char *sr = gpr_of_op(c, ir_inst_arg(in, gp_idxs[i]));
        if (sr) {
          if (strcmp(sr, arg_regs[i]) != 0) {
            mvs[nmvs].dst = arg_regs[i];
            mvs[nmvs].src = sr;
            mvs[nmvs].done = false;
            nmvs++;
          }
        } else {
          def_idx[ndef] = gp_idxs[i];
          def_dst[ndef] = arg_regs[i];
          ndef++;
        }
      }
      if (in->indirect) {
        const char *sr = gpr_of_op(c, ir_inst_arg(in, 0));
        if (sr) {
          if (strcmp(sr, "%r11") != 0) {
            mvs[nmvs].dst = "%r11";
            mvs[nmvs].src = sr;
            mvs[nmvs].done = false;
            nmvs++;
          }
        } else {
          def_idx[ndef] = 0;
          def_dst[ndef] = "%r11";
          ndef++;
        }
      }
      emit_parallel_moves(mvs, nmvs, os);
      for (int i = 0; i < ndef; ++i) {
        load_op(c, ir_inst_arg(in, def_idx[i]), def_dst[i], os);
      }

      if (in->indirect || !strmap_has(&c->defined_funcs, in->callee)) {
        if (nfp == 0) sb_puts(os, "  xorl %eax, %eax\n");
        else sb_printf(os, "  movl $%d, %%eax\n", nfp);
      }
      if (in->indirect) sb_puts(os, "  call *%r11\n");
      else sb_printf(os, "  call %s\n", in->callee);

      int cleanup = (nstk + (pad ? 1 : 0)) * 8;
      if (cleanup > 0) sb_printf(os, "  addq $%d, %%rsp\n", cleanup);

      if (in->ret2 == 1) {
        sb_printf(os, "  movq %s, -%d(%%rbp)\n", in->ret_float ? "%rax" : "%rdx", c->ret2_save_off);
      } else if (in->ret2 == 2) {
        sb_printf(os, "  movsd %s, -%d(%%rbp)\n", in->ret_float ? "%xmm1" : "%xmm0", c->ret2_save_off);
      }

      if (in->result >= 0) {
        if (in->ret_float) {
          sb_puts(os, "  movq %xmm0, %rax\n");
        } else {
          switch (in->ret_ext) {
            case 1: sb_puts(os, "  movsbq %al, %rax\n"); break;
            case 2: sb_puts(os, "  movzbl %al, %eax\n"); break;
            case 3: sb_puts(os, "  movswq %ax, %rax\n"); break;
            case 4: sb_puts(os, "  movzwl %ax, %eax\n"); break;
            case 5: sb_puts(os, "  movslq %eax, %rax\n"); break;
            case 6: sb_puts(os, "  movl %eax, %eax\n"); break;
            default: break;
          }
        }
        store_vreg(c, in->result, "%rax", os);
      }

      for (int r = 0; r < X64_NUM_CALLER; ++r) {
        if (mask & (1u << r)) sb_printf(os, "  movq -%d(%%rbp), %s\n", c->call_save_off[r], k_x64_regs[r]);
      }
      break;
    }
    case IR_PHI:
      break;
  }
}

static void peephole_emit_x64(const char *raw, StrBuf *out) {
  const char *p = raw;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    /* Drop self-move `  movq %rX, %rX` */
    if (len > 9 && strncmp(p, "  movq ", 7) == 0) {
      const char *comma = (const char *)memchr(p + 7, ',', len - 7);
      if (comma && (size_t)(comma - p + 2) < len && comma[1] == ' ') {
        size_t l1 = (size_t)(comma - (p + 7));
        size_t l2 = len - (size_t)((comma + 2) - p);
        if (l1 == l2 && strncmp(p + 7, comma + 2, l1) == 0) {
          p = nl ? nl + 1 : p + len;
          continue;
        }
      }
    }
    /* Drop fallthrough `  jmp .Lfoo` immediately followed by `.Lfoo:` */
    if (nl && len > 6 && strncmp(p, "  jmp ", 6) == 0) {
      const char *nxt = nl + 1;
      const char *nl2 = strchr(nxt, '\n');
      size_t len2 = nl2 ? (size_t)(nl2 - nxt) : strlen(nxt);
      size_t tlen = len - 6;
      if (len2 == tlen + 1 && strncmp(p + 6, nxt, tlen) == 0 && nxt[tlen] == ':') {
        p = nl + 1;
        continue;
      }
    }
    sb_append(out, p, len);
    sb_putc(out, '\n');
    p = nl ? nl + 1 : p + len;
  }
}

static void emit_func_x64(X64Ctx *c, IrFunc *fn, bool dump_ra, StrBuf *out) {
  c->fn = fn;
  bool has_call = false;
  bool has_ret2 = false;
  c->has_dyn_alloca = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_CALL) {
        has_call = true;
        if (in->ret2 != 0) has_ret2 = true;
      }
      if (in->op == IR_CALLRET2) has_ret2 = true;
      if (in->op == IR_DYNALLOCA) c->has_dyn_alloca = true;
    }
  }

  c->ra = regalloc_run(fn, X64_NUM_CALLER, X64_NUM_CALLEE, X64_NUM_FP);
  if (dump_ra) regalloc_dump(fn, &c->ra, k_x64_regs);

  c->nsaved_regs = 0;
  for (int r = X64_NUM_CALLER; r < X64_NUM_GPR; ++r) {
    if (c->ra.used_callee_mask & (1u << r)) c->saved_regs[c->nsaved_regs++] = r;
  }
  c->saved_bytes = c->nsaved_regs * 8;

  c->alloca_off = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
  c->spill_off = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
  int local_top = c->saved_bytes;

  c->va_save_off = 0;
  if (fn->is_variadic) {
    local_top = ((local_top + 176 + 7) / 8) * 8;
    c->va_save_off = local_top;
  }
  c->ret2_save_off = 0;
  if (has_ret2) {
    local_top += 8;
    c->ret2_save_off = local_top;
  }
  for (int r = 0; r < X64_NUM_CALLER; ++r) {
    if (c->ra.call_save_mask & (1u << r)) {
      local_top += 8;
      c->call_save_off[r] = local_top;
    }
  }
  bool any_spill = false;
  for (int i = 0; i < fn->nparams; ++i) {
    int pv = fn->params[i].vreg;
    if (c->ra.reg_of[pv] < 0 && c->spill_off[pv] == 0) {
      local_top += 8;
      c->spill_off[pv] = local_top;
      any_spill = true;
    }
  }
  bool any_alloca = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_ALLOCA) {
        if (c->alloca_off[in->result] == 0) {
          int bytes = in->alloc_slots * 8;
          int al = in->alloc_align >= 8 ? in->alloc_align : 8;
          local_top = (local_top + bytes + al - 1) & ~(al - 1);
          c->alloca_off[in->result] = local_top;
          any_alloca = true;
        }
      } else if (in->result >= 0 && c->ra.reg_of[in->result] < 0 && c->spill_off[in->result] == 0) {
        local_top += 8;
        c->spill_off[in->result] = local_top;
        any_spill = true;
      }
    }
  }

  int aligned_total = ((local_top + 15) / 16) * 16;
  c->sub_bytes = aligned_total - c->saved_bytes;

  c->num_gp_params = 0;
  c->num_fp_params = 0;
  c->num_stack_params = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    if (p->on_stack) c->num_stack_params++;
    else if (p->is_float) {
      if (c->num_fp_params < 8) c->num_fp_params++;
      else c->num_stack_params++;
    } else {
      if (c->num_gp_params < 6) c->num_gp_params++;
      else c->num_stack_params++;
    }
  }

  c->frameless = !has_call && !c->has_dyn_alloca && c->nsaved_regs == 0 && !any_alloca &&
                 !any_spill && c->num_stack_params == 0 && !fn->is_variadic;

  StrBuf fb;
  sb_init(&fb);
  if (!fn->is_static) sb_printf(&fb, ".globl %s\n", fn->name);
  sb_printf(&fb, ".type %s, @function\n%s:\n", fn->name, fn->name);
  if (!c->frameless) {
    sb_puts(&fb, "  pushq %rbp\n  movq %rsp, %rbp\n");
    for (int i = 0; i < c->nsaved_regs; ++i) {
      sb_printf(&fb, "  pushq %s\n", k_x64_regs[c->saved_regs[i]]);
    }
    if (c->sub_bytes > 0) sb_printf(&fb, "  subq $%d, %%rsp\n", c->sub_bytes);
  }

  static const char *const arg_regs[6] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};
  if (fn->is_variadic) {
    for (int k = 0; k < 6; ++k) {
      sb_printf(&fb, "  movq %s, %d(%%rbp)\n", arg_regs[k], -c->va_save_off + 8 * k);
    }
    for (int k = 0; k < 8; ++k) {
      sb_printf(&fb, "  movsd %%xmm%d, %d(%%rbp)\n", k, -c->va_save_off + 48 + 16 * k);
    }
  }

  /* Incoming GPR params */
  RegMove pmvs[8];
  int npmvs = 0;
  int gp_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    if (p->is_float || p->on_stack) continue;
    if (gp_i >= 6) break;
    const char *src = arg_regs[gp_i++];
    int r = c->ra.reg_of[p->vreg];
    if (r >= 0) {
      if (strcmp(k_x64_regs[r], src) != 0) {
        pmvs[npmvs].dst = k_x64_regs[r];
        pmvs[npmvs].src = src;
        pmvs[npmvs].done = false;
        npmvs++;
      }
    } else {
      store_vreg(c, p->vreg, src, &fb);
    }
  }
  emit_parallel_moves(pmvs, npmvs, &fb);

  /* Incoming XMM params */
  int fp_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    if (!p->is_float || p->on_stack) continue;
    if (fp_i >= 8) break;
    int xi = fp_i++;
    const char *dp = phys_of_vreg(c, p->vreg);
    if (dp) sb_printf(&fb, "  movq %%xmm%d, %s\n", xi, dp);
    else {
      sb_printf(&fb, "  movq %%xmm%d, %%rax\n", xi);
      store_vreg(c, p->vreg, "%rax", &fb);
    }
  }

  /* Incoming stack params */
  gp_i = 0;
  fp_i = 0;
  int stk_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    bool in_reg = !p->on_stack && (p->is_float ? (fp_i++ < 8) : (gp_i++ < 6));
    if (in_reg) continue;
    int off = 16 + stk_i++ * 8;
    sb_printf(&fb, "  movq %d(%%rbp), %%rax\n", off);
    store_vreg(c, p->vreg, "%rax", &fb);
  }

  /* Re-extend narrow integer register params */
  gp_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    if (p->is_float || p->on_stack) continue;
    if (gp_i++ >= 6) break;
    if (p->ext_width == 0) continue;
    const char *dp = gpr_of_vreg(c, p->vreg);
    if (!dp && c->spill_off[p->vreg] == 0) continue;
    const char *reg = dp ? dp : "%rax";
    if (!dp) load_op(c, op_vreg(p->vreg), "%rax", &fb);
    const char *sub = sub_reg_name(reg, p->ext_width);
    if (p->ext_width == 4) {
      if (p->ext_unsigned) sb_printf(&fb, "  movl %s, %s\n", sub, sub);
      else sb_printf(&fb, "  movslq %s, %s\n", sub, reg);
    } else if (p->ext_width == 2) {
      sb_printf(&fb, "  %s %s, %s\n", p->ext_unsigned ? "movzwq" : "movswq", sub, reg);
    } else {
      sb_printf(&fb, "  %s %s, %s\n", p->ext_unsigned ? "movzbq" : "movsbq", sub, reg);
    }
    if (!dp) store_vreg(c, p->vreg, "%rax", &fb);
  }

  /* Count uses per vreg in function for single-use fusion checks */
  int *uses = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < fn->next_vreg) uses[a.vreg]++;
      }
    }
  }

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    const IrBlock *next_bb = bb->next;
    sb_printf(&fb, ".L%s_%s:\n", fn->name, bb->name);
    for (IrInst *in = bb->head; in; in = in->next) {
      /* Fuse single-use ICmp + CondBr */
      if (in->op == IR_ICMP && in->next && in->next == bb->tail && in->next->op == IR_CONDBR &&
          in->result >= 0 && uses[in->result] == 1 && ir_inst_arg(in->next, 0).kind == OP_VREG &&
          ir_inst_arg(in->next, 0).vreg == in->result) {
        const IrInst *br = in->next;
        IrOperand l = ir_inst_arg(in, 0), r = ir_inst_arg(in, 1);
        const char *lr = gpr_of_op(c, l);
        if (!lr) {
          load_op(c, l, "%rax", &fb);
          lr = "%rax";
        }
        if (r.kind == OP_IMM && r.imm == 0) {
          sb_printf(&fb, "  testq %s, %s\n", lr, lr);
        } else if (r.kind == OP_IMM && fits_imm32(r.imm)) {
          sb_printf(&fb, "  cmpq $%lld, %s\n", (long long)r.imm, lr);
        } else {
          const char *rr = gpr_of_op(c, r);
          if (!rr) {
            load_op(c, r, "%rcx", &fb);
            rr = "%rcx";
          }
          sb_printf(&fb, "  cmpq %s, %s\n", rr, lr);
        }
        if (br->target_true == next_bb && br->target_false != next_bb) {
          sb_printf(&fb, "  j%s .L%s_%s\n", cc_suffix(invert_pred(in->pred)), fn->name,
                    br->target_false->name);
        } else {
          sb_printf(&fb, "  j%s .L%s_%s\n", cc_suffix(in->pred), fn->name, br->target_true->name);
          if (br->target_false != next_bb) {
            sb_printf(&fb, "  jmp .L%s_%s\n", fn->name, br->target_false->name);
          }
        }
        in = in->next;
        continue;
      }
      /* Fuse single-use Gep + Load/Store */
      if (in->op == IR_GEP && in->next && in->result >= 0 && uses[in->result] == 1 &&
          (in->gep_stride == 1 || in->gep_stride == 2 || in->gep_stride == 4 ||
           in->gep_stride == 8)) {
        const IrInst *nxt = in->next;
        if (nxt->op == IR_LOAD && ir_inst_arg(nxt, 0).kind == OP_VREG &&
            ir_inst_arg(nxt, 0).vreg == in->result) {
          char *addr = format_gep_mem(c, in, "%rax", "%rcx", &fb);
          emit_load_from(c, addr, nxt, &fb);
          in = in->next;
          continue;
        }
        if (nxt->op == IR_STORE && ir_inst_arg(nxt, 1).kind == OP_VREG &&
            ir_inst_arg(nxt, 1).vreg == in->result) {
          char *addr = format_gep_mem(c, in, "%rdx", "%rcx", &fb);
          emit_store_to(c, addr, nxt, &fb);
          in = in->next;
          continue;
        }
      }
      emit_inst_x64(c, in, next_bb, &fb);
    }
  }
  sb_putc(&fb, '\n');
  peephole_emit_x64(fb.data, out);
  sb_free(&fb);
}

void emit_x86_64_module(IrModule *mod, StrBuf *out, bool dump_ra, PtrVec *out_json_ra) {
  X64Ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  strmap_init(&ctx.defined_funcs);
  sb_init(&ctx.jump_tables);

  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (!fn->is_decl) strmap_put(&ctx.defined_funcs, fn->name, (void *)1);
  }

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
      sb_printf(out, ".align %d\n.type %s, @object\n.size %s, %d\n%s:\n", g->align, g->name,
                g->name, g->size, g->name);
      if (!g->has_init) {
        sb_printf(out, "  .zero %d\n", g->size);
      } else {
        int emitted = 0;
        for (int i = 0; i < g->nitems; ++i) {
          const IrDataItem *d = &g->items[i];
          if (d->kind == DATA_INT) {
            const char *dir = d->size == 1 ? ".byte" : d->size == 2 ? ".short" : d->size == 4 ? ".long" : ".quad";
            sb_printf(out, "  %s %lld\n", dir, (long long)d->val);
          } else if (d->kind == DATA_SYM) {
            if (d->val > 0) sb_printf(out, "  .quad %s+%lld\n", d->sym, (long long)d->val);
            else if (d->val < 0) sb_printf(out, "  .quad %s%lld\n", d->sym, (long long)d->val);
            else sb_printf(out, "  .quad %s\n", d->sym);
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

  sb_puts(out, ".section .text\n.align 16\n");
  for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
    if (fn->is_decl) continue;
    emit_func_x64(&ctx, fn, dump_ra, out);
    if (out_json_ra) {
      StrBuf jb;
      sb_init(&jb);
      int in_r = 0, sp_r = 0;
      for (int v = 0; v < ctx.ra.nvregs; ++v) {
        if (ctx.ra.reg_of[v] >= 0) in_r++;
        else if (ctx.ra.is_spilled[v]) sp_r++;
      }
      sb_printf(&jb, "    {\"name\": \"%s\", \"numRegs\": %d, \"inRegs\": %d, \"spilled\": %d, \"intervals\": [\n",
                fn->name, X64_NUM_ALL, in_r, sp_r);
      for (int i = 0; i < ctx.ra.nintervals; ++i) {
        const LiveIv *iv = &ctx.ra.intervals[i];
        int r = ctx.ra.reg_of[iv->vreg];
        sb_printf(&jb,
                  "      {\"vreg\": %d, \"start\": %d, \"end\": %d, \"segments\": %d, "
                  "\"crossesCall\": %s, \"reg\": \"%s\"}%s\n",
                  iv->vreg, iv->start, iv->end, iv->segments, iv->crosses_call ? "true" : "false",
                  r >= 0 ? k_x64_regs[r] : "SPILL", (i + 1 < ctx.ra.nintervals) ? "," : "");
      }
      sb_puts(&jb, "    ]}");
      pvec_push(out_json_ra, arena_strndup(jb.data, jb.len));
      sb_free(&jb);
    }
  }

  if (ctx.jump_tables.len > 0) {
    sb_puts(out, ".section .rodata\n.align 4\n");
    sb_append(out, ctx.jump_tables.data, ctx.jump_tables.len);
  }
  sb_free(&ctx.jump_tables);
  sb_puts(out, ".section .note.GNU-stack,\"\",@progbits\n");
}
