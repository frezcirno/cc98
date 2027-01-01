#!/usr/bin/env bash
# Survey: compile every Lua 5.4 source file with cc98 and report the first error per file.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LUA="$ROOT/test/external/realworld/lua/src"
OPT="${OPT:--O0}"
ok=0; fail=0
for f in "$LUA"/*.c; do
  b=$(basename "$f")
  [ "$b" = "luac.c" ] && continue
  r=$("$ROOT/translator" $OPT --preprocess --nostdinc -I "$ROOT/include" -DLUA_USE_C89 -o "/tmp/cc98_lua_${b%.c}.s" "$f" 2>&1 | head -2 | tr '\n' ' ')
  if [ -z "$r" ]; then ok=$((ok+1)); echo "OK   $b"; else fail=$((fail+1)); echo "FAIL $b: ${r:0:200}"; fi
done
echo "compiled: $ok ok, $fail failed"
