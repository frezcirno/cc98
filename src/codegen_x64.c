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
  const IrInst **remat;
  bool *not_i64_min;
  bool *fits_s32;
  bool *nonneg_s32;
  bool *only_low32;
  bool *is_vec;
  bool *is_bcast;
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

static bool is_pow2_u64(uint64_t v, int *out_sh) {
  if (v == 0 || (v & (v - 1ULL)) != 0) return false;
  int s = 0;
  while ((v >> s) > 1ULL) s++;
  *out_sh = s;
  return true;
}

typedef struct SdivMagic64 SdivMagic64;
struct SdivMagic64 {
  int64_t M;
  int s;
};

typedef struct UdivMagic64 UdivMagic64;
struct UdivMagic64 {
  uint64_t M;
  int a;
  int s;
};

/* Hacker's Delight Fig. 10-1 (64-bit signed constant division magic multiplier, pure C99) */
static SdivMagic64 compute_sdiv64_magic(int64_t d) {
  const uint64_t two63 = 0x8000000000000000ULL;
  uint64_t ad = (d < 0) ? (0ULL - (uint64_t)d) : (uint64_t)d;
  uint64_t t = two63 + ((uint64_t)d >> 63);
  uint64_t anc = t - 1ULL - (t % ad);
  int p = 63;
  uint64_t q1 = two63 / anc;
  uint64_t r1 = two63 - q1 * anc;
  uint64_t q2 = two63 / ad;
  uint64_t r2 = two63 - q2 * ad;
  uint64_t delta;
  do {
    p++;
    q1 *= 2ULL;
    r1 *= 2ULL;
    if (r1 >= anc) {
      q1 += 1ULL;
      r1 -= anc;
    }
    q2 *= 2ULL;
    r2 *= 2ULL;
    if (r2 >= ad) {
      q2 += 1ULL;
      r2 -= ad;
    }
    delta = ad - r2;
  } while (q1 < delta || (q1 == delta && r1 == 0ULL));
  SdivMagic64 mag;
  uint64_t m_u = q2 + 1ULL;
  if (d < 0) m_u = 0ULL - m_u;
  mag.M = (int64_t)m_u;
  mag.s = p - 64;
  return mag;
}

/* Hacker's Delight Fig. 10-2 (64-bit unsigned constant division magic multiplier, pure C99) */
static UdivMagic64 compute_udiv64_magic(uint64_t d) {
  const uint64_t two63 = 0x8000000000000000ULL;
  const uint64_t max64 = 0xffffffffffffffffULL;
  UdivMagic64 mag;
  mag.a = 0;
  uint64_t nc = max64 - ((0ULL - d) % d);
  int p = 63;
  uint64_t q1 = two63 / nc;
  uint64_t r1 = two63 - q1 * nc;
  uint64_t q2 = (two63 - 1ULL) / d;
  uint64_t r2 = (two63 - 1ULL) - q2 * d;
  uint64_t delta;
  do {
    p++;
    if (r1 >= nc - r1) {
      q1 = q1 * 2ULL + 1ULL;
      r1 = r1 * 2ULL - nc;
    } else {
      q1 = q1 * 2ULL;
      r1 = r1 * 2ULL;
    }
    if (r2 + 1ULL >= d - r2) {
      if (q2 >= two63 - 1ULL) mag.a = 1;
      q2 = q2 * 2ULL + 1ULL;
      r2 = r2 * 2ULL + 1ULL - d;
    } else {
      if (q2 >= two63) mag.a = 1;
      q2 = q2 * 2ULL;
      r2 = r2 * 2ULL + 1ULL;
    }
    delta = d - 1ULL - r2;
  } while (p < 128 && (q1 < delta || (q1 == delta && r1 == 0ULL)));
  mag.M = q2 + 1ULL;
  mag.s = p - 64;
  return mag;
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
    } else if (c->remat && c->remat[op.vreg] != NULL) {
      const IrInst *rm = c->remat[op.vreg];
      if (rm->op == IR_COPY) {
        load_op(c, ir_inst_arg(rm, 0), reg, os);
      } else if (rm->op == IR_GEP) {
        IrOperand b = ir_inst_arg(rm, 0), idx = ir_inst_arg(rm, 1);
        int64_t disp = idx.imm * rm->gep_stride - (int64_t)c->alloca_off[b.vreg];
        sb_printf(os, "  leaq %lld(%%rbp), %s\n", (long long)disp, reg);
      }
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
  int ext_w;
  bool ext_u;
  bool done;
};

static void emit_reg_ext_move(const char *src, const char *dst, int ext_w, bool ext_u, StrBuf *os) {
  if (ext_w == 4) {
    if (ext_u) sb_printf(os, "  movl %s, %s\n", sub_reg_name(src, 4), sub_reg_name(dst, 4));
    else sb_printf(os, "  movslq %s, %s\n", sub_reg_name(src, 4), dst);
  } else if (ext_w == 2) {
    if (ext_u) sb_printf(os, "  movzwl %s, %s\n", sub_reg_name(src, 2), sub_reg_name(dst, 4));
    else sb_printf(os, "  movswq %s, %s\n", sub_reg_name(src, 2), dst);
  } else if (ext_w == 1) {
    if (ext_u) sb_printf(os, "  movzbl %s, %s\n", sub_reg_name(src, 1), sub_reg_name(dst, 4));
    else sb_printf(os, "  movsbq %s, %s\n", sub_reg_name(src, 1), dst);
  } else if (strcmp(src, dst) != 0) {
    sb_printf(os, "  movq %s, %s\n", src, dst);
  }
}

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
      emit_reg_ext_move(mvs[ready].src, mvs[ready].dst, mvs[ready].ext_w, mvs[ready].ext_u, os);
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

static const char *vec_op_reg(const X64Ctx *c, IrOperand val, const char *scratch, StrBuf *os) {
  if (val.kind == OP_VREG) {
    const char *fp = fp_of_vreg(c, val.vreg);
    if (fp) return fp;
    if (c->spill_off[val.vreg] != 0) {
      sb_printf(os, "  movdqu -%d(%%rbp), %s\n", c->spill_off[val.vreg], scratch);
      return scratch;
    }
  }
  sb_printf(os, "  pxor %s, %s\n", scratch, scratch);
  return scratch;
}

static void store_vec_vreg(const X64Ctx *c, int v, const char *src_xmm, StrBuf *os) {
  if (v < 0 || v >= c->ra.nvregs) return;
  const char *fp = fp_of_vreg(c, v);
  if (fp) {
    if (strcmp(fp, src_xmm) != 0) sb_printf(os, "  movdqa %s, %s\n", src_xmm, fp);
  } else if (c->spill_off[v] != 0) {
    sb_printf(os, "  movdqu %s, -%d(%%rbp)\n", src_xmm, c->spill_off[v]);
  }
}

