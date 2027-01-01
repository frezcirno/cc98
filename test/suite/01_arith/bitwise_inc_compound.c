int main() {
  int x = 10;
  int y = 3;
  int a = x++ + ++y;       // 10 + 4 = 14, x=11, y=4
  int b = x-- - --y;       // 11 - 3 = 8,  x=10, y=3
  int c = ((x << 3) | (y & 6)) ^ 0x55;
  int d = (~0) + 1;        // 0
  int e = !0 + !5 + !!7;   // 1 + 0 + 1 = 2
  x += 5;
  x -= 2;
  x *= 3;
  x /= 3;
  x %= 10;
  return (a + b + c + d + e + x) & 255;
}
