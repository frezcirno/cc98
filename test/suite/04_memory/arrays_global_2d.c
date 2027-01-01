int g_arr[16];

int sum2d(int m[3][4]) {
  int s = 0;
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 4; j++) {
      s += m[i][j];
    }
  }
  return s;
}

int main() {
  int mat[3][4];
  int k = 1;
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 4; j++) {
      mat[i][j] = k++;
    }
  }
  for (int i = 0; i < 16; i++) g_arr[i] = i * 2;
  int gs = 0;
  for (int i = 0; i < 16; i++) gs += g_arr[i];
  return (sum2d(mat) + gs) & 255;
}
