#!/usr/bin/env node
// Example: run LuaJIT 2.1 (including LuaJIT 3.0 backport syntax) in Node.js
// with mounted virtual filesystem modules and JS <-> Lua calls.
//
// Usage:
//   node examples/basic.mjs

import { createLuaJIT } from "../dist/luajit.js";

const engine = await createLuaJIT();

// 1. Mount Lua modules into the in-memory virtual filesystem.
engine.mountFile("/app/math_util.lua", `
  local M = {}

  -- LuaJIT 3.0 backport syntax: compound assignment, lambdas, safe navigation, ??
  function M.summarize(items)
    local total = 0
    local scale = |v| -> (v ?? 0) * 2
    for i = 1, #items do
      local v = items[i]?.value
      if not v then continue end
      total += scale(v)
    end
    return total
  end

  return M
`);

const rawModule = new TextEncoder().encode(`
  local util = require("math_util")
  function run_demo(name, tag)
    local score = util.summarize({ { value = 10 }, {}, { value = 11 } })
    local out = "Hello, " .. tostring(name)
    out ..= " [" .. tostring(tag ?? "default") .. "] score=" .. tostring(score)
    return out
  end
`);
engine.mountFile("/app/main.lua", rawModule, { own: true });

// 2. Load the entry module from the virtual filesystem.
engine.chdir("/app");
await engine.doString('package.path = "/app/?.lua;" .. package.path; dofile("main.lua")');

// 3. Call a global Lua function from JavaScript.
const runDemo = engine.getGlobal("run_demo");
console.log("Runtime:", await engine.doString('return jit.version .. " (" .. jit.arch .. ")"'));
console.log(runDemo("luajit-wasm", "demo"));
console.log(runDemo("luajit-wasm", null));

// 4. Lua errors surface as JavaScript Error objects with stack tracebacks.
try {
  await engine.doString('local function boom() error("example error") end; boom()', "=demo");
} catch (err) {
  console.log("Caught Lua error:\n" + err.message);
}

engine.close();
