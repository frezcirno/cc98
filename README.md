# cc98

A C-subset compiler for x86-64 (System V AMD64) and RV64 (LP64D), implemented in C++ using Flex and Bison.

## Architecture

See [docs/architecture.md](docs/architecture.md) for the full IR specification and phased roadmap (SSA optimization passes, segmented register allocation, RV64 backend, and interactive Playground).

```text
Source (.c / .cmm)
   │
   ▼  Frontend (src/frontend/: Flex + Bison + AST)
AST ──► scanner / parser
   │
   ▼  IRGen & Verifier (src/ir/: SSA-ready IR + CFG)
IR ──► --emit-ir / --emit-cfg (.dot)
   │
   ▼  Register allocation and code generation (src/backend/)
x86-64 or RV64 Assembly (.s) ──► gcc (assemble & link) ──► Executable
```

## Requirements

- `g++` (C++17 or newer)
- `flex` & `bison`
- `gcc` (for assembling and linking generated `.s` output on Linux x86-64)
- Optional: `graphviz` (`dot`) for `make graph`

## Build & Usage

```bash
# Build scanner, parser, and translator
make all

# Debug build (adds -DDEBUG -g; DEBUG=2 also enables flex/bison trace)
make DEBUG=1 all

# Clean build artifacts
make clean
```

### Running Individual Stages

```bash
# 1. Lexer only
./scanner test/inputs/D-1.cmm

# 2. Parse and print AST
./parser test/inputs/D-1.cmm

# 3. Inspect IR (unoptimized vs -O2 SSA) or export Graphviz CFG
./translator -O0 --emit-ir test/inputs/D-1.cmm
./translator -O2 --emit-ir --pass-stats test/inputs/D-1.cmm
./translator -O2 --print-after-all --emit-ir test/inputs/D-1.cmm
./translator -O0 --emit-cfg test/inputs/D-1.cmm | dot -Tsvg -o cfg.svg

# 4. Compile to x86-64 or RISC-V 64 assembly (-O0 or -O2)
./translator -O2 --target=x86_64 --dump-regalloc -o out.s test/inputs/D-1.cmm
gcc out.s -o out
./out
echo $?   # 76

# Target RISC-V 64 (LP64 ABI)
./translator -O2 --target=rv64 -o out_rv64.s test/inputs/C-1.cmm
# 5. Export full compilation trace as JSON (passes, CFG, live intervals, asm)
./translator -O2 --target=x86_64 --emit-json test/inputs/C-1.cmm > trace.json

# 6. Launch interactive Compiler Playground (http://127.0.0.1:8098)
make playground
```

### Running End-to-End Tests & Differential Fuzzing

```bash
# Run categorized differential suite (vs gcc oracle across -O0/-O1/-O2/-O3),
# negative/diagnostic tests, CLI/DOT/JSON checks, and legacy tests
make test

# Run Csmith-lite deterministic differential fuzzer (default: 40 programs x 3 opt levels)
make fuzz
make fuzz N=100

# Run external industrial regression gate (975 passing tests from GCC torture, LLVM C, c-testsuite)
make test-external

# Compile & differentially test 5 unmodified real-world open-source C99 projects
# (zserge/jsmn JSON parser, tidwall/match.c, B-Con/base64, B-Con/arcfour RC4, B-Con/sha256)
make test-realworld

# Compile & differentially test unmodified Lua 5.4.7 (all 33 .c files, -O0/-O2/-O3)
make test-lua
```

- `test/run_suite.py` runs `test/suite/` (`01_arith` .. `06_opt_stress`) in parallel against `gcc -O0` as the ground-truth oracle (verifying both exit code and `stdout` across `-O0/-O1/-O2/-O3`, plus RV64 QEMU when `riscv64-linux-gnu-gcc` & `qemu-riscv64` are installed), checks clean failure diagnostics on `test/negative/`, and validates `--emit-ir`, `--emit-cfg` (`dot -Tsvg`), `--emit-json`, and `--preprocess`.
- `test/run_abi.py` links GCC and cc98 callers and callees in both directions at all four optimization levels. It checks scalar and aggregate calls, variadic arguments, alignment, LICM and volatile IR on x86-64 and, when available, RV64 under QEMU.
- `test/fuzz.py` generates deterministic random UB-free C99 programs (loops, branches, pointers, arrays, globals, bitwise/div/mod, helper calls) and cross-checks `cc98 -O0/-O2/-O3` against `gcc -O0`.

## Project Structure

