int printf(const char *fmt, ...);

static int mA[16][16];
static int mB[16][16];
static int mC[16][16];
static int v0[128];
static int v1[128];
static int v2[128];
static int carry_arr[65];

static int count_divisors_range(int hi) {
  int total = 0;
  for (int n = 2; n <= hi; n++) {
    for (int d = 2; d * d <= n; d++) {
      if (n % d == 0) {
        total += (n / d) ^ d;
        break;
      }
    }
  }
  return total;
}

int main(void) {
  for (int i = 0; i < 16; i++) {
    for (int j = 0; j < 16; j++) {
      mA[i][j] = (i * 17 - j * 23) + 5;
      mB[i][j] = (j * 13 - i * 29) - 11;
    }
  }
  for (int i = 0; i < 16; i++) {
    for (int j = 0; j < 16; j++) {
      int s = 0;
      for (int k = 0; k < 16; k++) {
        s = s + mA[i][k] * mB[k][j];
      }
      mC[i][j] = s;
    }
  }

  for (int i = 0; i < 128; i++) {
    v0[i] = i * 31 - 1000;
    v1[i] = (i ^ 0x5a) * -19 + 333;
  }
  int scale = -7;
  int bias = 0x12345;
  for (int i = 0; i < 128; i++) {
    v2[i] = ((v0[i] * v1[i] + v0[i] * scale - bias) ^ ((v1[i] & 0xffff) << 3)) & 0x7fffffff;
  }
  /* In-place zero-distance update */
  for (int i = 0; i < 128; i++) {
    v2[i] = (v2[i] + (v0[i] | 15)) ^ 0x55aa;
  }
  /* Loop-carried distance-1 recurrence (must NOT vectorize unsoundly) */
  carry_arr[0] = 7;
  for (int i = 0; i < 64; i++) {
    carry_arr[i + 1] = (carry_arr[i] * 3 + 1) & 65535;
  }

  long long csum = 0;
  for (int i = 0; i < 16; i++)
    for (int j = 0; j < 16; j++)
      csum += mC[i][j];
  for (int i = 0; i < 128; i++)
    csum += v2[i];
  csum += carry_arr[20];
  int dsum = count_divisors_range(600);
  printf("csum=%lld dsum=%d c64=%d\n", csum, dsum, carry_arr[15]);
  return (int)((csum ^ dsum) & 63);
}
