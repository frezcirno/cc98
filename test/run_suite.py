#!/usr/bin/env python3
"""Industry-grade differential test runner for cc98.

Compares cc98 (-O0, -O1, -O2, -O3) against gcc as the ground-truth oracle on
exit code and stdout, runs negative diagnostic tests, validates CLI/IR/CFG/JSON
outputs, and executes RV64 binaries under qemu-riscv64 when available.
"""

import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TRANSLATOR = ROOT / "translator"
SUITE_DIR = ROOT / "test" / "suite"
NEG_DIR = ROOT / "test" / "negative"
HAS_RV64 = bool(shutil.which("riscv64-linux-gnu-gcc") and shutil.which("qemu-riscv64"))
HAS_DOT = bool(shutil.which("dot"))


def run_cmd(cmd, timeout=5):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def run_differential_file(src: Path, opt_levels):
    results = []
    rel = str(src.relative_to(ROOT))
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        # 1. Ground-truth oracle: gcc -O0
        oracle_bin = td / "oracle"
        g = run_cmd(["gcc", "-O0", "-x", "c", str(src), "-o", str(oracle_bin)])
        if g.returncode != 0:
            return [(False, f"{rel} [oracle gcc failed]: {g.stderr.strip()}")]
        o_run = run_cmd([str(oracle_bin)])
        exp_rc, exp_out = o_run.returncode, o_run.stdout

        # 2. Test cc98 x86-64 at every optimization level
        for opt in opt_levels:
            asm_p = td / f"cc98_{opt}.s"
            bin_p = td / f"cc98_{opt}"
            c = run_cmd([str(TRANSLATOR), opt, "-o", str(asm_p), str(src)])
            if c.returncode != 0:
                results.append((False, f"{rel}[{opt}]: cc98 failed ({c.returncode}): {c.stderr.strip()}"))
                continue
            lk = run_cmd(["gcc", str(asm_p), "-o", str(bin_p)])
            if lk.returncode != 0:
                results.append((False, f"{rel}[{opt}]: gcc link failed: {lk.stderr.strip()}"))
                continue
            r = run_cmd([str(bin_p)])
            if r.returncode != exp_rc or r.stdout != exp_out:
                results.append((
                    False,
                    f"{rel}[{opt}]: mismatch vs gcc (rc {r.returncode}!={exp_rc}, out {r.stdout!r}!={exp_out!r})",
                ))
            else:
                results.append((True, f"{rel}[{opt}] (exit={r.returncode})"))

        # 3. Optional RV64 QEMU execution
        if HAS_RV64:
            for opt in ("-O2", "-O3"):
                asm_p = td / f"rv64_{opt}.s"
                bin_p = td / f"rv64_{opt}"
                c = run_cmd([str(TRANSLATOR), opt, "--target=rv64", "-o", str(asm_p), str(src)])
                if c.returncode != 0:
                    results.append((False, f"{rel}[rv64 {opt}]: cc98 failed"))
                    continue
                lk = run_cmd(["riscv64-linux-gnu-gcc", "-static", str(asm_p), "-o", str(bin_p)])
                if lk.returncode != 0:
                    results.append((False, f"{rel}[rv64 {opt}]: rv64 link failed: {lk.stderr.strip()}"))
                    continue
                r = run_cmd(["qemu-riscv64", str(bin_p)])
                if r.returncode != exp_rc or r.stdout != exp_out:
                    results.append((False, f"{rel}[rv64 {opt}]: mismatch vs gcc"))
                else:
                    results.append((True, f"{rel}[rv64 {opt}] (exit={r.returncode})"))

    return results


def run_negative_file(src: Path):
    rel = str(src.relative_to(ROOT))
    p = run_cmd([str(TRANSLATOR), "-O2", str(src)])
    # Must fail cleanly (non-zero, NOT killed by a signal like SIGSEGV=-11 / SIGABRT=-6)
    if p.returncode > 0:
        return (True, f"negative:{rel} (clean error exit={p.returncode})")
    return (False, f"negative:{rel}: expected clean error >0, got rc={p.returncode}")


