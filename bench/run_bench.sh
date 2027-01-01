#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TRANSLATOR="$ROOT_DIR/translator"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

# 1. Recursion / TRE / Self-Inlining
cat << 'EOF' > "$TMP_DIR/fib35.c"
int fib(int n) {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}
int main() {
  return fib(35) % 100;
}
EOF

# 2. Loops / Division & Modulo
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
  for (int i = 2; i <= 100000; i++) {
    if (is_prime(i)) count++;
  }
  return count % 100;
}
EOF

# 3. Nested Loops / Pure Function LICM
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

# 4. 2D Array Matrix Multiply (32x32 x 30 reps)
cat << 'EOF' > "$TMP_DIR/matmul.c"
int A[32][32];
int B[32][32];
int C[32][32];

int main() {
  for (int i = 0; i < 32; i++) {
    for (int j = 0; j < 32; j++) {
      A[i][j] = (i * 3 + j) & 15;
      B[i][j] = (i + j * 5) & 15;
    }
  }
  int total = 0;
  for (int rep = 0; rep < 30; rep++) {
    for (int i = 0; i < 32; i++) {
      for (int j = 0; j < 32; j++) {
        int s = 0;
        for (int k = 0; k < 32; k++) {
          s = s + A[i][k] * B[k][j];
        }
        C[i][j] = s;
      }
    }
    total = total + C[15][15];
  }
  return total & 127;
}
EOF

# 5. QuickSort on 2048 ints (15 reps)
cat << 'EOF' > "$TMP_DIR/quicksort.c"
int arr[2048];

void qsort_rec(int lo, int hi) {
  if (lo >= hi) return;
  int pivot = arr[(lo + hi) >> 1];
  int i = lo;
  int j = hi;
  while (i <= j) {
    while (arr[i] < pivot) i++;
    while (arr[j] > pivot) j--;
    if (i <= j) {
      int tmp = arr[i];
      arr[i] = arr[j];
      arr[j] = tmp;
      i++;
      j--;
    }
  }
  if (lo < j) qsort_rec(lo, j);
  if (i < hi) qsort_rec(i, hi);
}

int main() {
  int checksum = 0;
  for (int rep = 0; rep < 15; rep++) {
    int seed = 12345 + rep;
    for (int i = 0; i < 2048; i++) {
      seed = (seed * 1103515245 + 12345) & 65535;
      arr[i] = seed;
    }
    qsort_rec(0, 2047);
    checksum = checksum + arr[0] + arr[1024] + arr[2047];
  }
  return checksum & 127;
}
EOF

# 6. Sieve of Eratosthenes (i8 char[] byte array, 100k x 15 reps)
cat << 'EOF' > "$TMP_DIR/sieve.c"
char is_comp[100001];

int main() {
  int total = 0;
  for (int rep = 0; rep < 15; rep++) {
    for (int i = 0; i <= 100000; i++) is_comp[i] = 0;
    for (int p = 2; p * p <= 100000; p++) {
      if (!is_comp[p]) {
        for (int m = p * p; m <= 100000; m += p) {
          is_comp[m] = 1;
        }
      }
    }
    int cnt = 0;
    for (int i = 2; i <= 100000; i++) {
      if (!is_comp[i]) cnt++;
    }
    total = total + cnt;
  }
  return total % 100;
}
EOF

# 7. Struct Linked List Pointer Chasing (1024 nodes x 4000 traversals)
cat << 'EOF' > "$TMP_DIR/struct_list.c"
typedef struct Node {
  int val;
  struct Node* next;
} Node;

Node pool[1024];

int main() {
  for (int i = 0; i < 1024; i++) {
    pool[i].val = (i * 7 + 3) & 31;
    if (i + 1 < 1024)
      pool[i].next = &pool[i + 1];
    else
      pool[i].next = 0;
  }
  int sum = 0;
  for (int rep = 0; rep < 4000; rep++) {
    Node* cur = &pool[0];
    while (cur != 0) {
      sum = sum + cur->val;
      cur = cur->next;
    }
  }
  return sum & 127;
}
EOF

# 8. Switch-Case Bytecode VM Dispatch (300k steps)
cat << 'EOF' > "$TMP_DIR/vm_switch.c"
int prog[8];