| File / Directory | Description |
| :--- | :--- |
| `src/frontend/` | Flex lexer (`lexer.l`), Bison C11 grammar (`parser.ypp` with `typedef` tracking), AST (`ast.hpp`, `ast_printer.hpp`), type system (`type.hpp`), and `Sema` (`sema.hpp`: struct layouts, typedefs, const eval) |
| `src/ir/` | SSA-ready IR (`ir.hpp`/`ir.cpp`), `AST -> IR` lowering (`irgen.hpp`), CFG `.dot` & JSON trace exporter (`json_export.hpp`), and `IRVerifier` |
| `src/opt/` | `PassManager`, Dominator Tree (`dom.hpp`), `mem2reg`, `SCCP` (`sccp.hpp`), `MemOpt` (`mem_opt.hpp`: store-to-load forwarding & DSE), `SimplifyCFG`, `ConstFoldDCE`, `GVN`, `LICM` (`licm.hpp`: pure-function call + loop-invariant global base hoisting), `LoopRotate` (`loop_rotate.hpp`), `LoopIdiom` (`loop_idiom.hpp`: `memset` recognition), `IVSR` (`ivsr.hpp`: pointer induction variable strength reduction), `IfConvert` (`if_convert.hpp`: branchless triangle/diamond `select`), `TRE` (`tre.hpp`: tail-recursion + additive accumulator elimination), Function & Self-Inlining (`inline.hpp`), `PhiElim`, `CopyCoalesce` (`copy_coalesce.hpp`), and `BlockLayout` (`block_layout.hpp`: hot-cold trace layout) |
| `src/backend/` | Segmented live ranges and cost-based register allocation (`regalloc.hpp` with in-place reuse & Copy coalescing), x86-64 backend (`x86_64/codegen.hpp`: 11 GPRs and 14 scalar XMM registers, frameless leaf, fast 32-bit `divl` with 64-bit `idivq` fallback, PIC-safe `.rodata` O(1) `Switch` jump tables, branchless `cmov` `Select`, 3-address `leaq` `Add`/`Sub`, commutative in-place binary ops, pow2 `Gep` `shlq`, `Gep+Load/Store` addressing fusion, `LNot/ICmp+CondBr` fusion/inversion, imm stores, peephole), and RISC-V 64 backend (`rv64/codegen.hpp`: 12-bit imm ops, frameless leaf, fused/inverted branches, `Select`, `Switch`) |
| `tools/` | `scanner`, `parser`, and `translator` CLI drivers (`-O0..-O3`, `--target=x86_64\|rv64`, `--preprocess`, `--emit-ir\|cfg\|json`) |
| `playground/` | Zero-dependency interactive Compiler Playground (`server.py` + `index.html`) |
| `bench/` | Automated x86-64 benchmark suite comparing `cc98 -O0/-O2/-O3` vs `gcc -O1/-O2` (`make bench`) |
| `docs/` | Architecture and IR specification (`docs/architecture.md`) |
| `test/` | Industry-aligned differential test suite (`test/suite/01_arith`..`06_opt_stress`, `test/negative/`, `run_suite.py`), Csmith-lite differential fuzzer (`fuzz.py`), and legacy end-to-end tests (`run_tests.sh`) |
| `.github/workflows/` | GitHub Actions CI running full differential x86-64 + QEMU RV64 test suite and Csmith-lite fuzzing on every push/PR |

## Historical benchmarks (`make bench`, Linux x86-64, best of 3 runs, exit-code verified vs `gcc -O2`)

| Benchmark | cc98 -O0 | cc98 -O2 | **cc98 -O3** | gcc -O0 | gcc -O1 | gcc -O2 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fib35` | 59 ins / 56.8ms | 48 ins / 32.0ms | **93 ins / 14.0ms** | 41 ins / 31.4ms | 35 ins / 26.2ms | 320 ins / 10.3ms |
| `primes` | 108 ins / 7.1ms | 79 ins / 3.6ms | **79 ins / 3.6ms** | 56 ins / 3.6ms | 49 ins / 3.7ms | 64 ins / 3.4ms |
| `loop_licm` | 121 ins / 32.5ms | 62 ins / 0.3ms | **62 ins / 0.2ms** | 54 ins / 10.4ms | 37 ins / 0.3ms | 63 ins / 1.7ms |
| `matmul` | 188 ins / 2.3ms | 100 ins / 0.7ms | **100 ins / 0.7ms** | 105 ins / 1.2ms | 64 ins / 0.6ms | 91 ins / 0.5ms |
| `quicksort` | 230 ins / 2.1ms | 160 ins / 1.5ms | **252 ins / 1.4ms** | 134 ins / 1.5ms | 106 ins / 1.2ms | 108 ins / 1.2ms |
| `sieve` | 142 ins / 11.4ms | 77 ins / 1.5ms | **77 ins / 1.5ms** | 72 ins / 3.9ms | 49 ins / 1.5ms | 53 ins / 1.2ms |
| `struct_list` | 109 ins / 6.7ms | 45 ins / 4.0ms | **45 ins / 4.0ms** | 64 ins / 4.3ms | 35 ins / 3.9ms | 26 ins / 3.7ms |
| `vm_switch` | 104 ins / 0.8ms | 54 ins / 0.6ms | **54 ins / 0.6ms** | 61 ins / 0.6ms | 44 ins / 0.3ms | 43 ins / 0.4ms |

**Geometric-mean speedup of `cc98 -O3`**: **4.21x** vs `cc98 -O0`, **1.14x** vs `cc98 -O2`, **2.19x** vs `gcc -O0`, **0.99x** of `gcc -O1`, **1.04x** of `gcc -O2`.

**Verified Real-World C Projects**:
- **Lua 5.4.7** (33/33 `.c` files, official `all.lua -e "_U=true"`): **`-O0` 0.70s / `-O2` 0.38s / `-O3` 0.40s** — all `final OK !!!` (`-O2` is **1.84x** faster than `-O0`).
- **SQLite 3.47.0** (260k LOC amalgamation): compiles, assembles, links, and passes in-memory SQL queries at `-O0 / -O2 / -O3`.
- **zlib 1.4** (11/11 core `.c` files): `deflate`/`inflate` round-trip passes without `-D__attribute__` or `bswap` stubs.
- **cJSON**, **inih**, **tiny-regex-c**, **kilo**, **stb** (12/12 headers including `stb_truetype.h`), **jsmn**, **match.c**, **base64**, **arcfour**, **sha256**: all verified.
- **FFmpeg `libavutil`**: 88/116 `.c` files compile + assemble cleanly (`tx_template.c` is an `#include` template; `error.c` unblocked by `EFBIG`..`ELOOP`).

