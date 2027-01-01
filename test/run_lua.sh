#!/usr/bin/env bash
# Build Lua 5.4 with cc98 (every .c file compiled by cc98, linked with libc/libm) and
# differentially test it against a gcc-built Lua on the smoke scripts.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LUA="$ROOT/test/external/realworld/lua"
OPTS="${OPTS:-O0 O2 O3}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

if [ ! -d "$LUA/src" ]; then
  mkdir -p "$(dirname "$LUA")"
  curl -fsSL https://www.lua.org/ftp/lua-5.4.7.tar.gz -o "$WORK/lua.tgz"
  tar xzf "$WORK/lua.tgz" -C "$WORK" && mv "$WORK/lua-5.4.7" "$LUA"
fi
SRCS=$(ls "$LUA"/src/*.c | grep -v '/luac\.c$')

# gcc reference interpreter
gcc -O0 -w -DLUA_USE_C89 $SRCS -lm -o "$WORK/lua_gcc" 2>/dev/null || { echo "gcc reference build failed"; exit 1; }

fail=0
for opt in $OPTS; do
  asms=""
  for f in $SRCS; do
    b=$(basename "$f" .c)
    if ! "$ROOT/translator" -$opt --preprocess --nostdinc -I "$ROOT/include" -DLUA_USE_C89 \
         -o "$WORK/${b}_$opt.s" "$f" 2> "$WORK/err.txt"; then
      echo "[FAIL] -$opt compile $b.c: $(head -c 200 "$WORK/err.txt")"
      fail=1
      continue 2
    fi
    asms="$asms $WORK/${b}_$opt.s"
  done
  if ! gcc -no-pie $asms -lm -o "$WORK/lua_cc98_$opt" 2> "$WORK/ld.txt"; then
    echo "[FAIL] -$opt link: $(grep -v tmpnam "$WORK/ld.txt" | head -c 300)"
    fail=1
    continue
  fi
  for script in "$ROOT"/test/lua/*.lua; do
    name=$(basename "$script")
    (cd "$(dirname "$script")" && "$WORK/lua_gcc" "$name" > "$WORK/ref.txt" 2>&1; echo "rc=$?" >> "$WORK/ref.txt")
    (cd "$(dirname "$script")" && timeout 60 "$WORK/lua_cc98_$opt" "$name" > "$WORK/out.txt" 2>&1; echo "rc=$?" >> "$WORK/out.txt")
    if diff -q "$WORK/ref.txt" "$WORK/out.txt" > /dev/null; then
      echo "[PASS] lua -$opt $name ($(wc -l < "$WORK/out.txt") lines identical to gcc-built Lua)"
    else
      echo "[FAIL] lua -$opt $name"
      diff "$WORK/ref.txt" "$WORK/out.txt" | head -10
      fail=1
    fi
  done
done
exit $fail
