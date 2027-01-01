int is_odd(int n);

int is_even(int n) {
  if (n == 0) return 1;
  return is_odd(n - 1);
}

int is_odd(int n) {
  if (n == 0) return 0;
  return is_even(n - 1);
}

int sum10(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10;
}

int gcd(int a, int b) {
  if (b == 0) return a;
  return gcd(b, a % b);
}

int main() {
  int r1 = is_even(14) * 10 + is_odd(13) * 20 + is_even(7);
  int r2 = sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
  int r3 = gcd(1071, 462);
  return (r1 + r2 + r3) & 255;
}
