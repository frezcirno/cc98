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

  for opt in -O0 -O2 -O3; do
    local tag="${name}[${opt}]"
    local asm_file="$TMP_DIR/${name}_${opt}.s"
    local bin_file="$TMP_DIR/${name}_${opt}"

    if ! "$TRANSLATOR" "$opt" -o "$asm_file" "$src_file" 2>"$TMP_DIR/${name}_${opt}.err"; then
      echo "[FAIL] $tag: translator failed"
      cat "$TMP_DIR/${name}_${opt}.err"
      FAIL=$((FAIL + 1))
      continue
    fi

    if ! gcc "$asm_file" -o "$bin_file" 2>"$TMP_DIR/${name}_${opt}.gcc.err"; then
      echo "[FAIL] $tag: gcc assemble/link failed"
      cat "$TMP_DIR/${name}_${opt}.gcc.err"
      FAIL=$((FAIL + 1))
      continue
    fi

    set +e
    timeout 5s "$bin_file"
    local actual=$?
    set -e

    if [ "$actual" -eq "$expected" ]; then
      echo "[PASS] $tag (exit=$actual)"
      PASS=$((PASS + 1))
    else
      echo "[FAIL] $tag: expected exit=$expected, got exit=$actual"
      FAIL=$((FAIL + 1))
    fi
  done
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

# 12. Iterative Fibonacci (SSA Phi cycle stress test) & GVN CSE
run_inline "ssa_phi_cycle_gvn" 89 '
int fib_iter(int n) {
  int a = 0;
  int b = 1;
  for (int i = 0; i < n; i++) {
    int next = a + b;
    a = b;
    b = next;
  }
  return a;
}

int gvn_check(int x, int y) {
  int p = (x + y) * (x + y);
  int q = (y + x) * (x + y);
  return p - q;
}

int main() {
  return fib_iter(11) + gvn_check(7, 13);
}
'

# 13. Verify --emit-ir (-O0 and -O2) and --emit-cfg CLI flags
if "$TRANSLATOR" -O0 --emit-ir "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "alloca i64" && \
   "$TRANSLATOR" -O2 --emit-ir "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "ret 76" && \
   "$TRANSLATOR" -O0 --emit-cfg "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "digraph cc98_cfg"; then
  echo "[PASS] cli_emit_ir_cfg_opt"
  PASS=$((PASS + 1))
else
  echo "[FAIL] cli_emit_ir_cfg_opt"
  FAIL=$((FAIL + 1))
fi

# 14. Verify RV64 backend emission & --dump-regalloc (and execute via QEMU if available)
if "$TRANSLATOR" -O2 --target=rv64 --dump-regalloc "$ROOT_DIR/test/inputs/C-1.cmm" \
     -o "$TMP_DIR/c1_rv64.s" 2>"$TMP_DIR/c1_ra.err" && \
   grep -q "MatrixMax:" "$TMP_DIR/c1_rv64.s" && \
   grep -q "=== RegAlloc @MatrixMax" "$TMP_DIR/c1_ra.err"; then
  echo "[PASS] rv64_emit_and_regalloc"
  PASS=$((PASS + 1))
else
  echo "[FAIL] rv64_emit_and_regalloc"
  FAIL=$((FAIL + 1))
fi

if command -v riscv64-linux-gnu-gcc >/dev/null 2>&1 && command -v qemu-riscv64 >/dev/null 2>&1; then
  "$TRANSLATOR" -O2 --target=rv64 -o "$TMP_DIR/d1_rv64.s" "$ROOT_DIR/test/inputs/D-1.cmm"
  riscv64-linux-gnu-gcc -static "$TMP_DIR/d1_rv64.s" -o "$TMP_DIR/d1_rv64"
  set +e
  qemu-riscv64 "$TMP_DIR/d1_rv64"
  rv_exit=$?
  set -e
  if [ "$rv_exit" -eq 76 ]; then
    echo "[PASS] rv64_qemu_D-1.cmm (exit=76)"
    PASS=$((PASS + 1))
  else
    echo "[FAIL] rv64_qemu_D-1.cmm: expected 76, got $rv_exit"
    FAIL=$((FAIL + 1))
  fi
fi

# 15. Verify --emit-json full pipeline trace for both x86_64 and rv64
for tgt in x86_64 rv64; do
  if "$TRANSLATOR" -O2 --target="$tgt" --emit-json "$ROOT_DIR/test/inputs/C-1.cmm" > "$TMP_DIR/trace_${tgt}.json" && \
     python3 -c '
import json, sys
d = json.load(open(sys.argv[1]))
assert d["target"] == sys.argv[2]
assert d["optLevel"] == 2
assert len(d["passes"]) >= 5 and d["passes"][0]["name"] == "irgen"
assert len(d["cfg"]) >= 1 and len(d["cfg"][0]["blocks"]) >= 1
assert len(d["regalloc"]) >= 1 and len(d["regalloc"][0]["intervals"]) >= 1
assert len(d["asm"]) > 20
' "$TMP_DIR/trace_${tgt}.json" "$tgt"; then
    echo "[PASS] emit_json_${tgt}"
    PASS=$((PASS + 1))
  else
    echo "[FAIL] emit_json_${tgt}"
    FAIL=$((FAIL + 1))
  fi
done

# 16. Structs (. and ->) + typedef
run_inline "struct_typedef" 42 '
typedef struct Point {
  int x;
  int y;
} Point;

