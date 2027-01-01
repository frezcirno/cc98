int eval(int x) {
  int r = 0;
  switch (x) {
    case -1:
      r = 11;
      break;
    case 0:
    case 1:
      r += 5;
      // intentional fallthrough
    case 2:
      r += 7;
      break;
    default:
      r = 99;
      break;
  }
  return r;
}

int main() {
  return (eval(-1) + eval(0) + eval(2) + eval(42)) & 255;
}
