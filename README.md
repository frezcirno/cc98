# cc98

A **self-hosting**, zero-external-dependency pure-C99 optimizing compiler for **x86-64 (System V AMD64)** and **RISC-V 64 (LP64D)**, featuring an in-memory token-stream C99 preprocessor, hand-written recursive-descent C99 parser, standard header sysroot (`include/`), 19-pass SSA middle-end optimizer, segmented register allocator, **built-in native x86-64 machine-code encoder & ELF64 `.o` object writer** (zero GNU `as` dependency), and drop-in GCC-compatible CLI driver (`./cc98`).

## Architecture & 3-Stage Self-Hosting

See [docs/architecture.md](docs/architecture.md) for the full IR specification, ABI rules, optimization pipeline, register allocation design, and native ELF64 object writer.

```text
Source (.c / .cmm)
   │
   ▼  In-Memory Token-Stream C99 Lexer & Preprocessor (src/lexer.c + src/cpp.c, or -E)
Preprocessed Token Stream (#include, #define/#, ##, __VA_ARGS__, #if, #pragma once/push_macro)
   │
   ▼  Recursive-Descent C99 Parser & LP64 Type/Layout Engine (src/parse.c + src/type.c)
Typed AST (natural/packed/aligned structs & bit-fields, designated initializers, compound literals)
   │
   ▼  IRGen & Verifier (src/irgen.c + src/ir.c: SSA-ready IR + explicit CFG + target ABI)
IR ──► --emit-ir / --emit-cfg (.dot) / --emit-json
   │
   ▼  SSA Middle-End Optimizer (src/opt_ssa.c + src/opt_loop.c: SROA, Mem2Reg, Inline, SCCP, GVN, ...)
Optimized SSA IR
   │
   ▼  Segmented Register Allocation & Code Generation (src/regalloc.c + codegen_x64.c / codegen_rv64.c)
x86-64 or RV64 Assembly (.s) ──► Built-in Native ELF64 Writer (src/elf64_x64.c, --native-obj) ──► .o
```

### 3-Stage Deterministic Bootstrap (`Stage 3 == Stage 4`)

`cc98` is written in **17,997 lines of strict ISO C99** (`src/*.c`, `src/cc98.h`) with zero `C++`, `Flex`, `Bison`, `libm`, or GNU `as` dependencies:
- **`make bootstrap`** (`./bootstrap.sh`): Compiles `Stage 1` from `src/*.c`, compiles `Stage 2` with `Stage 1`, self-compiles `Stage 3` with `Stage 2` (`-O2 --native-obj`, directly emitting native ELF64 `.o` files), and re-compiles `Stage 4` with `Stage 3` — verifying **100% bit-for-bit SHA-256 identity** across all 14 `.s` files, all 14 native ELF64 `.o` objects, and the linked `392 KB` `cc98` executable.
- **`make bootstrap-self`** (`./bootstrap.sh --seed=self`): Self-rebuilds and verifies `Stage 2 → Stage 3 == Stage 4` using `./cc98` itself without invoking any external C compiler (producing the exact same SHA-256 fixed point as `--seed=cc`).

### Recursive Self-Improvement (`rsi/`)

Because `cc98` compiles its own source code directly to native ELF64 `.o` objects, every compiler improvement compounds on itself at `Stage 3`. The `rsi/` harness ([rsi/eval.py](rsi/eval.py) + [rsi/autotune.py](rsi/autotune.py)) enforces a 3-stage deterministic fixed-point gate (`Stage 3 == Stage 4` SHA-256), differential/ABI/external test gates, and hardware retired-instruction fitness (`perf stat -e instructions:u`):

| Generation | Stage 3 `.text` | Static Insns | Self-Compile Retired Insns (`perf :u`) | Key Self-Improvement |
| :--- | ---: | ---: | ---: | :--- |
| **Gen-0** | 548.3 KB | 127,972 | 5,191,064,974 | Baseline pure-C99 self-hosted Stage 3 (`581 KB` binary) |
| **Gen-1** | 499.7 KB (-8.9%) | 115,061 | 3,802,147,757 (-26.8%) | Direct short-circuit `gen_branch` + boolean/cmp/GEP `InstCombine` |
| **Gen-2** | 481.9 KB (-12.1%) | 112,273 | 3,671,924,845 (-29.3%) | Load CSE across pure calls + `xorl`/`movl`/`testq` + in-reg GEP/narrow mem |
| **Gen-3** | 445.3 KB (-18.8%) | 112,435 | 3,731,521,325 (-28.1%) | Native ELF64 short-branch relaxation (`rel8`) + dominator `MemOpt` |
| **Gen-4** | 406.8 KB (-25.8%) | 101,848 | 3,493,917,468 (-32.7%) | Precomputed relaxation index + Wave-1 auto-tuned regalloc/inliner (`rsi/autotune.py`) |
| **Gen-5** | 388.7 KB (-29.1%) | 97,691 | 3,407,459,416 (-34.4%) | x86-64 ISel GEP sinking, `disp(%rbp)`/mem-cmp/ALU fusion, and fused-vreg elision |
| **Gen-6** | 396.0 KB (-27.8%) | 99,640 | 3,284,714,957 (-36.7%) | Zero-block `memset`/`memcpy`/`strlen`/`select` lowering, `GlobalDCE`, `Load-LICM`, fast `tok_eq` |
| **Gen-7** | 365.9 KB (-33.3%) | 94,110 | 3,117,925,349 (-39.9%) | 16B 2-reg `IrOperand` + wide-store `SROA`, spill rematerialization, ABI hints, hash-cached `StrMap` |
| **Gen-8** | **360.0 KB (-34.3%)** | **92,851 (-27.4%)** | **3,058,816,981 (-41.1%)** | 2-reg struct-return inlining + Wave-2 evolutionary auto-tuned `CALL_MULT=1` & inline budget |

