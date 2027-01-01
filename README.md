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

### Running End-to-End Tests

```bash
make test
```

`test/run_tests.sh` compiles test programs with `./translator`, assembles and links them with `gcc`, executes the resulting native binaries, and checks exit codes.

## Project Structure

| File / Directory | Description |
| :--- | :--- |
| `src/frontend/` | Flex lexer (`lexer.l`), Bison C11 grammar (`parser.ypp` with `typedef` tracking), AST (`ast.hpp`, `ast_printer.hpp`), type system (`type.hpp`), and `Sema` (`sema.hpp`: struct layouts, typedefs, const eval) |
| `src/ir/` | SSA-ready IR (`ir.hpp`/`ir.cpp`), `AST -> IR` lowering (`irgen.hpp`), CFG `.dot` & JSON trace exporter (`json_export.hpp`), and `IRVerifier` |
| `src/opt/` | `PassManager`, Dominator Tree (`dom.hpp`), `mem2reg`, `SimplifyCFG`, `ConstFoldDCE`, `GVN`, and `PhiElim` |
| `src/backend/` | Liveness Analysis & Linear Scan RegAlloc (`regalloc.hpp`), x86-64 backend (`x86_64/codegen.hpp`), and RISC-V 64 backend (`rv64/codegen.hpp`) |
| `tools/` | `scanner`, `parser`, and `translator` CLI drivers |
| `playground/` | Zero-dependency interactive Compiler Playground (`server.py` + `index.html`) |
| `docs/` | Architecture and IR specification (`docs/architecture.md`) |
| `test/` | Sample `.cmm` inputs and `run_tests.sh` end-to-end test suite (34 checks) |

## Feature Status

### Implemented & Verified End-to-End (C99 Core Subset)
- **Literals & Arithmetic**: Decimal/hex/octal integer constants, string literals (`.rodata` `.asciz`, callable with libc `printf`), `+`, `-`, `*`, `/`, `%`, unary `-`/`!`/`~`, bitwise `&`/`|`/`^`, shifts `<<`/`>>`, compound assignments (`+=`, `-=`, etc.), prefix/postfix `++`/`--`
- **Comparisons & Logic**: `<`, `>`, `<=`, `>=`, `==`, `!=`, short-circuit `&&` / `||`, ternary `?:`
- **Control Flow**: `if`/`else`, `switch`/`case`/`default` (with fallthrough & `break`), `while`, `do-while`, `for` (with `break`/`continue`), `goto`/labels, `return`, nested block scopes
- **Types, Functions & Data**: `struct` layout & `.`/`->` member access, `typedef`, System V AMD64 & RV64 LP64 ABI calls (register + stack arguments, recursion, external libc calls), 1D/2D arrays & array parameter decay, global variables, pointers (`&x`, `*p`, `*p = val`)
- **SSA Middle-End (`src/opt/`)**: Cooper-Harvey-Kennedy Dominator Tree + Dominance Frontier, `mem2reg` SSA construction (with address-taken escape detection), `SimplifyCFG`, `ConstFoldDCE` (constant folding, algebraic identities, trivial phi & copy propagation, DCE), Dominator-scoped `GVN` (with commutativity normalization), `PhiElim` (critical edge splitting + cycle-safe parallel copy lowering), `PassManager` (`-O0/-O1/-O2`, `--print-after-all`, `--pass-stats`)
- **Register Allocation & Multi-Target (`src/backend/`)**: Iterative Liveness Analysis, Linear Scan Register Allocation with stack spilling (`--dump-regalloc`), direct physical-register instruction emission for **x86-64** (`%rbx/%r12-%r15`) and **RISC-V 64** (`--target=rv64`, `s1-s11`)
- **Observability & Interactive Playground (`playground/`)**: `--emit-json` full-pipeline trace exporter + zero-dependency web Playground (`make playground`) featuring Pass-by-Pass SSA IR diff, interactive SVG CFG graph, Live Intervals Gantt chart, target assembly viewer, and native x86-64 execution
