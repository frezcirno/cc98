#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TRANSLATOR="$ROOT_DIR/translator"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

run_case() {
  local name="$1"
  local expected="$2"
  local src_file="$3"

  local asm_file="$TMP_DIR/${name}.s"
  local bin_file="$TMP_DIR/${name}"

  if ! "$TRANSLATOR" -o "$asm_file" "$src_file" 2>"$TMP_DIR/${name}.err"; then
    echo "[FAIL] $name: translator failed"
    cat "$TMP_DIR/${name}.err"
    FAIL=$((FAIL + 1))
    return
  fi

  if ! gcc "$asm_file" -o "$bin_file" 2>"$TMP_DIR/${name}.gcc.err"; then
    echo "[FAIL] $name: gcc assemble/link failed"
    cat "$TMP_DIR/${name}.gcc.err"
    FAIL=$((FAIL + 1))
    return
  fi

  set +e
  timeout 5s "$bin_file"
  local actual=$?
  set -e

  if [ "$actual" -eq "$expected" ]; then
    echo "[PASS] $name (exit=$actual)"
    PASS=$((PASS + 1))
  else
    echo "[FAIL] $name: expected exit=$expected, got exit=$actual"
    FAIL=$((FAIL + 1))
  fi
}

run_inline() {
  local name="$1"
  local expected="$2"
  local code="$3"
  local src_file="$TMP_DIR/${name}.c"
  printf '%s\n' "$code" > "$src_file"
  run_case "$name" "$expected" "$src_file"
}

# 1. Existing repository test case (hex/octal/decimal + if/else)
run_case "D-1.cmm" 76 "$ROOT_DIR/test/inputs/D-1.cmm"

# 2. Arithmetic, div/mod, shifts, unary ops
run_inline "arith_div_mod" 34 '
int main() {
  int a = 100;
  int b = 7;
  int q = a / b;
  int r = a % b;
  int s = (1 << 4) + (64 >> 2);
  int neg = -(-10);
  return q + r + s - neg - 4;
}
'

# 3. Comparisons, short-circuit && / ||, ternary ?:
run_inline "logic_ternary" 11 '
int main() {
  int x = 0;
  int a = (0 && (1 / x));
  int b = (2 || (1 / x));
  int c = (3 < 5) ? 10 : 20;
  return a + b + c;
}
'

# 4. Loops: for, while, do-while, break, continue, ++/--
run_inline "loops_control_flow" 55 '
int main() {
  int sum = 0;
  for (int i = 1; i <= 15; i++) {
    if (i > 10) break;
    sum += i;
  }
  int cnt = 0;
  int j = 0;
  while (j < 6) {
    j++;
    if (j % 2 == 0) continue;
    cnt++;
  }
  int k = 0;
  do {
    k++;
  } while (k < 3);
  return sum + cnt - k;
}
'

# 5. Recursive function calls (Fibonacci)
run_inline "recursion_fib" 55 '
int fib(int n) {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}

int main() {
  return fib(10);
}
'

# 6. Multi-argument function call (>6 args, SysV AMD64 ABI stack args)
run_inline "multi_arg_abi" 36 '
int sum8(int a, int b, int c, int d, int e, int f, int g, int h) {
  return a + b + c + d + e + f + g + h;
}

int main() {
  return sum8(1, 2, 3, 4, 5, 6, 7, 8);
}
'

# 7. Pointers: address-of, dereference load/store, pass-by-pointer
run_inline "pointers_swap" 30 '
int swap_add(int* p, int* q) {
  int tmp = *p;
  *p = *q;
  *q = tmp;
  return *p * 2 + *q;
}

int main() {
  int a = 6;
  int b = 12;
  return swap_add(&a, &b);
}
'

# 8. Nested block scopes (non-overlapping stack slots)
run_inline "nested_scopes" 33 '
int main() {
  int x = 10;
  {
    int y = 20;
    {
      int z = 3;
      x = x + y + z;
    }
  }
  return x;
}
'

# 9. 1D and 2D arrays + array parameter decay
run_inline "arrays_1d_2d" 45 '
int sum_mat(int m[3][3]) {
  int s = 0;
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      s += m[i][j];
    }
  }
  return s;
}

int main() {
  int a[3][3];
  int v = 1;
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      a[i][j] = v;
      v++;
    }
  }
  return sum_mat(a);
}
'

# 10. Global variables
run_inline "globals" 25 '
int g = 10;
int inc_g(int d) {
  g = g + d;
  return g;
}

int main() {
  inc_g(7);
  return inc_g(8);
}
'

# 11. Deep expression (>6 simultaneous temporaries, no register exhaustion)
run_inline "deep_expr" 51 '
int main() {
  int a = 1, b = 2, c = 3, d = 4, e = 5;
  return (a + b) + (c + d) + (e + (a + b) * (c + d)) + (e * 3);
}
'

# 12. Verify --emit-ir and --emit-cfg CLI flags
if "$TRANSLATOR" --emit-ir "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "define i64 @main()" && \
   "$TRANSLATOR" --emit-cfg "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "digraph cc98_cfg"; then
  echo "[PASS] cli_emit_ir_cfg"
  PASS=$((PASS + 1))
else
  echo "[FAIL] cli_emit_ir_cfg"
  FAIL=$((FAIL + 1))
fi

echo "----------------------------------------"
echo "Passed: $PASS, Failed: $FAIL"
[ "$FAIL" -eq 0 ]