def run_tooling_checks():
    checks = []
    d1 = ROOT / "test" / "inputs" / "D-1.cmm"
    c1 = ROOT / "test" / "inputs" / "C-1.cmm"

    # Inspect mem2reg output before the subsequent simplifier removes dead code.
    pruned = SUITE_DIR / "06_opt_stress/pruned_ssa.c"
    phi = subprocess.run([str(TRANSLATOR), "-O1", "--emit-ir", str(pruned)], timeout=5,
                         capture_output=True, text=True,
                         env={**os.environ, "CC98_DISABLE_PASSES": "const-fold-dce"})
    dead = phi.stdout.partition("@dead(")[2].partition("}")[0]
    needed = phi.stdout.partition("@needed(")[2].partition("}")[0]
    checks.append((phi.returncode == 0 and bool(dead) and " = phi " not in dead
                   and " = phi " in needed, "mem2reg: prune dead merges and retain live ones"))

    fp = run_cmd([str(TRANSLATOR), "-O3", "--emit-json", str(SUITE_DIR / "06_opt_stress/fp_registers.c")])
    trace = json.loads(fp.stdout) if fp.returncode == 0 else {}
    xmm = any(iv["reg"].startswith("%xmm") for fn in trace.get("regalloc", [])
              if fn["name"] == "transform" for iv in fn["intervals"])
    checks.append((xmm, "regalloc: assign binary32 arithmetic to XMM registers"))

    # --emit-ir & --emit-cfg
    ir_p = run_cmd([str(TRANSLATOR), "-O2", "--emit-ir", str(d1)])
    ok_ir = ir_p.returncode == 0 and "ret 76" in ir_p.stdout
    checks.append((ok_ir, "cli: --emit-ir -O2 constant folds D-1.cmm"))

    cfg_p = run_cmd([str(TRANSLATOR), "-O0", "--emit-cfg", str(d1)])
    ok_cfg = cfg_p.returncode == 0 and "digraph cc98_cfg" in cfg_p.stdout
    if ok_cfg and HAS_DOT:
        dot_p = subprocess.run(["dot", "-Tsvg"], input=cfg_p.stdout, capture_output=True, text=True, timeout=5)
        ok_cfg = dot_p.returncode == 0 and "<svg" in dot_p.stdout
    checks.append((ok_cfg, "cli: --emit-cfg valid Graphviz DOT" + (" (+ dot -Tsvg)" if HAS_DOT else "")))

    # --emit-json schema for x86_64 and rv64
    for tgt in ("x86_64", "rv64"):
        jp = run_cmd([str(TRANSLATOR), "-O3", f"--target={tgt}", "--emit-json", str(c1)])
        ok_j = False
        if jp.returncode == 0:
            try:
                d = json.loads(jp.stdout)
                ok_j = (
                    d["target"] == tgt
                    and d["optLevel"] == 3
                    and len(d["passes"]) >= 5
                    and len(d["cfg"]) >= 1
                    and len(d["regalloc"]) >= 1
                    and len(d["asm"]) > 20
                )
            except Exception:
                ok_j = False
        checks.append((ok_j, f"cli: --emit-json schema ({tgt} -O3)"))

    # --preprocess (built-in C99 preprocessor) & drop-in cc98 multi-file driver
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        pp_src = td / "pp.c"
        pp_src.write_text("#define BASE 14\n#define TRIPLE(x) ((x) * 3)\nint main(){ return TRIPLE(BASE); }\n")
        asm_p, bin_p = td / "pp.s", td / "pp"
        c = run_cmd([str(TRANSLATOR), "-O2", "--preprocess", "-o", str(asm_p), str(pp_src)])
        ok_pp = False
        if c.returncode == 0 and run_cmd(["gcc", str(asm_p), "-o", str(bin_p)]).returncode == 0:
            ok_pp = run_cmd([str(bin_p)]).returncode == 42
        checks.append((ok_pp, "cli: --preprocess #define macros"))

        # SROA check: local struct fields promoted to SSA vregs with 0 allocas/loads/stores
        sroa_src = SUITE_DIR / "06_opt_stress/sroa_and_unroll.c"
        sroa_ir = run_cmd([str(TRANSLATOR), "-O2", "--emit-ir", str(sroa_src)])
        body = sroa_ir.stdout.partition("@compute_sroa_unroll(")[2].partition("}")[0]
        ok_sroa = (sroa_ir.returncode == 0 and bool(body)
                   and "alloca" not in body and "load " not in body and "store " not in body)
        checks.append((ok_sroa, "sroa: promote local struct fields to SSA registers"))

        # RV64 LP64D hardware FP struct ABI check ({float, float} -> fa0/fa1; {float, int} -> fa0/a0)
        rv_src = td / "rv_fp_abi.c"
        rv_src.write_text(
            "struct FF { float a; float b; };\n"
            "struct FI { float a; int b; };\n"
            "float take_ff(struct FF s) { return s.a + s.b; }\n"
            "int take_fi(struct FI s) { return (int)s.a + s.b; }\n"
        )
        rv_asm = run_cmd([str(TRANSLATOR), "-O2", "--target=rv64", str(rv_src)])
        ff_asm = rv_asm.stdout.partition("take_ff:")[2].partition("take_fi:")[0]
        fi_asm = rv_asm.stdout.partition("take_fi:")[2]
        ok_rv_abi = (rv_asm.returncode == 0 and "fa0" in ff_asm and "fa1" in ff_asm
                     and "fa0" in fi_asm and "a0" in fi_asm)
        checks.append((ok_rv_abi, "rv64: LP64D hardware FP aggregate calling convention"))

        # Drop-in cc98 driver (-E, -c -> .o, multi-file link, built-in sysroot & macro pasting/variadics)
        cc98_bin = ROOT / "cc98"
        hdr = td / "calc.h"
        hdr.write_text(
            "#pragma once\n"
            "#include <stdint.h>\n"
            "#define CAT(a, b) a ## b\n"
            "#define STR(x) #x\n"
            "#define LOG_ADD(base, ...) (base + add_pair(__VA_ARGS__))\n"
            "int32_t add_pair(int32_t x, int32_t y);\n"
        )
        lib_c = td / "lib.c"
        lib_c.write_text(
            '#include "calc.h"\n'
            "int32_t CAT(add_, pair)(int32_t x, int32_t y) { return x + y; }\n"
        )
        main_c = td / "main.c"
        main_c.write_text(
            '#include "calc.h"\n'
            "#include <string.h>\n"
            "#if defined(__cc98__) && (__STDC_VERSION__ >= 199901L) && (-1 < 0)\n"
            "int main(void) {\n"
            "  int s = (int)strlen(STR(hello));\n"
            "  return LOG_ADD(s, 17, 20);\n"
            "}\n"
            "#else\n"
            "#error preprocessor check failed\n"
            "#endif\n"
        )
        lib_o, main_o, app_bin = td / "lib.o", td / "main.o", td / "app"
        c1_r = run_cmd([str(cc98_bin), "-O2", "-Wall", "-std=c99", "-c", str(lib_c), "-o", str(lib_o)])
        c2_r = run_cmd([str(cc98_bin), "-O2", "-c", str(main_c), "-o", str(main_o)])
        lk_r = run_cmd([str(cc98_bin), str(lib_o), str(main_o), "-o", str(app_bin)])
        ok_drv = (c1_r.returncode == 0 and c2_r.returncode == 0 and lk_r.returncode == 0
                  and run_cmd([str(app_bin)]).returncode == 42)
        checks.append((ok_drv, "driver: standalone cc98 -c/-o multi-file build with built-in C99 CPP"))

    return checks


def main():
    opt_levels = ("-O0", "-O1", "-O2", "-O3")
    suite_files = sorted(SUITE_DIR.rglob("*.c"))
    suite_files.append(ROOT / "test" / "inputs" / "D-1.cmm")
    neg_files = sorted(NEG_DIR.glob("*.c"))

    all_results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        futs = [ex.submit(run_differential_file, f, opt_levels) for f in suite_files]
        for fut in futs:
            all_results.extend(fut.result())

    for nf in neg_files:
        all_results.append(run_negative_file(nf))

    all_results.extend(run_tooling_checks())

    passed = sum(1 for ok, _ in all_results if ok)
    failed = sum(1 for ok, _ in all_results if not ok)

    for ok, msg in all_results:
        if not ok or os.environ.get("VERBOSE") == "1":
            print(f"[{'PASS' if ok else 'FAIL'}] {msg}")

    print(f"Differential Suite ({len(suite_files)} files x {len(opt_levels)} opt levels"
          f"{' + RV64 QEMU' if HAS_RV64 else ''}, {len(neg_files)} negative, tooling): "
          f"Passed={passed}, Failed={failed}")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
