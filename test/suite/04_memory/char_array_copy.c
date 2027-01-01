int main() {
  char buf[16];
  char* src = "Hello, cc98!";
  int n = 0;
  while (src[n] != '\0') {
    buf[n] = src[n];
    n++;
  }
  buf[n] = '\0';
  int h = 0;
  for (int i = 0; i < n; i++) {
    h = (h * 31 + buf[i]) & 65535;
  }
  return (h + n) & 255;
}
