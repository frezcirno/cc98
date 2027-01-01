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

# 3. Inspect IR or export Graphviz CFG
./translator --emit-ir test/inputs/D-1.cmm
./translator --emit-cfg test/inputs/D-1.cmm | dot -Tsvg -o cfg.svg

# 4. Compile to x86-64 assembly, link with gcc, and run
./translator -o out.s test/inputs/D-1.cmm
gcc out.s -o out
./out
echo $?   # 76
```

### Running End-to-End Tests

```bash
make test
```

`test/run_tests.sh` compiles test programs with `./translator`, assembles and links them with `gcc`, executes the resulting native binaries, and checks exit codes.

## Project Structure

| File / Directory | Description |
| :--- | :--- |
| `lexer.l`, `scanner.cpp` | Flex lexical specification (decimal/hex/octal integers, floats, strings, C11 keywords) and standalone scanner driver |
| `parser.ypp`, `parser.cpp` | Bison C11-style grammar and standalone AST printer driver |
| `ast.hpp`, `ast.cpp`, `ast_printer.hpp`, `c2.hpp` | AST node hierarchy, RTTI helpers (`isa`/`cast`/`dyn_cast`), and tree printer |
| `type.hpp`, `type.cpp` | Type system, `Symbol`, `Value`, and lexical `ScopeManager` |
| `translator.hpp`, `translator.cpp` | Visitor-based semantic analysis and code generation driver |
| `backend.hpp`, `x86.hpp` | Abstract `AsmHelper` interface and x86-64 AT&T backend with ref-counted scratch registers |
| `ir.hpp` | Early-stage IR opcode definitions (WIP, not yet wired into codegen) |
| `mips.hpp`, `mips.cpp` | Legacy MIPS writer (unused in current build) |
| `test/` | Sample `.cmm` test inputs and `run_tests.sh` end-to-end test suite |

## Feature Status

### Implemented & Verified End-to-End
- **Literals & Arithmetic**: Decimal/hex/octal integer constants, `+`, `-`, `*`, `/`, `%`, unary `-`/`!`/`~`, bitwise `&`/`|`/`^`, shifts `<<`/`>>`, compound assignments (`+=`, `-=`, etc.), prefix/postfix `++`/`--`
- **Comparisons & Logic**: `<`, `>`, `<=`, `>=`, `==`, `!=`, short-circuit `&&` / `||`, ternary `?:`
- **Control Flow**: `if`/`else`, `while`, `do-while`, `for` (with `break`/`continue`), `goto`/labels, `return`, nested block scopes
- **Functions**: System V AMD64 ABI calls (6 register arguments + stack arguments for 7+, 16-byte stack alignment, caller-saved live register preservation, recursion)
- **Pointers**: Address-of (`&x`), dereference load (`*p`) and store (`*p = val`), pass-by-pointer

### Known Limitations / WIP
- No C preprocessor (`#include`, `#define`, etc.)
- No register spilling yet (expressions requiring >6 simultaneous scratch registers will exhaust the register pool)
- Floating-point codegen, `typedef` lookup, `switch`/`case` dispatch, `struct`/`union` member access (`.` / `->`), nested initializers (`{...}`), and multi-dimensional array indexing codegen are not yet implemented
- `ir.hpp` intermediate representation is a skeleton and not yet connected to the translation pipeline
