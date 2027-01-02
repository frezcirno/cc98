#!/usr/bin/env bash
# 3-Stage Deterministic Self-Hosting Bootstrap for cc98 (src/*.c)
#
# Modes:
#   ./bootstrap.sh              Seed Stage 1 with host C99 compiler (${CC:-gcc}), then self-host
#   ./bootstrap.sh --seed=self  Use existing ./cc98 directly (zero external C compiler invocation)
#
# Verifies:
#   1. Stage 1 -> Stage 2 (compiles pure-C99 src/*.c at -O2)
#   2. Stage 2 -> Stage 3 (self-compiles src/*.c at -O2 using built-in CPP + native ELF64 .o writer)
#   3. Stage 3 -> Stage 4 (re-compiles src/*.c at -O2 using Stage 3 + native ELF64 .o writer)
#   4. 100% bit-for-bit identity across all 14 .s files, all 14 native ELF64 .o files,
#      and the final linked executables (SHA-256 Stage 3 == Stage 4).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

SEED_MODE="cc"
HOST_CC="${CC:-gcc}"
for arg in "$@"; do
  case "$arg" in
    --seed=cc|--seed=gcc) SEED_MODE="cc" ;;
    --seed=self)          SEED_MODE="self" ;;
    *) echo "Usage: $0 [--seed=cc|--seed=self]" >&2; exit 1 ;;
  esac
done

rm -rf build/stage1 build/stage2 build/stage3 build/stage4
mkdir -p build/stage1 build/stage2 build/stage3/asm build/stage3/obj build/stage4/asm build/stage4/obj

SRCS=(src/*.c)

if [[ "$SEED_MODE" == "self" ]]; then
  if [[ ! -x ./cc98 ]]; then
    echo "error: ./cc98 not found; run 'make' or './bootstrap.sh --seed=cc' first" >&2
    exit 1
  fi
  cp -f ./cc98 build/stage1/cc98_seed
else
  echo "=== [Stage 1] Building seed compiler from src/*.c with host C99 compiler ($HOST_CC) ==="
  "$HOST_CC" -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter \
    "${SRCS[@]}" -o build/stage1/cc98_seed
fi
SEED_BIN="$ROOT/build/stage1/cc98_seed"

echo "=== [Stage 1 -> Stage 2] Compiling src/*.c with $SEED_BIN ==="
"$SEED_BIN" -O2 "${SRCS[@]}" -o build/stage2/cc98

echo "=== [Stage 2 -> Stage 3] Self-compiling src/*.c (-O2 --native-obj, zero GNU as) ==="
for f in "${SRCS[@]}"; do
  b="$(basename "$f" .c)"
  ./build/stage2/cc98 -O2 -S "$f" -o "build/stage3/asm/$b.s"
  ./build/stage2/cc98 -O2 -c --native-obj "$f" -o "build/stage3/obj/$b.o"
done
./build/stage2/cc98 build/stage3/obj/*.o -o build/stage3/cc98

echo "=== [Stage 3 -> Stage 4] Fixed-point verification (-O2 --native-obj, zero GNU as) ==="
for f in "${SRCS[@]}"; do
  b="$(basename "$f" .c)"
  ./build/stage3/cc98 -O2 -S "$f" -o "build/stage4/asm/$b.s"
  ./build/stage3/cc98 -O2 -c --native-obj "$f" -o "build/stage4/obj/$b.o"
done
./build/stage3/cc98 build/stage4/obj/*.o -o build/stage4/cc98

echo "=== Verifying Bit-for-Bit Reproducibility (Stage 3 vs Stage 4) ==="
diff -qr build/stage3/asm build/stage4/asm
diff -qr build/stage3/obj build/stage4/obj

HASH3="$(sha256sum build/stage3/cc98 | awk '{print $1}')"
HASH4="$(sha256sum build/stage4/cc98 | awk '{print $1}')"
echo "  Stage 3 SHA-256: $HASH3"
echo "  Stage 4 SHA-256: $HASH4"

if [[ "$HASH3" != "$HASH4" ]]; then
  echo "BOOTSTRAP FAILED: Stage 3 and Stage 4 binaries differ!" >&2
  exit 1
fi

cp -f build/stage3/cc98 cc98
cp -f build/stage3/cc98 translator
echo "=== Bootstrap SUCCEEDED: Self-hosted pure-C99 ./cc98 & ./translator installed ($(du -h cc98 | awk '{print $1}')) ==="
