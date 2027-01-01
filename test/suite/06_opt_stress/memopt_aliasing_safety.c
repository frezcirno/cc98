// Verify MemOpt does NOT wrongly forward across aliasing pointer writes
int alias_test(int* p, int* q) {
  *p = 10;
  *q = 42;
  return *p; // if p == q, must return 42, NOT 10!
}

int main() {
  int x = 0;
  int y = 0;
  int same = alias_test(&x, &x);  // 42
  int diff = alias_test(&x, &y);  // 10
  return (same + diff) & 255;
}
