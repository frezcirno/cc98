#!/usr/bin/env python3
"""RSI Gen-4 Automated Hyperparameter & Pass-Schedule Auto-Tuner for cc98.

Searches over compiler optimization thresholds, register-allocator spill/priority
heuristics, and SSA pass-ordering switches (`CC98_TUNE_*`) using hardware
`perf stat -e instructions:u` + ELF `.text` size as an exact, low-noise fitness
signal on full self-compilation (`src/*.c`, 16.5k+ LOC).

For every candidate vector theta:
  1. `seed_cc` compiles `src/*.c` with `CC98_TUNE_* = theta` -> `cand_cc`
     (so `cand_cc`'s own binary code reflects policy theta).
  2. `cand_cc` runs with `CC98_TUNE_* = theta` to single-process compile all 14
     `src/*.c` files (`-O2 -c --native-obj`) under `perf stat -e instructions:u`.
  3. Composite loss:
       J(theta) = 0.85 * (dyn_insns / base_dyn_insns) + 0.15 * (text_bytes / base_text_bytes)

With `--apply`, patches the winning `CC98_DEF_*` defaults back into `src/cc98.h`.
"""

import argparse
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER_PATH = ROOT / "src" / "cc98.h"
LOG_PATH = ROOT / "rsi" / "autotune_log.json"

SEARCH_SPACE = {
    "INLINE_O2":     [16, 24, 32, 40, 48, 64],
    "INLINE_BUDGET": [4, 6, 8, 12, 16],
    "IFCONV_MAX":    [0, 2, 3, 4, 6],
    "LOOP_SHIFT":    [1, 2, 3],
    "CALL_MULT":     [1, 2, 3, 4],
    "SCORE_MODE":    [0, 1, 2, 3, 4],
    "TRE_O2":        [0, 1],
    "EARLY_SCCP":    [0, 1],
    "POST_GVN":      [0, 1],
}

DEFAULTS = {
    "INLINE_O2":     40,
    "INLINE_O3":     64,
    "INLINE_BUDGET": 8,
    "IFCONV_MAX":    3,
    "LOOP_SHIFT":    2,
    "CALL_MULT":     2,
    "SCORE_MODE":    0,
    "TRE_O2":        0,
    "EARLY_SCCP":    0,
    "POST_GVN":      0,
}


def run(cmd, cwd=None, env=None, check=True, timeout=60):
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, check=check, timeout=timeout)


def elf_text_bytes(bin_path: Path) -> int:
    r = run(["size", str(bin_path)])
    lines = [ln.strip() for ln in r.stdout.strip().splitlines() if ln.strip()]
    return int(lines[-1].split()[0])


def cfg_key(cfg: dict) -> tuple:
    return tuple((k, cfg[k]) for k in sorted(cfg.keys()))


def make_env(cfg: dict) -> dict:
    env = os.environ.copy()
    for k, v in cfg.items():
        env[f"CC98_TUNE_{k}"] = str(v)
    return env


