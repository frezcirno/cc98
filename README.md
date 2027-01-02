# cc98

A self-contained, SSA-based optimizing C99 compiler for **x86-64 (System V AMD64)** and **RISC-V 64 (LP64D)**, featuring a built-in C99 preprocessor, standard header sysroot (`include/`), 19-pass middle-end optimizer, segmented register allocator, and drop-in GCC-compatible CLI driver (`./cc98`).

## Architecture

See [docs/architecture.md](docs/architecture.md) for the full IR specification, ABI rules, optimization pipeline, and register allocation design.

```text
Source (.c / .cmm)
   │
   ▼  Built-in C99 Preprocessor (src/frontend/cpp.hpp, or -E)
Preprocessed Token Stream (#include, #define/#, ##, __VA_ARGS__, #if, #pragma once/push_macro)
   │
   ▼  Frontend (src/frontend/: Flex + Bison GLR + Sema)
AST ──► scanner / parser
   │
   ▼  IRGen & Verifier (src/ir/: SSA-ready IR + explicit CFG + target ABI)
IR ──► --emit-ir / --emit-cfg (.dot) / --emit-json
   │
   ▼  SSA Middle-End Optimizer (src/opt/: SROA, Mem2Reg, Inline, SCCP, GVN, LICM, IVSR, Unroll, ...)
Optimized SSA IR
   │
   ▼  Register Allocation & Code Generation (src/backend/: 11 GPRs + 14 XMMs on x86-64; 15 GPRs on RV64)
x86-64 or RV64 Assembly (.s) ──► as / gcc (via ./cc98 driver) ──► Object (.o) / Executable
```

## Requirements

- `g++` (C++17 or newer)
- `flex` & `bison`
- `binutils` / `gcc` (for assembling `.o` and linking final executables on Linux x86-64)
- Optional: `riscv64-linux-gnu-gcc` & `qemu-riscv64` for RV64 execution tests; `graphviz` (`dot`) for `make graph`

## Build & Usage

```bash
# Build scanner, parser, translator, and drop-in cc98 driver
make -j$(nproc) all

# Drop-in GCC-compatible C99 compilation & multi-file linking (uses built-in C99 preprocessor & include/)
./cc98 -O2 -Wall -std=c99 hello.c -o hello
./cc98 -O2 -c a.c -o a.o && ./cc98 -O2 -c b.c -o b.o && ./cc98 a.o b.o -lm -o app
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
| `src/frontend/` | Built-in C99 preprocessor (`cpp.hpp`), Flex lexer (`lexer.l`), Bison GLR grammar (`parser.ypp`), AST (`ast.hpp`), LP64 type system (`type.hpp`), and `Sema` (`sema.hpp`: natural/packed/aligned layouts, bit-field promotions, const eval) |
| `src/ir/` | Typed SSA IR (`ir.hpp`/`ir.cpp`), target-ABI-aware `AST -> IR` lowering (`irgen.hpp`), CFG `.dot` & JSON trace exporter (`json_export.hpp`), and `IRVerifier` |
| `src/opt/` | `PassManager`, Dominator Tree (`dom.hpp`), `SROA` (`sroa.hpp`), pruned `Mem2Reg`, `SCCP`, `MemOpt` (store-to-load forwarding & DSE), `SimplifyCFG`, `ConstFoldDCE`, `GVN`, `LICM`, `LoopRotate`, `LoopIdiom` (`memset`), `IVSR`, `LoopUnroll` (`loop_unroll.hpp`, `-O3`), `IfConvert`, `TRE`, `Inline`, `PhiElim`, `CopyCoalesce`, and `BlockLayout` |
| `src/backend/` | Segmented live-range cost-based `RegisterAllocator` (`regalloc.hpp`), x86-64 backend (`x86_64/codegen.hpp`: 11 GPRs + 14 scalar XMM regs, selective caller-save, parallel arg moves, frameless leaf, PIC `Switch` jump tables, addressing/branch fusion), and RISC-V 64 LP64D backend (`rv64/codegen.hpp`) |
| `include/` | Built-in freestanding + hosted C99 standard library header sysroot (`stdio.h`, `stdlib.h`, `stdint.h`, `stdarg.h`, `math.h`, `float.h`, `limits.h`, `string.h`, `alloca.h`, `termios.h`, `unistd.h`, etc.) |
| `tools/` | `cc98` / `translator` unified compiler driver, plus standalone `scanner` and `parser` tools |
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
