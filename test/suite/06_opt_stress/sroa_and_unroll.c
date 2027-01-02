int printf(const char *fmt, ...);

struct Acc {
  double x;
  double y;
  long count;
};

double compute_sroa_unroll(int seed) {
  struct Acc a = {0.0, 1.0, 0};
  /* Full-unroll candidate (8 constant trips) */
  for (int i = 1; i <= 8; ++i) {
    double v = (double)(seed + i);
    a.x += -(v * 0.5);
    a.y += v * 1.25;
    a.count += i;
  }
  /* 4x partial-unroll candidate (32 constant trips) */
  int last_k = 0;
  for (int k = 0; k < 32; ++k) {
    last_k = k;
    a.x += (double)(unsigned int)k * 0.25;
  }
  if (a.x < -1000.0) return -1.0;
  return a.x + a.y + (double)(a.count + last_k);
}

int main(void) {
  double r = compute_sroa_unroll(3);
  printf("sroa_unroll=%.2f\n", r);
  return (int)r & 127;
}