class Evaluator:
    def __init__(self, workdir: Path):
        self.workdir = workdir
        self.srcs = sorted((ROOT / "src").glob("*.c"))
        self.inc = ["-I", str(ROOT / "include")]
        self.seed_cc = workdir / "seed_cc"
        self.cache = {}
        self.trials = []
        self.base_dyn = None
        self.base_text = None

        # Build Stage-1 (gcc) -> Stage-2 (cc98 seed) so seed_cc supports all new CC98_TUNE_* env vars
        s1 = workdir / "s1_gcc"
        run(["gcc", "-D_POSIX_C_SOURCE=200809L", "-std=c99", "-O2",
             *[str(s) for s in self.srcs], "-o", str(s1)])
        run([str(s1), *self.inc, "-O2", *[str(s) for s in self.srcs], "-o", str(self.seed_cc)])

    def evaluate(self, cfg: dict, tag: str = "") -> dict:
        key = cfg_key(cfg)
        if key in self.cache:
            return self.cache[key]

        t0 = time.perf_counter()
        env = make_env(cfg)
        cand_cc = self.workdir / "cand_cc"
        obj_dir = self.workdir / "objs"
        if obj_dir.exists():
            shutil.rmtree(obj_dir)
        obj_dir.mkdir()

        # 1. Compile cand_cc using policy cfg
        r1 = run([str(self.seed_cc), *self.inc, "-O2", *[str(s) for s in self.srcs], "-o", str(cand_cc)],
                 env=env, check=False)
        if r1.returncode != 0:
            res = {"ok": False, "loss": 1e9, "cfg": dict(cfg), "tag": tag}
            self.cache[key] = res
            return res

        text_b = elf_text_bytes(cand_cc)

        # 2. Measure exact retired user instructions of cand_cc self-compiling src/*.c under policy cfg
        self_cmd = [str(cand_cc), *self.inc, "-O2", "-c", "--native-obj", *[str(s) for s in self.srcs]]
        p = run(["perf", "stat", "-x,", "-e", "instructions:u,cycles:u", "--", *self_cmd],
                cwd=obj_dir, env=env, check=False)
        if p.returncode != 0:
            res = {"ok": False, "loss": 1e9, "cfg": dict(cfg), "tag": tag}
            self.cache[key] = res
            return res

        dyn_insns = 0
        dyn_cycles = 0
        for ln in p.stderr.splitlines():
            parts = ln.split(",")
            if len(parts) >= 3 and parts[0].strip().isdigit():
                val = int(parts[0].strip())
                ev = parts[2].strip()
                if "instructions" in ev:
                    dyn_insns = val
                elif "cycles" in ev:
                    dyn_cycles = val

        if self.base_dyn is None:
            self.base_dyn = dyn_insns
            self.base_text = text_b

        loss = 0.85 * (dyn_insns / self.base_dyn) + 0.15 * (text_b / self.base_text)
        elapsed_ms = round((time.perf_counter() - t0) * 1000.0, 1)

        res = {
            "trial": len(self.trials),
            "tag": tag,
            "ok": True,
            "loss": round(loss, 6),
            "dyn_insns": dyn_insns,
            "dyn_cycles": dyn_cycles,
            "text_bytes": text_b,
            "eval_ms": elapsed_ms,
            "cfg": dict(cfg),
        }
        self.cache[key] = res
        self.trials.append(res)

        d_ins = (dyn_insns - self.base_dyn) * 100.0 / self.base_dyn
        d_txt = (text_b - self.base_text) * 100.0 / self.base_text
        print(f"  [{res['trial']:02d}] {tag:<22} loss={loss:.5f} | "
              f"insns={dyn_insns:,} ({d_ins:+.2f}%) | "
              f".text={text_b/1024:.1f}KB ({d_txt:+.2f}%)")
        return res


