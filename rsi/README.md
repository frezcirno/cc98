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

## Multi-Generation Lineage (`Gen-0` → `Gen-4`)

| Generation | `.text` (KB) | Static Insns | Dynamic Insns (`perf :u`) | vs `Gen-0` Insns | Summary |
| :--- | ---: | ---: | ---: | ---: | :--- |
| **Gen-0** | 548.3 KB | 127,972 | 5,191,064,974 | — | Baseline pure-C99 self-hosted Stage 3 |
| **Gen-1** | 499.7 KB | 115,061 | 3,802,147,757 | **-26.8%** | Direct short-circuit `gen_branch` control-flow lowering + boolean/cmp/GEP `InstCombine` |
| **Gen-2** | 481.9 KB | 112,273 | 3,671,924,845 | **-29.3%** | Load-to-load CSE across pure read-only libc calls + `xorl`/`movl`/`testq` + in-register GEP/narrow mem |
| **Gen-3** | 445.3 KB | 112,435 | 3,731,521,325 | **-28.1%** | Monotone fixed-point ELF64 short-branch relaxation (`rel32` → 2-byte `rel8`) + single-pred dominator `MemOpt` |
| **Gen-4** | **406.8 KB** | **101,848** | **3,493,917,468** | **-32.7%** | Precomputed branch-relaxation index + auto-tuned regalloc (`(ref*ref)/(len+8)`, `2^depth`) & `-O2` inline budget |

## Usage

```bash
# Evaluate current working tree (3-stage fixed point + core test gates + perf counters)
python3 rsi/eval.py

# Full industrial safety gate + record a new RSI generation
python3 rsi/eval.py --full --record Gen-5 --desc "..."

# Run evolutionary hyperparameter & pass-schedule search (add --apply to update src/cc98.h)
python3 rsi/autotune.py --rounds 2 --mutations 12 --apply
```
