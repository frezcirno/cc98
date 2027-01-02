#!/usr/bin/env python3
"""RSI (Recursive Self-Improvement) Evaluation & Safety Gate Harness for cc98.

Verifies:
  1. 3-stage deterministic self-hosting fixed point (SHA-256 Stage 3 == Stage 4)
  2. Differential & ABI correctness gate (zero regression allowed)
  3. Exact multi-objective fitness of the self-compiled Stage 3 compiler:
     - ELF .text code size (bytes) & total native .o size (bytes)
     - Static emitted x86-64 instruction count across all 14 src/*.c files
     - Exact hardware retired instructions:u & cycles:u (via `perf stat`) when
       Stage 3 single-process self-compiles all 16k+ LOC of src/*.c (`-O2 -c --native-obj`)
     - Best-of-5 single-process self-compile wall-clock latency (ms)
"""

import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HISTORY_PATH = ROOT / "rsi" / "history.json"


def run(cmd, cwd=None, check=True, timeout=120):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=check, timeout=timeout)


def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def elf_text_bytes(bin_path: Path) -> int:
    r = run(["size", str(bin_path)])
    lines = [ln.strip() for ln in r.stdout.strip().splitlines() if ln.strip()]
    return int(lines[-1].split()[0])


def count_static_insns(cc_bin: Path, srcs, opt="-O2", is_gcc=False) -> int:
    total = 0
    for s in srcs:
        if is_gcc:
            cmd = [str(cc_bin), "-D_POSIX_C_SOURCE=200809L", "-std=c99", opt, "-S", str(s), "-o", "-"]
        else:
            cmd = [str(cc_bin), "-I", str(ROOT / "include"), opt, "-S", str(s), "-o", "-"]
        r = run(cmd)
        for ln in r.stdout.splitlines():
            st = ln.lstrip()
            if st and not st.startswith((".", "#")) and ":" not in st.split()[0]:
                total += 1
    return total


def measure_self_compile(cc_bin: Path, srcs, opt="-O2"):
    with tempfile.TemporaryDirectory(prefix="cc98_rsi_perf_") as td:
        cmd = [str(cc_bin), "-I", str(ROOT / "include"), opt, "-c", "--native-obj", *[str(s) for s in srcs]]
        # Warmup + best-of-5 wall clock
        best_ms = 1e9
        for _ in range(5):
            t0 = time.perf_counter()
            run(cmd, cwd=td)
            dt = (time.perf_counter() - t0) * 1000.0
            if dt < best_ms:
                best_ms = dt

        dyn_insns = 0
        dyn_cycles = 0
        if shutil.which("perf"):
            p = run(["perf", "stat", "-x,", "-e", "instructions:u,cycles:u", "--", *cmd], cwd=td, check=False)
            if p.returncode == 0:
                for ln in p.stderr.splitlines():
                    parts = ln.split(",")
                    if len(parts) >= 3 and parts[0].strip().isdigit():
                        val = int(parts[0].strip())
                        ev = parts[2].strip()
                        if "instructions" in ev:
                            dyn_insns = val
                        elif "cycles" in ev:
                            dyn_cycles = val
    return dyn_insns, dyn_cycles, round(best_ms, 2)


def bootstrap_and_verify(boot_opt="-O2"):
    srcs = sorted((ROOT / "src").glob("*.c"))
    with tempfile.TemporaryDirectory(prefix="cc98_rsi_boot_") as td:
        td = Path(td)
        s1 = td / "cc98_s1"
        s2 = td / "cc98_s2"
        s3 = td / "cc98_s3"
        s4 = td / "cc98_s4"
        o3_dir = td / "obj3"
        o4_dir = td / "obj4"
        o3_dir.mkdir()
        o4_dir.mkdir()

        # Stage 1: host gcc -O2 reference binary (also serves as gcc reference!)
        run(["gcc", "-D_POSIX_C_SOURCE=200809L", "-std=c99", "-O2", "-Wall", "-Wextra",
             "-Wno-unused-parameter", *[str(s) for s in srcs], "-o", str(s1)])
        gcc_text = elf_text_bytes(s1)
        gcc_dyn_insns, gcc_cycles, gcc_ms = measure_self_compile(s1, srcs, boot_opt)

        inc_arg = ["-I", str(ROOT / "include")]

        # Stage 1 -> Stage 2
        run([str(s1), *inc_arg, boot_opt, *[str(s) for s in srcs], "-o", str(s2)])

        # Stage 2 -> Stage 3 (native ELF64 .o)
        o3_files = []
        for s in srcs:
            o = o3_dir / (s.stem + ".o")
            run([str(s2), *inc_arg, boot_opt, "-c", "--native-obj", str(s), "-o", str(o)])
            o3_files.append(o)
        run([str(s2), *[str(o) for o in o3_files], "-o", str(s3)])

        # Stage 3 -> Stage 4 (fixed-point verification)
        o4_files = []
        for s in srcs:
            o = o4_dir / (s.stem + ".o")
            run([str(s3), *inc_arg, boot_opt, "-c", "--native-obj", str(s), "-o", str(o)])
            o4_files.append(o)
        run([str(s3), *[str(o) for o in o4_files], "-o", str(s4)])

        for a, b in zip(o3_files, o4_files):
            if a.read_bytes() != b.read_bytes():
                raise RuntimeError(f"Fixed-point mismatch on object {a.name}!")
        h3 = sha256_file(s3)
        h4 = sha256_file(s4)
        if h3 != h4:
            raise RuntimeError(f"Fixed-point SHA-256 mismatch: {h3} != {h4}")

        obj_bytes = sum(o.stat().st_size for o in o3_files)
        text_b = elf_text_bytes(s3)
        static_ins = count_static_insns(s3, srcs, boot_opt, is_gcc=False)
        dyn_ins, dyn_cyc, wall_ms = measure_self_compile(s3, srcs, boot_opt)

        # Install verified Stage 3 binary so downstream test suites test Stage 3!
        shutil.copy2(s3, ROOT / "cc98")
        shutil.copy2(s3, ROOT / "translator")

        return {
            "boot_opt": boot_opt,
            "sha256": h3,
            "src_loc": sum(len(s.read_text().splitlines()) for s in list(srcs) + [ROOT / "src" / "cc98.h"]),
            "text_bytes": text_b,
            "obj_bytes": obj_bytes,
            "static_insns": static_ins,
            "self_dyn_insns": dyn_ins,
            "self_cycles": dyn_cyc,
            "self_wall_ms": wall_ms,
            "gcc_ref_text_bytes": gcc_text,
            "gcc_ref_dyn_insns": gcc_dyn_insns,
            "gcc_ref_cycles": gcc_cycles,
            "gcc_ref_wall_ms": gcc_ms,
        }


