# Changes on top of LuaJIT

This repository tracks upstream LuaJIT `v2.1` as a git submodule in `luajit/`
at commit `b82d612fe6d4d9901e63cb9fb9d7ddd201b03180` (`LuaJIT 2.1.1795877850`).

The `luajit/` submodule is unmodified. At build time, `scripts/build-wasm.sh`
stages a copy of `luajit/src`, applies `patches/luajit-c-target.patch`, and
copies `src/lj_vm_c.c` into the staged source tree.

## Patch summary (`patches/luajit-c-target.patch`)

The patch adds a generic portable C interpreter target (`LJ_TARGET_GENERIC` /
`LJ_ARCH_GENERIC`) with minimal changes (7 files, +109 / -5 lines):

- `src/lj_arch.h`: Define `LUAJIT_ARCH_GENERIC`, `LJ_ARCH_GENERIC`,
  `LJ_TARGET_GENERIC`, and `LJ_ARCH_NAME` (`"wasm32"` on Emscripten/Wasm,
  `"generic"` otherwise). Disable JIT (`LJ_HASJIT 0`), FFI (`LJ_HASFFI 0`),
  dual-number mode (`LJ_DUALNUM 0`), and native unwinding (`LJ_NO_UNWIND 1`).
  Detect 32-bit vs 64-bit pointers so the same C target builds natively on
  Linux x64 (both GC64 and non-GC64) and on `wasm32`.
- `src/lj_frame.h`: Export `lj_vm_c_setpc` helper for frame PC updates in C.
- `src/lj_vm.h`: Declare C interpreter entry points and helper symbols when
  `LJ_TARGET_GENERIC` is active.
- `src/lj_prng.c`: Use portable C rotate helpers when compiling for
  `LJ_TARGET_GENERIC`.
- `src/host/buildvm.c`: Add `-m cdef` / generic target handling and skip the
  host pointer-size check when `LJ_TARGET_GENERIC` is enabled (the generic C
  target emits no struct offsets in `buildvm`).
- `src/host/buildvm_lib.c`: Generate C fast-function dispatch IDs and
  fallbacks compatible with `src/lj_vm_c.c`.
- `src/Makefile`: Select `lj_vm_c.o` instead of `lj_vm.o` when building the
  generic C target, and skip DynASM generation.

## Added files

- `src/lj_vm_c.c`: Portable C implementation of the LuaJIT
  interpreter (`lj_vm_call`, `lj_vm_pcall`, `lj_vm_cpcall`, `lj_vm_resume`,
  `lj_vm_unwind_c`, `lj_vm_unwind_ff`, and all bytecode instructions,
  fast-function dispatch, metamethod continuations, coroutines, varargs,
  tail calls, and debug hooks). Supports both `LJ_FR2=0` (32-bit non-GC64)
  and `LJ_FR2=1` (64-bit GC64).
- `wasm/luajit_wasm.c`: Thin C bridge exporting state lifecycle, virtual
  filesystem `chdir`, `doString`, and string-based global function calls.
- `wasm/luajit.js` and `wasm/luajit.d.ts`: Minimal typed ES module wrapper
  for browsers, Web Workers, and Node.js.

## Updating the LuaJIT pin

1. Update the submodule: `git -C luajit fetch origin v2.1 && git -C luajit checkout <commit>`
2. Test applying `patches/luajit-c-target.patch` and run native + Wasm tests.
3. Run `scripts/build-wasm.sh` to refresh `LUAJIT_RELVER`, `dist/`, and
   `CHECKSUMS.sha256`.
