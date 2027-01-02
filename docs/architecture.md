# cc98 Architecture & IR Specification

`cc98` is a self-contained, observable, SSA-based optimizing C99 compiler targeting **x86-64 (System V AMD64)** and **RISC-V 64 (LP64D)**, featuring a built-in C99 preprocessor, standard header sysroot (`include/`), and drop-in GCC-compatible CLI driver (`./cc98`).

## 1. Compilation Pipeline

```text
Source (.c / .cmm)
  │
  ▼  Built-in Token-Stream C99 Lexer & Preprocessor (src/lexer.c + src/cpp.c, or -E)
Preprocessed C99 Token Stream (#include, #define/#, ##, __VA_ARGS__, #if, #pragma once/push_macro)
  │
  ▼  Recursive-Descent Frontend (src/parse.c + src/type.c)
Typed AST + LP64 Type/Layout System (structs, packed/aligned attributes, bit-fields, initializers)
  │
  ▼  IRGen (src/irgen.c)
SSA-Ready IR (alloca/dynalloca/load/store + explicit CFG + target ABI lowering)
  │     ├── --emit-ir   (human-readable textual IR)
  │     ├── --emit-cfg  (Graphviz .dot CFG)
  │     └── IRVerifier  (structural & SSA invariants verified after every pass)
  │
  ▼  SSA Optimization Pipeline (src/opt_ssa.c + src/opt_loop.c, -O1 / -O2 / -O3)
SROA → Pruned Mem2Reg → SimplifyCFG → Inline → SCCP → MemOpt → GVN → LICM
  → LoopRotate → LoopIdiom → IVSR → LoopUnroll (-O3) → IfConvert → TRE (-O3) → ConstFoldDCE
  │     └── --print-after-all / --pass-stats / --emit-json
  │
  ▼  SSA Deconstruction & Backend (src/opt_ssa.c + src/regalloc.c + src/codegen_*.c)
PhiElim → CopyCoalesce → BlockLayout → Segmented Cost-Based Register Allocation
  ├── x86-64 (System V AMD64 ABI, 11 GPRs + 14 scalar XMM registers, AT&T assembly)
  └── RV64   (RISC-V LP64D hardware FP & aggregate ABI)
  │
  ▼  Assembler / Native ELF64 Object Writer (`src/elf64_x64.c`, `--native-obj` default) & Linker Driver
ELF64 Relocatable Object (`.o`) or Native Executable
```

### Pure-C99 Self-Hosting & Native ELF64 Object Writer (`src/`)

`src/` is a complete, zero-dependency, self-hosting pure-C99 implementation of the entire compiler pipeline with **100% bit-for-bit reproducible 3-stage bootstrap (`Stage 3 == Stage 4`)**:
- **ASLR-Deterministic Data Structures (`src/base.c`)**: Bump-pointer `Arena`, FNV-1a open-addressing `StrMap`, and dense integer `vreg` / `bb->id` bitvectors guarantee zero pointer-address hash iteration nondeterminism across stages.
- **In-Memory Token-Stream Frontend (`src/lexer.c`, `src/cpp.c`, `src/type.c`, `src/parse.c`)**: Preprocesses `#include`, `#define`/`#`/`##`/`__VA_ARGS__`, Prosser hide-sets, and `#if` expressions directly on token lists (no temporary files), feeding a hand-written recursive-descent C99 parser & LP64 layout engine.
- **Native x86-64 Machine-Code Encoder & ELF64 `.o` Serializer (`src/elf64_x64.c`)**: Encodes all GPR, ModRM/SIB/REX, RIP-relative, conditional branch/cmov/setcc, and SSE/SSE2 scalar floating-point instructions directly into 12-section ELF64 relocatable objects (`.text`, `.data`, `.rodata`, `.bss`, `.note.GNU-stack`, `.symtab`, `.strtab`, `.rela.text`, `.rela.data`, `.rela.rodata`, `.shstrtab`) with `R_X86_64_64`, `R_X86_64_PC32` (including cross-section PIC `.rodata` jump tables), and `R_X86_64_PLT32` relocations — eliminating any runtime dependency on GNU `as`.

