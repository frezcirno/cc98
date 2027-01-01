# cc98

A C-subset to x86-64 (AT&T syntax, System V AMD64 ABI) compiler implemented in C++ using Flex and Bison.

## Architecture

See [docs/architecture.md](docs/architecture.md) for the full IR specification and phased roadmap (SSA optimization passes, Linear Scan register allocation, RV64 backend, and interactive Playground).

```text
Source (.c / .cmm)
   │
   ▼  Frontend (src/frontend/: Flex + Bison + AST)
AST ──► scanner / parser
   │
   ▼  IRGen & Verifier (src/ir/: SSA-ready IR + CFG)
IR ──► --emit-ir / --emit-cfg (.dot)
   │
   ▼  x86-64 Backend (src/backend/x86_64/)
x86-64 Assembly (.s) ──► gcc (assemble & link) ──► Executable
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

# Run external industrial regression gate (525 passing tests from GCC torture, LLVM C, c-testsuite)
make test-external

# Compile & differentially test 5 unmodified real-world open-source C99 projects
# (zserge/jsmn JSON parser, tidwall/match.c, B-Con/base64, B-Con/arcfour RC4, B-Con/sha256)
make test-realworld
```

- `test/run_suite.py` runs `test/suite/` (`01_arith` .. `06_opt_stress`) in parallel against `gcc -O0` as the ground-truth oracle (verifying both exit code and `stdout` across `-O0/-O1/-O2/-O3`, plus RV64 QEMU when `riscv64-linux-gnu-gcc` & `qemu-riscv64` are installed), checks clean failure diagnostics on `test/negative/`, and validates `--emit-ir`, `--emit-cfg` (`dot -Tsvg`), `--emit-json`, and `--preprocess`.
- `test/fuzz.py` generates deterministic random UB-free C99 programs (loops, branches, pointers, arrays, globals, bitwise/div/mod, helper calls) and cross-checks `cc98 -O0/-O2/-O3` against `gcc -O0`.

## Project Structure

| File / Directory | Description |
| :--- | :--- |
| `src/frontend/` | Flex lexer (`lexer.l`), Bison C11 grammar (`parser.ypp` with `typedef` tracking), AST (`ast.hpp`, `ast_printer.hpp`), type system (`type.hpp`), and `Sema` (`sema.hpp`: struct layouts, typedefs, const eval) |
| `src/ir/` | SSA-ready IR (`ir.hpp`/`ir.cpp`), `AST -> IR` lowering (`irgen.hpp`), CFG `.dot` & JSON trace exporter (`json_export.hpp`), and `IRVerifier` |
| `src/opt/` | `PassManager`, Dominator Tree (`dom.hpp`), `mem2reg`, `SCCP` (`sccp.hpp`), `MemOpt` (`mem_opt.hpp`: store-to-load forwarding & DSE), `SimplifyCFG`, `ConstFoldDCE`, `GVN`, `LICM` (`licm.hpp`: pure-function call + loop-invariant global base hoisting), `LoopRotate` (`loop_rotate.hpp`), `LoopIdiom` (`loop_idiom.hpp`: `memset` recognition), `IVSR` (`ivsr.hpp`: pointer induction variable strength reduction), `IfConvert` (`if_convert.hpp`: branchless triangle/diamond `select`), `TRE` (`tre.hpp`: tail-recursion + additive accumulator elimination), Function & Self-Inlining (`inline.hpp`), `PhiElim`, `CopyCoalesce` (`copy_coalesce.hpp`), and `BlockLayout` (`block_layout.hpp`: hot-cold trace layout) |
| `src/backend/` | Liveness Analysis & Caller/Callee-Saved Linear Scan RegAlloc (`regalloc.hpp` with in-place reuse & Copy coalescing), x86-64 backend (`x86_64/codegen.hpp`: 11-reg leaf pool, frameless leaf, fast 32-bit `divl` with 64-bit `idivq` fallback, PIC-safe `.rodata` O(1) `Switch` jump tables, branchless `cmov` `Select`, 3-address `leaq` `Add`/`Sub`, commutative in-place binary ops, pow2 `Gep` `shlq`, `Gep+Load/Store` addressing fusion, `LNot/ICmp+CondBr` fusion/inversion, imm stores, peephole), and RISC-V 64 backend (`rv64/codegen.hpp`: 12-bit imm ops, frameless leaf, fused/inverted branches, `Select`, `Switch`) |
| `tools/` | `scanner`, `parser`, and `translator` CLI drivers (`-O0..-O3`, `--target=x86_64\|rv64`, `--preprocess`, `--emit-ir\|cfg\|json`) |
| `playground/` | Zero-dependency interactive Compiler Playground (`server.py` + `index.html`) |
| `bench/` | Automated x86-64 benchmark suite comparing `cc98 -O0/-O2/-O3` vs `gcc -O1/-O2` (`make bench`) |
| `docs/` | Architecture and IR specification (`docs/architecture.md`) |
| `test/` | Industry-aligned differential test suite (`test/suite/01_arith`..`06_opt_stress`, `test/negative/`, `run_suite.py`), Csmith-lite differential fuzzer (`fuzz.py`), and legacy end-to-end tests (`run_tests.sh`) |
| `.github/workflows/` | GitHub Actions CI running full differential x86-64 + QEMU RV64 test suite and Csmith-lite fuzzing on every push/PR |