## Feature Status

### Implemented & Verified End-to-End (C99 Core Subset)
- **Literals & Arithmetic**: Decimal/hex/octal integer constants, character literals (`'a'`, `'\n'`, `'\0'`), string literals (`.rodata` `.asciz`, callable with libc `printf`), `+`, `-`, `*`, `/`, `%`, unary `-`/`!`/`~`, bitwise `&`/`|`/`^`, shifts `<<`/`>>`, compound assignments (`+=`, `-=`, etc.), prefix/postfix `++`/`--`
- **Preprocessing**: `--preprocess` runs `gcc -E -P` before parsing (`#define`, `#include`, etc.)
- **Comparisons & Logic**: `<`, `>`, `<=`, `>=`, `==`, `!=`, short-circuit `&&` / `||`, ternary `?:`
- **Control Flow**: `if`/`else`, `switch`/`case`/`default` (with fallthrough & `break`), `while`, `do-while`, `for` (with `break`/`continue`), `goto`/labels, `return`, nested block scopes
- **Types, Functions & Data**: Real LP64 C99 type system (`char=1`, `short=2`, `int=4`, `long=8`, `float=4`, `double=8`, `ptr=8`), unsigned arithmetic & comparisons, natural struct/union/bit-field layout & anonymous flattening, designated & brace-elided static/auto initializers, compound literals, SSE2 floating-point (`float`/`double`), function pointers & indirect calls, System V AMD64 struct-by-value arguments/returns (`sret`), variadic callees (`va_start`/`va_arg`), static locals, K&R params, `__func__`, `typedef` (including as struct/union/enum tags), built-in C99 sysroot headers (`include/`). The RV64 backend supports scalar floating-point arguments and returns, indirect calls and scalar varargs. Aggregate ABI support is partial.
- **SSA Middle-End (`src/opt/`)**: Cooper-Harvey-Kennedy Dominator Tree + Dominance Frontier, `mem2reg` SSA construction (with address-taken escape detection), `InlinePass` (small non-recursive helper inlining), `LICMPass` (natural loop detection + loop-invariant hoisting), `SimplifyCFG`, `ConstFoldDCE`, Dominator-scoped `GVN`, `PhiElim`, `PassManager` (`-O0/-O1/-O2`, `--print-after-all`, `--pass-stats`)
- **Register Allocation & Multi-Target (`src/backend/`)**: Iterative Liveness Analysis, segmented live ranges, loop-weighted spill costs, selective saves at calls and stack spilling (`--dump-regalloc`), fused compare-and-branch (`cmp + jcc` / `blt..bne`), fallthrough jump elimination, and direct physical-register instruction emission for **x86-64** (`%r10-%r11`, `%r8-%r9`, `%rsi/%rdi`, `%rbx/%r12-%r15`, `%xmm2-%xmm15`) and **RISC-V 64** (`--target=rv64`, `t3-t6`, `s1-s11`)
- **Observability & Interactive Playground (`playground/`)**: `--emit-json` full-pipeline trace exporter + zero-dependency web Playground (`make playground`) featuring Pass-by-Pass SSA IR diff, interactive SVG CFG graph, Live Intervals Gantt chart, target assembly viewer, and native x86-64 execution
