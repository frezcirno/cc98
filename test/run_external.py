#!/usr/bin/env python3
"""Parallel differential runner for external C compiler test suites:
- c-testsuite (c-testsuite/c-testsuite)
- GCC C Torture Execute (via llvm-test-suite SingleSource/Regression/C/gcc-c-torture/execute)
- LLVM/Clang Regression/C (via llvm-test-suite SingleSource/Regression/C)
"""
import argparse
import collections
import concurrent.futures
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXT_DIR = ROOT / "test" / "external"
TRANSLATOR = str(ROOT / "translator")

SUITES = {
    "c-testsuite": EXT_DIR / "c-testsuite" / "tests" / "single-exec",
    "llvm-c": EXT_DIR / "llvm-test-suite" / "SingleSource" / "Regression" / "C",
    "gcc-torture": EXT_DIR / "llvm-test-suite" / "SingleSource" / "Regression" / "C" / "gcc-c-torture" / "execute",
}


def discover_files(suite_names):
    files = []
    for name in suite_names:
        base = SUITES[name]
        if not base.exists():
            continue
        if name == "llvm-c":
            paths = sorted(base.glob("*.c"))
        else:
            paths = sorted(base.rglob("*.c"))
        for p in paths:
            rel = f"{name}/{p.relative_to(base)}"
            files.append((rel, p))
    return files


def run_cmd(cmd, timeout=5, cwd=None):
    try:
        return subprocess.run(cmd, capture_output=True, timeout=timeout, cwd=cwd)
    except subprocess.TimeoutExpired:
        return None


