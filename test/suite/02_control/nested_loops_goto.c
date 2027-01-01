int main() {
  int sum = 0;
  for (int i = 0; i < 10; i++) {
    if (i == 2) continue;
    if (i == 8) break;
    int j = 0;
    while (j < 5) {
      j++;
      if (j == 3) continue;
      if (j == 5) break;
      sum += i * 10 + j;
    }
  }
  int k = 0;
  do {
    k++;
    if (k == 4) break;
  } while (k < 10);
  goto done;
  sum = 999;
done:
  return (sum + k) & 255;
}