def run_safety_gates(full=False):
    run(["python3", "test/run_suite.py"], cwd=ROOT)
    run(["python3", "test/run_abi.py"], cwd=ROOT)
    if full:
        run(["bash", "test/run_tests.sh"], cwd=ROOT)
        run(["python3", "test/fuzz.py", "--count", "40"], cwd=ROOT)
        run(["python3", "test/run_realworld.py"], cwd=ROOT)
        run(["bash", "test/run_lua.sh"], cwd=ROOT)
        if (ROOT / "test" / "external").exists():
            run(["python3", "test/run_external.py", "--manifest", "test/external_passing.txt"],
                cwd=ROOT, timeout=180)


def print_table(history):
    if not history:
        return
    g0 = history[0]
    print("\n| Generation | `.text` (KB) | Static Insns | Dynamic Insns (`perf :u`) | Self-Compile (ms) | vs `gcc -O2` Insns | Description |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: | :--- |")
    for h in history:
        tk = h["text_bytes"] / 1024.0
        dt_pct = (h["text_bytes"] - g0["text_bytes"]) * 100.0 / g0["text_bytes"]
        di_pct = (h["self_dyn_insns"] - g0["self_dyn_insns"]) * 100.0 / g0["self_dyn_insns"] if g0["self_dyn_insns"] else 0.0
        vs_gcc = h["self_dyn_insns"] / h["gcc_ref_dyn_insns"] if h["gcc_ref_dyn_insns"] else 0.0
        t_delta = f" ({dt_pct:+.1f}%)" if h is not g0 else ""
        i_delta = f" ({di_pct:+.1f}%)" if h is not g0 else ""
        print(
            f"| **{h['gen']}** | {tk:6.1f} KB{t_delta} | {h['static_insns']:,} | "
            f"{h['self_dyn_insns']:,}{i_delta} | {h['self_wall_ms']:6.1f} ms | "
            f"{vs_gcc:.2f}x | {h.get('desc', '')} |"
        )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--opt", default="-O2", help="Bootstrap optimization level (default: -O2)")
    ap.add_argument("--full", action="store_true", help="Run full external + realworld + fuzz gates")
    ap.add_argument("--skip-tests", action="store_true", help="Only run 3-stage fixed point + perf")
    ap.add_argument("--record", help="Generation label to record in rsi/history.json (e.g. Gen-0)")
    ap.add_argument("--desc", default="", help="Short description of this RSI generation")
    ap.add_argument("--json", action="store_true", help="Print raw JSON metrics")
    args = ap.parse_args()

    metrics = bootstrap_and_verify(args.opt)
    if not args.skip_tests:
        run_safety_gates(full=args.full)

    if args.json:
        print(json.dumps(metrics))
        return

    history = []
    if HISTORY_PATH.exists():
        history = json.loads(HISTORY_PATH.read_text())

    if args.record:
        entry = {"gen": args.record, "desc": args.desc, **metrics}
        history = [h for h in history if h.get("gen") != args.record]
        history.append(entry)
        HISTORY_PATH.parent.mkdir(parents=True, exist_ok=True)
        HISTORY_PATH.write_text(json.dumps(history, indent=2) + "\n")
    else:
        entry = {"gen": "(candidate)", "desc": args.desc or "unrecorded candidate", **metrics}
        history = [*history, entry]

    print_table(history)


if __name__ == "__main__":
    main()