## 2. IR Design (`src/cc98.h` & `src/ir.c`)

The IR is a typed, three-address, explicit-CFG intermediate representation modeled after a minimal subset of LLVM IR.

### Hierarchy
- **`Module`**: Owns static data (`GlobalVar`s with byte/relocation initializers and string literals) and `Function`s.
- **`Function`**: Has a name, return metadata (`retType`, `retFloat`, `ret2`, `isVariadic`, `isStatic`), `Param` list (with ABI register/stack/extension classification), and an ordered list of `BasicBlock`s (`blocks[0]` is always `entry`).
- **`BasicBlock`**: Has a unique label and a sequence of `Inst`s ending with exactly one **terminator** (`Br`, `CondBr`, `Switch`, `Ret`). Maintains explicit `preds` / `succs` CFG edges.
- **`Inst`**: Produces at most one virtual register (`%0`, `%1`, ...) of `IRType` (`Void`, `I64`, `Ptr`).

### Instruction Set

| Category | Opcode | Textual Form | Semantics |
| :--- | :--- | :--- | :--- |
| **Memory** | `Alloca` | `%x = alloca i64, N, align A` | Fixed entry-block stack allocation (`N * 8` bytes, alignment `A`) |
| | `DynAlloca` | `%p = dynalloca %bytes` | Dynamic runtime 16-byte-aligned stack allocation (`alloca` / `__builtin_alloca`) |
| | `Load` | `%v = load [volatile] %ptr` | Width/sign/float32-aware memory load (`1/2/4/8` bytes) |
| | `Store` | `store [volatile] %val, %ptr` | Width/float32-aware memory store (`1/2/4/8` bytes) |
| | `Gep` | `%p = gep %base, %idx, stride` | Address calculation `%base + %idx * stride` |
| **Integer** | `Add`, `Sub`, `Mul`, `SDiv`, `SRem`, `UDiv`, `URem` | `%r = add %a, %b` | 64-bit signed/unsigned integer arithmetic |
| **Bitwise** | `And`, `Or`, `Xor`, `Shl`, `AShr`, `LShr` | `%r = lshr %a, %b` | 64-bit bitwise operations & arithmetic/logical shifts |
| **Unary** | `Neg`, `Not`, `LNot` | `%r = neg %a` | `-a`, `~a`, `!a` (`0` or `1`) |
| **Floating-Point** | `FAdd`, `FSub`, `FMul`, `FDiv`, `FNeg` | `%r = fmul [f32] %a, %b` | IEEE-754 `binary64` / `binary32` (`fp32`) arithmetic |
| **Conversions** | `SIToFP`, `UIToFP`, `FPToSI`, `FPToUI` | `%r = sitofp [f32] %a` | Signed/unsigned integer ↔ floating-point conversions |
| | `F32Round`, `F32Pack`, `F32Unpack` | `%r = f32.round %a` | Explicit `binary32` rounding and ABI bit-packing |
| **Compare & Select** | `ICmp`, `FCmp` | `%r = icmp lt %a, %b` | Integer (signed/unsigned) & IEEE-754 unordered-aware comparisons |
| | `Select` | `%r = select %c, %t, %f` | Branchless conditional value selection (`cmov` on x86-64) |
| **Control Flow** | `Br`, `CondBr`, `Switch`, `Ret` | `switch %v, %def [...]` | Unconditional/conditional branches, O(1) PIC jump tables, 1- or 2-reg return |
| **Calls & Varargs** | `Call`, `CallRet2`, `VaStart` | `%r = call @fn(...)` | Direct/indirect calls, second 8-byte aggregate return extraction, `va_start` |
| **SSA** | `Phi`, `Copy` | `%r = phi [%v0, %bb0], ...` | Pruned SSA merge nodes and post-SSA parallel-move copies |

### Calling Conventions, Precision & Attributes

