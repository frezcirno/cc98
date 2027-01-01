int main() {
  int a = -7;
  int b = 3;
  int q1 = a / b;       // -2
  int r1 = a % b;       // -1
  int q2 = 7 / (-3);    // -2
  int r2 = 7 % (-3);    // 1
  int q3 = (-7) / (-3); // 2
  int r3 = (-7) % (-3); // -1
  return (q1 + r1 + q2 + r2 + q3 + r3 + 50) & 255;
}
