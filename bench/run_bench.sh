#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TRANSLATOR="$ROOT_DIR/translator"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

cat << 'EOF' > "$TMP_DIR/fib35.c"
int fib(int n) {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}
int main() {
  return fib(35) % 100;
}
EOF

cat << 'EOF' > "$TMP_DIR/primes.c"
int is_prime(int n) {
  if (n < 2) return 0;
  for (int d = 2; d * d <= n; d++) {
    if (n % d == 0) return 0;
  }
  return 1;
}
int main() {
  int count = 0;
  for (int i = 2; i <= 80000; i++) {
    if (is_prime(i)) count++;
  }
  return count % 100;
}
EOF

cat << 'EOF' > "$TMP_DIR/loop_licm.c"
int work(int n, int a, int b) {
  int acc = 0;
  for (int i = 0; i < n; i++) {
    int inv = (a * b + 17) * (b + 3);
    for (int j = 0; j < 200; j++) {
      acc = acc + inv + (i ^ j);
    }
  }
  return acc;
}
int main() {
  int res = 0;
  for (int k = 0; k < 200; k++) {
    res = res + work(400, 7, 13);
  }
  return res & 127;
}
EOF

count_asm_insts() {
  grep -E '^[[:space:]]+[a-z]' "$1" | grep -v -E '^[[:space:]]+\.' | wc -l
}

time_ms() {
  python3 -c '
import subprocess, sys, time
t0 = time.perf_counter()
p = subprocess.run([sys.argv[1]])
t1 = time.perf_counter()
print(f"{(t1 - t0) * 1000:.1f}ms (exit={p.returncode})")
' "$1"
}

printf "| %-10s | %-18s | %-18s | %-18s | %-18s | %-18s |\n" "Benchmark" "cc98 -O0" "cc98 -O2" "cc98 -O3" "gcc -O1" "gcc -O2"
printf "| :--- | :--- | :--- | :--- | :--- | :--- |\n"

for bench in fib35 primes loop_licm; do
  src="$TMP_DIR/${bench}.c"

  "$TRANSLATOR" -O0 -o "$TMP_DIR/${bench}_c0.s" "$src"
  gcc "$TMP_DIR/${bench}_c0.s" -o "$TMP_DIR/${bench}_c0"
  c0_insts=$(count_asm_insts "$TMP_DIR/${bench}_c0.s")
  c0_time=$(time_ms "$TMP_DIR/${bench}_c0")

  "$TRANSLATOR" -O2 -o "$TMP_DIR/${bench}_c2.s" "$src"
  gcc "$TMP_DIR/${bench}_c2.s" -o "$TMP_DIR/${bench}_c2"
  c2_insts=$(count_asm_insts "$TMP_DIR/${bench}_c2.s")
  c2_time=$(time_ms "$TMP_DIR/${bench}_c2")

  "$TRANSLATOR" -O3 -o "$TMP_DIR/${bench}_c3.s" "$src"
  gcc "$TMP_DIR/${bench}_c3.s" -o "$TMP_DIR/${bench}_c3"
  c3_insts=$(count_asm_insts "$TMP_DIR/${bench}_c3.s")
  c3_time=$(time_ms "$TMP_DIR/${bench}_c3")

  gcc -O1 -S "$src" -o "$TMP_DIR/${bench}_g1.s"
  gcc "$TMP_DIR/${bench}_g1.s" -o "$TMP_DIR/${bench}_g1"
  g1_insts=$(count_asm_insts "$TMP_DIR/${bench}_g1.s")
  g1_time=$(time_ms "$TMP_DIR/${bench}_g1")

  gcc -O2 -S "$src" -o "$TMP_DIR/${bench}_g2.s"
  gcc "$TMP_DIR/${bench}_g2.s" -o "$TMP_DIR/${bench}_g2"
  g2_insts=$(count_asm_insts "$TMP_DIR/${bench}_g2.s")
  g2_time=$(time_ms "$TMP_DIR/${bench}_g2")

  printf "| %-10s | %3d ins / %-9s | %3d ins / %-9s | %3d ins / %-9s | %3d ins / %-9s | %3d ins / %-9s |\n" \
    "$bench" "$c0_insts" "${c0_time%% *}" "$c2_insts" "${c2_time%% *}" "$c3_insts" "${c3_time%% *}" "$g1_insts" "${g1_time%% *}" "$g2_insts" "${g2_time%% *}"
done