int dot_prod(Point* a, Point* b) {
  return a->x * b->x + a->y * b->y;
}

int main() {
  Point p;
  Point q;
  p.x = 3;
  p.y = 6;
  q.x = 4;
  q.y = 5;
  return dot_prod(&p, &q);
}
'

# 17. Switch / case / default (with break & fallthrough)
run_inline "switch_case" 27 '
int classify(int x) {
  int r = 0;
  switch (x) {
    case 1:
      r = 10;
      break;
    case 2:
    case 3:
      r = 20;
      break;
    default:
      r = 7;
      break;
  }
  return r;
}

int main() {
  return classify(2) + classify(99);
}
'

# 18. String literals & libc printf call
run_inline "string_printf" 0 '
int printf(char* fmt, ...);

int main() {
  int x = 6 * 7;
  printf("cc98 answer=%ld\n", x);
  return 0;
}
'

# 19. char* byte indexing (i8 load) & char literals
cat << 'EOF' > "$TMP_DIR/char_str.c"
int my_strlen(char* s) {
  int n = 0;
  while (s[n] != '\0') {
    n++;
  }
  return n;
}

int main() {
  char* msg = "hello";
  if (msg[0] == 'h' && msg[4] == 'o') {
    return my_strlen(msg);
  }
  return 1;
}
EOF
run_case "char_string_indexing" 5 "$TMP_DIR/char_str.c"

# 20. LICM (loop-invariant code motion) & Function Inlining
run_inline "licm_and_inline" 50 '
int helper(int a, int b) {
  return a * b + 1;
}

int loop_work(int n, int x, int y) {
  int acc = 0;
  for (int i = 0; i < n; i++) {
    int inv = x * y + 3;
    acc += inv;
  }
  return acc;
}

int main() {
  return loop_work(5, 2, 3) + helper(2, 2);
}
'

# 21. Verify --preprocess (gcc -E) with #define macros
cat << 'EOF' > "$TMP_DIR/pp_test.c"
#define BASE 14
#define TRIPLE(x) ((x) * 3)
int main() {
  return TRIPLE(BASE);
}
EOF
if "$TRANSLATOR" -O2 --preprocess -o "$TMP_DIR/pp_test.s" "$TMP_DIR/pp_test.c" && \
   gcc "$TMP_DIR/pp_test.s" -o "$TMP_DIR/pp_test" && \
   (set +e; "$TMP_DIR/pp_test"; [ $? -eq 42 ]); then
  echo "[PASS] preprocess_macros (exit=42)"
  PASS=$((PASS + 1))
else
  echo "[FAIL] preprocess_macros"
  FAIL=$((FAIL + 1))
fi

# 22. Verify Inline + LICM actually trigger in -O2 --pass-stats
cat << 'EOF' > "$TMP_DIR/opt_check.c"
int add1(int x) { return x + 1; }
int f(int n, int a, int b) {
  int s = 0;
  for (int i = 0; i < n; i++) {
    s += (a * b + 7) + add1(i);
  }
  return s;
}
int main() { return f(4, 2, 3); }
EOF
"$TRANSLATOR" -O2 --pass-stats --emit-ir "$TMP_DIR/opt_check.c" >/dev/null 2>"$TMP_DIR/opt_stats.err"
if grep -q "inline:.*(changed)" "$TMP_DIR/opt_stats.err" && \
   grep -q "licm:.*(changed)" "$TMP_DIR/opt_stats.err"; then
  echo "[PASS] opt_inline_and_licm_triggered"
  PASS=$((PASS + 1))
else
  echo "[FAIL] opt_inline_and_licm_triggered"
  cat "$TMP_DIR/opt_stats.err"
  FAIL=$((FAIL + 1))
fi

# 23. Verify SCCP (cross-loop constant propagation) & MemOpt (store-to-load forwarding + DSE)
run_inline "sccp_and_mem_opt" 64 '
int main() {
  int x = 8;
  int arr[4];
  arr[0] = 99;
  arr[0] = x * 8;
  int r = arr[0];
  int flag = 1;
  int y = 0;
  if (flag) {
    y = r;
  } else {
    y = 123;
  }
  return y;
}
'

# 24. Verify frameless leaf function emits no pushq %rbp on D-1.cmm -O2
if "$TRANSLATOR" -O2 "$ROOT_DIR/test/inputs/D-1.cmm" | grep -Eq "movl \\\$76, %eax|movq \\\$76, %rax" && \
   ! "$TRANSLATOR" -O2 "$ROOT_DIR/test/inputs/D-1.cmm" | grep -q "pushq %rbp"; then
  echo "[PASS] frameless_leaf_x86"
  PASS=$((PASS + 1))
else
  echo "[FAIL] frameless_leaf_x86"
  FAIL=$((FAIL + 1))
fi

# 25. Direct tail recursion (GCD) + negative division (verifies 64-bit idivq fallback)
run_inline "tail_rec_gcd_neg_div" 13 '
int gcd(int a, int b) {
  if (b == 0) return a;
  return gcd(b, a % b);
}

int main() {
  int g = gcd(1071, 462);
  int neg = (-40) / 5;
  return g + neg;
}
'

echo "----------------------------------------"
echo "Passed: $PASS, Failed: $FAIL"
[ "$FAIL" -eq 0 ]
