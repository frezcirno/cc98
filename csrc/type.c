#include "cc98.h"

Type *ty_void;
Type *ty_bool;
Type *ty_char;
Type *ty_schar;
Type *ty_uchar;
Type *ty_short;
Type *ty_ushort;
Type *ty_int;
Type *ty_uint;
Type *ty_long;
Type *ty_ulong;
Type *ty_float;
Type *ty_double;

static Type *make_prim(TypeKind kind, int size, int align, bool is_uns) {
  Type *t = (Type *)arena_alloc(sizeof(Type));
  t->kind = kind;
  t->size = size;
  t->align = align;
  t->is_unsigned = is_uns;
  return t;
}

void types_init(void) {
  ty_void = make_prim(TY_VOID, 1, 1, false);
  ty_bool = make_prim(TY_BOOL, 1, 1, true);
  ty_char = make_prim(TY_CHAR, 1, 1, false);
  ty_schar = make_prim(TY_CHAR, 1, 1, false);
  ty_uchar = make_prim(TY_CHAR, 1, 1, true);
  ty_short = make_prim(TY_SHORT, 2, 2, false);
  ty_ushort = make_prim(TY_SHORT, 2, 2, true);
  ty_int = make_prim(TY_INT, 4, 4, false);
  ty_uint = make_prim(TY_INT, 4, 4, true);
  ty_long = make_prim(TY_LONG, 8, 8, false);
  ty_ulong = make_prim(TY_LONG, 8, 8, true);
  ty_float = make_prim(TY_FLOAT, 4, 4, false);
  ty_double = make_prim(TY_DOUBLE, 8, 8, false);
}

bool ty_is_integer(const Type *t) {
  if (!t) return false;
  return t->kind == TY_BOOL || t->kind == TY_CHAR || t->kind == TY_SHORT || t->kind == TY_INT ||
         t->kind == TY_LONG || t->kind == TY_ENUM;
}

bool ty_is_flonum(const Type *t) {
  return t && (t->kind == TY_FLOAT || t->kind == TY_DOUBLE);
}

bool ty_is_float32(const Type *t) { return t && t->kind == TY_FLOAT; }

bool ty_is_numeric(const Type *t) { return ty_is_integer(t) || ty_is_flonum(t); }

bool ty_is_ptr_like(const Type *t) {
  return t && (t->kind == TY_PTR || t->kind == TY_ARRAY);
}

bool ty_is_struct_like(const Type *t) {
  return t && (t->kind == TY_STRUCT || t->kind == TY_UNION);
}

bool ty_is_scalar(const Type *t) {
  return ty_is_numeric(t) || ty_is_ptr_like(t) || (t && t->kind == TY_FUNC);
}

Type *copy_type(const Type *t) {
  Type *c = (Type *)arena_alloc(sizeof(Type));
  *c = *t;
  return c;
}

Type *with_align(Type *t, int align) {
  if (align <= 0) return t;
  Type *c = copy_type(t);
  if (align > c->explicit_align) c->explicit_align = align;
  if (align > c->align) c->align = align;
  return c;
}

Type *with_volatile(Type *t, bool is_vol) {
  if (!is_vol || !t || t->is_volatile) return t;
  Type *c = copy_type(t);
  c->is_volatile = true;
  return c;
}

Type *pointer_to(Type *base) {
  Type *t = make_prim(TY_PTR, 8, 8, true);
  t->base = base;
  return t;
}

Type *array_of(Type *base, int len) {
  Type *t = (Type *)arena_alloc(sizeof(Type));
  t->kind = TY_ARRAY;
  t->base = base;
  t->array_len = len;
  t->align = base->align;
  t->size = len > 0 ? base->size * len : 0;
  t->is_incomplete = (len < 0);
  return t;
}

Type *func_type(Type *ret_ty, ParamType *params, bool is_variadic, bool has_proto) {
  Type *t = (Type *)arena_alloc(sizeof(Type));
  t->kind = TY_FUNC;
  t->size = 1;
  t->align = 1;
  t->return_ty = ret_ty;
  t->params = params;
  t->is_variadic = is_variadic;
  t->has_proto = has_proto;
  return t;
}

Type *int_promote(Type *t) {
  if (!t) return ty_int;
  if (t->kind == TY_BOOL || t->kind == TY_CHAR || t->kind == TY_SHORT) return ty_int;
  if (t->kind == TY_ENUM) return t->is_unsigned ? ty_uint : ty_int;
  return t;
}

Type *promote_bitfield(Type *t, int bit_width) {
  if (bit_width > 0 && bit_width < 32) return ty_int;
  return int_promote(t);
}

static int int_rank_of(const Type *t) {
  switch (t->kind) {
    case TY_BOOL: return 1;
    case TY_CHAR: return 2;
    case TY_SHORT: return 3;
    case TY_INT:
    case TY_ENUM: return 4;
    case TY_LONG: return 5;
    default: return 4;
  }
}

