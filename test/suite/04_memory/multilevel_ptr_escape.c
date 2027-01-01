void mutate(int* p, int n) {
  for (int i = 0; i < n; i++) {
    *p = *p + i;
  }
}

int main() {
  int x = 10;
  int* p = &x;
  int** pp = &p;
  **pp = 20;
  mutate(&x, 6); // 20 + 0+1+2+3+4+5 = 35
  return x & 255;
}
