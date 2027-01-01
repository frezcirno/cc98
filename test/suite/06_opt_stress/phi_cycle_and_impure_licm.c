// 3-way Phi rotation cycle (a=b; b=c; c=a) + GVN + LICM + impure call barrier
int counter = 0;

int impure(int x) {
  counter = counter + 1;
  return x + counter;
}

int main() {
  int a = 1, b = 2, c = 3;
  int acc = 0;
  for (int i = 0; i < 10; i++) {
    int t = a;
    a = b;
    b = c;
    c = t + 1;
    // impure(5) MUST NOT be hoisted out of the loop!
    acc += impure(5);
  }
  return (a * 10 + b * 20 + c * 30 + acc) & 255;
}
