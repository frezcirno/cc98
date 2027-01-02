# Recursive Self-Improvement (`rsi/`)

`cc98` is a fully self-hosting pure-C99 compiler with its own built-in x86-64 machine-code encoder and ELF64 object writer (`--native-obj`). When `cc98` improves its IR lowering, SSA optimizations, register allocator, or machine-code encoder, the newly compiled **Stage 3** compiler immediately inherits those improvements in its own executable binary.

## Architecture of the Closed-Loop RSI Harness

1. **[eval.py](eval.py) — Fixed-Point, Safety & Hardware-Counter Fitness Gate**
   - Performs a clean 3-stage bootstrap (`gcc` Stage 1 → `cc98` Stage 2 → `cc98` Stage 3 → `cc98` Stage 4) and enforces **bit-for-bit identity** across all 14 native ELF64 `.o` files and the linked `Stage 3 == Stage 4` SHA-256 hash.
   - Runs zero-regression correctness gates (`test/run_suite.py`, `test/run_abi.py`, and with `--full`: `test/run_tests.sh`, Csmith-lite fuzzing, real-world C99 projects, Lua 5.4.7, and **1,133** external GCC/LLVM/c-testsuite tests).
   - Measures noise-free hardware retired user-space instructions (`perf stat -e instructions:u,cycles:u`), ELF `.text` byte size, static emitted x86-64 instructions, and single-process self-compilation latency (`./cc98 -I include -O2 -c --native-obj src/*.c`), recording lineage history in [history.json](history.json).

2. **[autotune.py](autotune.py) — Evolutionary Hyperparameter & Pass-Schedule Search**
   - Tunes `TuneConfig` (`CC98_TUNE_*` / `CC98_DEF_*` in `src/cc98.h`) via coordinate descent followed by multi-knob evolutionary mutations, evaluating each candidate $\theta$ at its **true self-compiled operating point** (compiling `cand_cc` under policy $\theta$, then measuring `cand_cc` self-compiling `src/*.c` under policy $\theta$).
   - Minimizes composite loss $J(\theta) = 0.85 \cdot \frac{I(\theta)}{I(\theta_0)} + 0.15 \cdot \frac{S(\theta)}{S(\theta_0)}$, logging all trials in [autotune_log.json](autotune_log.json) and patching winning defaults back into `src/cc98.h` (`--apply`).

## Multi-Generation Lineage (`Gen-0` → `Gen-10`)

| Generation | `.text` (KB) | Static Insns | Dynamic Insns (`perf :u`) | vs `Gen-0` Insns | vs `gcc -O2` Insns | Summary |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Gen-0** | 548.3 KB | 127,972 | 5,191,064,974 | — | 2.07x | Baseline pure-C99 self-hosted Stage 3 |
| **Gen-1** | 499.7 KB | 115,061 | 3,802,147,757 | -26.8% | 1.68x | Direct short-circuit `gen_branch` control-flow lowering + boolean/cmp/GEP `InstCombine` |
| **Gen-2** | 481.9 KB | 112,273 | 3,671,924,845 | -29.3% | 1.61x | Load-to-load CSE across pure read-only libc calls + `xorl`/`movl`/`testq` + in-register GEP/narrow mem |
| **Gen-3** | 445.3 KB | 112,435 | 3,731,521,325 | -28.1% | 1.60x | Monotone fixed-point ELF64 short-branch relaxation (`rel32` → 2-byte `rel8`) + single-pred dominator `MemOpt` |
| **Gen-4** | 406.8 KB | 101,848 | 3,493,917,468 | -32.7% | 1.63x | Precomputed branch-relaxation index + Wave-1 auto-tuned regalloc (`(ref*ref)/(len+8)`, `2^depth`) & `-O2` inline budget |
| **Gen-5** | 388.7 KB | 97,691 | 3,407,459,416 | -34.4% | 1.55x | x86-64 ISel GEP sinking, `disp(%rbp)`/mem-cmp/ALU fusion, and fused-vreg elision |
| **Gen-6** | 396.0 KB | 99,640 | 3,284,714,957 | -36.7% | 1.64x | Zero-block `memset`/`memcpy`/`strlen`/`select` lowering, `GlobalDCE`, header `Load-LICM`, and fast `tok_eq` |
| **Gen-7** | 365.9 KB | 94,110 | 3,117,925,349 | -39.9% | 1.62x | 16B 2-reg `IrOperand` + wide-store `SROA`, spill rematerialization, ABI param hints, and hash-cached `StrMap`/`func_map` |
| **Gen-8** | 360.0 KB | 92,851 | 3,058,816,981 | -41.1% | 1.61x | 2-reg struct-return inlining + Wave-2 evolutionary auto-tuned `CALL_MULT=1` & inline budget |
| **Gen-9** | 370.7 KB | 95,305 | 3,490,674,171 | -32.8% | 1.50x | Greatest-fixpoint narrow bit-width pruning & `sext`/`zext` fusion, 64-bit magic `div`/`rem`, direct param/ret & post-SSA loop/jump opt |
| **Gen-10** | **417.6 KB** (`1.10x` gcc) | **101,042** | **4,338,744,922** | **-16.4%** | **1.35x** | Cross-block GEP sink & 8B load `SROA`, cold-call RA, call-site inliner & loop trace layout, demanded-32b/`idivl` & baseline SSE2 `int32` vectorization |

## Usage

```bash
# Evaluate current working tree (3-stage fixed point + core test gates + perf counters)
python3 rsi/eval.py

# Full industrial safety gate + record a new RSI generation
python3 rsi/eval.py --full --record Gen-5 --desc "..."

# Run evolutionary hyperparameter & pass-schedule search (add --apply to update src/cc98.h)
python3 rsi/autotune.py --rounds 2 --mutations 12 --apply
```
