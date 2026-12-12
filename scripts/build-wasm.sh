#!/usr/bin/env bash
# Reproducible build of LuaJIT (portable C interpreter) for WebAssembly (wasm32).
#
# Usage:
#   scripts/build-wasm.sh [--with-cli] [--assert]
#
# Requires:
#   - Emscripten 7.0.5 (emcc, emar) on PATH or under $EMSDK / ~/emsdk
#   - Host C compiler (gcc or cc) for LuaJIT's buildvm tool
#   - patch, make, sha256sum, gzip

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PINNED_EMSDK_VERSION="7.0.5"
WITH_CLI=0
USE_ASSERT=0

for arg in "$@"; do
  case "$arg" in
    --with-cli) WITH_CLI=1 ;;
    --assert)   USE_ASSERT=1 ;;
    *) echo "Unknown option: $arg" >&2; exit 2 ;;
  esac
done

# Locate Emscripten if not already on PATH.
if ! command -v emcc >/dev/null 2>&1; then
  for dir in "${EMSDK:-}" "$HOME/emsdk" "/opt/emsdk"; do
    if [ -n "$dir" ] && [ -f "$dir/emsdk_env.sh" ]; then
      # shellcheck disable=SC1091
      EMSDK_QUIET=1 source "$dir/emsdk_env.sh"
      break
    fi
  done
fi

if ! command -v emcc >/dev/null 2>&1; then
  echo "Error: emcc not found. Install Emscripten $PINNED_EMSDK_VERSION with emsdk." >&2
  exit 1
fi

EMCC_VER="$(emcc --version | head -n 1)"
echo "Using: $EMCC_VER"
if [[ "$EMCC_VER" != *"$PINNED_EMSDK_VERSION"* ]]; then
  echo "Warning: expected Emscripten $PINNED_EMSDK_VERSION for byte-identical builds." >&2
fi

STAGE="$ROOT/build/wasm-src"
DIST="$ROOT/dist"
rm -rf "$STAGE"
mkdir -p "$STAGE" "$DIST"

# Copy LuaJIT source without .git so the build is identical inside source archives.
cp -r "$ROOT/luajit/src" "$STAGE/src"
cp "$ROOT/luajit/Makefile" "$STAGE/Makefile"
if [ -e "$ROOT/luajit/.git" ]; then
  git -C "$ROOT/luajit" show -s --format=%ct HEAD > "$STAGE/.relver"
elif [ -f "$ROOT/LUAJIT_RELVER" ]; then
  cp "$ROOT/LUAJIT_RELVER" "$STAGE/.relver"
elif [ -f "$ROOT/luajit/.relver" ]; then
  cp "$ROOT/luajit/.relver" "$STAGE/.relver"
fi

# Record .relver for git-less source-archive rebuilds.
if [ -f "$STAGE/.relver" ]; then
  cp "$STAGE/.relver" "$ROOT/LUAJIT_RELVER"
fi

# Apply the minimal generic C target patch and add the C interpreter.
patch -d "$STAGE" -p1 < "$ROOT/patches/luajit-c-target.patch" >/dev/null
cp "$ROOT/src/lj_vm_c.c" "$STAGE/src/lj_vm_c.c"

# Common deterministic compiler flags for wasm32.
WASM_CFLAGS="-O2 -DLUAJIT_USE_SYSMALLOC -sSUPPORT_LONGJMP=wasm -fdebug-prefix-map=$STAGE=/lj"
if [ "$USE_ASSERT" -eq 1 ]; then
  WASM_CFLAGS="$WASM_CFLAGS -DLUA_USE_ASSERT"
fi

HOST_CC_BIN="${HOST_CC:-$(command -v gcc || command -v cc)}"
JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

# Build libluajit.a for wasm32 (and luajit.o if --with-cli).
(
  cd "$STAGE/src"
  make -j"$JOBS" \
    HOST_CC="$HOST_CC_BIN" \
    CC=emcc \
    STATIC_CC=emcc \
    DYNAMIC_CC=emcc \
    TARGET_LD=emcc \
    TARGET_AR="emar rcus" \
    TARGET_STRIP=: \
    TARGET_SYS=Other \
    BUILDMODE=static \
    TARGET_CFLAGS="$WASM_CFLAGS" \
    TARGET_LDFLAGS="-sSUPPORT_LONGJMP=wasm" \
    libluajit.a jit/vmdef.lua
)