Type *usual_arith_conv(Type *a, Type *b) {
  if (a->kind == TY_DOUBLE || b->kind == TY_DOUBLE) return ty_double;
  if (a->kind == TY_FLOAT || b->kind == TY_FLOAT) return ty_float;
  a = int_promote(a);
  b = int_promote(b);
  if (a->size == b->size && a->is_unsigned == b->is_unsigned) return a->kind == TY_LONG ? a : (a->is_unsigned ? ty_uint : ty_int);
  if (a->is_unsigned == b->is_unsigned) return int_rank_of(a) >= int_rank_of(b) ? a : b;
  Type *u = a->is_unsigned ? a : b;
  Type *s = a->is_unsigned ? b : a;
  if (int_rank_of(u) >= int_rank_of(s)) return u;
  if (s->size > u->size) return s;
  return s->kind == TY_LONG ? ty_ulong : ty_uint;
}

static int align_up(int val, int al) {
  if (al <= 1) return val;
  return (val + al - 1) & ~(al - 1);
}

void layout_record(Type *rec) {
  bool is_union = (rec->kind == TY_UNION);
  bool rec_packed = rec->is_packed;
  int max_al = rec->explicit_align > 0 ? rec->explicit_align : 1;

  if (is_union) {
    int max_sz = 0;
    int idx = 0;
    for (Member *m = rec->members; m; m = m->next) {
      m->idx = idx++;
      m->offset = 0;
      m->bit_offset = 0;
      int fal = rec_packed ? 1 : m->ty->align;
      if (m->explicit_align > fal) fal = m->explicit_align;
      if (fal > max_al) max_al = fal;
      if (m->ty->size > max_sz) max_sz = m->ty->size;
    }
    rec->align = max_al;
    rec->size = align_up(max_sz, max_al);
    rec->is_incomplete = false;
    return;
  }

  int cur_bytes = 0;
  int bf_unit_off = -1;
  int bf_unit_sz = 0;
  int bf_bit_pos = 0;
  int packed_bit_cursor = -1;
  int idx = 0;

  for (Member *m = rec->members; m; m = m->next) {
    m->idx = idx++;
    bool f_packed = rec_packed || m->ty->is_packed;
    int f_sz = m->ty->size > 0 ? m->ty->size : 0;
    int f_al = f_packed ? 1 : (m->ty->align > 0 ? m->ty->align : 1);
    if (m->explicit_align > f_al) f_al = m->explicit_align;

    if (m->bit_width >= 0) {
      int u_sz = f_sz > 0 ? f_sz : 4;
      int u_bits = u_sz * 8;
      if (m->bit_width == 0) {
        if (packed_bit_cursor >= 0) {
          cur_bytes = (packed_bit_cursor + 7) / 8;
          packed_bit_cursor = -1;
        }
        cur_bytes = align_up(cur_bytes, f_packed ? 1 : (m->ty->align > 0 ? m->ty->align : 1));
        bf_unit_off = -1;
        bf_unit_sz = 0;
        bf_bit_pos = 0;
        m->offset = cur_bytes;
        m->bit_offset = 0;
        continue;
      }
      if (f_al > max_al) max_al = f_al;
      if (f_packed) {
        if (packed_bit_cursor < 0) packed_bit_cursor = cur_bytes * 8;
        if (m->explicit_align > 1) packed_bit_cursor = align_up(packed_bit_cursor, m->explicit_align * 8);
        m->offset = packed_bit_cursor / 8;
        m->bit_offset = packed_bit_cursor % 8;
        packed_bit_cursor += m->bit_width;
        cur_bytes = (packed_bit_cursor + 7) / 8;
        bf_unit_off = -1;
        continue;
      }
      if (bf_unit_off >= 0 && bf_unit_sz == u_sz && bf_bit_pos + m->bit_width <= u_bits) {
        m->offset = bf_unit_off;
        m->bit_offset = bf_bit_pos;
        bf_bit_pos += m->bit_width;
      } else {
        cur_bytes = align_up(cur_bytes, f_al);
        bf_unit_off = cur_bytes;
        bf_unit_sz = u_sz;
        m->offset = cur_bytes;
        m->bit_offset = 0;
        bf_bit_pos = m->bit_width;
        cur_bytes += u_sz;
      }
      continue;
    }

    if (packed_bit_cursor >= 0) {
      cur_bytes = (packed_bit_cursor + 7) / 8;
      packed_bit_cursor = -1;
    }
    bf_unit_off = -1;
    bf_unit_sz = 0;
    bf_bit_pos = 0;
    if (f_al > max_al) max_al = f_al;
    cur_bytes = align_up(cur_bytes, f_al);
    m->offset = cur_bytes;
    m->bit_offset = 0;
    cur_bytes += f_sz;
  }

  rec->align = max_al;
  rec->size = align_up(cur_bytes, max_al);
  rec->is_incomplete = false;
}

Member *find_member(const Type *rec, const char *name, int *out_extra_off) {
  if (!rec || !name) return NULL;
  for (Member *m = rec->members; m; m = m->next) {
    if (m->name && (m->name == name || strcmp(m->name, name) == 0)) {
      if (out_extra_off) *out_extra_off = 0;
      return m;
    }
    if (!m->name && ty_is_struct_like(m->ty)) {
      int sub_off = 0;
      Member *found = find_member(m->ty, name, &sub_off);
      if (found) {
        if (out_extra_off) *out_extra_off = m->offset + sub_off;
        return found;
      }
    }
  }
  return NULL;
}
