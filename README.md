# cc98

A **self-hosting**, SSA-based optimizing C99 compiler for **x86-64 (System V AMD64)** and **RISC-V 64 (LP64D)**, featuring a pure-C99 self-hosted implementation (`csrc/`), built-in token-stream C99 preprocessor, hand-written recursive-descent parser, standard header sysroot (`include/`), 19-pass middle-end SSA optimizer, segmented register allocator, **built-in native x86-64 machine-code encoder & ELF64 `.o` object writer** (zero GNU `as` dependency), and drop-in GCC-compatible CLI driver (`./cc98`).

## Architecture & 3-Stage Self-Hosting

See [docs/architecture.md](docs/architecture.md) for the full IR specification, ABI rules, optimization pipeline, register allocation design, and native ELF64 object writer.

```text
Source (.c / .cmm)
   │
   ▼  In-Memory Token-Stream C99 Lexer & Preprocessor (csrc/lexer.c + csrc/cpp.c, or -E)
Preprocessed Token Stream (#include, #define/#, ##, __VA_ARGS__, #if, #pragma once/push_macro)
   │
   ▼  Recursive-Descent C99 Parser & LP64 Type/Layout Engine (csrc/parse.c + csrc/type.c)
Typed AST (natural/packed/aligned structs & bit-fields, designated initializers, compound literals)
   │
   ▼  IRGen & Verifier (csrc/irgen.c + csrc/ir.c: SSA-ready IR + explicit CFG + target ABI)
IR ──► --emit-ir / --emit-cfg (.dot) / --emit-json
   │
   ▼  SSA Middle-End Optimizer (csrc/opt_ssa.c + csrc/opt_loop.c: SROA, Mem2Reg, Inline, SCCP, GVN, ...)
Optimized SSA IR
   │
   ▼  Segmented Register Allocation & Code Generation (csrc/regalloc.c + codegen_x64.c / codegen_rv64.c)
x86-64 or RV64 Assembly (.s) ──► Built-in Native ELF64 Writer (csrc/elf64_x64.c, --native-obj) ──► .o
```

### 3-Stage Deterministic Bootstrap (`Stage 3 == Stage 4`)

`cc98` supports two deterministic 3-stage self-hosting paths:
1. **`make bootstrap`** (`./bootstrap.sh --seed=stage1`): Uses the in-repo C++17 Stage 1 seed compiler (`src/`) to compile `csrc/*.c` → `Stage 2`, then `Stage 2` self-compiles `csrc/*.c` (with `-O2 --native-obj`, zero `g++`/Flex/Bison/GNU `as`) → `Stage 3`, and `Stage 3` re-compiles `csrc/*.c` → `Stage 4`, verifying **100% bit-for-bit SHA-256 identity** across all 14 `.s` files, all 14 native ELF64 `.o` objects, and the linked `581 KB` `cc98` binary (`0.85s` user CPU).
2. **`make bootstrap-c`** (`./bootstrap.sh --seed=gcc`): Pure-C99 3-stage bootstrap starting from any host C99 compiler (`gcc`/`clang`), requiring **zero `g++`, `flex`, or `bison`**.

## Requirements

- **Pure-C99 Bootstrap (`make bootstrap-c`)**: Any C99 host compiler (`gcc` or `clang`) + system linker
- **In-Repo C++17 Stage-1 Bootstrap (`make bootstrap` / `make all`)**: `g++` (C++17), `flex`, `bison`
- Optional: `riscv64-linux-gnu-gcc` & `qemu-riscv64` for RV64 execution tests; `graphviz` (`dot`) for `make graph`

## Build & Usage

