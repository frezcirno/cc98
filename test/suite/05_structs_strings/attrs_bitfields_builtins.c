int printf(const char *fmt, ...);

struct PackedBF {
  unsigned char tag;
  unsigned int a : 5;
  unsigned int b : 11;
  int c : 7;
  unsigned int d : 9;
} __attribute__((packed));

struct __attribute__((packed)) PackedRaw {
  char c;
  long x;
  short s;
};

typedef int AlignedInt32 __attribute__((aligned(32)));

struct AlignedStruct {
  char c;
  int v __attribute__((aligned(16)));
};

struct NarrowUnsignedBF {
  unsigned int u3 : 3;
  unsigned int u32 : 32;
};

int test_alloca_sum(int n) {
  int *buf = (int *)__builtin_alloca((unsigned long)n * sizeof(int));
  for (int i = 0; i < n; ++i) buf[i] = i * 3 + 1;
  int s = 0;
  for (int i = 0; i < n; ++i) s += buf[i];
  return s;
}

int main(void) {
  /* 1. Narrow unsigned bit-field promotes to signed int (C99 6.3.1.1) */
  struct NarrowUnsignedBF nbf = {1, 1};
  if (!((nbf.u3 - 5) < 0)) return 1;
  if ((nbf.u32 - 5U) < 100U) return 2;

  /* 2. Packed struct & byte-straddling packed bit-fields */
  if (sizeof(struct PackedRaw) != 11) return 3;
  struct PackedRaw pr = {7, 0x1122334455667788L, -1234};
  if (pr.c != 7 || pr.x != 0x1122334455667788L || pr.s != -1234) return 4;

  if (sizeof(struct PackedBF) != 5) return 5;
  struct PackedBF pbf = {0x5a, 19, 1337, -45, 311};
  if (pbf.tag != 0x5a || pbf.a != 19 || pbf.b != 1337 || pbf.c != -45 || pbf.d != 311) return 6;
  pbf.b = 2047;
  pbf.c = -64;
  if (pbf.a != 19 || pbf.b != 2047 || pbf.c != -64 || pbf.d != 311) return 7;

  /* 3. __attribute__((aligned(N))) on field, typedef, and local object */
  if (sizeof(struct AlignedStruct) != 32 || _Alignof(struct AlignedStruct) != 16) return 8;
  AlignedInt32 localAligned = 99;
  if (_Alignof(AlignedInt32) != 32 || (((unsigned long)&localAligned) & 31UL) != 0) return 9;

  /* 4. Dynamic stack allocation (__builtin_alloca) */
  if (test_alloca_sum(17) != 425) return 10;

  /* 5. Pure-IR bit-manipulation and FP classification builtins */
  if (__builtin_ctz(40U) != 3 || __builtin_ctzll(1ULL << 45) != 45) return 11;
  if (__builtin_clz(1U) != 31 || __builtin_clzll(1ULL << 62) != 1) return 12;
  if (__builtin_popcount(0x12345678U) != 13 || __builtin_popcountll(0xf0f0f0f00f0f0f0fULL) != 32)
    return 13;
  if (__builtin_parity(0x7U) != 1 || __builtin_parityll(0x3ULL) != 0) return 14;
  if (__builtin_ffs(0) != 0 || __builtin_ffs(24) != 4 || __builtin_ffsll(1LL << 50) != 51) return 15;
  if (__builtin_copysign(3.5, -2.0) != -3.5 || __builtin_copysignf(-1.25f, 4.0f) != 1.25f) return 16;
  double inf = 1e300 * 1e300;
  if (!__builtin_isinf(inf) || __builtin_isfinite(inf) || !__builtin_isfinite(42.5)) return 17;

  printf("attrs_bf_builtins=%d\n", localAligned + pbf.a);
  return 0;
}
