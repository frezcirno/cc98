#!/usr/bin/env python3
"""End-to-end differential test runner for real-world unmodified open-source C99 projects."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RW = ROOT / "test" / "external" / "realworld"
TR = str(ROOT / "translator")
INC = str(ROOT / "include")

REPOS = [
    ("jsmn", "https://github.com/zserge/jsmn.git"),
    ("match.c", "https://github.com/tidwall/match.c.git"),
    ("crypto-algorithms", "https://github.com/B-Con/crypto-algorithms.git"),
]

PROJECTS = [
    ("tidwall/match.c", [RW / "match.c/match.c"], [RW / "match.c"], ["MATCH_TEST"]),
    ("zserge/jsmn (simple)", [RW / "jsmn/example/simple.c"], [RW / "jsmn"], []),
    (
        "B-Con/base64",
        [RW / "crypto-algorithms/base64.c", RW / "crypto-algorithms/base64_test.c"],
        [RW / "crypto-algorithms"],
        [],
    ),
    (
        "B-Con/arcfour (RC4)",
        [RW / "crypto-algorithms/arcfour.c", RW / "crypto-algorithms/arcfour_test.c"],
        [RW / "crypto-algorithms"],
        [],
    ),
    (
        "B-Con/sha256 (SHA-256)",
        [RW / "crypto-algorithms/sha256.c", RW / "crypto-algorithms/sha256_test.c"],
        [RW / "crypto-algorithms"],
        [],
    ),
]


def ensure_repos():
    RW.mkdir(parents=True, exist_ok=True)
    for name, url in REPOS:
        dest = RW / name
        if not (dest / ".git").exists():
            subprocess.run(["git", "clone", "--depth=1", url, str(dest)], check=True)


def run_project(name, cfiles, inc_dirs, defines, opts=("O0", "O2", "O3")):
    with tempfile.TemporaryDirectory(prefix="cc98_rw_") as tmp:
        gcc_bin = os.path.join(tmp, "ref")
        gcc_cmd = (
            ["gcc", "-O0", "-w"]
            + [f"-I{d}" for d in inc_dirs]
            + [f"-D{m}" for m in defines]
            + [str(f) for f in cfiles]
            + ["-o", gcc_bin]
        )
        r_g = subprocess.run(gcc_cmd, capture_output=True, text=True)
        if r_g.returncode != 0:
            print(f"[GCC_FAIL] {name}: {r_g.stderr[:200]}")
            return False
        r_grun = subprocess.run([gcc_bin], capture_output=True, text=True, timeout=5)

        all_ok = True
        statuses = []
        for opt in opts:
            asm_files = []
            ok = True
            for idx, cf in enumerate(cfiles):
                asm = os.path.join(tmp, f"u{idx}_{opt}.s")
                cc_cmd = [TR, f"-{opt}", "--preprocess", "--nostdinc", "-I", INC]
                for d in inc_dirs:
                    cc_cmd += ["-I", str(d)]
                for m in defines:
                    cc_cmd += ["-D", m]
                cc_cmd += ["-o", asm, str(cf)]
                r_c = subprocess.run(cc_cmd, capture_output=True, text=True, timeout=10)
                if r_c.returncode != 0:
                    statuses.append(f"{opt}:COMPILE_FAIL")
                    ok = False
                    all_ok = False
                    break
                asm_files.append(asm)
            if not ok:
                continue
            cc_bin = os.path.join(tmp, f"cc98_{opt}")
            r_l = subprocess.run(["gcc", "-no-pie"] + asm_files + ["-o", cc_bin], capture_output=True, text=True)
            if r_l.returncode != 0:
                statuses.append(f"{opt}:LINK_FAIL")
                all_ok = False
                continue
            r_crun = subprocess.run([cc_bin], capture_output=True, text=True, timeout=5)
            if r_crun.returncode == r_grun.returncode and r_crun.stdout == r_grun.stdout:
                statuses.append(f"{opt}:PASS")
            else:
                statuses.append(f"{opt}:MISMATCH")
                all_ok = False
        print(f"  {name:24s} -> {' | '.join(statuses)}")
        return all_ok


def main():
    ensure_repos()
    print("=== Real-World Open-Source C99 Projects (unmodified, vs gcc -O0 oracle) ===")
    passed = 0
    for name, cfiles, inc_dirs, defines in PROJECTS:
        if run_project(name, cfiles, inc_dirs, defines):
            passed += 1
    print(f"Real-World C99 Projects: Passed={passed}/{len(PROJECTS)}")
    if passed != len(PROJECTS):
        sys.exit(1)


if __name__ == "__main__":
    main()
