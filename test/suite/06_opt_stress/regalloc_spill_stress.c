// Stress Linear Scan spilling (>14 simultaneous live values across calls)
int id(int x) { return x; }

int main() {
  int v1 = id(1), v2 = id(2), v3 = id(3), v4 = id(4);
  int v5 = id(5), v6 = id(6), v7 = id(7), v8 = id(8);
  int v9 = id(9), v10 = id(10), v11 = id(11), v12 = id(12);
  int v13 = id(13), v14 = id(14);
  int s = v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 + v10 + v11 + v12 + v13 + v14;
  int s2 = (v1 * v2) + (v3 * v4) + (v5 * v6) + (v7 * v8) + (v9 * v10) + (v11 * v12) + (v13 * v14);
  return (s + s2) & 255;
}
