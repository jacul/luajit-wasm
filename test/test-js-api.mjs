#!/usr/bin/env node
// Unit test for the JavaScript WebAssembly API (dist/luajit.js).
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { createLuaJIT } from "../dist/luajit.js";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const wasmBytes = fs.readFileSync(path.join(ROOT, "dist", "luajit_wasm.wasm"));

const engine = await createLuaJIT({ wasmBinary: wasmBytes });

// 1. Version and arch check
const info = await engine.doString('return jit.version .. "|" .. jit.arch');
assert.match(info, /^LuaJIT 2\.1\.\d+\|wasm32$/, `unexpected version/arch: ${info}`);

// 2. LuaJIT 3.0 backport syntax
const bp = await engine.doString(`
  local x = 10
  x += 5
  local f = |a, b| -> (a ?? 0) + b
  local t = { k = { v = f(nil, x) } }
  return tostring(t?.k?.v)
`);
assert.equal(bp, "15");

// 3. Virtual FS mountFile + nested directory auto-creation + zero-copy own + overwrite + chdir + dofile
engine.mountFile("/work/sub/mod.lua", "return { greeting = 'old' }");
engine.mountFile("/work/sub/mod.lua", new TextEncoder().encode("return { greeting = 'hello from vfs' }"), { own: true });
engine.mountFile("/work/main.lua", `
  local m = dofile("sub/mod.lua")
  function greet(who, suffix)
    return m.greeting .. ", " .. tostring(who) .. tostring(suffix ?? "!")
  end
`);
engine.chdir("/work");
await engine.doString('dofile("main.lua")');

// 4. getGlobal / callGlobal with string and nil args
const greet = engine.getGlobal("greet");
assert.equal(greet("world", "?"), "hello from vfs, world?");
assert.equal(greet("world", null), "hello from vfs, world!");
assert.equal(greet("world"), "hello from vfs, world!");

// 5. Lua errors become JS exceptions with message + traceback
await assert.rejects(
  () => engine.doString(`
    local function inner() error("boom-from-inner") end
    local function outer() inner() end
    outer()
  `, "=errtest"),
  (err) => {
    assert.ok(err instanceof Error);
    assert.match(err.message, /boom-from-inner/);
    assert.match(err.message, /stack traceback:/);
    assert.match(err.message, /in function 'inner'/);
    assert.match(err.message, /in function 'outer'/);
    return true;
  }
);

// 6. Close frees memory and rejects subsequent calls
engine.close();
assert.throws(() => engine.doStringSync("return 1"), /closed/);

// 7. Zero-argument createLuaJIT() auto-locates dist/luajit_wasm.wasm
const autoEngine = await createLuaJIT();
assert.equal(await autoEngine.doString("return 'auto-ok'"), "auto-ok");
autoEngine.close();

console.log(`JS API tests passed (${info})`);