```bash
# 3-stage pure-C99 self-hosting bootstrap (recommended; verifies Stage 3 == Stage 4 SHA-256)
make bootstrap        # from in-repo C++17 Stage 1 seed
make bootstrap-c      # or pure-C99 bootstrap without g++/Flex/Bison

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
# 1. Lexer & AST printer
./scanner test/inputs/D-1.cmm
./parser test/inputs/D-1.cmm

# 2. Inspect SSA IR, per-pass stats, or Graphviz CFG
./translator -O0 --emit-ir test/inputs/D-1.cmm
./translator -O2 --emit-ir --pass-stats test/inputs/D-1.cmm
./translator -O3 --print-after-all --emit-ir test/inputs/D-1.cmm
./translator -O0 --emit-cfg test/inputs/D-1.cmm | dot -Tsvg -o cfg.svg

# 3. Target x86-64 or RISC-V 64 (LP64D) assembly & inspect live intervals
./translator -O3 --target=x86_64 --dump-regalloc -o out.s test/inputs/D-1.cmm
./translator -O3 --target=rv64 -o out_rv64.s test/inputs/C-1.cmm

# 4. Export full compilation trace as JSON & launch interactive Web Playground (http://127.0.0.1:8098)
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
| `csrc/` | **Self-hosting pure-C99 compiler** (`cc98.h`, `base.c`, `lexer.c`, `cpp.c`, `type.c`, `parse.c`, `ir.c`, `irgen.c`, `opt_ssa.c`, `opt_loop.c`, `regalloc.c`, `codegen_x64.c`, `codegen_rv64.c`, `elf64_x64.c`, `main.c`) — zero C++/Flex/Bison/libm/GNU `as` dependencies |
| `bootstrap.sh` | Automated 3-stage deterministic bootstrap (`Stage 1 → Stage 2 → Stage 3 == Stage 4` bit-for-bit SHA-256 verification) |
| `src/` & `tools/` | Stage 1 C++17 seed compiler (`src/frontend/`, `src/ir/`, `src/opt/`, `src/backend/`, `tools/`) |
| `include/` | Built-in freestanding + hosted C99/POSIX standard library header sysroot (`stdio.h`, `stdlib.h`, `stdint.h`, `stdarg.h`, `math.h`, `float.h`, `limits.h`, `string.h`, `alloca.h`, `sys/wait.h`, `sys/mman.h`, `dlfcn.h`, `unistd.h`, etc.) |
| `playground/` | Zero-dependency interactive Compiler Playground (`server.py` + `index.html`) |
| `bench/` | x86-64 benchmark suite (`bench/run_bench.sh`) |
| `test/` | Differential suite (`test/suite/`, `run_suite.py`), cross-object ABI matrix (`test/abi/`, `run_abi.py`), Csmith-lite fuzzer (`fuzz.py`), external runner & manifest (`run_external.py`, `external_passing.txt`, **1,133** tests), real-world & Lua runners |

## Benchmarks (`make bench`, Linux x86-64, best of 3 runs, exit-code verified vs `gcc -O2`)

| Benchmark | cc98 -O0 | cc98 -O2 | **cc98 -O3** | gcc -O0 | gcc -O1 | gcc -O2 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fib35` | 59 ins / 58.7ms | 48 ins / 33.3ms | **84 ins / 12.8ms** | 41 ins / 32.3ms | 35 ins / 26.8ms | 320 ins / 11.0ms |
| `primes` | 108 ins / 7.3ms | 79 ins / 3.7ms | **79 ins / 3.7ms** | 56 ins / 3.8ms | 49 ins / 3.6ms | 64 ins / 3.6ms |
| `loop_licm` | 121 ins / 33.1ms | 55 ins / 0.3ms | **55 ins / 0.3ms** | 54 ins / 10.4ms | 37 ins / 0.3ms | 63 ins / 1.9ms |
| `matmul` | 184 ins / 2.5ms | 101 ins / 0.7ms | **139 ins / 0.7ms** | 105 ins / 1.3ms | 64 ins / 0.6ms | 91 ins / 0.4ms |
| `quicksort` | 230 ins / 2.2ms | 126 ins / 1.3ms | **184 ins / 1.5ms** | 134 ins / 1.5ms | 106 ins / 1.3ms | 108 ins / 1.2ms |
| `sieve` | 142 ins / 11.9ms | 63 ins / 1.5ms | **66 ins / 1.6ms** | 72 ins / 4.1ms | 49 ins / 1.8ms | 53 ins / 1.4ms |
| `struct_list` | 108 ins / 7.0ms | 46 ins / 4.1ms | **49 ins / 3.8ms** | 64 ins / 4.6ms | 35 ins / 3.9ms | 26 ins / 4.0ms |
| `vm_switch` | 104 ins / 1.0ms | 55 ins / 0.6ms | **55 ins / 0.7ms** | 61 ins / 0.6ms | 44 ins / 0.4ms | 43 ins / 0.4ms |

**Geometric-mean speedup of `cc98 -O3`**: **4.23x** vs `cc98 -O0`, **1.09x** vs `cc98 -O2`, **2.16x** vs `gcc -O0`, **0.98x** of `gcc -O1`, **1.04x** of `gcc -O2`.

**Verified Real-World C Projects**:
- **Lua 5.4.7** (`lua` + `luac`, 33/33 `.c` files): builds directly via upstream `make CC=./cc98 MYCFLAGS="-DLUA_USE_C89" lua luac` using the built-in C99 preprocessor, and passes official `all.lua -e "_U=true"` (`final OK !!!`) across `-O0 / -O2 / -O3`.
- **SQLite 3.47.0** (260k LOC amalgamation): compiles, assembles, links, and passes in-memory SQL queries across `-O0 / -O2 / -O3`.
- **zlib 1.4** (11/11 core `.c` files): `deflate`/`inflate` round-trip passes out of the box.
- **cJSON**, **inih**, **tiny-regex-c**, **kilo**, **stb** (12/12 headers), **jsmn**, **match.c**, **base64**, **arcfour**, **sha256**: all verified.
- **External Compiler Suites** (`make test-external`): **1,133** tests passing across `-O0/-O2/-O3` (`c-testsuite`: **211/220**, `gcc-c-torture/execute`: **896**, `LLVM Regression/C`: **26/36**, `0` compiler crashes across 1,964 tests).

## Feature Summary

- **Built-in C99 Preprocessor & Driver**: Full `#include` search, `#pragma once`, `#pragma push_macro`/`pop_macro`, object/function-like `#define` with `#` stringification, `##` token pasting, variadic `__VA_ARGS__` (and GNU `, ## __VA_ARGS__` / named variadics), Prosser hide-set recursion handling, 64-bit signed/unsigned `#if`/`#elif` constant evaluation, and drop-in `./cc98` (`-E`, `-S`, `-c`, multi-file compile & link, `-MD`/`-MMD`/`-MF`).
- **C99 Type System, Layout & Builtins**: Full LP64 scalar/aggregate types, C99 narrow unsigned bit-field promotion, `_Alignas`/`_Alignof`, `__attribute__((aligned(N)))` & `__attribute__((packed))` (including byte-straddling packed bit-fields), designated/brace-elided initializers, compound literals, dynamic stack allocation (`alloca`/`__builtin_alloca`), bit-manipulation builtins (`__builtin_ctz*`, `clz*`, `popcount*`, `parity*`, `ffs*`, `bswap*`), and IEEE-754 builtins (`__builtin_copysign*`, `isinf*`, `isfinite`, `isnan`).
- **Dual-Target ABI Parity**: System V AMD64 and RISC-V LP64D calling conventions covering GPR/FP argument & return registers, variadic functions (`va_start`/`va_arg`/`va_copy`), indirect calls, 2-register small aggregate passing/returns (including RV64 hardware FP struct flattening & NaN-boxing), and large aggregate `sret`/indirect passing.
