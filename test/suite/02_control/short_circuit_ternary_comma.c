int g = 0;
int bump(int v) {
  g = g + v;
  return v;
}

int main() {
  int a = 0 && bump(10);      // must NOT call bump(10)
  int b = 1 || bump(20);      // must NOT call bump(20)
  int c = 1 && bump(3);       // calls bump(3) -> g=3
  int d = 0 || bump(4);       // calls bump(4) -> g=7
  int t = (c ? (d ? 15 : 2) : 9);
  int cm = (g += 1, g += 2, g); // g=10
  return (a + b + c + d + t + cm) & 255;
}
