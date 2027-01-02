# cc98 Architecture & IR Specification

`cc98` is an observable, SSA-based optimizing C-subset compiler targeting **x86-64** and **RISC-V 64 (RV64)**.

## 1. Compilation Pipeline

```text
Source (.c / .cmm)
  │
  ▼  Frontend (src/frontend/)
AST (Flex + Bison + Type/Scope)
  │
  ▼  IRGen (src/ir/irgen.hpp)
SSA-Ready IR (alloca/load/store + explicit CFG)
  │     ├── --emit-ir   (human-readable textual IR)
  │     ├── --emit-cfg  (Graphviz .dot CFG)
  │     └── IRVerifier  (structural & SSA invariants)
  │
  ▼  Optimization Pipeline (src/opt/, Phase 2)
SSA IR (mem2reg → SimplifyCFG → SCCP → DCE → GVN → LICM → Inline)
  │     └── --print-after-all / --emit-json (pass-by-pass diff)
  │
  ▼  Backend (src/backend/)
Liveness & Register Allocation (Segmented Ranges + Weighted Spilling, Phase 3)
  ├── x86-64 (System V AMD64 ABI, AT&T assembly)
  └── RV64   (LP64D ABI, Phase 3)
```

## 2. IR Design (`src/ir/ir.hpp`)

The IR is a typed, three-address, explicit-CFG intermediate representation modeled after a minimal subset of LLVM IR.

### Hierarchy
- **`Module`**: Owns a list of `GlobalVar`s and `Function`s.
- **`Function`**: Has a name, return type, parameter list (`Operand`s), and an ordered list of `BasicBlock`s (`blocks[0]` is always the entry block).
- **`BasicBlock`**: Has a unique label (`entry`, `if.then0`, `for.cond1`, ...) and a sequence of `Inst`s ending with exactly one **terminator** instruction (`Br`, `CondBr`, `Switch`, `Ret`). Maintains explicit `preds` / `succs` CFG edges.
- **`Inst`**: Produces at most one virtual register (`%0`, `%1`, ...) of `IRType` (`Void`, `I64`, `Ptr`).

### Instruction Set

| Category | Opcode | Textual Form | Semantics |
| :--- | :--- | :--- | :--- |
| **Memory** | `Alloca` | `%x = alloca i64, N` | Allocate `N * 8` bytes on stack; returns address (`Ptr`) |
| | `Load` | `%v = load %ptr` | Load 64-bit value from memory at `%ptr` |
| | `Store` | `store %val, %ptr` | Store 64-bit value `%val` into memory at `%ptr` |
| | `Gep` | `%p = gep %base, %idx, stride` | Compute `%base + %idx * stride` |
| **Arithmetic** | `Add`, `Sub`, `Mul`, `SDiv`, `SRem` | `%r = add %a, %b` | Signed 64-bit arithmetic |
| **Bitwise** | `And`, `Or`, `Xor`, `Shl`, `AShr` | `%r = shl %a, %b` | 64-bit bitwise & arithmetic shift |
| **Unary** | `Neg`, `Not`, `LNot` | `%r = neg %a` | `-a`, `~a`, `!a` (0 or 1) |
| **Compare** | `ICmp` (`lt/le/gt/ge/eq/ne`) | `%r = icmp lt %a, %b` | Produces `0` or `1` (`I64`) |
| **Control Flow** | `Br` | `br %target` | Unconditional branch (terminator) |
| | `CondBr` | `condbr %cond, %t, %f` | Branch to `%t` if `%cond != 0`, else `%f` (terminator) |
| | `Ret` | `ret %val` / `ret void` | Return from function (terminator) |
| **Calls & SSA** | `Call` | `%r = call @fn(%a0, ...)` | Call function `@fn` with arguments |
| | `Phi` | `%r = phi [%v0, %bb0], ...` | SSA merge node (used after `mem2reg` in Phase 2) |
| | `Copy` | `%r = copy %v` | Value copy (used during SSA / phi lowering) |

### Precision and memory effects

Binary32 operations carry an explicit precision flag. The general-purpose register representation uses a binary64 carrier. `F32Round` marks a required rounding point and `F32Pack` / `F32Unpack` convert to and from the calling convention. `UIToFP` and `FPToUI` handle unsigned 64-bit conversion. The x86 backend can keep a chain of compatible loads, arithmetic and stores in scalar XMM registers.

Volatile loads and stores are observable. Promotion, dead-code elimination, memory forwarding and loop-idiom recognition preserve them. Inlining copies the instruction before remapping SSA and CFG references.

### Register allocation

1. Pruned mem2reg builds live-in sets from reads before the first store. Only live merge points receive Phi nodes.
2. After Phi elimination, only register-copy endpoints enter the coalescing interference graph.
3. The allocator computes separate read/write slots and live segments per block. It prioritizes weighted references divided by the square root of live length. Layout back edges estimate loop depth for cost only.
4. A value keeps one register across segments. Other values may use the gaps. At calls, a value can use a callee-saved register, save and restore at the specific calls it crosses, or spill. The x86 backend resolves outgoing argument shuffles and indirect call targets as parallel moves.
5. Scalar XMM candidates must agree on precision at every definition and use, and cannot cross calls. Mixed uses and pressure overflow fall back to GPRs or stack slots.

### IR Verifier Invariants (`src/ir/ir.cpp`)
Every IR transformation can run `verifyModule(mod)` to assert:
1. Every function with a body has at least one basic block (`entry`).
2. Every basic block is non-empty and ends with a terminator (`Br`, `CondBr`, `Switch`, `Ret`), with no terminator in the middle.
3. All branch targets exist within the same function.
4. Every Phi has exactly one incoming value for each CFG predecessor.
5. Every `Phi` instruction appears only at the top of a basic block.
6. Every virtual register operand references a defined instruction or parameter (SSA def-use sanity).

## 3. Phased Implementation Plan

- **Phase 0**: Modular directory layout (`src/frontend/`, `src/ir/`, `src/opt/`, `src/backend/`, `tools/`), clean build & test targets.
- **Phase 1**: SSA-ready IR, `IRPrinter`, `CFGExporter` (`.dot`), `IRVerifier`, `AST -> IR` lowering (`IRGen`), and `IR -> x86-64` lowering with `--emit-ir` / `--emit-cfg` CLI flags.
- **Phase 2**: Dominator tree + `mem2reg` (SSA construction), `PassManager` (`-O0/-O1/-O2`, `--print-after-all`), `SimplifyCFG`, `SCCP`, `DCE`, `GVN`, `LICM`, `Inline`, and benchmarks.
- **Phase 3**: Phi deconstruction, Liveness Analysis, Cost-based register allocation with spilling, and **RV64** backend (`src/backend/rv64/`, tested via `qemu-riscv64`).
- **Phase 4**: Source-location diagnostics (Clang-style carets), `--emit-json` compilation trace export, and interactive Compiler Explorer-style Web Playground.