def test_one(item, opt_levels):
    rel, path = item
    with tempfile.TemporaryDirectory(prefix="cc98_ext_") as tmp:
        # 1. Oracle: gcc -O0
        ref_bin = os.path.join(tmp, "ref")
        r_gcc = run_cmd(["gcc", "-O0", "-w", str(path), "-o", ref_bin, "-lm"], timeout=5)
        if r_gcc is None or r_gcc.returncode != 0:
            return (rel, "GCC_SKIP", "gcc compile failed")
        r_ref = run_cmd([ref_bin], timeout=3, cwd=tmp)
        if r_ref is None:
            return (rel, "GCC_SKIP", "gcc timeout")
        ref_rc = r_ref.returncode
        ref_out = r_ref.stdout

        # 2. Run cc98 across opt_levels
        o0_passed = False
        for opt in opt_levels:
            asm_path = os.path.join(tmp, f"out_{opt}.s")
            bin_path = os.path.join(tmp, f"out_{opt}")

            # Try with --preprocess (isolated to cc98's built-in sysroot) when source uses '#'
            src_text = path.read_bytes()
            cmd = [TRANSLATOR, f"-{opt}"]
            if b"#" in src_text:
                cmd += ["--preprocess", "--nostdinc", "-I", str(ROOT / "include")]
            cmd += ["-o", asm_path, str(path)]

            r_cc = run_cmd(cmd, timeout=5)
            if r_cc is None:
                return (rel, "CRASH", f"[{opt}] translator timeout")
            if r_cc.returncode < 0 or r_cc.returncode >= 128:
                return (rel, "CRASH", f"[{opt}] translator signal {r_cc.returncode}")
            if r_cc.returncode != 0:
                if opt == opt_levels[0]:
                    return (rel, "UNSUPPORTED", f"[{opt}] {r_cc.stderr.decode('utf-8', 'replace').strip()[:120]}")
                return (rel, "OPT_CRASH", f"[{opt}] failed after O0 passed")

            r_link = run_cmd(["gcc", "-no-pie", asm_path, "-o", bin_path, "-lm"], timeout=5)
            if r_link is None or r_link.returncode != 0:
                err = r_link.stderr.decode("utf-8", "replace").strip()[:120] if r_link else "timeout"
                return (rel, "LINK_FAIL", f"[{opt}] {err}")

            r_run = run_cmd([bin_path], timeout=3, cwd=tmp)
            if r_run is None:
                return (rel, "OPT_MISMATCH" if o0_passed else "MISCOMPILE", f"[{opt}] runtime timeout")
            if r_run.returncode != ref_rc or r_run.stdout != ref_out:
                kind = "OPT_MISMATCH" if o0_passed else "MISCOMPILE"
                return (rel, kind, f"[{opt}] rc={r_run.returncode} (ref={ref_rc})")

            if opt == opt_levels[0]:
                o0_passed = True

        return (rel, "PASS", "")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", choices=["all", "c-testsuite", "llvm-c", "gcc-torture"], default="all")
    ap.add_argument("--opts", default="O0,O2,O3", help="Comma-separated opt levels")
    ap.add_argument("--manifest", help="Only run tests listed in manifest file; fail if any regress")
    ap.add_argument("--update-manifest", help="Write all PASS tests to this manifest file")
    ap.add_argument("--show", default="CRASH,MISCOMPILE,OPT_MISMATCH,LINK_FAIL",
                    help="Comma-separated statuses to print details for")
    ap.add_argument("--limit", type=int, default=0, help="Limit number of tests (0=all)")
    ap.add_argument("-j", "--jobs", type=int, default=min(16, (os.cpu_count() or 4) * 2))
    args = ap.parse_args()

    opt_levels = [o.strip() for o in args.opts.split(",") if o.strip()]
    show_set = set(s.strip() for s in args.show.split(",") if s.strip())

    if not EXT_DIR.exists():
        print("External test suites not found. Run: bash test/fetch_external.sh", file=sys.stderr)
        sys.exit(2)

    if args.manifest:
        with open(args.manifest) as f:
            wanted = [line.strip() for line in f if line.strip() and not line.startswith("#")]
        items = []
        for rel in wanted:
            suite_name, sub = rel.split("/", 1)
            p = SUITES[suite_name] / sub
            if not p.exists():
                print(f"[MISSING] {rel}", file=sys.stderr)
                sys.exit(1)
            items.append((rel, p))
    else:
        suite_names = ["c-testsuite", "llvm-c", "gcc-torture"] if args.suite == "all" else [args.suite]
        items = discover_files(suite_names)
        if args.limit > 0:
            items = items[:args.limit]

    counts = collections.Counter()
    by_suite = collections.defaultdict(collections.Counter)
    details = collections.defaultdict(list)
    passed_list = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [ex.submit(test_one, item, opt_levels) for item in items]
        for fut in concurrent.futures.as_completed(futs):
            rel, status, msg = fut.result()
            suite_name = rel.split("/", 1)[0]
            counts[status] += 1
            by_suite[suite_name][status] += 1
            if status == "PASS":
                passed_list.append(rel)
            if status in show_set:
                details[status].append((rel, msg))

    passed_list.sort()
    print(f"=== External Suite Results (opts={','.join(opt_levels)}, total={len(items)}) ===")
    for s in sorted(by_suite.keys()):
        c = by_suite[s]
        tot = sum(c.values())
        print(f"  {s:12s}: PASS={c['PASS']:4d} | UNSUPPORTED={c['UNSUPPORTED']:4d} | "
              f"MISCOMPILE={c['MISCOMPILE']:3d} | OPT_MISMATCH={c['OPT_MISMATCH']:3d} | "
              f"CRASH={c['CRASH']:3d} | LINK_FAIL={c['LINK_FAIL']:3d} | GCC_SKIP={c['GCC_SKIP']:3d} (total={tot})")
    print(f"  {'TOTAL':12s}: PASS={counts['PASS']:4d} | UNSUPPORTED={counts['UNSUPPORTED']:4d} | "
          f"MISCOMPILE={counts['MISCOMPILE']:3d} | OPT_MISMATCH={counts['OPT_MISMATCH']:3d} | "
          f"CRASH={counts['CRASH']:3d} | LINK_FAIL={counts['LINK_FAIL']:3d} | GCC_SKIP={counts['GCC_SKIP']:3d}")

    for st in ["CRASH", "OPT_MISMATCH", "MISCOMPILE", "LINK_FAIL"]:
        if st in show_set and details[st]:
            print(f"\n--- {st} ({len(details[st])}, showing up to 25) ---")
            for rel, msg in sorted(details[st])[:25]:
                print(f"  {rel}: {msg}")

    if args.update_manifest:
        with open(args.update_manifest, "w") as f:
            f.write("# Passing baseline of external C compiler test suites (c-testsuite, llvm-c, gcc-torture)\n")
            for rel in passed_list:
                f.write(rel + "\n")
        print(f"\nUpdated manifest {args.update_manifest} with {len(passed_list)} passing tests.")

    if args.manifest:
        regressed = len(items) - counts["PASS"]
        if regressed > 0:
            print(f"\nREGRESSION: {regressed} manifest tests failed!", file=sys.stderr)
            sys.exit(1)
        print(f"\nManifest check PASSED: {counts['PASS']}/{len(items)} external tests OK.")


if __name__ == "__main__":
    main()