static void emit_load_from(const X64Ctx *c, const char *addr, const IrInst *ld, StrBuf *os) {
  if (ld->op == IR_VLOAD128) {
    const char *fp = fp_of_vreg(c, ld->result);
    if (fp) {
      sb_printf(os, "  movdqu %s, %s\n", addr, fp);
    } else {
      sb_printf(os, "  movdqu %s, %%xmm0\n", addr);
      store_vec_vreg(c, ld->result, "%xmm0", os);
    }
    return;
  }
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
  if (st->op == IR_VSTORE128) {
    const char *vx = vec_op_reg(c, val, "%xmm0", os);
    sb_printf(os, "  movdqu %s, %s\n", vx, addr);
    return;
  }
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
  if (b_op.kind == OP_VREG && c->alloca_off[b_op.vreg] != 0) {
    int64_t aoff = (int64_t)c->alloca_off[b_op.vreg];
    if (i_op.kind == OP_IMM && fits_imm32(i_op.imm * gep->gep_stride - aoff)) {
      int64_t disp = i_op.imm * gep->gep_stride - aoff;
      return disp == 0 ? arena_fmt("(%%rbp)") : arena_fmt("%lld(%%rbp)", (long long)disp);
    }
    const char *idx = gpr_of_op(c, i_op);
    if (!idx) {
      load_op(c, i_op, sidx, os);
      idx = sidx;
    }
    return arena_fmt("-%lld(%%rbp, %s, %d)", (long long)aoff, idx, gep->gep_stride);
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

static char *format_ptr_mem(const X64Ctx *c, const IrInst *opt_gep, IrOperand ptr_op,
                            const char *sbase, const char *sidx, StrBuf *os) {
  if (opt_gep) return format_gep_mem(c, opt_gep, sbase, sidx, os);
  if (ptr_op.kind == OP_GLOBAL) return arena_fmt("%s(%%rip)", ptr_op.global_name);
  if (ptr_op.kind == OP_VREG && c->alloca_off[ptr_op.vreg] != 0)
    return arena_fmt("-%d(%%rbp)", c->alloca_off[ptr_op.vreg]);
  const char *pr = gpr_of_op(c, ptr_op);
  if (!pr) {
    load_op(c, ptr_op, sbase, os);
    pr = sbase;
  }
  return arena_fmt("(%s)", pr);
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
        } else if (a0.kind == OP_VREG && c->alloca_off[a0.vreg] != 0 &&
                   fits_imm32(off - (int64_t)c->alloca_off[a0.vreg])) {
          int64_t disp = off - (int64_t)c->alloca_off[a0.vreg];
          sb_printf(os, "  leaq %lld(%%rbp), %s\n", (long long)disp, dst);
        } else {
          load_op(c, a0, dst, os);
          if (off != 0) sb_printf(os, "  addq $%lld, %s\n", (long long)off, dst);
        }
      } else if (a0.kind == OP_VREG && c->alloca_off[a0.vreg] != 0 && ip &&
                 (in->gep_stride == 1 || in->gep_stride == 2 || in->gep_stride == 4 ||
                  in->gep_stride == 8)) {
        sb_printf(os, "  leaq -%d(%%rbp, %s, %d), %s\n", c->alloca_off[a0.vreg], ip,
                  in->gep_stride, dst);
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
      if (a1.kind == OP_IMM && a1.imm != 0 && a1.imm != INT64_MIN) {
        int64_t d = a1.imm;
        const char *dp = gpr_of_vreg(c, in->result);
        const char *dst = dp ? dp : "%rax";
        if (d == 1 || d == -1) {
          if (in->op == IR_SREM) {
            load_op(c, op_imm(0), dst, os);
          } else {
            load_op(c, a0, dst, os);
            if (d == -1) sb_printf(os, "  negq %s\n", dst);
          }
          if (!dp) store_vreg(c, in->result, dst, os);
          break;
        }
        int64_t ad = d < 0 ? -d : d;
        int sh = 0;
        if (is_pow2_pos(ad, &sh)) {
          load_op(c, a0, "%rax", os);
          if (sh == 1) {
            sb_puts(os, "  movq %rax, %rdx\n  shrq $63, %rdx\n");
          } else {
            sb_printf(os, "  cqto\n  shrq $%d, %%rdx\n", 64 - sh);
          }
          if (in->op == IR_SDIV) {
            sb_printf(os, "  addq %%rdx, %%rax\n  sarq $%d, %%rax\n", sh);
            if (d < 0) sb_puts(os, "  negq %rax\n");
            store_vreg(c, in->result, "%rax", os);
          } else {
            sb_puts(os, "  addq %rdx, %rax\n");
            if (sh <= 31) {
              sb_printf(os, "  andl $%lld, %%eax\n", (long long)((1ULL << sh) - 1ULL));
            } else if (sh == 32) {
              sb_puts(os, "  movl %eax, %eax\n");
            } else {
              sb_printf(os, "  movabsq $%lld, %%rcx\n  andq %%rcx, %%rax\n",
                        (long long)((1ULL << sh) - 1ULL));
            }
            sb_puts(os, "  subq %rdx, %rax\n");
            store_vreg(c, in->result, "%rax", os);
          }
          break;
        }
        SdivMagic64 mag = compute_sdiv64_magic(d);
        const char *sr = gpr_of_op(c, a0);
        load_op(c, op_imm(mag.M), "%rcx", os);
        load_op(c, a0, "%rax", os);
        sb_puts(os, "  imulq %rcx\n");
        bool need_n = (d > 0 && mag.M < 0) || (d < 0 && mag.M > 0) || (in->op == IR_SREM);
        if (need_n && !sr) {
          load_op(c, a0, "%rcx", os);
          sr = "%rcx";
        }
        if (d > 0 && mag.M < 0) sb_printf(os, "  addq %s, %%rdx\n", sr);
        else if (d < 0 && mag.M > 0) sb_printf(os, "  subq %s, %%rdx\n", sr);
        if (mag.s > 0) sb_printf(os, "  sarq $%d, %%rdx\n", mag.s);
        sb_puts(os, "  movq %rdx, %rax\n  shrq $63, %rax\n  addq %rdx, %rax\n");
        if (in->op == IR_SDIV) {
          store_vreg(c, in->result, "%rax", os);
        } else {
          if (fits_imm32(d)) {
            sb_printf(os, "  imulq $%lld, %%rax, %%rax\n", (long long)d);
          } else {
            sb_printf(os, "  movabsq $%lld, %%rdx\n  imulq %%rdx, %%rax\n", (long long)d);
          }
          const char *rdst = dp ? dp : "%rdx";
          if (strcmp(sr, rdst) != 0) sb_printf(os, "  movq %s, %s\n", sr, rdst);
          sb_printf(os, "  subq %%rax, %s\n", rdst);
          if (!dp) store_vreg(c, in->result, rdst, os);
        }
        break;
      }
      /* Fast 32-bit hardware `cltd; idivl` when dividend is in [0, INT32_MAX] & divisor fits s32 */
      bool can_idiv32 =
          ((a0.kind == OP_IMM && a0.imm >= 0 && a0.imm <= 2147483647LL) ||
           (a0.kind == OP_VREG && a0.vreg >= 0 && c->nonneg_s32 && c->nonneg_s32[a0.vreg])) &&
          ((a1.kind == OP_IMM && a1.imm >= -2147483648LL && a1.imm <= 2147483647LL) ||
           (a1.kind == OP_VREG && a1.vreg >= 0 && c->fits_s32 && c->fits_s32[a1.vreg]));
      const char *dr = gpr_of_op(c, a1);
      if (!dr) {
        load_op(c, a1, "%rcx", os);
        dr = "%rcx";
      }
      if (can_idiv32) {
        const char *sr0 = gpr_of_op(c, a0);
        if (sr0) sb_printf(os, "  movl %s, %%eax\n", sub_reg_name(sr0, 4));
        else load_op(c, a0, "%rax", os);
        sb_printf(os, "  cltd\n  idivl %s\n", sub_reg_name(dr, 4));
        if (in->op == IR_SREM) {
          /* a0 >= 0 => remainder in [0, INT32_MAX], already zero-extended in %rdx */
          store_vreg(c, in->result, "%rdx", os);
        } else {
          const char *dp = gpr_of_vreg(c, in->result);
          const char *dst = dp ? dp : "%rax";
          if (c->only_low32 && in->result >= 0 && c->only_low32[in->result]) {
            if (strcmp(dst, "%rax") != 0)
              sb_printf(os, "  movl %%eax, %s\n", sub_reg_name(dst, 4));
          } else {
            sb_printf(os, "  movslq %%eax, %s\n", dst);
          }
          if (!dp) store_vreg(c, in->result, dst, os);
        }
        break;
      }

      /* Guard INT64_MIN / -1 so hardware idivq never traps with SIGFPE */
      load_op(c, a0, "%rax", os);
      bool safe_dividend = (a0.kind == OP_IMM && a0.imm != INT64_MIN) ||
                           (a0.kind == OP_VREG && a0.vreg >= 0 && c->not_i64_min &&
                            c->not_i64_min[a0.vreg]);
      if (safe_dividend) {
        sb_printf(os, "  cqto\n  idivq %s\n", dr);
        store_vreg(c, in->result, in->op == IR_SREM ? "%rdx" : "%rax", os);
        break;
      }
      int id = c->div_lbl_id++;
      if (in->op == IR_SREM) {
        sb_printf(os, "  xorl %%edx, %%edx\n  cmpq $-1, %s\n  je .Lsdiv_done_%d\n", dr, id);
        sb_printf(os, "  cqto\n  idivq %s\n.Lsdiv_done_%d:\n", dr, id);
        store_vreg(c, in->result, "%rdx", os);
      } else {
        sb_printf(os, "  cmpq $-1, %s\n  jne .Lsdiv_go_%d\n  negq %%rax\n  jmp .Lsdiv_done_%d\n",
                  dr, id, id);
        sb_printf(os, ".Lsdiv_go_%d:\n  cqto\n  idivq %s\n.Lsdiv_done_%d:\n", id, dr, id);
        store_vreg(c, in->result, "%rax", os);
      }
      break;
    }
    case IR_UDIV:
    case IR_UREM: {
      int sh = 0;
      if (a1.kind == OP_IMM && a1.imm != 0) {
        uint64_t ud = (uint64_t)a1.imm;
        const char *dp = gpr_of_vreg(c, in->result);
        const char *t = dp ? dp : "%rax";
        if (is_pow2_u64(ud, &sh)) {
          load_op(c, a0, t, os);
          if (in->op == IR_UDIV) {
            if (sh > 0) sb_printf(os, "  shrq $%d, %s\n", sh, t);
          } else {
            uint64_t mask = ud - 1ULL;
            if (mask == 0ULL) {
              load_op(c, op_imm(0), t, os);
            } else if (mask <= 2147483647ULL) {
              sb_printf(os, "  andl $%llu, %s\n", (unsigned long long)mask, sub_reg_name(t, 4));
            } else if (mask == 0xffffffffULL) {
              sb_printf(os, "  movl %s, %s\n", sub_reg_name(t, 4), sub_reg_name(t, 4));
            } else {
              sb_printf(os, "  movabsq $%lld, %%rcx\n  andq %%rcx, %s\n", (long long)mask, t);
            }
          }
          if (!dp) store_vreg(c, in->result, t, os);
          break;
        }
        UdivMagic64 mag = compute_udiv64_magic(ud);
        const char *sr = gpr_of_op(c, a0);
        load_op(c, op_imm((int64_t)mag.M), "%rcx", os);
        load_op(c, a0, "%rax", os);
        sb_puts(os, "  mulq %rcx\n");
        bool need_n = (mag.a != 0) || (in->op == IR_UREM);
        if (need_n && !sr) {
          load_op(c, a0, "%rcx", os);
          sr = "%rcx";
        }
        const char *qreg = "%rdx";
        if (mag.a == 0) {
          if (mag.s > 0) sb_printf(os, "  shrq $%d, %%rdx\n", mag.s);
          qreg = "%rdx";
        } else {
          sb_printf(os,
                    "  movq %s, %%rax\n  subq %%rdx, %%rax\n  shrq $1, %%rax\n  addq %%rdx, %%rax\n",
                    sr);
          if (mag.s - 1 > 0) sb_printf(os, "  shrq $%d, %%rax\n", mag.s - 1);
          qreg = "%rax";
        }
        if (in->op == IR_UDIV) {
          store_vreg(c, in->result, qreg, os);
        } else {
          if (fits_imm32((int64_t)ud)) {
            sb_printf(os, "  imulq $%lld, %s, %%rax\n", (long long)(int64_t)ud, qreg);
          } else {
            if (strcmp(qreg, "%rax") != 0) sb_printf(os, "  movq %s, %%rax\n", qreg);
            sb_printf(os, "  movabsq $%lld, %%rdx\n  imulq %%rdx, %%rax\n", (long long)(int64_t)ud);
          }
          const char *rdst = dp ? dp : "%rdx";
          if (strcmp(sr, rdst) != 0) sb_printf(os, "  movq %s, %s\n", sr, rdst);
          sb_printf(os, "  subq %%rax, %s\n", rdst);
          if (!dp) store_vreg(c, in->result, rdst, os);
        }
        break;
      }
      const char *dr = gpr_of_op(c, a1);
      if (!dr) {
        load_op(c, a1, "%rcx", os);
        dr = "%rcx";
      }
      load_op(c, a0, "%rax", os);
      sb_printf(os, "  xorl %%edx, %%edx\n  divq %s\n", dr);
      store_vreg(c, in->result, in->op == IR_UDIV ? "%rax" : "%rdx", os);
      break;
    }
    case IR_AND: {
      if (a1.kind == OP_IMM &&
          (a1.imm == 0xffffffffLL || a1.imm == 0xffffLL || a1.imm == 0xffLL)) {
        const char *dp = gpr_of_vreg(c, in->result);
        const char *dst = dp ? dp : "%rax";
        const char *sr = gpr_of_op(c, a0);
        if (a1.imm == 0xffffffffLL) {
          if (sr) sb_printf(os, "  movl %s, %s\n", sub_reg_name(sr, 4), sub_reg_name(dst, 4));
          else if (a0.kind == OP_VREG && c->spill_off[a0.vreg] != 0)
            sb_printf(os, "  movl -%d(%%rbp), %s\n", c->spill_off[a0.vreg], sub_reg_name(dst, 4));
          else {
            load_op(c, a0, dst, os);
            sb_printf(os, "  movl %s, %s\n", sub_reg_name(dst, 4), sub_reg_name(dst, 4));
          }
        } else if (a1.imm == 0xffffLL) {
          if (sr) sb_printf(os, "  movzwl %s, %s\n", sub_reg_name(sr, 2), sub_reg_name(dst, 4));
          else if (a0.kind == OP_VREG && c->spill_off[a0.vreg] != 0)
            sb_printf(os, "  movzwl -%d(%%rbp), %s\n", c->spill_off[a0.vreg], sub_reg_name(dst, 4));
          else {
            load_op(c, a0, dst, os);
            sb_printf(os, "  movzwl %s, %s\n", sub_reg_name(dst, 2), sub_reg_name(dst, 4));
          }
        } else {
          if (sr) sb_printf(os, "  movzbl %s, %s\n", sub_reg_name(sr, 1), sub_reg_name(dst, 4));
          else if (a0.kind == OP_VREG && c->spill_off[a0.vreg] != 0)
            sb_printf(os, "  movzbl -%d(%%rbp), %s\n", c->spill_off[a0.vreg], sub_reg_name(dst, 4));
          else {
            load_op(c, a0, dst, os);
            sb_printf(os, "  movzbl %s, %s\n", sub_reg_name(dst, 1), sub_reg_name(dst, 4));
          }
        }
        if (!dp) store_vreg(c, in->result, dst, os);
        break;
      }
      if (a1.kind == OP_IMM && a1.imm > 0 && a1.imm <= 2147483647LL) {
        const char *dp = gpr_of_vreg(c, in->result);
        const char *dst = dp ? dp : "%rax";
        load_op(c, a0, dst, os);
        sb_printf(os, "  andl $%lld, %s\n", (long long)a1.imm, sub_reg_name(dst, 4));
        if (!dp) store_vreg(c, in->result, dst, os);
        break;
      }
      emit_bin_x64(c, "andq", in, true, os);
      break;
    }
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
      sb_printf(os, "  testq %s, %s\n  sete %%al\n  movzbl %%al, %s\n", sr, sr,
                sub_reg_name(dst, 4));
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
      const char *dst32 = sub_reg_name(dst, 4);
      if (in->pred == ICMP_EQ) {
        sb_printf(os, "  ucomisd %s, %s\n  sete %%al\n  setnp %%cl\n  andb %%cl, %%al\n  movzbl %%al, %s\n",
                  rhs, lhs, dst32);
      } else if (in->pred == ICMP_NE) {
        sb_printf(os, "  ucomisd %s, %s\n  setne %%al\n  setp %%cl\n  orb %%cl, %%al\n  movzbl %%al, %s\n",
                  rhs, lhs, dst32);
      } else if (in->pred == ICMP_LT || in->pred == ICMP_ULT) {
        sb_printf(os, "  ucomisd %s, %s\n  seta %%al\n  movzbl %%al, %s\n", lhs, rhs, dst32);
      } else if (in->pred == ICMP_LE || in->pred == ICMP_ULE) {
        sb_printf(os, "  ucomisd %s, %s\n  setae %%al\n  movzbl %%al, %s\n", lhs, rhs, dst32);
      } else if (in->pred == ICMP_GT || in->pred == ICMP_UGT) {
        sb_printf(os, "  ucomisd %s, %s\n  seta %%al\n  movzbl %%al, %s\n", rhs, lhs, dst32);
      } else {
        sb_printf(os, "  ucomisd %s, %s\n  setae %%al\n  movzbl %%al, %s\n", rhs, lhs, dst32);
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
      sb_printf(os, "  set%s %%al\n  movzbl %%al, %s\n", cc_suffix(in->pred), sub_reg_name(dst, 4));
      if (!dp) store_vreg(c, in->result, dst, os);
      break;
    }
    case IR_SELECT: {
      IrOperand a2 = ir_inst_arg(in, 2);
      const char *cr = gpr_of_op(c, a0);
      if (!cr) {
        load_op(c, a0, "%rdx", os);
        cr = "%rdx";
      }
      const char *dp = gpr_of_vreg(c, in->result);
      const char *tr = gpr_of_op(c, a1);
      if (dp && tr && strcmp(dp, tr) == 0 && strcmp(dp, cr) != 0) {
        const char *fr = gpr_of_op(c, a2);
        if (!fr) {
          load_op(c, a2, "%rax", os);
          fr = "%rax";
        }
        sb_printf(os, "  testq %s, %s\n  cmoveq %s, %s\n", cr, cr, fr, dp);
        break;
      }
      if (!tr) {
        load_op(c, a1, "%rcx", os);
        tr = "%rcx";
      }
      if (dp && strcmp(dp, cr) != 0 && strcmp(dp, tr) != 0) {
        load_op(c, a2, dp, os);
        sb_printf(os, "  testq %s, %s\n  cmovneq %s, %s\n", cr, cr, tr, dp);
        break;
      }
      load_op(c, a2, "%rax", os);
      sb_printf(os, "  testq %s, %s\n  cmovneq %s, %%rax\n", cr, cr, tr);
      store_vreg(c, in->result, "%rax", os);
      break;
    }
    case IR_COPY: {
      if (in->result >= 0 && c->is_vec && c->is_vec[in->result]) {
        const char *sx = vec_op_reg(c, a0, "%xmm0", os);
        store_vec_vreg(c, in->result, sx, os);
        break;
      }
      const char *dfp = fp_of_vreg(c, in->result);
      const char *sfp = (a0.kind == OP_VREG) ? fp_of_vreg(c, a0.vreg) : NULL;
      if (dfp && sfp) {
        if (strcmp(dfp, sfp) != 0) sb_printf(os, "  movsd %s, %s\n", sfp, dfp);
        break;
      }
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
        if (c->fn->ret_float) {
          const char *fp = (a0.kind == OP_VREG) ? fp_of_vreg(c, a0.vreg) : NULL;
          if (fp) sb_printf(os, "  movsd %s, %%xmm0\n", fp);
          else {
            load_op(c, a0, "%rax", os);
            sb_puts(os, "  movq %rax, %xmm0\n");
          }
        } else {
          load_op(c, a0, "%rax", os);
        }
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
        IrOperand sa = ir_inst_arg(in, stk_idxs[i]);
        const char *sr = gpr_of_op(c, sa);
        if (sr) sb_printf(os, "  pushq %s\n", sr);
        else {
          load_op(c, sa, "%rax", os);
          sb_puts(os, "  pushq %rax\n");
        }
      }
      for (int i = 0; i < nfp; ++i) {
        IrOperand fa = ir_inst_arg(in, fp_idxs[i]);
        const char *xfp = (fa.kind == OP_VREG) ? fp_of_vreg(c, fa.vreg) : NULL;
        const char *sr = gpr_of_op(c, fa);
        if (xfp) sb_printf(os, "  movsd %s, %%xmm%d\n", xfp, i);
        else if (sr) sb_printf(os, "  movq %s, %%xmm%d\n", sr, i);
        else {
          load_op(c, fa, "%rax", os);
          sb_printf(os, "  movq %%rax, %%xmm%d\n", i);
        }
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
            mvs[nmvs].ext_w = 0;
            mvs[nmvs].ext_u = false;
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
            mvs[nmvs].ext_w = 0;
            mvs[nmvs].ext_u = false;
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
        const char *xfp = in->ret_float ? fp_of_vreg(c, in->result) : NULL;
        if (xfp) {
          sb_printf(os, "  movsd %%xmm0, %s\n", xfp);
        } else {
          const char *dp = gpr_of_vreg(c, in->result);
          const char *dst = dp ? dp : "%rax";
          if (in->ret_float) {
            sb_printf(os, "  movq %%xmm0, %s\n", dst);
          } else {
            switch (in->ret_ext) {
              case 1: sb_printf(os, "  movsbq %%al, %s\n", dst); break;
              case 2: sb_printf(os, "  movzbl %%al, %s\n", sub_reg_name(dst, 4)); break;
              case 3: sb_printf(os, "  movswq %%ax, %s\n", dst); break;
              case 4: sb_printf(os, "  movzwl %%ax, %s\n", sub_reg_name(dst, 4)); break;
              case 5: sb_printf(os, "  movslq %%eax, %s\n", dst); break;
              case 6: sb_printf(os, "  movl %%eax, %s\n", sub_reg_name(dst, 4)); break;
              default:
                if (strcmp(dst, "%rax") != 0) sb_printf(os, "  movq %%rax, %s\n", dst);
                break;
            }
          }
          if (!dp) store_vreg(c, in->result, dst, os);
        }
      }

      for (int r = 0; r < X64_NUM_CALLER; ++r) {
        if (mask & (1u << r)) sb_printf(os, "  movq -%d(%%rbp), %s\n", c->call_save_off[r], k_x64_regs[r]);
      }
      break;
    }
    case IR_PHI:
      break;
    case IR_VZERO128: {
      const char *fp = fp_of_vreg(c, in->result);
      const char *dst = fp ? fp : "%xmm0";
      sb_printf(os, "  pxor %s, %s\n", dst, dst);
      if (!fp) store_vec_vreg(c, in->result, dst, os);
      break;
    }
    case IR_VBCAST32: {
      const char *fp = fp_of_vreg(c, in->result);
      const char *dst = fp ? fp : "%xmm0";
      if (a0.kind == OP_IMM && a0.imm == 0) {
        sb_printf(os, "  pxor %s, %s\n", dst, dst);
      } else {
        const char *sr = gpr_of_op(c, a0);
        if (!sr) {
          load_op(c, a0, "%rax", os);
          sr = "%rax";
        }
        sb_printf(os, "  movd %s, %s\n  pshufd $0, %s, %s\n", sub_reg_name(sr, 4), dst, dst, dst);
      }
      if (!fp) store_vec_vreg(c, in->result, dst, os);
      break;
    }
    case IR_VLOAD128: {
      char *addr = format_ptr_mem(c, NULL, a0, "%rcx", "%rdx", os);
      emit_load_from(c, addr, in, os);
      break;
    }
    case IR_VSTORE128: {
      char *addr = format_ptr_mem(c, NULL, a1, "%rcx", "%rdx", os);
      emit_store_to(c, addr, in, os);
      break;
    }
    case IR_VADD32:
    case IR_VSUB32:
    case IR_VPAND128:
    case IR_VPOR128:
    case IR_VPXOR128: {
      const char *mnem = (in->op == IR_VADD32)     ? "paddd"
                         : (in->op == IR_VSUB32)   ? "psubd"
                         : (in->op == IR_VPAND128) ? "pand"
                         : (in->op == IR_VPOR128)  ? "por"
                                                   : "pxor";
      bool comm = (in->op != IR_VSUB32);
      const char *dfp = fp_of_vreg(c, in->result);
      const char *v0 = vec_op_reg(c, a0, "%xmm0", os);
      const char *v1 = vec_op_reg(c, a1, "%xmm1", os);
      if (dfp) {
        if (comm && strcmp(v1, dfp) == 0 && strcmp(v0, dfp) != 0) {
          sb_printf(os, "  %s %s, %s\n", mnem, v0, dfp);
        } else if (strcmp(v1, dfp) == 0 && strcmp(v0, dfp) != 0) {
          sb_printf(os, "  movdqa %s, %%xmm0\n  %s %s, %%xmm0\n  movdqa %%xmm0, %s\n", v0, mnem,
                    dfp, dfp);
        } else {
          if (strcmp(v0, dfp) != 0) sb_printf(os, "  movdqa %s, %s\n", v0, dfp);
          sb_printf(os, "  %s %s, %s\n", mnem, v1, dfp);
        }
      } else {
        if (strcmp(v0, "%xmm0") != 0) sb_printf(os, "  movdqa %s, %%xmm0\n", v0);
        sb_printf(os, "  %s %s, %%xmm0\n", mnem, v1);
        store_vec_vreg(c, in->result, "%xmm0", os);
      }
      break;
    }
    case IR_VPSLLD_IMM: {
      int sh = (int)(a1.imm & 31);
      const char *dfp = fp_of_vreg(c, in->result);
      const char *dst = dfp ? dfp : "%xmm0";
      const char *v0 = vec_op_reg(c, a0, "%xmm0", os);
      if (strcmp(v0, dst) != 0) sb_printf(os, "  movdqa %s, %s\n", v0, dst);
      if (sh > 0) sb_printf(os, "  pslld $%d, %s\n", sh, dst);
      if (!dfp) store_vec_vreg(c, in->result, dst, os);
      break;
    }
    case IR_VMUL32: {
      /* Baseline SSE2 4-lane int32 multiply (`pmuludq` + `psrlq $32` + `pshufd $8` + `punpckldq`) */
      const char *dfp = fp_of_vreg(c, in->result);
      const char *dst = dfp ? dfp : "%xmm0";
      const char *f0 = (a0.kind == OP_VREG) ? fp_of_vreg(c, a0.vreg) : NULL;
      const char *f1 = (a1.kind == OP_VREG) ? fp_of_vreg(c, a1.vreg) : NULL;
      bool bc0 = (a0.kind == OP_VREG && a0.vreg >= 0 && c->is_bcast && c->is_bcast[a0.vreg]);
      bool bc1 = (a1.kind == OP_VREG && a1.vreg >= 0 && c->is_bcast && c->is_bcast[a1.vreg]);
      if (f0 && f1 && (bc0 || bc1)) {
        const char *va = bc0 ? f0 : f1;
        const char *vb = bc0 ? f1 : f0;
        sb_printf(os,
                  "  movdqa %s, %%xmm1\n  psrlq $32, %%xmm1\n  pmuludq %s, %%xmm1\n"
                  "  pshufd $8, %%xmm1, %%xmm1\n  movdqa %s, %%xmm0\n  pmuludq %s, %%xmm0\n"
                  "  pshufd $8, %%xmm0, %s\n  punpckldq %%xmm1, %s\n",
                  vb, va, vb, va, dst, dst);
      } else {
        const char *v0 = vec_op_reg(c, a0, "%xmm0", os);
        if (strcmp(v0, "%xmm0") != 0) sb_printf(os, "  movdqa %s, %%xmm0\n", v0);
        const char *v1 = vec_op_reg(c, a1, "%xmm1", os);
        if (strcmp(v1, "%xmm1") != 0) sb_printf(os, "  movdqa %s, %%xmm1\n", v1);
        sb_puts(os,
                "  psrlq $32, %xmm0\n  psrlq $32, %xmm1\n  pmuludq %xmm1, %xmm0\n"
                "  pshufd $8, %xmm0, %xmm0\n");
        const char *v0b = vec_op_reg(c, a0, "%xmm1", os);
        if (strcmp(v0b, "%xmm1") != 0) sb_printf(os, "  movdqa %s, %%xmm1\n", v0b);
        if (f1) {
          sb_printf(os, "  pmuludq %s, %%xmm1\n", f1);
        } else if (dfp) {
          const char *v1b = vec_op_reg(c, a1, dfp, os);
          sb_printf(os, "  pmuludq %s, %%xmm1\n", v1b);
        }
        sb_printf(os, "  pshufd $8, %%xmm1, %s\n  punpckldq %%xmm0, %s\n", dst, dst);
      }
      if (!dfp) store_vec_vreg(c, in->result, dst, os);
      break;
    }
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