## Requirements

- Any C99 bootstrap compiler (`gcc`, `clang`, or an existing `./cc98`) + system linker
- Optional: `riscv64-linux-gnu-gcc` & `qemu-riscv64` for RV64 execution tests; `graphviz` (`dot`) for CFG rendering

## Build & Usage

```bash
# Fast parallel build of ./cc98 & ./translator (< 0.4s)
make -j$(nproc)

# Full 3-stage deterministic self-hosting bootstrap (verifies Stage 3 == Stage 4 SHA-256)
make bootstrap

# Drop-in GCC-compatible C99 compilation & multi-file linking (native ELF64 .o writer by default!)
./cc98 -O2 -Wall -std=c99 hello.c -o hello
./cc98 -O2 -c --native-obj a.c -o a.o && ./cc98 -O2 -c --native-obj b.c -o b.o && ./cc98 a.o b.o -lm -o app
./cc98 -E -DFOO=42 hello.c

# Build unmodified upstream projects directly via Make (e.g. Lua 5.4.7)
make -C path/to/lua-5.4.7/src CC=/path/to/cc98 MYCFLAGS="-DLUA_USE_C89" lua luac

# Clean build artifacts
make clean
```

### Inspecting Individual Compilation Stages

```bash
# 1. Inspect preprocessed output, SSA IR, per-pass stats, or Graphviz CFG
./cc98 -E test/suite/01_basics/arith.c
./translator -O0 --emit-ir test/inputs/D-1.cmm
./translator -O2 --emit-ir --pass-stats test/inputs/D-1.cmm
./translator -O3 --print-after-all --emit-ir test/inputs/D-1.cmm
./translator -O0 --emit-cfg test/inputs/D-1.cmm | dot -Tsvg -o cfg.svg

# 2. Target x86-64 or RISC-V 64 (LP64D) assembly & inspect live intervals
./translator -O3 --target=x86_64 --dump-regalloc -o out.s test/inputs/D-1.cmm
./translator -O3 --target=rv64 -o out_rv64.s test/inputs/C-1.cmm

# 3. Export full compilation trace as JSON & launch interactive Web Playground (http://127.0.0.1:8098)
./translator -O3 --target=x86_64 --emit-json test/inputs/C-1.cmm > trace.json
make playground
```

### Running End-to-End Tests & Differential Fuzzing

```bash
# Categorized differential suite (22 files x 4 opt levels vs gcc oracle), cross-compiler ABI suite
# (gcc <-> cc98 at -O0..-O3), negative diagnostic checks, CLI/SROA/RV64/driver checks, and legacy suite
make test

# Csmith-lite deterministic differential fuzzer (default: 40 programs x 3 opt levels)
make fuzz N=60

# External industrial regression gate (1,133 passing tests from c-testsuite, GCC torture, LLVM C)
make test-external

# Unmodified real-world open-source C99 projects (match.c, jsmn, base64, arcfour, sha256)
make test-realworld

# Unmodified Lua 5.4.7 differential build & execution (-O0/-O2/-O3)
make test-lua

# Automated x86-64 benchmark suite comparing cc98 -O0/-O2/-O3 vs gcc -O0/-O1/-O2
make bench
```

## Project Structure