int main() {
  prog[0] = 1;
  prog[1] = 2;
  prog[2] = 3;
  prog[3] = 4;
  prog[4] = 1;
  prog[5] = 3;
  prog[6] = 2;
  prog[7] = 4;

  int acc = 1;
  int r1 = 3;
  for (int step = 0; step < 300000; step++) {
    int op = prog[step & 7];
    switch (op) {
      case 1:
        acc = acc + r1;
        break;
      case 2:
        acc = acc ^ (step & 15);
        break;
      case 3:
        r1 = (r1 + 1) & 31;
        break;
      case 4:
        acc = (acc + 7) & 65535;
        break;
      default:
        acc = acc + 1;
        break;
    }
  }
  return acc & 127;
}
EOF

python3 - "$TRANSLATOR" "$TMP_DIR" << 'PYEOF'
import math, subprocess, sys, time
from pathlib import Path

translator = sys.argv[1]
tmp = Path(sys.argv[2])

benchmarks = [
    "fib35",
    "primes",
    "loop_licm",
    "matmul",
    "quicksort",
    "sieve",
    "struct_list",
    "vm_switch",
]

configs = [
    ("cc98 -O0", "cc98", "-O0"),
    ("cc98 -O2", "cc98", "-O2"),
    ("cc98 -O3", "cc98", "-O3"),
    ("gcc -O0",  "gcc",  "-O0"),
    ("gcc -O1",  "gcc",  "-O1"),
    ("gcc -O2",  "gcc",  "-O2"),
]

def count_ins(asm_path: Path) -> int:
    n = 0
    for line in asm_path.read_text().splitlines():
        if line.startswith(("  ", "\t")):
            s = line.strip()
            if s and not s.startswith("."):
                n += 1
    return n

def run_best_ms(bin_path: Path, reps: int = 3):
    best = 1e9
    rc = 0
    for _ in range(reps):
        t0 = time.perf_counter()
        p = subprocess.run([str(bin_path)], check=False)
        dt = (time.perf_counter() - t0) * 1000.0
        rc = p.returncode
        if dt < best:
            best = dt
    return best, rc

header = "| Benchmark   | " + " | ".join(f"{name:16s}" for name, _, _ in configs) + " |"
sep    = "| :---        | " + " | ".join(":---            " for _ in configs) + " |"
print(header)
print(sep)

ratios = {name: [] for name, _, _ in configs}
all_ok = True

for b in benchmarks:
    src = tmp / f"{b}.c"
    row_cells = []
    expected_rc = None
    times = {}

    # Compile & run gcc -O2 first to establish reference exit code
    results = {}
    for label, kind, flag in configs:
        tag = label.replace(" ", "_").replace("-", "")
        asm_p = tmp / f"{b}_{tag}.s"
        bin_p = tmp / f"{b}_{tag}"
        if kind == "cc98":
            subprocess.run([translator, flag, "-o", str(asm_p), str(src)], check=True)
            subprocess.run(["gcc", str(asm_p), "-o", str(bin_p)], check=True)
        else:
            subprocess.run(["gcc", flag, "-S", str(src), "-o", str(asm_p)], check=True)
            subprocess.run(["gcc", str(asm_p), "-o", str(bin_p)], check=True)
        ins = count_ins(asm_p)
        ms, rc = run_best_ms(bin_p)
        results[label] = (ins, ms, rc)
        times[label] = ms

    expected_rc = results["gcc -O2"][2]
    for label, _, _ in configs:
        ins, ms, rc = results[label]
        if rc != expected_rc:
            row_cells.append(f"MISMATCH({rc}!={expected_rc})")
            all_ok = False
        else:
            row_cells.append(f"{ins:3d} ins / {ms:5.1f}ms")
        ratios[label].append(max(ms, 0.1) / max(times["cc98 -O3"], 0.1))

    print(f"| `{b:10s}` | " + " | ".join(f"{c:16s}" for c in row_cells) + " |")

print()
print("Geomean speedup of `cc98 -O3` relative to each baseline (>1.0x means cc98 -O3 is faster):")
for label, _, _ in configs:
    if label == "cc98 -O3":
        continue
    gm = math.exp(sum(math.log(r) for r in ratios[label]) / len(ratios[label]))
    print(f"  vs {label:8s}: {gm:.2f}x")

if not all_ok:
    sys.exit(1)
PYEOF