## Benchmarks (`make bench`, Linux x86-64, best of 3 runs, exit-code verified vs `gcc -O2`)

| Benchmark | cc98 -O0 | cc98 -O2 | **cc98 -O3** | gcc -O0 | gcc -O1 | gcc -O2 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fib35` | 54 ins / 47.6ms | 44 ins / 27.2ms | **88 ins / 13.6ms** | 41 ins / 32.2ms | 35 ins / 26.6ms | 320 ins / 10.3ms |
| `primes` | 102 ins / 4.0ms | 78 ins / 3.6ms | **78 ins / 3.6ms** | 56 ins / 3.8ms | 49 ins / 3.8ms | 64 ins / 3.5ms |
| `loop_licm` | 108 ins / 12.8ms | 59 ins / 0.3ms | **59 ins / 0.3ms** | 54 ins / 10.5ms | 37 ins / 0.2ms | 63 ins / 1.9ms |
| `matmul` | 177 ins / 1.6ms | 100 ins / 0.7ms | **100 ins / 0.7ms** | 105 ins / 1.3ms | 64 ins / 0.6ms | 91 ins / 0.5ms |
| `quicksort` | 210 ins / 1.7ms | 157 ins / 1.4ms | **243 ins / 1.4ms** | 134 ins / 1.5ms | 106 ins / 1.2ms | 108 ins / 1.3ms |
| `sieve` | 134 ins / 4.2ms | 77 ins / 1.7ms | **77 ins / 1.6ms** | 72 ins / 4.2ms | 49 ins / 1.9ms | 53 ins / 1.3ms |
| `struct_list` | 105 ins / 5.0ms | 51 ins / 3.3ms | **51 ins / 3.4ms** | 64 ins / 4.3ms | 35 ins / 3.9ms | 26 ins / 3.8ms |
| `vm_switch` | 97 ins / 0.7ms | 54 ins / 0.6ms | **54 ins / 0.6ms** | 61 ins / 0.6ms | 44 ins / 0.4ms | 43 ins / 0.4ms |

**Geometric-mean speedup of `cc98 -O3`**: **2.63x** vs `cc98 -O0`, **2.23x** vs `gcc -O0`, **1.02x** of `gcc -O1`, **1.08x** of `gcc -O2`.

## Feature Status

### Implemented & Verified End-to-End (C99 Core Subset)
- **Literals & Arithmetic**: Decimal/hex/octal integer constants, character literals (`'a'`, `'\n'`, `'\0'`), string literals (`.rodata` `.asciz`, callable with libc `printf`), `+`, `-`, `*`, `/`, `%`, unary `-`/`!`/`~`, bitwise `&`/`|`/`^`, shifts `<<`/`>>`, compound assignments (`+=`, `-=`, etc.), prefix/postfix `++`/`--`
- **Preprocessing**: `--preprocess` runs `gcc -E -P` before parsing (`#define`, `#include`, etc.)
- **Comparisons & Logic**: `<`, `>`, `<=`, `>=`, `==`, `!=`, short-circuit `&&` / `||`, ternary `?:`
- **Control Flow**: `if`/`else`, `switch`/`case`/`default` (with fallthrough & `break`), `while`, `do-while`, `for` (with `break`/`continue`), `goto`/labels, `return`, nested block scopes
- **Types, Functions & Data**: `char*` byte-indexed `i8` loads/stores (`movsbq`/`movb`, `lb`/`sb`), `struct` layout & `.`/`->` member access, `typedef`, System V AMD64 & RV64 LP64 ABI calls (register + stack arguments, recursion, external libc calls), 1D/2D arrays & array parameter decay, global variables, pointers (`&x`, `*p`, `*p = val`)
- **SSA Middle-End (`src/opt/`)**: Cooper-Harvey-Kennedy Dominator Tree + Dominance Frontier, `mem2reg` SSA construction (with address-taken escape detection), `InlinePass` (small non-recursive helper inlining), `LICMPass` (natural loop detection + loop-invariant hoisting), `SimplifyCFG`, `ConstFoldDCE`, Dominator-scoped `GVN`, `PhiElim`, `PassManager` (`-O0/-O1/-O2`, `--print-after-all`, `--pass-stats`)
- **Register Allocation & Multi-Target (`src/backend/`)**: Iterative Liveness Analysis, Linear Scan Register Allocation with separate caller-saved & callee-saved pools (`crossesCall`-aware) and stack spilling (`--dump-regalloc`), fused compare-and-branch (`cmp + jcc` / `blt..bne`), fallthrough jump elimination, and direct physical-register instruction emission for **x86-64** (`%r10-%r11`, `%rbx/%r12-%r15`) and **RISC-V 64** (`--target=rv64`, `t3-t6`, `s1-s11`)
- **Observability & Interactive Playground (`playground/`)**: `--emit-json` full-pipeline trace exporter + zero-dependency web Playground (`make playground`) featuring Pass-by-Pass SSA IR diff, interactive SVG CFG graph, Live Intervals Gantt chart, target assembly viewer, and native x86-64 execution