- **Floating-Point Precision**: `binary32` operations carry `fp32 = true` while values in GPRs use a `binary64` bit-pattern carrier; `F32Round` preserves C99 narrowing cast precision, and `F32Pack` / `F32Unpack` marshal raw 32-bit float bits across ABI boundaries.
- **Aggregate ABI Parity**:
  - **x86-64 System V AMD64**: Eightbyte classification (`INTEGER` / `SSE` / `MEMORY`), 2-register struct returns (`%rax`/`%rdx`/`%xmm0`/`%xmm1` via `CallRet2`), and hidden `sret` pointer for `>16B` aggregates.
  - **RISC-V 64 LP64D**: Hardware floating-point aggregate flattening (`{float}` → `fa0`, `{float, float}` → `fa0, fa1` with NaN-boxing, `{float, int}` → `fa0, a0` with sign-extension), automatic integer-chunk fallback when FP registers are exhausted or variadic, and caller-copied indirect pointer passing for `>16B` aggregates.
- **Layout & Attributes**: Supports C11 `_Alignas`/`_Alignof`, GNU `__attribute__((aligned(N)))` on structs/fields/typedefs/variables, and `__attribute__((packed))` (including bit-stream packed bit-fields straddling byte boundaries), while explicitly rejecting ABI/SIMD-altering attributes (`vector_size`, `mode`, inline `asm`) with clean diagnostics.
- **Observable Memory**: `volatile` loads/stores are preserved across `SROA`, `Mem2Reg`, `ConstFoldDCE`, `MemOpt`, `LoopIdiom`, and `Inline`.

### Middle-End Optimization Highlights (`src/opt_ssa.c` & `src/opt_loop.c`)

1. **`SROA` + Pruned `Mem2Reg`**: Splits non-escaping constant-offset local structs into scalar slots before dominance-frontier SSA promotion so local aggregate fields live directly in registers.
2. **`Inline` & `TRE`**: Inlines small helpers (plus bounded self-recursive unrolling at `-O3`) and converts tail recursion (including additive accumulators) into loops.
3. **`SCCP`, `GVN` & `MemOpt`**: Sparse conditional constant propagation across control-flow edges, dominator-scoped value numbering, block-local store-to-load forwarding, and dead store elimination.
4. **Loop Pipeline (`LICM` → `LoopRotate` → `LoopIdiom` → `IVSR` → `LoopUnroll`)**: Hoists loop-invariant expressions, pure calls, and global addresses; rotates loops into `do-while` preheader form; recognizes byte-zeroing loops into `memset`; strength-reduces array indexing; and unrolls constant-trip inner loops (`full` or `4x`/`2x`) at `-O3`.

### Register Allocation (`src/regalloc.c`)

1. Computes segmented live ranges (allowing lifetime holes to be reused by non-overlapping virtual registers) and loop-depth-weighted spill costs.
2. Allocates across **11 GPRs** (`%r10`, `%r11`, `%r8`, `%r9`, `%rsi`, `%rdi`, `%rbx`, `%r12`..`%r15`) and **14 scalar XMM registers** (`%xmm2`..`%xmm15` covering FP loads/stores, arithmetic, `FNeg`, `FCmp`, `SIToFP`/`UIToFP`, and `FPToSI`/`FPToUI`) on x86-64, and **15 GPRs** (`t3`..`t6`, `s1`..`s11`) on RV64.
3. Chooses per-vreg between callee-saved registers, selective caller-save around crossed call sites (`saveAtCall`), or stack spilling, and resolves outgoing call arguments via cycle-safe parallel moves.

### IR Verifier Invariants (`src/ir.c`)
`PassManager` runs `verifyModule(mod)` after `IRGen` and after every optimization pass to assert:
1. Every defined function has a non-empty `entry` block.
2. Every basic block ends with a single terminator (`Br`, `CondBr`, `Switch`, `Ret`) and contains no interior terminators.
3. All branch targets belong to the enclosing function.
4. Every `Phi` appears at the start of its block and matches the exact CFG predecessor set.
5. Every virtual register use references a valid dominating/defined instruction or function parameter.