# Link the browser/worker/Node ES module library.
COMMON_LINK_FLAGS=(
  -O2
  -sSUPPORT_LONGJMP=wasm
  -sMODULARIZE=1
  -sEXPORT_ES6=1
  -sENVIRONMENT=web,worker,node
  -sFILESYSTEM=1
  -sFORCE_FILESYSTEM=1
  -sALLOW_MEMORY_GROWTH=1
  -sINITIAL_MEMORY=16777216
  -sMEMORY_GROWTH_LINEAR_STEP=2097152
  -sSTACK_SIZE=524288
  -sDYNAMIC_EXECUTION=0
  -sMALLOC=dlmalloc
  -sEXPORTED_FUNCTIONS='["_malloc","_free","_ljw_new","_ljw_close","_ljw_chdir","_ljw_dostring","_ljw_call_global","_ljw_has_result","_ljw_result_ptr","_ljw_result_len","_ljw_error_ptr","_ljw_error_len","_ljw_clear_buffers"]'
  -sEXPORTED_RUNTIME_METHODS='["FS","HEAPU8","HEAPU32"]'
  -Wl,--build-id=none
)

(
  cd "$STAGE/src"
  emcc -O2 -I. -sSUPPORT_LONGJMP=wasm \
    -fdebug-prefix-map="$ROOT"=/repo \
    -c "$ROOT/wasm/luajit_wasm.c" -o luajit_wasm_bridge.o
  emcc "${COMMON_LINK_FLAGS[@]}" \
    luajit_wasm_bridge.o libluajit.a -lm \
    -o "$DIST/luajit_wasm.js"
)

cp "$ROOT/wasm/luajit.js" "$DIST/luajit.js"
cp "$ROOT/wasm/luajit.d.ts" "$DIST/luajit.d.ts"

# Optional: build standalone Node CLI (for running LuaJIT-test-cleanup directly).
if [ "$WITH_CLI" -eq 1 ]; then
  CLI_DIR="$ROOT/build/wasm-cli"
  mkdir -p "$CLI_DIR"
  (
    cd "$STAGE/src"
    emcc $WASM_CFLAGS -I. -c luajit.c -o luajit.o
    emcc -O2 \
      -sSUPPORT_LONGJMP=wasm \
      -sNODERAWFS=1 \
      -sALLOW_MEMORY_GROWTH=1 \
      -sINITIAL_MEMORY=16777216 \
      -sMEMORY_GROWTH_LINEAR_STEP=2097152 \
      -sSTACK_SIZE=524288 \
      -sMALLOC=dlmalloc \
      -sEXIT_RUNTIME=1 \
      -Wl,--build-id=none \
      luajit.o libluajit.a -lm \
      -o "$CLI_DIR/luajit.cjs"
  )
  echo "Built Node CLI: $CLI_DIR/luajit.cjs"
fi

# Verify no eval / new Function in shipped JS.
if grep -En '\beval\s*\(|new\s+Function\b' "$DIST/luajit_wasm.js" "$DIST/luajit.js" >/dev/null 2>&1; then
  echo "ERROR: eval or new Function found in dist/*.js!" >&2
  grep -En '\beval\s*\(|new\s+Function\b' "$DIST/luajit_wasm.js" "$DIST/luajit.js" >&2
  exit 1
fi

# Report sizes and checksums.
RAW_BYTES="$(wc -c < "$DIST/luajit_wasm.wasm")"
GZIP_BYTES="$(gzip -cn9 "$DIST/luajit_wasm.wasm" | wc -c)"
echo "Built dist/luajit_wasm.wasm: $RAW_BYTES bytes raw, $GZIP_BYTES bytes gzip"
(cd "$DIST" && sha256sum luajit_wasm.wasm luajit_wasm.js luajit.js luajit.d.ts)