enum {
  FUSE_NONE = 0,
  FUSE_SKIP,
  FUSE_GEP_LOAD,
  FUSE_GEP_STORE,
  FUSE_ICMP_BR,
  FUSE_LOAD_ICMP_IMM_BR,
  FUSE_GEP_LOAD_ICMP_IMM_BR,
  FUSE_LOAD_ICMP_IMM_SET,
  FUSE_GEP_LOAD_ICMP_IMM_SET,
  FUSE_LOAD64_ALU,
  FUSE_GEP_LOAD64_ALU,
  FUSE_LOAD32_ALU_LOW,
  FUSE_GEP_LOAD32_ALU_LOW,
  FUSE_LOAD32_ALU_SEXT,
  FUSE_GEP_LOAD32_ALU_SEXT,
  FUSE_LOAD64_ICMP_REG_BR,
  FUSE_GEP_LOAD64_ICMP_REG_BR,
  FUSE_REM_ZERO_BR,
  FUSE_SEXT
};

static IrCmpPred to_unsigned_pred(IrCmpPred p) {
  switch (p) {
    case ICMP_LT: return ICMP_ULT;
    case ICMP_LE: return ICMP_ULE;
    case ICMP_GT: return ICMP_UGT;
    case ICMP_GE: return ICMP_UGE;
    default: return p;
  }
}

