# luajit-wasm

[![CI](https://github.com/jacul/luajit-wasm/actions/workflows/ci.yml/badge.svg)](https://github.com/jacul/luajit-wasm/actions/workflows/ci.yml)
[![npm](https://img.shields.io/npm/v/luajit-wasm)](https://www.npmjs.com/package/luajit-wasm)

`luajit-wasm` compiles LuaJIT 2.1 to WebAssembly (`wasm32`) using a portable C
interpreter (`src/lj_vm_c.c`) and a minimal patch on top of upstream LuaJIT.

It runs LuaJIT bytecode and LuaJIT 3.0 backported syntax (`+=`, `..=`, `?.`,
`??`, `continue`, `|x| -> expr`, bitwise operators, and more) in browsers, Web
Workers, and Node.js with results identical to native `luajit -joff`.

- **License:** MIT (same as LuaJIT). See `LICENSE` and `NOTICE`.
- **Mode:** Interpreter only (JIT and FFI are compiled out).
- **Target:** 32-bit non-GC64 (`wasm32`), single-number mode.
- **CSP fit:** No `eval` or `new Function` at run time. Only
  `'wasm-unsafe-eval'` is needed in Content Security Policy.
- **Size:** `282,568 bytes` raw (`123,427 bytes` gzip).
- **Pinned upstream LuaJIT:** `v2.1` commit
  `b82d612fe6d4d9901e63cb9fb9d7ddd201b03180` (`LuaJIT 2.1.1795877850`).
- **Pinned Emscripten:** `7.0.5`.

## Install

```bash
npm install luajit-wasm
```

Prebuilt WebAssembly artifacts and checksums are also attached to each
[GitHub Release](https://github.com/jacul/luajit-wasm/releases).

## Requirements (building from source)

- Linux or macOS host with a C compiler (`gcc` or `cc`), `make`, `patch`,
  `gzip`, and `sha256sum`
- Node.js 18 or later
- Emscripten `7.0.5` installed via `emsdk`:

```bash
git clone https://github.com/emscripten-core/emsdk.git ~/emsdk
~/emsdk/emsdk install 7.0.5
~/emsdk/emsdk activate 7.0.5
source ~/emsdk/emsdk_env.sh
```

## Build (reproducible)

Clone with submodules and run the build script:

```bash
git clone --recurse-submodules https://github.com/jacul/luajit-wasm.git
cd luajit-wasm
scripts/build-wasm.sh
```

Outputs are written to `dist/`:

- `dist/luajit_wasm.wasm` (282,568 bytes raw, 123,427 bytes gzip)
- `dist/luajit_wasm.js` (Emscripten ES module loader)
- `dist/luajit.js` (typed JS API wrapper)
- `dist/luajit.d.ts` (TypeScript declarations)

Verify SHA-256 checksums against `CHECKSUMS.sha256`:

```bash
(cd dist && sha256sum -c ../CHECKSUMS.sha256)
```

Pass `--with-cli` to also build a standalone Node CLI (`build/wasm-cli/luajit.cjs`)
for running Lua scripts and the LuaJIT test suite directly.

## Example

```bash
node examples/basic.mjs
```

See `examples/basic.mjs` for a complete Node.js example covering virtual
filesystem mounting, LuaJIT 3.0 backport syntax, global function calls, and
error tracebacks.

## JavaScript API

```js
import { createLuaJIT } from "luajit-wasm";

// Auto-locates dist/luajit_wasm.wasm in Node.js, browsers, and bundlers.
// Pass { wasmUrl } or { wasmBinary } to override the .wasm location.
const engine = await createLuaJIT();

engine.mountFile("/app/hello.lua", "return 'hello from LuaJIT'");
engine.chdir("/app");

const result = await engine.doString("return dofile('hello.lua')");

await engine.doString(`
  function add_json(a, b)
    return tostring(tonumber(a) + tonumber(b))
  end
`);
const add = engine.getGlobal("add_json");
console.log(add("20", "22")); // "42"

engine.close();
```

### Methods

- `createLuaJIT({ wasmUrl?, wasmBinary?, stdout?, stderr? })`: Creates and
  initializes an engine instance.
- `engine.mountFile(path, data, options?)`: Writes a `Uint8Array` or UTF-8
  string into the Emscripten virtual filesystem, creating parent directories
  as needed. Pass `{ own: true }` to transfer ownership of a `Uint8Array`
  without copying (strings are always mounted without an extra copy).
- `engine.mkdir(path)`: Creates a directory and any missing parents.
- `engine.readFile(path)`: Reads a file from the virtual filesystem as
  `Uint8Array`.
- `engine.chdir(path)`: Changes the virtual filesystem working directory.
- `engine.doString(code, name?)` / `engine.doStringSync(code, name?)`: Runs
  Lua code and returns a string if Lua returns one (or `undefined`).
- `engine.callGlobal(name, ...args)`: Calls a global Lua function with string
  (or `null`/`undefined` for `nil`) arguments and returns its string result.
- `engine.getGlobal(name)`: Returns a JS wrapper calling `callGlobal(name, ...)`.
- `engine.close()`: Closes the Lua state and frees allocated memory.

Lua errors are thrown as JavaScript `Error` objects containing the Lua error
message and stack traceback.

## Test

### Native host C interpreter

Build reference native LuaJIT (`-joff`) alongside the portable C interpreter
(both GC64 and non-GC64 with `-DLUA_USE_ASSERT`):

```bash
scripts/build-native.sh
build/native-gc64/src/luajit test/extra_tests.lua
build/native-nogc64/src/luajit test/extra_tests.lua
```

### JavaScript API test

```bash
node test/test-js-api.mjs
```

### LuaJIT test suite (WebAssembly)

```bash
scripts/build-wasm.sh --with-cli
node build/wasm-cli/luajit.cjs test/extra_tests.lua
# Against https://github.com/LuaJIT/LuaJIT-test-cleanup (test/ directory):
(cd /path/to/LuaJIT-test-cleanup/test && \
  node /path/to/luajit-wasm/build/wasm-cli/luajit.cjs test.lua)
```

Both native `luajit -joff` (from commit `b82d612fe6d4`) and `luajit-wasm` pass
**301 of 304** tests in `LuaJIT-test-cleanup`. The same 3 tests fail on both
(`#282 pre-5.2 math`, `#284 pre-5.2 string`, `#285 pre-5.2 table`) because
upstream LuaJIT `v2.1` removed `math.mod` / `string.gfind` and added
`table.move`.

## Error unwinding design

WebAssembly has no native DWARF/SEH stack unwinder. `luajit-wasm` sets
`LJ_NO_UNWIND 1` in `src/lj_arch.h` so LuaJIT uses `setjmp`/`longjmp`
(`lj_err.c` protected frames via `lj_vm_pcall` and `lj_vm_cpcall`).

Emscripten compiles `setjmp`/`longjmp` with `-sSUPPORT_LONGJMP=wasm`, which
uses standard WebAssembly Exception Handling instructions (supported in Chrome
95+, Firefox 100+, Safari 15.2+, and Node 17+). This avoids JS trampoline
overhead and requires no `eval` or `new Function`.