| File / Directory | Description |
| :--- | :--- |
| `src/cc98.h` | Master pure-C99 interfaces, AST/Type/IR data structures, and pass declarations |
| `src/base.c` | Deterministic `Arena` allocator, FNV-1a open-addressing `StrMap`, string interning, and diagnostics |
| `src/lexer.c` & `src/cpp.c` | In-memory C99 pp-tokenizer and preprocessor (`#include`, `#pragma once`/`push_macro`, `#`/`##`, `__VA_ARGS__`, Prosser hide-sets, `#if`) |
| `src/type.c` & `src/parse.c` | LP64 type/layout engine (`aligned`/`packed` structs & bit-stream bit-fields) and hand-written recursive-descent C99 parser & constant evaluator |
| `src/ir.c` & `src/irgen.c` | Intrusive SSA IR, `IRVerifier`, `--emit-ir`/`--emit-cfg`, and dual-ABI `AST -> IR` lowering (x86-64 SysV AMD64 & RV64 LP64D) |
| `src/opt_ssa.c` & `src/opt_loop.c` | 19-pass deterministic SSA middle-end (`DomTree`, `SimplifyCFG`, `SROA`, `Mem2Reg`, `ConstFoldDCE`, `SCCP`, `MemOpt`, `GVN`, `IfConvert`, `TRE`, `Inline`, `LICM`, `LoopRotate`, `LoopIdiom`, `IVSR`, `LoopUnroll`, `PhiElim`, `CopyCoalesce`, `BlockLayout`) |
| `src/regalloc.c` | $O(N \log N)$ segmented live-range cost-based register allocator (11 GPRs + 14 XMMs on x86-64; 15 GPRs on RV64) |
| `src/codegen_x64.c` & `src/codegen_rv64.c` | x86-64 AT&T and RISC-V 64 LP64D assembly backends + JSON trace export |
| `src/elf64_x64.c` | Self-contained x86-64 machine-code encoder and 12-section ELF64 relocatable `.o` writer (`--native-obj` default) |
| `src/main.c` & `bootstrap.sh` | Drop-in `cc98`/`translator` CLI driver and 3-stage deterministic bootstrap verifier |
| `include/` | Built-in freestanding + hosted C99/POSIX header sysroot (`stdio.h`, `stdlib.h`, `stdint.h`, `stdarg.h`, `math.h`, `sys/wait.h`, `sys/mman.h`, `dlfcn.h`, `unistd.h`, etc.) |
| `playground/` | Zero-dependency interactive Compiler Playground (`server.py` + `index.html`) |
| `rsi/` | Recursive Self-Improvement harness (`eval.py` fixed-point/perf verifier, `autotune.py` evolutionary hyperparameter search, `history.json`) |
| `bench/` & `test/` | Benchmark suite (`bench/run_bench.sh`), differential/ABI/fuzz tests, **1,133** external tests, and real-world project runners |

## Benchmarks (`make bench`, self-hosted Stage 3 `cc98`, Linux x86-64)

| Benchmark | cc98 -O0 | cc98 -O2 | **cc98 -O3** | gcc -O0 | gcc -O1 | gcc -O2 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fib35` | 61 ins / 80.6ms | 49 ins / 57.5ms | **93 ins / 30.6ms** | 41 ins / 51.8ms | 35 ins / 76.1ms | 320 ins / 44.8ms |
| `primes` | 92 ins / 17.8ms | 96 ins / 12.1ms | **96 ins / 11.7ms** | 56 ins / 11.5ms | 49 ins / 10.0ms | 64 ins / 9.9ms |
| `loop_licm` | 98 ins / 47.1ms | 105 ins / 1.0ms | **105 ins / 2.2ms** | 54 ins / 32.4ms | 37 ins / 2.3ms | 63 ins / 6.8ms |
| `matmul` | 144 ins / 9.7ms | 129 ins / 6.2ms | **129 ins / 5.2ms** | 105 ins / 6.6ms | 64 ins / 1.1ms | 91 ins / 3.0ms |
| `quicksort` | 182 ins / 4.3ms | 168 ins / 2.6ms | **168 ins / 2.7ms** | 134 ins / 5.4ms | 106 ins / 5.3ms | 108 ins / 5.0ms |
| `sieve` | 112 ins / 18.8ms | 89 ins / 14.9ms | **89 ins / 17.0ms** | 72 ins / 14.0ms | 49 ins / 8.0ms | 53 ins / 5.5ms |
| `struct_list` | 89 ins / 17.6ms | 65 ins / 11.6ms | **65 ins / 11.0ms** | 64 ins / 7.1ms | 35 ins / 5.6ms | 26 ins / 5.5ms |
| `vm_switch` | 82 ins / 4.0ms | 66 ins / 3.0ms | **66 ins / 1.6ms** | 61 ins / 2.9ms | 44 ins / 3.0ms | 43 ins / 2.4ms |

**Geometric-mean speedup of self-hosted `cc98 -O3`**: **2.41x** vs `cc98 -O0`, **1.08x** vs `cc98 -O2`, **1.68x** vs `gcc -O0`, **1.00x** of `gcc -O2`.

**Verified Self-Hosting & Real-World C Projects**:
- **cc98 itself** (16,385 LOC pure C99): 3-stage deterministic bootstrap (`Stage 3 == Stage 4` bit-for-bit SHA-256 identity via `--native-obj` in **0.85s** user CPU).
- **Lua 5.4.7** (`lua` + `luac`, 33/33 `.c` files): builds directly via upstream `make CC=./cc98 MYCFLAGS="-DLUA_USE_C89 --native-obj" lua luac` and passes differential tests across `-O0 / -O2 / -O3`.
- **SQLite 3.47.0** (260,438-LOC amalgamation): compiles directly to native ELF64 `.o` via `./cc98 -O2 --native-obj` in **5.19s** user CPU and passes in-memory SQL queries.
- **External Compiler Suites** (`make test-external`): **1,133 / 1,133** tests passing across `-O0/-O2/-O3` (`c-testsuite`: **211**, `gcc-c-torture/execute`: **896**, `LLVM Regression/C`: **26**, `0` crashes / `0` miscompiles).