static bool can_fuse_load_icmp_imm(const IrInst *ld, const IrInst *cmp, IrCmpPred *out_pred,
                                   const char **out_mnem) {
  if (!ld || !cmp || ld->op != IR_LOAD || cmp->op != IR_ICMP) return false;
  if (ld->mem_volatile || ld->mem_float32 || ld->result < 0) return false;
  IrOperand c0 = ir_inst_arg(cmp, 0), c1 = ir_inst_arg(cmp, 1);
  if (c0.kind != OP_VREG || c0.vreg != ld->result || c1.kind != OP_IMM) return false;
  int64_t imm = c1.imm;
  if (ld->mem_width == 8) {
    if (!fits_imm32(imm)) return false;
    *out_pred = cmp->pred;
    *out_mnem = "cmpq";
    return true;
  }
  if (ld->mem_width == 4) {
    if (!ld->mem_unsigned) {
      if (imm < -2147483648LL || imm > 2147483647LL) return false;
      *out_pred = cmp->pred;
      *out_mnem = "cmpl";
      return true;
    }
    if (imm < 0 || imm > 4294967295LL) return false;
    *out_pred = to_unsigned_pred(cmp->pred);
    *out_mnem = "cmpl";
    return true;
  }
  if (ld->mem_width == 2) {
    if (!ld->mem_unsigned) {
      if (imm < -32768LL || imm > 32767LL) return false;
      *out_pred = cmp->pred;
      *out_mnem = "cmpw";
      return true;
    }
    if (imm < 0 || imm > 65535LL) return false;
    *out_pred = to_unsigned_pred(cmp->pred);
    *out_mnem = "cmpw";
    return true;
  }
  if (ld->mem_width == 1) {
    if (!ld->mem_unsigned) {
      if (imm < -128LL || imm > 127LL) return false;
      *out_pred = cmp->pred;
      *out_mnem = "cmpb";
      return true;
    }
    if (imm < 0 || imm > 255LL) return false;
    *out_pred = to_unsigned_pred(cmp->pred);
    *out_mnem = "cmpb";
    return true;
  }
  return false;
}

static bool can_fuse_load64_alu(const IrInst *ld, const IrInst *alu) {
  if (!ld || !alu || ld->op != IR_LOAD || ld->mem_volatile || ld->mem_float32 ||
      ld->mem_width != 8 || ld->result < 0)
    return false;
  if (alu->op == IR_ADD || alu->op == IR_AND || alu->op == IR_OR || alu->op == IR_XOR) {
    IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
    return (a0.kind == OP_VREG && a0.vreg == ld->result) ||
           (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  if (alu->op == IR_SUB) {
    IrOperand a1 = ir_inst_arg(alu, 1);
    return (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  return false;
}

static bool can_fuse_load32_alu_low(const IrInst *ld, const IrInst *alu, const bool *only_low32) {
  if (!only_low32 || !ld || !alu || ld->op != IR_LOAD || ld->mem_volatile || ld->mem_float32 ||
      ld->mem_width != 4 || ld->result < 0 || alu->result < 0 || !only_low32[alu->result])
    return false;
  if (alu->op == IR_ADD || alu->op == IR_AND || alu->op == IR_OR || alu->op == IR_XOR) {
    IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
    return (a0.kind == OP_VREG && a0.vreg == ld->result) ||
           (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  if (alu->op == IR_SUB) {
    IrOperand a1 = ir_inst_arg(alu, 1);
    return (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  return false;
}

static bool can_fuse_load32_alu_sext(const IrInst *ld, const IrInst *alu, const int *uses) {
  if (!ld || !alu || ld->op != IR_LOAD || ld->mem_volatile || ld->mem_float32 ||
      ld->mem_width != 4 || ld->result < 0)
    return false;
  if (alu->result < 0 || uses[alu->result] != 1 || !alu->next || alu->next->op != IR_SHL)
    return false;
  const IrInst *sh = alu->next;
  if (sh->result < 0 || uses[sh->result] != 1 || ir_inst_arg(sh, 0).kind != OP_VREG ||
      ir_inst_arg(sh, 0).vreg != alu->result || ir_inst_arg(sh, 1).kind != OP_IMM ||
      (ir_inst_arg(sh, 1).imm & 63) != 32 || !sh->next || sh->next->op != IR_ASHR)
    return false;
  const IrInst *as = sh->next;
  if (ir_inst_arg(as, 0).kind != OP_VREG || ir_inst_arg(as, 0).vreg != sh->result ||
      ir_inst_arg(as, 1).kind != OP_IMM || (ir_inst_arg(as, 1).imm & 63) != 32)
    return false;
  if (alu->op == IR_ADD || alu->op == IR_AND || alu->op == IR_OR || alu->op == IR_XOR) {
    IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
    return (a0.kind == OP_VREG && a0.vreg == ld->result) ||
           (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  if (alu->op == IR_SUB) {
    IrOperand a1 = ir_inst_arg(alu, 1);
    return (a1.kind == OP_VREG && a1.vreg == ld->result);
  }
  return false;
}

static bool is_fusable_gep_stride(int s) { return s == 1 || s == 2 || s == 4 || s == 8; }

static void emit_mem_cmp_imm(const char *mnem, int width, int64_t imm, const char *addr,
                             StrBuf *os) {
  if (width == 1) sb_printf(os, "  %s $%d, %s\n", mnem, (int)(int8_t)(uint8_t)imm, addr);
  else if (width == 2) sb_printf(os, "  %s $%d, %s\n", mnem, (int)(int16_t)(uint16_t)imm, addr);
  else if (width == 4) sb_printf(os, "  %s $%d, %s\n", mnem, (int)(int32_t)(uint32_t)imm, addr);
  else sb_printf(os, "  %s $%lld, %s\n", mnem, (long long)imm, addr);
}

static void emit_condbr_cc(const char *fn_name, IrCmpPred pred, const IrInst *br,
                           const IrBlock *next_bb, StrBuf *os) {
  if (br->target_true == next_bb && br->target_false != next_bb) {
    sb_printf(os, "  j%s .L%s_%s\n", cc_suffix(invert_pred(pred)), fn_name, br->target_false->name);
  } else {
    sb_printf(os, "  j%s .L%s_%s\n", cc_suffix(pred), fn_name, br->target_true->name);
    if (br->target_false != next_bb) {
      sb_printf(os, "  jmp .L%s_%s\n", fn_name, br->target_false->name);
    }
  }
}

/* Pre-RegAlloc sinking/cloning of address-only GEPs right before each Load/Store user so
 * x86-64 addressing modes (`disp(%rbp)`, `sym+disp(%rip)`, `disp(%base)`) fold cleanly and
 * free the intermediate pointer vreg completely from register allocation. */
static void sink_addr_geps_x64(IrFunc *fn) {
  int nv = fn->next_vreg;
  if (!fn->blocks_head || nv <= 0) return;

  int *ndefs = (int *)arena_alloc((size_t)nv * sizeof(int));
  int *uses = (int *)arena_alloc((size_t)nv * sizeof(int));
  bool *is_param_v = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  bool *is_alloca_v = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  bool *bad_use = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  IrInst **def_in = (IrInst **)arena_alloc((size_t)nv * sizeof(IrInst *));
  IrBlock **def_bb = (IrBlock **)arena_alloc((size_t)nv * sizeof(IrBlock *));
  bool *cross_bb = (bool *)arena_alloc((size_t)nv * sizeof(bool));

  for (int i = 0; i < fn->nparams; ++i) {
    if (fn->params[i].vreg >= 0 && fn->params[i].vreg < nv) {
      ndefs[fn->params[i].vreg]++;
      is_param_v[fn->params[i].vreg] = true;
    }
  }
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->result >= 0 && in->result < nv) {
        ndefs[in->result]++;
        def_in[in->result] = in;
        def_bb[in->result] = bb;
        if (in->op == IR_ALLOCA) is_alloca_v[in->result] = true;
      }
    }
  }

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind != OP_VREG || a.vreg < 0 || a.vreg >= nv) continue;
        int v = a.vreg;
        uses[v]++;
        if (def_bb[v] != bb) cross_bb[v] = true;
        bool ok_addr = ((in->op == IR_LOAD || in->op == IR_VLOAD128) && i == 0) ||
                       ((in->op == IR_STORE || in->op == IR_VSTORE128) && i == 1 &&
                        !(ir_inst_arg(in, 0).kind == OP_VREG && ir_inst_arg(in, 0).vreg == v));
        if (!ok_addr) bad_use[v] = true;
      }
      if (in->op == IR_PHI) {
        for (int i = 0; i < in->nphi; ++i) {
          IrOperand a = in->phi_in[i].val;
          if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < nv) {
            uses[a.vreg]++;
            bad_use[a.vreg] = true;
          }
        }
      }
    }
  }

  bool *do_sink = (bool *)arena_alloc((size_t)nv * sizeof(bool));
  bool any = false;
  for (int v = 0; v < nv; ++v) {
    IrInst *g = def_in[v];
    if (!g || g->op != IR_GEP || ndefs[v] != 1 || uses[v] < 1 || bad_use[v]) continue;
    if (!is_fusable_gep_stride(g->gep_stride)) continue;
    /* Already adjacent to its single user? */
    if (uses[v] == 1 && g->next &&
        (((g->next->op == IR_LOAD || g->next->op == IR_VLOAD128) &&
          ir_inst_arg(g->next, 0).kind == OP_VREG && ir_inst_arg(g->next, 0).vreg == v) ||
         ((g->next->op == IR_STORE || g->next->op == IR_VSTORE128) &&
          ir_inst_arg(g->next, 1).kind == OP_VREG && ir_inst_arg(g->next, 1).vreg == v))) {
      continue;
    }

    IrOperand b_op = ir_inst_arg(g, 0), i_op = ir_inst_arg(g, 1);
    if (i_op.kind == OP_IMM) {
      int64_t off = i_op.imm * g->gep_stride;
      if (off < -1073741824LL || off > 1073741824LL) continue;
      if (b_op.kind == OP_GLOBAL ||
          (b_op.kind == OP_VREG && b_op.vreg >= 0 && b_op.vreg < nv && is_alloca_v[b_op.vreg])) {
        do_sink[v] = true;
        any = true;
      } else if (b_op.kind == OP_VREG && b_op.vreg >= 0 && b_op.vreg < nv &&
                 ndefs[b_op.vreg] <= 1) {
        bool immut_base = (ndefs[b_op.vreg] == 1) &&
                          (is_param_v[b_op.vreg] ||
                           (def_bb[b_op.vreg] == fn->blocks_head && fn->blocks_head->npreds == 0));
        if ((immut_base && uses[v] <= 32) || (!cross_bb[v] && uses[v] <= 6)) {
          do_sink[v] = true;
          any = true;
        }
      }
    } else if (i_op.kind == OP_VREG && i_op.vreg >= 0 && i_op.vreg < nv &&
               !is_alloca_v[i_op.vreg] && ndefs[i_op.vreg] <= 1 && uses[v] == 1 && !cross_bb[v]) {
      if (b_op.kind == OP_VREG && b_op.vreg >= 0 && b_op.vreg < nv &&
          (is_alloca_v[b_op.vreg] || ndefs[b_op.vreg] <= 1)) {
        do_sink[v] = true;
        any = true;
      }
    }
  }
  if (!any) return;

  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->op == IR_LOAD || in->op == IR_VLOAD128) {
        IrOperand p = ir_inst_arg(in, 0);
        if (p.kind == OP_VREG && p.vreg >= 0 && p.vreg < nv && do_sink[p.vreg]) {
          IrInst *src_g = def_in[p.vreg];
          IrInst *cg = ir_inst_new(IR_GEP);
          cg->type = IRT_PTR;
          cg->result = ir_alloc_vreg(fn);
          cg->nargs = 2;
          cg->args[0] = ir_inst_arg(src_g, 0);
          cg->args[1] = ir_inst_arg(src_g, 1);
          cg->gep_stride = src_g->gep_stride;
          ir_insert_before(bb, in, cg);
          ir_inst_set_arg(in, 0, op_vreg(cg->result));
        }
      } else if (in->op == IR_STORE || in->op == IR_VSTORE128) {
        IrOperand p = ir_inst_arg(in, 1);
        if (p.kind == OP_VREG && p.vreg >= 0 && p.vreg < nv && do_sink[p.vreg]) {
          IrInst *src_g = def_in[p.vreg];
          IrInst *cg = ir_inst_new(IR_GEP);
          cg->type = IRT_PTR;
          cg->result = ir_alloc_vreg(fn);
          cg->nargs = 2;
          cg->args[0] = ir_inst_arg(src_g, 0);
          cg->args[1] = ir_inst_arg(src_g, 1);
          cg->gep_stride = src_g->gep_stride;
          ir_insert_before(bb, in, cg);
          ir_inst_set_arg(in, 1, op_vreg(cg->result));
        }
      }
    }
  }
  for (int v = 0; v < nv; ++v) {
    if (do_sink[v]) ir_remove_inst(def_bb[v], def_in[v]);
  }
}

