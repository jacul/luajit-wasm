#!/usr/bin/env bash
# Build native reference LuaJIT and the portable C interpreter on the host
# (both 64-bit GC64 and 32-bit-layout non-GC64 modes with assertions).
#
# Usage:
#   scripts/build-native.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

stage_luajit() {
  local dst="$1"
  local apply_patch="$2"
  rm -rf "$dst"
  mkdir -p "$dst"
  cp -r "$ROOT/luajit/src" "$dst/src"
  cp -r "$ROOT/luajit/dynasm" "$dst/dynasm"
  cp "$ROOT/luajit/Makefile" "$dst/Makefile"
  if [ -e "$ROOT/luajit/.git" ]; then
    git -C "$ROOT/luajit" show -s --format=%ct HEAD > "$dst/.relver"
  elif [ -f "$ROOT/LUAJIT_RELVER" ]; then
    cp "$ROOT/LUAJIT_RELVER" "$dst/.relver"
  fi
  if [ "$apply_patch" = "1" ]; then
    patch -d "$dst" -p1 < "$ROOT/patches/luajit-c-target.patch" >/dev/null
    cp "$ROOT/src/lj_vm_c.c" "$dst/src/lj_vm_c.c"
  fi
}

echo "=== Building reference native LuaJIT (build/ref/src/luajit) ==="
stage_luajit "$ROOT/build/ref" 0
make -C "$ROOT/build/ref/src" -j"$JOBS" luajit >/dev/null

echo "=== Building portable C interpreter, GC64 (build/native-gc64/src/luajit) ==="
stage_luajit "$ROOT/build/native-gc64" 1
make -C "$ROOT/build/native-gc64/src" -j"$JOBS" \
  TARGET_CFLAGS="-DLUAJIT_TARGET=LUAJIT_ARCH_GENERIC -DLUA_USE_ASSERT" \
  luajit >/dev/null

echo "=== Building portable C interpreter, non-GC64 (build/native-nogc64/src/luajit) ==="
stage_luajit "$ROOT/build/native-nogc64" 1
make -C "$ROOT/build/native-nogc64/src" -j"$JOBS" \
  TARGET_CFLAGS="-DLUAJIT_TARGET=LUAJIT_ARCH_GENERIC -DLUA_USE_ASSERT" \
  XCFLAGS="-DLUAJIT_DISABLE_GC64" \
  luajit >/dev/null

echo "Built:"
echo "  $ROOT/build/ref/src/luajit"
echo "  $ROOT/build/native-gc64/src/luajit"
echo "  $ROOT/build/native-nogc64/src/luajit"