def apply_to_header(best_cfg: dict):
    src = HEADER_PATH.read_text()
    for k, v in best_cfg.items():
        pat = rf"(#define\s+CC98_DEF_{k}\s+)(-?\d+)"
        src, n = re.subn(pat, rf"\g<1>{v}", src)
        if n != 1:
            raise RuntimeError(f"Failed to patch CC98_DEF_{k} in {HEADER_PATH}")
    HEADER_PATH.write_text(src)
    print(f"\nPatched winning CC98_DEF_* defaults into {HEADER_PATH}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=2, help="Coordinate-descent rounds (default: 2)")
    ap.add_argument("--mutations", type=int, default=12, help="Random multi-knob evolutionary mutations (default: 12)")
    ap.add_argument("--seed", type=int, default=98, help="Deterministic RNG seed")
    ap.add_argument("--apply", action="store_true", help="Write winning defaults back into src/cc98.h")
    args = ap.parse_args()

    rng = random.Random(args.seed)

    with tempfile.TemporaryDirectory(prefix="cc98_autotune_") as td:
        ev = Evaluator(Path(td))
        print("=== RSI Gen-4 Auto-Tuner: Evaluating Baseline Defaults ===")
        best = ev.evaluate(dict(DEFAULTS), tag="baseline")

        knob_order = [
            "TRE_O2",
            "EARLY_SCCP",
            "POST_GVN",
            "INLINE_O2",
            "INLINE_BUDGET",
            "IFCONV_MAX",
            "SCORE_MODE",
            "LOOP_SHIFT",
            "CALL_MULT",
        ]

        for r in range(1, args.rounds + 1):
            print(f"\n=== Coordinate-Descent Round {r}/{args.rounds} ===")
            improved_in_round = False
            for knob in knob_order:
                cur_val = best["cfg"][knob]
                best_for_knob = best
                for val in SEARCH_SPACE[knob]:
                    if val == cur_val:
                        continue
                    cand = dict(best["cfg"])
                    cand[knob] = val
                    res = ev.evaluate(cand, tag=f"r{r}:{knob}={val}")
                    if res["ok"] and res["loss"] < best_for_knob["loss"] - 1e-6:
                        best_for_knob = res
                if best_for_knob is not best:
                    print(f"  --> Accepted {knob}={best_for_knob['cfg'][knob]} (loss {best['loss']:.5f} -> {best_for_knob['loss']:.5f})")
                    best = best_for_knob
                    improved_in_round = True
            if not improved_in_round:
                print("  (Converged in coordinate descent)")
                break

        print(f"\n=== Multi-Knob Evolutionary Mutation Phase ({args.mutations} offspring) ===")
        for m in range(1, args.mutations + 1):
            cand = dict(best["cfg"])
            # Mutate 2 or 3 random knobs simultaneously to escape axis-aligned local minima
            k_mut = rng.sample(knob_order, k=rng.choice([2, 3]))
            desc = []
            for k in k_mut:
                choices = [v for v in SEARCH_SPACE[k] if v != cand[k]]
                cand[k] = rng.choice(choices)
                desc.append(f"{k}={cand[k]}")
            res = ev.evaluate(cand, tag=f"mut{m}:" + ",".join(desc)[:16])
            if res["ok"] and res["loss"] < best["loss"] - 1e-6:
                print(f"  --> Accepted multi-knob mutation ({', '.join(desc)}): loss {best['loss']:.5f} -> {res['loss']:.5f}")
                best = res

        base = ev.trials[0]
        summary = {
            "baseline": base,
            "best": best,
            "delta_dyn_insns": best["dyn_insns"] - base["dyn_insns"],
            "delta_dyn_insns_pct": round((best["dyn_insns"] - base["dyn_insns"]) * 100.0 / base["dyn_insns"], 3),
            "delta_text_bytes": best["text_bytes"] - base["text_bytes"],
            "delta_text_bytes_pct": round((best["text_bytes"] - base["text_bytes"]) * 100.0 / base["text_bytes"], 3),
            "total_unique_trials": len(ev.trials),
            "trials": ev.trials,
        }
        LOG_PATH.write_text(json.dumps(summary, indent=2) + "\n")

        print("\n=== Auto-Tune Summary ===")
        print(f"  Unique configurations evaluated : {len(ev.trials)}")
        print(f"  Baseline dynamic instructions   : {base['dyn_insns']:,} (.text {base['text_bytes']/1024:.1f} KB)")
        print(f"  Best dynamic instructions       : {best['dyn_insns']:,} ({summary['delta_dyn_insns_pct']:+.2f}%)")
        print(f"  Best .text size                 : {best['text_bytes']/1024:.1f} KB ({summary['delta_text_bytes_pct']:+.2f}%)")
        print(f"  Winning hyperparameters         : {json.dumps(best['cfg'])}")

        if args.apply:
            apply_to_header(best["cfg"])


if __name__ == "__main__":
    main()
