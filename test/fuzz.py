#!/usr/bin/env python3
"""Csmith-lite deterministic differential fuzzer for cc98 vs gcc.

Generates random UB-free C99 programs (arithmetic, bitwise, shifts, safe div/mod,
if/else, bounded loops, local arrays, pointers, helper functions) and verifies
cc98 (-O0, -O2, -O3) matches gcc -O0 on exit code.
"""

import argparse
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TRANSLATOR = ROOT / "translator"


class CGenerator:
    def __init__(self, rng: random.Random):
        self.rng = rng

    def gen_expr(self, vars_list, depth=0):
        if depth >= 3 or (depth >= 1 and self.rng.random() < 0.4):
            if vars_list and self.rng.random() < 0.7:
                return self.rng.choice(vars_list)
            return str(self.rng.randint(-20, 40))

        kind = self.rng.choice(["bin", "bin", "cmp", "unary", "ternary"])
        if kind == "unary":
            op = self.rng.choice(["-", "!", "~"])
            return f"({op}({self.gen_expr(vars_list, depth + 1)}))"
        if kind == "ternary":
            c = self.gen_expr(vars_list, depth + 1)
            t = self.gen_expr(vars_list, depth + 1)
            e = self.gen_expr(vars_list, depth + 1)
            return f"(({c}) ? ({t}) : ({e}))"
        if kind == "cmp":
            op = self.rng.choice(["<", "<=", ">", ">=", "==", "!=", "&&", "||"])
            l = self.gen_expr(vars_list, depth + 1)
            r = self.gen_expr(vars_list, depth + 1)
            return f"(({l}) {op} ({r}))"

        op = self.rng.choice(["+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>"])
        l = self.gen_expr(vars_list, depth + 1)
        r = self.gen_expr(vars_list, depth + 1)
        if op in ("/", "%"):
            # Guard against div-by-zero and INT_MIN / -1 UB
            return f"(((({l}) & 1023)) {op} (((({r}) & 15) == 0) ? 1 : (({r}) & 15)))"
        if op in ("<<", ">>"):
            return f"(((({l}) & 1023)) {op} ((({r}) & 3)))"
        if op == "*":
            return f"(((({l}) & 255)) * ((({r}) & 255)))"
        return f"((({l}) & 4095) {op} (({r}) & 4095))"

    def gen_program(self):
        lines = []
        # 1. Pure/impure helper function
        lines.append("int helper(int a, int b, int c) {")
        lines.append(f"  int r = {self.gen_expr(['a', 'b', 'c'], 0)};")
        lines.append(f"  if ({self.gen_expr(['a', 'b', 'c', 'r'], 1)}) {{")
        lines.append(f"    r = r + {self.gen_expr(['a', 'b', 'c'], 1)};")
        lines.append("  } else {")
        lines.append(f"    r = r - {self.gen_expr(['a', 'b', 'c'], 1)};")
        lines.append("  }")
        lines.append("  return r & 4095;")
        lines.append("}")
        lines.append("")

        lines.append("int main() {")
        n_vars = self.rng.randint(3, 6)
        vnames = [f"v{i}" for i in range(n_vars)]
        for v in vnames:
            lines.append(f"  int {v} = {self.rng.randint(-15, 30)};")
        lines.append("  int arr[4];")
        for i in range(4):
            lines.append(f"  arr[{i}] = {self.rng.randint(1, 20)};")

        # Random statements
        for _ in range(self.rng.randint(4, 7)):
            stmt_kind = self.rng.choice(["assign", "if", "for", "call", "ptr"])
            dst = self.rng.choice(vnames)
            if stmt_kind == "assign":
                lines.append(f"  {dst} = ({self.gen_expr(vnames, 0)}) & 4095;")
            elif stmt_kind == "call":
                a, b, c = [self.rng.choice(vnames) for _ in range(3)]
                lines.append(f"  {dst} = ({dst} + helper({a}, {b}, {c})) & 4095;")
            elif stmt_kind == "ptr":
                lines.append(f"  {{ int* p = &{dst}; *p = (*p + arr[{self.rng.randint(0,3)}]) & 4095; }}")
            elif stmt_kind == "if":
                lines.append(f"  if ({self.gen_expr(vnames, 1)}) {{")
                lines.append(f"    {dst} = ({self.gen_expr(vnames, 1)}) & 4095;")
                lines.append("  } else {")
                lines.append(f"    {dst} = ({self.gen_expr(vnames, 1)}) & 4095;")
                lines.append("  }")
            elif stmt_kind == "for":
                bound = self.rng.randint(3, 8)
                idx = f"i_{self.rng.randint(0, 9999)}"
                lines.append(f"  for (int {idx} = 0; {idx} < {bound}; {idx}++) {{")
                lines.append(f"    {dst} = ({dst} + ({self.gen_expr(vnames + [idx], 1)}) + arr[{idx} & 3]) & 4095;")
                lines.append("  }")

        ret_expr = " + ".join(vnames) + " + arr[0] + arr[3]"
        lines.append(f"  return ({ret_expr}) & 255;")
        lines.append("}")
        return "\n".join(lines) + "\n"


def test_one(seed: int):
    rng = random.Random(seed)
    code = CGenerator(rng).gen_program()
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / f"fuzz_{seed}.c"
        src.write_text(code)

        o_bin = td / "oracle"
        g = subprocess.run(["gcc", "-O0", str(src), "-o", str(o_bin)], capture_output=True, text=True)
        if g.returncode != 0:
            return (False, seed, f"gcc failed: {g.stderr}", code)
        exp = subprocess.run([str(o_bin)], capture_output=True, timeout=3).returncode

        for opt in ("-O0", "-O2", "-O3"):
            asm_p = td / f"c_{opt}.s"
            bin_p = td / f"c_{opt}"
            c = subprocess.run([str(TRANSLATOR), opt, "-o", str(asm_p), str(src)],
                               capture_output=True, text=True, timeout=5)
            if c.returncode != 0:
                return (False, seed, f"cc98 {opt} compile failed: {c.stderr}", code)
            lk = subprocess.run(["gcc", str(asm_p), "-o", str(bin_p)], capture_output=True, text=True)
            if lk.returncode != 0:
                return (False, seed, f"cc98 {opt} link failed: {lk.stderr}", code)
            got = subprocess.run([str(bin_p)], capture_output=True, timeout=3).returncode
            if got != exp:
                return (False, seed, f"cc98 {opt} mismatch: got {got}, expected {exp}", code)

    return (True, seed, "", "")


def main():
    ap = argparse.ArgumentParser(description="Csmith-lite differential fuzzer for cc98")
    ap.add_argument("--seed", type=int, default=2027)
    ap.add_argument("--count", type=int, default=30)
    args = ap.parse_args()

    seeds = [args.seed + i for i in range(args.count)]
    passed = 0
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        for ok, seed, err, code in ex.map(test_one, seeds):
            if ok:
                passed += 1
            else:
                failed += 1
                print(f"[FAIL] seed={seed}: {err}")
                if failed == 1:
                    print("--- failing program ---")
                    print(code)

    print(f"Differential Fuzzing ({args.count} random programs x 3 opt levels = {args.count * 3} runs): "
          f"Passed={passed}, Failed={failed}")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