static void emit_func_x64(X64Ctx *c, IrFunc *fn, bool dump_ra, bool allow_sink, StrBuf *out) {
  c->fn = fn;
  if (allow_sink) sink_addr_geps_x64(fn);

  bool has_call = false;
  bool has_ret2 = false;
  c->has_dyn_alloca = false;
  int ninsts = 0;
  int *uses = (int *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(int));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      in->uid = ninsts++;
      if (in->op == IR_CALL) {
        has_call = true;
        if (in->ret2 != 0) has_ret2 = true;
      }
      if (in->op == IR_CALLRET2) has_ret2 = true;
      if (in->op == IR_DYNALLOCA) c->has_dyn_alloca = true;
      for (int i = 0; i < in->nargs; ++i) {
        IrOperand a = ir_inst_arg(in, i);
        if (a.kind == OP_VREG && a.vreg >= 0 && a.vreg < fn->next_vreg) uses[a.vreg]++;
      }
    }
  }

  /* Precompute post-SSA narrow value & demanded-low32 properties before fusion & regalloc */
  int nv = fn->next_vreg;
  int *ndefs = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
  bool *is_param_v = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  bool *is_alloca_v = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  IrInst **def_in = (IrInst **)arena_alloc((size_t)(nv + 1) * sizeof(IrInst *));
  IrInst **def_in2 = (IrInst **)arena_alloc((size_t)(nv + 1) * sizeof(IrInst *));
  for (int i = 0; i < fn->nparams; ++i) {
    if (fn->params[i].vreg >= 0 && fn->params[i].vreg < nv) is_param_v[fn->params[i].vreg] = true;
  }
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (in->result >= 0 && in->result < nv) {
        int cnd = ndefs[in->result]++;
        if (cnd == 0) def_in[in->result] = in;
        else if (cnd == 1) def_in2[in->result] = in;
        if (in->op == IR_ALLOCA) is_alloca_v[in->result] = true;
      }
    }
  }

  c->is_vec = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  c->is_bcast = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  bool any_vec = false;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      if (!ir_op_is_vec(in->op)) continue;
      any_vec = true;
      if (in->result >= 0 && in->result < nv) {
        c->is_vec[in->result] = true;
        if (in->op == IR_VBCAST32 && ndefs[in->result] == 1) c->is_bcast[in->result] = true;
      }
      if (in->op == IR_VSTORE128 || in->op == IR_VPSLLD_IMM) {
        if (in->args[0].kind == OP_VREG && in->args[0].vreg >= 0 && in->args[0].vreg < nv)
          c->is_vec[in->args[0].vreg] = true;
      } else if (in->op >= IR_VADD32 && in->op <= IR_VPXOR128) {
        for (int k = 0; k < 2; ++k) {
          if (in->args[k].kind == OP_VREG && in->args[k].vreg >= 0 && in->args[k].vreg < nv)
            c->is_vec[in->args[k].vreg] = true;
        }
      }
    }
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
            if (c->is_vec[dv] != c->is_vec[sv]) {
              c->is_vec[dv] = c->is_vec[sv] = true;
              vchg = true;
            }
          }
        }
      }
    }
  }

  c->only_low32 = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  if (allow_sink) {
    for (int v = 0; v < nv; ++v) {
      c->only_low32[v] =
          (!is_param_v[v] && !is_alloca_v[v] && !c->is_vec[v] && ndefs[v] >= 1 && uses[v] >= 1);
    }
    bool chg32 = true;
    while (chg32) {
      chg32 = false;
      for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
        for (IrInst *in = bb->tail; in; in = in->prev) {
          bool r32 = (in->result >= 0 && in->result < nv && c->only_low32[in->result]);
#define X64_NEED64(opnd)                                                                  \
  do {                                                                                    \
    IrOperand _o = (opnd);                                                                \
    if (_o.kind == OP_VREG && _o.vreg >= 0 && _o.vreg < nv && c->only_low32[_o.vreg]) {   \
      c->only_low32[_o.vreg] = false;                                                     \
      chg32 = true;                                                                       \
    }                                                                                     \
  } while (0)
          if (in->op == IR_STORE) {
            X64_NEED64(in->args[1]);
            if (in->mem_volatile || in->mem_float32 || in->mem_width > 4) X64_NEED64(in->args[0]);
          } else if (in->op == IR_VBCAST32) {
          } else if (in->op == IR_AND && in->args[1].kind == OP_IMM && in->args[1].imm >= 0 &&
                     in->args[1].imm <= 0xffffffffLL) {
          } else if (in->op == IR_SHL && in->args[1].kind == OP_IMM &&
                     ((in->args[1].imm & 63) >= 32 || r32)) {
          } else if (in->op == IR_ADD || in->op == IR_SUB || in->op == IR_MUL || in->op == IR_OR ||
                     in->op == IR_XOR) {
            if (!r32) {
              X64_NEED64(in->args[0]);
              X64_NEED64(in->args[1]);
            }
          } else if (in->op == IR_NEG || in->op == IR_NOT || in->op == IR_COPY) {
            if (!r32) X64_NEED64(in->args[0]);
          } else if (in->op == IR_SELECT) {
            X64_NEED64(in->args[0]);
            if (!r32) {
              X64_NEED64(in->args[1]);
              X64_NEED64(in->args[2]);
            }
          } else if (in->call_args) {
            for (int i = 0; i < in->nargs; ++i) X64_NEED64(in->call_args[i]);
          } else {
            for (int i = 0; i < in->nargs; ++i) X64_NEED64(in->args[i]);
          }
#undef X64_NEED64
        }
      }
    }
  }

  /* Pre-RegAlloc instruction fusion matching & elided-vreg marking */
  int *fuse_tag = (int *)arena_alloc((size_t)(ninsts + 1) * sizeof(int));
  bool *skip_vreg = (bool *)arena_alloc((size_t)(fn->next_vreg + 1) * sizeof(bool));
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    for (IrInst *in = bb->head; in; in = in->next) {
      IrCmpPred dummy_p;
      const char *dummy_m;
      /* 4-inst: GEP + Load + ICmp + CondBr */
      if (in->op == IR_GEP && in->result >= 0 && uses[in->result] == 1 &&
          is_fusable_gep_stride(in->gep_stride) && in->next && in->next->op == IR_LOAD) {
        IrInst *ld = in->next;
        if (!ld->mem_volatile && !ld->mem_float32 && ld->result >= 0 && uses[ld->result] == 1 &&
            ir_inst_arg(ld, 0).kind == OP_VREG && ir_inst_arg(ld, 0).vreg == in->result &&
            ld->next && ld->next->op == IR_ICMP) {
          IrInst *cmp = ld->next;
          if (cmp->result >= 0 && uses[cmp->result] == 1 && cmp->next && cmp->next == bb->tail &&
              cmp->next->op == IR_CONDBR && ir_inst_arg(cmp->next, 0).kind == OP_VREG &&
              ir_inst_arg(cmp->next, 0).vreg == cmp->result) {
            if (can_fuse_load_icmp_imm(ld, cmp, &dummy_p, &dummy_m)) {
              fuse_tag[in->uid] = FUSE_GEP_LOAD_ICMP_IMM_BR;
              fuse_tag[ld->uid] = fuse_tag[cmp->uid] = fuse_tag[cmp->next->uid] = FUSE_SKIP;
              skip_vreg[in->result] = skip_vreg[ld->result] = skip_vreg[cmp->result] = true;
              in = cmp->next;
              continue;
            }
            if (ld->mem_width == 8 &&
                ((ir_inst_arg(cmp, 0).kind == OP_VREG && ir_inst_arg(cmp, 0).vreg == ld->result) ||
                 (ir_inst_arg(cmp, 1).kind == OP_VREG && ir_inst_arg(cmp, 1).vreg == ld->result))) {
              fuse_tag[in->uid] = FUSE_GEP_LOAD64_ICMP_REG_BR;
              fuse_tag[ld->uid] = fuse_tag[cmp->uid] = fuse_tag[cmp->next->uid] = FUSE_SKIP;
              skip_vreg[in->result] = skip_vreg[ld->result] = skip_vreg[cmp->result] = true;
              in = cmp->next;
              continue;
            }
          }
        }
      }

      /* 3-inst: Load + ICmp + CondBr */
      if (in->op == IR_LOAD && !in->mem_volatile && !in->mem_float32 && in->result >= 0 &&
          uses[in->result] == 1 && in->next && in->next->op == IR_ICMP) {
        IrInst *cmp = in->next;
        if (cmp->result >= 0 && uses[cmp->result] == 1 && cmp->next && cmp->next == bb->tail &&
            cmp->next->op == IR_CONDBR && ir_inst_arg(cmp->next, 0).kind == OP_VREG &&
            ir_inst_arg(cmp->next, 0).vreg == cmp->result) {
          if (can_fuse_load_icmp_imm(in, cmp, &dummy_p, &dummy_m)) {
            fuse_tag[in->uid] = FUSE_LOAD_ICMP_IMM_BR;
            fuse_tag[cmp->uid] = fuse_tag[cmp->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[cmp->result] = true;
            in = cmp->next;
            continue;
          }
          if (in->mem_width == 8 &&
              ((ir_inst_arg(cmp, 0).kind == OP_VREG && ir_inst_arg(cmp, 0).vreg == in->result) ||
               (ir_inst_arg(cmp, 1).kind == OP_VREG && ir_inst_arg(cmp, 1).vreg == in->result))) {
            fuse_tag[in->uid] = FUSE_LOAD64_ICMP_REG_BR;
            fuse_tag[cmp->uid] = fuse_tag[cmp->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[cmp->result] = true;
            in = cmp->next;
            continue;
          }
        }
      }

      /* 3-inst: GEP + Load + (ICmp_imm_set OR ALU64) */
      if (in->op == IR_GEP && in->result >= 0 && uses[in->result] == 1 &&
          is_fusable_gep_stride(in->gep_stride) && in->next && in->next->op == IR_LOAD) {
        IrInst *ld = in->next;
        if (!ld->mem_volatile && !ld->mem_float32 && ld->result >= 0 && uses[ld->result] == 1 &&
            ir_inst_arg(ld, 0).kind == OP_VREG && ir_inst_arg(ld, 0).vreg == in->result &&
            ld->next) {
          if (can_fuse_load_icmp_imm(ld, ld->next, &dummy_p, &dummy_m)) {
            fuse_tag[in->uid] = FUSE_GEP_LOAD_ICMP_IMM_SET;
            fuse_tag[ld->uid] = fuse_tag[ld->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[ld->result] = true;
            in = ld->next;
            continue;
          }
          if (can_fuse_load64_alu(ld, ld->next)) {
            fuse_tag[in->uid] = FUSE_GEP_LOAD64_ALU;
            fuse_tag[ld->uid] = fuse_tag[ld->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[ld->result] = true;
            in = ld->next;
            continue;
          }
          if (can_fuse_load32_alu_low(ld, ld->next, c->only_low32)) {
            fuse_tag[in->uid] = FUSE_GEP_LOAD32_ALU_LOW;
            fuse_tag[ld->uid] = fuse_tag[ld->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[ld->result] = true;
            in = ld->next;
            continue;
          }
          if (can_fuse_load32_alu_sext(ld, ld->next, uses)) {
            IrInst *alu = ld->next, *sh = alu->next, *as = sh->next;
            fuse_tag[in->uid] = FUSE_GEP_LOAD32_ALU_SEXT;
            fuse_tag[ld->uid] = fuse_tag[alu->uid] = fuse_tag[sh->uid] = fuse_tag[as->uid] =
                FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[ld->result] = skip_vreg[alu->result] =
                skip_vreg[sh->result] = true;
            in = as;
            continue;
          }
        }
      }

      /* 2-inst: Load + (ICmp_imm_set OR ALU64 OR ALU32+SEXT) */
      if (in->op == IR_LOAD && !in->mem_volatile && !in->mem_float32 && in->result >= 0 &&
          uses[in->result] == 1 && in->next) {
        if (can_fuse_load_icmp_imm(in, in->next, &dummy_p, &dummy_m)) {
          fuse_tag[in->uid] = FUSE_LOAD_ICMP_IMM_SET;
          fuse_tag[in->next->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = in->next;
          continue;
        }
        if (can_fuse_load64_alu(in, in->next)) {
          fuse_tag[in->uid] = FUSE_LOAD64_ALU;
          fuse_tag[in->next->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = in->next;
          continue;
        }
        if (can_fuse_load32_alu_low(in, in->next, c->only_low32)) {
          fuse_tag[in->uid] = FUSE_LOAD32_ALU_LOW;
          fuse_tag[in->next->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = in->next;
          continue;
        }
        if (can_fuse_load32_alu_sext(in, in->next, uses)) {
          IrInst *alu = in->next, *sh = alu->next, *as = sh->next;
          fuse_tag[in->uid] = FUSE_LOAD32_ALU_SEXT;
          fuse_tag[alu->uid] = fuse_tag[sh->uid] = fuse_tag[as->uid] = FUSE_SKIP;
          skip_vreg[in->result] = skip_vreg[alu->result] = skip_vreg[sh->result] = true;
          in = as;
          continue;
        }
      }

      /* 2/3-inst: SREM/UREM(var) + [ICmp(eq/ne, 0)] + CondBr -> test %rdx/%edx directly */
      if ((in->op == IR_SREM || in->op == IR_UREM) && ir_inst_arg(in, 1).kind != OP_IMM &&
          in->result >= 0 && uses[in->result] == 1 && in->next) {
        if (in->next == bb->tail && in->next->op == IR_CONDBR &&
            ir_inst_arg(in->next, 0).kind == OP_VREG &&
            ir_inst_arg(in->next, 0).vreg == in->result) {
          fuse_tag[in->uid] = FUSE_REM_ZERO_BR;
          fuse_tag[in->next->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = in->next;
          continue;
        }
        if (in->next->op == IR_ICMP) {
          IrInst *cmp = in->next;
          if ((cmp->pred == ICMP_EQ || cmp->pred == ICMP_NE) && cmp->result >= 0 &&
              uses[cmp->result] == 1 && ir_inst_arg(cmp, 0).kind == OP_VREG &&
              ir_inst_arg(cmp, 0).vreg == in->result && ir_inst_arg(cmp, 1).kind == OP_IMM &&
              ir_inst_arg(cmp, 1).imm == 0 && cmp->next && cmp->next == bb->tail &&
              cmp->next->op == IR_CONDBR && ir_inst_arg(cmp->next, 0).kind == OP_VREG &&
              ir_inst_arg(cmp->next, 0).vreg == cmp->result) {
            fuse_tag[in->uid] = FUSE_REM_ZERO_BR;
            fuse_tag[cmp->uid] = fuse_tag[cmp->next->uid] = FUSE_SKIP;
            skip_vreg[in->result] = skip_vreg[cmp->result] = true;
            in = cmp->next;
            continue;
          }
        }
      }

      /* 2-inst: ICmp + CondBr */
      if (in->op == IR_ICMP && in->result >= 0 && uses[in->result] == 1 && in->next &&
          in->next == bb->tail && in->next->op == IR_CONDBR &&
          ir_inst_arg(in->next, 0).kind == OP_VREG &&
          ir_inst_arg(in->next, 0).vreg == in->result) {
        fuse_tag[in->uid] = FUSE_ICMP_BR;
        fuse_tag[in->next->uid] = FUSE_SKIP;
        skip_vreg[in->result] = true;
        in = in->next;
        continue;
      }

      /* 2-inst: SHL(32/48/56) + ASHR(32/48/56) -> movslq / movswq / movsbq */
      if (in->op == IR_SHL && in->result >= 0 && uses[in->result] == 1 &&
          ir_inst_arg(in, 1).kind == OP_IMM && in->next && in->next->op == IR_ASHR &&
          ir_inst_arg(in->next, 0).kind == OP_VREG && ir_inst_arg(in->next, 0).vreg == in->result &&
          ir_inst_arg(in->next, 1).kind == OP_IMM) {
        int64_t k1 = ir_inst_arg(in, 1).imm & 63;
        int64_t k2 = ir_inst_arg(in->next, 1).imm & 63;
        if (k1 == k2 && (k1 == 32 || k1 == 48 || k1 == 56)) {
          fuse_tag[in->uid] = FUSE_SEXT;
          fuse_tag[in->next->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = in->next;
          continue;
        }
      }

      /* 2-inst: GEP + Load/Store/VLoad128/VStore128 */
      if (in->op == IR_GEP && in->result >= 0 && uses[in->result] == 1 &&
          is_fusable_gep_stride(in->gep_stride) && in->next) {
        IrInst *nxt = in->next;
        if ((nxt->op == IR_LOAD || nxt->op == IR_VLOAD128) &&
            ir_inst_arg(nxt, 0).kind == OP_VREG && ir_inst_arg(nxt, 0).vreg == in->result) {
          fuse_tag[in->uid] = FUSE_GEP_LOAD;
          fuse_tag[nxt->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = nxt;
          continue;
        }
        if ((nxt->op == IR_STORE || nxt->op == IR_VSTORE128) &&
            ir_inst_arg(nxt, 1).kind == OP_VREG && ir_inst_arg(nxt, 1).vreg == in->result &&
            !(ir_inst_arg(nxt, 0).kind == OP_VREG && ir_inst_arg(nxt, 0).vreg == in->result)) {
          fuse_tag[in->uid] = FUSE_GEP_STORE;
          fuse_tag[nxt->uid] = FUSE_SKIP;
          skip_vreg[in->result] = true;
          in = nxt;
          continue;
        }
      }
    }
  }

  /* Identify single-def rematerializable vregs (constants, globals, and alloca+imm addresses) */
  bool *is_remat = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  if (allow_sink) {
    for (int v = 0; v < nv; ++v) {
      if (is_param_v[v] || ndefs[v] != 1 || skip_vreg[v] || !def_in[v]) continue;
      IrInst *d = def_in[v];
      if (fuse_tag[d->uid] != FUSE_NONE) continue;
      if (d->op == IR_COPY) {
        IrOperand src = ir_inst_arg(d, 0);
        if ((src.kind == OP_IMM && fits_imm32(src.imm)) || src.kind == OP_GLOBAL) is_remat[v] = true;
      } else if (d->op == IR_GEP) {
        IrOperand b = ir_inst_arg(d, 0), idx = ir_inst_arg(d, 1);
        if (b.kind == OP_VREG && b.vreg >= 0 && b.vreg < nv && is_alloca_v[b.vreg] &&
            idx.kind == OP_IMM) {
          int64_t off = idx.imm * d->gep_stride;
          if (off >= -1073741824LL && off <= 1073741824LL) is_remat[v] = true;
        }
      }
    }
  }

  c->not_i64_min = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  c->fits_s32 = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  c->nonneg_s32 = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  bool *proven_iv_nn32 = (bool *)arena_alloc((size_t)(nv + 1) * sizeof(bool));
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    if (!p->is_float && !p->on_stack && p->ext_width > 0 && p->vreg >= 0 && p->vreg < nv &&
        ndefs[p->vreg] == 0) {
      c->not_i64_min[p->vreg] = true;
      if (p->ext_width < 4 || (p->ext_width == 4 && !p->ext_unsigned)) c->fits_s32[p->vreg] = true;
      if (p->ext_width < 4 && p->ext_unsigned) c->nonneg_s32[p->vreg] = true;
    }
  }
  for (int v = 0; v < nv; ++v) {
    if (is_param_v[v] || is_alloca_v[v] || c->is_vec[v] || ndefs[v] < 1) continue;
    c->not_i64_min[v] = c->fits_s32[v] = c->nonneg_s32[v] = true;
    if (ndefs[v] == 2 && def_in[v] && def_in2[v]) {
      const IrInst *c1 = def_in[v], *c2 = def_in2[v];
      if (c1->op != IR_COPY) { const IrInst *t = c1; c1 = c2; c2 = t; }
      if (c1->op == IR_COPY && c1->args[0].kind == OP_IMM && c1->args[0].imm >= 0 &&
          c2->op == IR_ADD && c2->args[0].kind == OP_VREG && c2->args[0].vreg == v &&
          c2->args[1].kind == OP_IMM && c2->args[1].imm > 0 &&
          c2->args[1].imm <= 1073741823LL &&
          c1->args[0].imm <= 2147483647LL - c2->args[1].imm &&
          c1->parent && c1->parent->tail && c1->parent->tail->op == IR_BR &&
          c2->parent && c2->parent->tail && c2->parent->tail->op == IR_CONDBR &&
          c2->next && c2->next->op == IR_ICMP && c2->next->next == c2->parent->tail &&
          c2->parent->tail->args[0].kind == OP_VREG &&
          c2->parent->tail->args[0].vreg == c2->next->result &&
          c2->next->args[0].kind == OP_VREG && c2->next->args[0].vreg == v &&
          c2->next->args[1].kind == OP_IMM) {
        IrBlock *b_hdr = c1->parent->tail->target_true;
        IrBlock *b_lat = c2->parent;
        IrBlock *b_exit = b_lat->tail->target_false;
        int64_t step = c2->args[1].imm, bound = c2->next->args[1].imm;
        bool bound_ok = (c2->next->pred == ICMP_LT && bound <= 2147483647LL - step + 1) ||
                        (c2->next->pred == ICMP_LE && bound <= 2147483647LL - step);
        if (bound_ok && b_hdr && b_hdr->npreds == 2 && b_lat->tail->target_true == b_hdr &&
            b_exit && b_exit != b_hdr) {
          if (b_hdr == b_lat) {
            proven_iv_nn32[v] = true;
          } else if (fn->blocks_head != b_hdr && fn->nblocks <= 256) {
            /* Verify `b_hdr` strictly dominates `b_lat` and `b_exit` cannot reach `b_lat`
             * without passing through `b_hdr`. */
            bool *vis = (bool *)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(bool));
            IrBlock **q = (IrBlock **)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(IrBlock *));
            int qh = 0, qt = 0;
            vis[fn->blocks_head->id] = true;
            q[qt++] = fn->blocks_head;
            while (qh < qt) {
              IrBlock *cur = q[qh++];
              for (int si = 0; si < cur->nsuccs; ++si) {
                IrBlock *s = cur->succs[si];
                if (s != b_hdr && !vis[s->id]) {
                  vis[s->id] = true;
                  q[qt++] = s;
                }
              }
            }
            if (vis[c1->parent->id] && !vis[b_lat->id]) {
              bool *vis2 = (bool *)arena_alloc((size_t)(fn->nblocks + 1) * sizeof(bool));
              qh = qt = 0;
              vis2[b_exit->id] = true;
              q[qt++] = b_exit;
              while (qh < qt) {
                IrBlock *cur = q[qh++];
                for (int si = 0; si < cur->nsuccs; ++si) {
                  IrBlock *s = cur->succs[si];
                  if (s != b_hdr && !vis2[s->id]) {
                    vis2[s->id] = true;
                    q[qt++] = s;
                  }
                }
              }
              if (!vis2[b_lat->id]) proven_iv_nn32[v] = true;
            }
          }
        }
      }
    }
  }
  bool rng_chg = true;
  while (rng_chg) {
    rng_chg = false;
    for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
      for (IrInst *d = bb->head; d; d = d->next) {
        int v = d->result;
        if (v < 0 || v >= nv || is_param_v[v] || is_alloca_v[v] || c->is_vec[v] ||
            proven_iv_nn32[v])
          continue;
        if (!c->not_i64_min[v] && !c->fits_s32[v] && !c->nonneg_s32[v]) continue;
        bool nm = false, fs = false, nn = false;
        if (d->op == IR_LOAD && !d->mem_volatile && !d->mem_float32 && d->mem_width < 8) {
          nm = true;
          fs = (d->mem_width < 4 || !d->mem_unsigned);
          nn = (d->mem_width < 4 && d->mem_unsigned);
        } else if (d->op == IR_ICMP || d->op == IR_FCMP || d->op == IR_LNOT) {
          nm = fs = nn = true;
        } else if (d->op == IR_CALL && !d->ret_float && d->ret_ext >= 1 && d->ret_ext <= 6) {
          nm = true;
          fs = (d->ret_ext <= 5);
          nn = (d->ret_ext == 2 || d->ret_ext == 4);
        } else if (d->op == IR_ASHR && ir_inst_arg(d, 1).kind == OP_IMM) {
          int64_t sh = ir_inst_arg(d, 1).imm & 63;
          nm = (sh > 0);
          if (sh >= 32) {
            fs = true;
            if (sh == 32 && d->args[0].kind == OP_VREG && d->args[0].vreg >= 0 &&
                d->args[0].vreg < nv && ndefs[d->args[0].vreg] == 1) {
              const IrInst *shl = def_in[d->args[0].vreg];
              if (shl && shl->op == IR_SHL && shl->args[1].kind == OP_IMM &&
                  (shl->args[1].imm & 63) == 32 && shl->args[0].kind == OP_VREG &&
                  shl->args[0].vreg >= 0 && shl->args[0].vreg < nv &&
                  c->nonneg_s32[shl->args[0].vreg]) {
                nn = true;
              }
            }
          }
        } else if (d->op == IR_LSHR && ir_inst_arg(d, 1).kind == OP_IMM) {
          int64_t sh = ir_inst_arg(d, 1).imm & 63;
          nm = (sh > 0);
          fs = nn = (sh >= 33);
        } else if (d->op == IR_AND && ir_inst_arg(d, 1).kind == OP_IMM &&
                   ir_inst_arg(d, 1).imm >= 0) {
          nm = true;
          fs = nn = (ir_inst_arg(d, 1).imm <= 2147483647LL);
        } else if (d->op == IR_COPY) {
          IrOperand s = ir_inst_arg(d, 0);
          if (s.kind == OP_IMM) {
            nm = (s.imm != INT64_MIN);
            fs = (s.imm >= -2147483648LL && s.imm <= 2147483647LL);
            nn = (s.imm >= 0 && s.imm <= 2147483647LL);
          } else if (s.kind == OP_VREG && s.vreg >= 0 && s.vreg < nv) {
            nm = c->not_i64_min[s.vreg];
            fs = c->fits_s32[s.vreg];
            nn = c->nonneg_s32[s.vreg];
          }
        } else if (d->op == IR_SELECT) {
          IrOperand t = ir_inst_arg(d, 1), f = ir_inst_arg(d, 2);
          bool t_nm = (t.kind == OP_IMM && t.imm != INT64_MIN) ||
                      (t.kind == OP_VREG && t.vreg >= 0 && t.vreg < nv && c->not_i64_min[t.vreg]);
          bool f_nm = (f.kind == OP_IMM && f.imm != INT64_MIN) ||
                      (f.kind == OP_VREG && f.vreg >= 0 && f.vreg < nv && c->not_i64_min[f.vreg]);
          bool t_fs = (t.kind == OP_IMM && t.imm >= -2147483648LL && t.imm <= 2147483647LL) ||
                      (t.kind == OP_VREG && t.vreg >= 0 && t.vreg < nv && c->fits_s32[t.vreg]);
          bool f_fs = (f.kind == OP_IMM && f.imm >= -2147483648LL && f.imm <= 2147483647LL) ||
                      (f.kind == OP_VREG && f.vreg >= 0 && f.vreg < nv && c->fits_s32[f.vreg]);
          bool t_nn = (t.kind == OP_IMM && t.imm >= 0 && t.imm <= 2147483647LL) ||
                      (t.kind == OP_VREG && t.vreg >= 0 && t.vreg < nv && c->nonneg_s32[t.vreg]);
          bool f_nn = (f.kind == OP_IMM && f.imm >= 0 && f.imm <= 2147483647LL) ||
                      (f.kind == OP_VREG && f.vreg >= 0 && f.vreg < nv && c->nonneg_s32[f.vreg]);
          nm = t_nm && f_nm;
          fs = t_fs && f_fs;
          nn = t_nn && f_nn;
        }
        if (c->not_i64_min[v] && !nm) { c->not_i64_min[v] = false; rng_chg = true; }
        if (c->fits_s32[v] && !fs) { c->fits_s32[v] = false; rng_chg = true; }
        if (c->nonneg_s32[v] && !nn) { c->nonneg_s32[v] = false; rng_chg = true; }
      }
    }
  }

  /* Note: regalloc_run rewrites in->uid, so snapshot def uid before regalloc_run! */
  int *def_orig_uid = (int *)arena_alloc((size_t)(nv + 1) * sizeof(int));
  for (int v = 0; v < nv; ++v) {
    def_orig_uid[v] = def_in[v] ? def_in[v]->uid : -1;
  }

  c->ra = regalloc_run(fn, X64_NUM_CALLER, X64_NUM_CALLEE, X64_NUM_FP,
                       allow_sink ? skip_vreg : NULL, allow_sink ? is_remat : NULL);
  if (dump_ra) regalloc_dump(fn, &c->ra, k_x64_regs);

  c->remat = (const IrInst **)arena_alloc((size_t)(nv + 1) * sizeof(IrInst *));
  if (allow_sink) {
    for (int v = 0; v < nv; ++v) {
      if (is_remat[v] && c->ra.reg_of[v] < 0 && def_orig_uid[v] >= 0) {
        c->remat[v] = def_in[v];
        fuse_tag[def_orig_uid[v]] = FUSE_SKIP;
        skip_vreg[v] = true;
      }
    }
  }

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
      } else if (in->result >= 0 && !(allow_sink && skip_vreg[in->result]) &&
                 c->ra.reg_of[in->result] < 0 && c->spill_off[in->result] == 0) {
        local_top += (c->is_vec && c->is_vec[in->result]) ? 16 : 8;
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

  /* Incoming GPR params (fusing register move + narrow integer extension into 1 instruction) */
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
      if (strcmp(k_x64_regs[r], src) != 0 || p->ext_width > 0) {
        pmvs[npmvs].dst = k_x64_regs[r];
        pmvs[npmvs].src = src;
        pmvs[npmvs].ext_w = p->ext_width;
        pmvs[npmvs].ext_u = p->ext_unsigned;
        pmvs[npmvs].done = false;
        npmvs++;
      }
    } else if (c->spill_off[p->vreg] != 0) {
      if (p->ext_width > 0) {
        emit_reg_ext_move(src, "%rax", p->ext_width, p->ext_unsigned, &fb);
        store_vreg(c, p->vreg, "%rax", &fb);
      } else {
        store_vreg(c, p->vreg, src, &fb);
      }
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
    const char *xfp = fp_of_vreg(c, p->vreg);
    const char *dp = gpr_of_vreg(c, p->vreg);
    if (xfp) sb_printf(&fb, "  movsd %%xmm%d, %s\n", xi, xfp);
    else if (dp) sb_printf(&fb, "  movq %%xmm%d, %s\n", xi, dp);
    else if (c->spill_off[p->vreg] != 0) {
      sb_printf(&fb, "  movsd %%xmm%d, -%d(%%rbp)\n", xi, c->spill_off[p->vreg]);
    }
  }

  /* Incoming stack params (loading/extending directly into destination register) */
  gp_i = 0;
  fp_i = 0;
  int stk_i = 0;
  for (int i = 0; i < fn->nparams; ++i) {
    const IrParam *p = &fn->params[i];
    bool in_reg = !p->on_stack && (p->is_float ? (fp_i++ < 8) : (gp_i++ < 6));
    if (in_reg) continue;
    int off = 16 + stk_i++ * 8;
    const char *xfp = p->is_float ? fp_of_vreg(c, p->vreg) : NULL;
    const char *dp = gpr_of_vreg(c, p->vreg);
    if (!xfp && !dp && c->spill_off[p->vreg] == 0) continue;
    if (xfp) {
      sb_printf(&fb, "  movsd %d(%%rbp), %s\n", off, xfp);
    } else {
      const char *dst = dp ? dp : "%rax";
      if (!p->is_float && !p->on_stack && p->ext_width > 0) {
        if (p->ext_width == 4) {
          if (p->ext_unsigned) sb_printf(&fb, "  movl %d(%%rbp), %s\n", off, sub_reg_name(dst, 4));
          else sb_printf(&fb, "  movslq %d(%%rbp), %s\n", off, dst);
        } else if (p->ext_width == 2) {
          if (p->ext_unsigned) sb_printf(&fb, "  movzwl %d(%%rbp), %s\n", off, sub_reg_name(dst, 4));
          else sb_printf(&fb, "  movswq %d(%%rbp), %s\n", off, dst);
        } else {
          if (p->ext_unsigned) sb_printf(&fb, "  movzbl %d(%%rbp), %s\n", off, sub_reg_name(dst, 4));
          else sb_printf(&fb, "  movsbq %d(%%rbp), %s\n", off, dst);
        }
      } else {
        sb_printf(&fb, "  movq %d(%%rbp), %s\n", off, dst);
      }
      if (!dp) store_vreg(c, p->vreg, dst, &fb);
    }
  }

  int emit_idx = 0;
  for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
    const IrBlock *next_bb = bb->next;
    sb_printf(&fb, ".L%s_%s:\n", fn->name, bb->name);
    for (IrInst *in = bb->head; in; in = in->next) {
      int tag = fuse_tag[emit_idx++];
      if (tag == FUSE_SKIP) continue;

      if (tag == FUSE_GEP_LOAD) {
        char *addr = format_gep_mem(c, in, "%rax", "%rcx", &fb);
        emit_load_from(c, addr, in->next, &fb);
        continue;
      }
      if (tag == FUSE_GEP_STORE) {
        char *addr = format_gep_mem(c, in, "%rdx", "%rcx", &fb);
        emit_store_to(c, addr, in->next, &fb);
        continue;
      }
      if (tag == FUSE_ICMP_BR) {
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
        emit_condbr_cc(fn->name, in->pred, br, next_bb, &fb);
        continue;
      }
      if (tag == FUSE_LOAD_ICMP_IMM_BR || tag == FUSE_GEP_LOAD_ICMP_IMM_BR) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD_ICMP_IMM_BR) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *cmp = ld->next;
        const IrInst *br = cmp->next;
        IrCmpPred pred = cmp->pred;
        const char *mnem = "cmpq";
        can_fuse_load_icmp_imm(ld, cmp, &pred, &mnem);
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rax", "%rcx", &fb);
        emit_mem_cmp_imm(mnem, ld->mem_width, ir_inst_arg(cmp, 1).imm, addr, &fb);
        emit_condbr_cc(fn->name, pred, br, next_bb, &fb);
        continue;
      }
      if (tag == FUSE_LOAD64_ICMP_REG_BR || tag == FUSE_GEP_LOAD64_ICMP_REG_BR) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD64_ICMP_REG_BR) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *cmp = ld->next;
        const IrInst *br = cmp->next;
        IrOperand c0 = ir_inst_arg(cmp, 0), c1 = ir_inst_arg(cmp, 1);
        bool ld_is_lhs = (c0.kind == OP_VREG && c0.vreg == ld->result);
        IrOperand other = ld_is_lhs ? c1 : c0;
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rax", "%rcx", &fb);
        const char *rr = gpr_of_op(c, other);
        if (!rr) {
          load_op(c, other, "%rdx", &fb);
          rr = "%rdx";
        }
        if (ld_is_lhs) sb_printf(&fb, "  cmpq %s, %s\n", rr, addr);
        else sb_printf(&fb, "  cmpq %s, %s\n", addr, rr);
        emit_condbr_cc(fn->name, cmp->pred, br, next_bb, &fb);
        continue;
      }
      if (tag == FUSE_LOAD_ICMP_IMM_SET || tag == FUSE_GEP_LOAD_ICMP_IMM_SET) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD_ICMP_IMM_SET) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *cmp = ld->next;
        IrCmpPred pred = cmp->pred;
        const char *mnem = "cmpq";
        can_fuse_load_icmp_imm(ld, cmp, &pred, &mnem);
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rax", "%rcx", &fb);
        emit_mem_cmp_imm(mnem, ld->mem_width, ir_inst_arg(cmp, 1).imm, addr, &fb);
        const char *dp = gpr_of_vreg(c, cmp->result);
        const char *dst = dp ? dp : "%rax";
        sb_printf(&fb, "  set%s %%al\n  movzbl %%al, %s\n", cc_suffix(pred), sub_reg_name(dst, 4));
        if (!dp) store_vreg(c, cmp->result, dst, &fb);
        continue;
      }
      if (tag == FUSE_LOAD64_ALU || tag == FUSE_GEP_LOAD64_ALU) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD64_ALU) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *alu = ld->next;
        const char *mnem = (alu->op == IR_ADD)   ? "addq"
                           : (alu->op == IR_SUB) ? "subq"
                           : (alu->op == IR_AND) ? "andq"
                           : (alu->op == IR_OR)  ? "orq"
                                                 : "xorq";
        IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
        IrOperand other = (a0.kind == OP_VREG && a0.vreg == ld->result) ? a1 : a0;
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rcx", "%rdx", &fb);
        const char *dp = gpr_of_vreg(c, alu->result);
        if (dp && strstr(addr, dp) == NULL) {
          load_op(c, other, dp, &fb);
          sb_printf(&fb, "  %s %s, %s\n", mnem, addr, dp);
        } else {
          load_op(c, other, "%rax", &fb);
          sb_printf(&fb, "  %s %s, %%rax\n", mnem, addr);
          store_vreg(c, alu->result, "%rax", &fb);
        }
        continue;
      }
      if (tag == FUSE_LOAD32_ALU_LOW || tag == FUSE_GEP_LOAD32_ALU_LOW) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD32_ALU_LOW) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *alu = ld->next;
        const char *mnem = (alu->op == IR_ADD)   ? "addl"
                           : (alu->op == IR_SUB) ? "subl"
                           : (alu->op == IR_AND) ? "andl"
                           : (alu->op == IR_OR)  ? "orl"
                                                 : "xorl";
        IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
        IrOperand other = (a0.kind == OP_VREG && a0.vreg == ld->result) ? a1 : a0;
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rcx", "%rdx", &fb);
        const char *dp = gpr_of_vreg(c, alu->result);
        if (dp && strstr(addr, dp) == NULL) {
          load_op(c, other, dp, &fb);
          sb_printf(&fb, "  %s %s, %s\n", mnem, addr, sub_reg_name(dp, 4));
        } else {
          load_op(c, other, "%rax", &fb);
          sb_printf(&fb, "  %s %s, %%eax\n", mnem, addr);
          store_vreg(c, alu->result, "%rax", &fb);
        }
        continue;
      }
      if (tag == FUSE_LOAD32_ALU_SEXT || tag == FUSE_GEP_LOAD32_ALU_SEXT) {
        const IrInst *gep = (tag == FUSE_GEP_LOAD32_ALU_SEXT) ? in : NULL;
        const IrInst *ld = gep ? in->next : in;
        const IrInst *alu = ld->next;
        const IrInst *as = alu->next->next;
        const char *mnem = (alu->op == IR_ADD)   ? "addl"
                           : (alu->op == IR_SUB) ? "subl"
                           : (alu->op == IR_AND) ? "andl"
                           : (alu->op == IR_OR)  ? "orl"
                                                 : "xorl";
        IrOperand a0 = ir_inst_arg(alu, 0), a1 = ir_inst_arg(alu, 1);
        IrOperand other = (a0.kind == OP_VREG && a0.vreg == ld->result) ? a1 : a0;
        char *addr = format_ptr_mem(c, gep, ir_inst_arg(ld, 0), "%rcx", "%rdx", &fb);
        const char *dp = gpr_of_vreg(c, as->result);
        if (dp && strstr(addr, dp) == NULL) {
          load_op(c, other, dp, &fb);
          const char *dp32 = sub_reg_name(dp, 4);
          sb_printf(&fb, "  %s %s, %s\n  movslq %s, %s\n", mnem, addr, dp32, dp32, dp);
        } else {
          load_op(c, other, "%rax", &fb);
          sb_printf(&fb, "  %s %s, %%eax\n  movslq %%eax, %%rax\n", mnem, addr);
          store_vreg(c, as->result, "%rax", &fb);
        }
        continue;
      }
      if (tag == FUSE_REM_ZERO_BR) {
        const IrInst *br = (in->next->op == IR_CONDBR) ? in->next : in->next->next;
        IrCmpPred pred = (in->next->op == IR_CONDBR) ? ICMP_NE : in->next->pred;
        IrOperand a0 = ir_inst_arg(in, 0), a1 = ir_inst_arg(in, 1);
        const char *dr = gpr_of_op(c, a1);
        if (!dr) {
          load_op(c, a1, "%rcx", &fb);
          dr = "%rcx";
        }
        if (in->op == IR_UREM) {
          load_op(c, a0, "%rax", &fb);
          sb_printf(&fb, "  xorl %%edx, %%edx\n  divq %s\n  testq %%rdx, %%rdx\n", dr);
        } else {
          bool can_idiv32 =
              ((a0.kind == OP_IMM && a0.imm >= 0 && a0.imm <= 2147483647LL) ||
               (a0.kind == OP_VREG && a0.vreg >= 0 && c->nonneg_s32 && c->nonneg_s32[a0.vreg])) &&
              ((a1.kind == OP_IMM && a1.imm >= -2147483648LL && a1.imm <= 2147483647LL) ||
               (a1.kind == OP_VREG && a1.vreg >= 0 && c->fits_s32 && c->fits_s32[a1.vreg]));
          if (can_idiv32) {
            const char *sr0 = gpr_of_op(c, a0);
            if (sr0) sb_printf(&fb, "  movl %s, %%eax\n", sub_reg_name(sr0, 4));
            else load_op(c, a0, "%rax", &fb);
            sb_printf(&fb, "  cltd\n  idivl %s\n  testl %%edx, %%edx\n", sub_reg_name(dr, 4));
          } else {
            load_op(c, a0, "%rax", &fb);
            bool safe_dividend = (a0.kind == OP_IMM && a0.imm != INT64_MIN) ||
                                 (a0.kind == OP_VREG && a0.vreg >= 0 && c->not_i64_min &&
                                  c->not_i64_min[a0.vreg]);
            if (safe_dividend) {
              sb_printf(&fb, "  cqto\n  idivq %s\n  testq %%rdx, %%rdx\n", dr);
            } else {
              int id = c->div_lbl_id++;
              sb_printf(&fb, "  xorl %%edx, %%edx\n  cmpq $-1, %s\n  je .Lsdiv_done_%d\n", dr, id);
              sb_printf(&fb, "  cqto\n  idivq %s\n.Lsdiv_done_%d:\n  testq %%rdx, %%rdx\n", dr, id);
            }
          }
        }
        emit_condbr_cc(fn->name, pred, br, next_bb, &fb);
        continue;
      }
      if (tag == FUSE_SEXT) {
        const IrInst *as = in->next;
        int64_t k = ir_inst_arg(in, 1).imm & 63;
        int w = (k == 32) ? 4 : (k == 48 ? 2 : 1);
        const char *mnem = (w == 4) ? "movslq" : (w == 2 ? "movswq" : "movsbq");
        IrOperand src = ir_inst_arg(in, 0);
        const char *dp = gpr_of_vreg(c, as->result);
        const char *dst = dp ? dp : "%rax";
        const char *sr = gpr_of_op(c, src);
        if (sr) {
          sb_printf(&fb, "  %s %s, %s\n", mnem, sub_reg_name(sr, w), dst);
        } else if (src.kind == OP_VREG && c->spill_off[src.vreg] != 0) {
          sb_printf(&fb, "  %s -%d(%%rbp), %s\n", mnem, c->spill_off[src.vreg], dst);
        } else {
          load_op(c, src, dst, &fb);
          sb_printf(&fb, "  %s %s, %s\n", mnem, sub_reg_name(dst, w), dst);
        }
        if (!dp) store_vreg(c, as->result, dst, &fb);
        continue;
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
    emit_func_x64(&ctx, fn, dump_ra, out_json_ra == NULL, out);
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
