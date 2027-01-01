#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
EXT_DIR="$ROOT_DIR/test/external"
mkdir -p "$EXT_DIR"

echo "=== [1/2] Fetching c-testsuite (portable C compiler test suite) ==="
if [ ! -d "$EXT_DIR/c-testsuite/.git" ]; then
    git clone --depth=1 https://github.com/c-testsuite/c-testsuite.git "$EXT_DIR/c-testsuite"
else
    echo "c-testsuite already present."
fi

echo "=== [2/2] Sparse-fetching LLVM test-suite (gcc-c-torture/execute + Regression/C) ==="
if [ ! -d "$EXT_DIR/llvm-test-suite/.git" ]; then
    git clone --depth=1 --filter=blob:none --sparse \
        https://github.com/llvm/llvm-test-suite.git "$EXT_DIR/llvm-test-suite"
    git -C "$EXT_DIR/llvm-test-suite" sparse-checkout set \
        SingleSource/Regression/C
else
    echo "llvm-test-suite already present."
fi

echo "Done! Counts:"
echo -n "  c-testsuite:            "; find "$EXT_DIR/c-testsuite/tests/single-exec" -name '*.c' | wc -l
echo -n "  gcc-c-torture/execute:  "; find "$EXT_DIR/llvm-test-suite/SingleSource/Regression/C/gcc-c-torture/execute" -name '*.c' | wc -l
echo -n "  llvm Regression/C:      "; find "$EXT_DIR/llvm-test-suite/SingleSource/Regression/C" -maxdepth 1 -name '*.c' | wc -l
