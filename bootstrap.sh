#!/usr/bin/env bash
# 3-Stage Deterministic Self-Hosting Bootstrap for cc98 (csrc/*.c)
#
# Modes:
#   ./bootstrap.sh              Use in-repo Stage 1 C++ compiler (build/stage1/cc98)
#   ./bootstrap.sh --seed=gcc   Bootstrap directly from host C99 compiler (zero g++/Flex/Bison)
#
# Verifies:
#   1. Stage 1 -> Stage 2 (compiles pure-C99 csrc/*.c at -O2)
#   2. Stage 2 -> Stage 3 (self-compiles csrc/*.c at -O2 using built-in CPP + native ELF64 .o writer)
#   3. Stage 3 -> Stage 4 (re-compiles csrc/*.c at -O2 using Stage 3 + native ELF64 .o writer)
#   4. 100% bit-for-bit identity across all 14 .s files, all 14 native ELF64 .o files,
#      and the final linked executables (SHA-256 Stage 3 == Stage 4).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

SEED_MODE="stage1"
HOST_CC="${CC:-gcc}"
for arg in "$@"; do
  case "$arg" in
    --seed=gcc|--seed=cc) SEED_MODE="cc" ;;
    --seed=stage1)        SEED_MODE="stage1" ;;
    *) echo "Usage: $0 [--seed=stage1|--seed=gcc]" >&2; exit 1 ;;
  esac
done

rm -rf build/stage2 build/stage3 build/stage4
mkdir -p build/stage1 build/stage2 build/stage3/asm build/stage3/obj build/stage4/asm build/stage4/obj

CSRCS=(csrc/*.c)

if [[ "$SEED_MODE" == "cc" ]]; then
  echo "=== [Stage 1] Building seed compiler from csrc/*.c with host C99 compiler ($HOST_CC) ==="
  "$HOST_CC" -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter \
    "${CSRCS[@]}" -o build/stage1/cc98_seed
  SEED_BIN="$ROOT/build/stage1/cc98_seed"
else
  if [[ ! -x build/stage1/cc98 ]]; then
    echo "=== [Stage 1] Building C++17 seed compiler (make stage1) ==="
    make stage1
  fi
  SEED_BIN="$ROOT/build/stage1/cc98"
fi

echo "=== [Stage 1 -> Stage 2] Compiling csrc/*.c with $SEED_BIN ==="
"$SEED_BIN" -O2 "${CSRCS[@]}" -o build/stage2/cc98

echo "=== [Stage 2 -> Stage 3] Self-compiling csrc/*.c (-O2 --native-obj, zero GNU as) ==="
for f in "${CSRCS[@]}"; do
  b="$(basename "$f" .c)"
  ./build/stage2/cc98 -O2 -S "$f" -o "build/stage3/asm/$b.s"
  ./build/stage2/cc98 -O2 -c --native-obj "$f" -o "build/stage3/obj/$b.o"
done
./build/stage2/cc98 build/stage3/obj/*.o -o build/stage3/cc98

echo "=== [Stage 3 -> Stage 4] Fixed-point verification (-O2 --native-obj, zero GNU as) ==="
for f in "${CSRCS[@]}"; do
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
