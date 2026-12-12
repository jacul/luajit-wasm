-- Comprehensive edge-case tests for the portable C LuaJIT interpreter.
-- Covers LuaJIT 3.0 backport syntax, hooks, coroutines, metamethods,
-- error handling, varargs, tail calls, and bitops.

local function check(cond, msg)
  if not cond then error("FAIL: " .. tostring(msg), 2) end
end

-- 1. LuaJIT 3.0 backport syntax (https://luajit.org/extensions.html#lj30_bp_syntax)
do
  -- Compound assignment: +=, -=, *=, /=, %=, ^=, ..=
  local x = 10
  x += 5; check(x == 15, "+=")
  x -= 3; check(x == 12, "-=")
  x *= 2; check(x == 24, "*=")
  x /= 4; check(x == 6, "/=")
  x %= 4; check(x == 2, "%=")
  local s = "hello"
  s ..= " world"; check(s == "hello world", "..=")

  -- Table field compound assignment (side-effect evaluated once)
  local calls = 0
  local t = { a = 10 }
  local function gett() calls += 1; return t end
  gett().a += 7
  check(t.a == 17 and calls == 1, "table compound assignment")

  -- Safe navigation: ?. ?.[ ?.:
  local obj = { nested = { val = 42, fn = function(self, y) return self.val + y end } }
  local nilobj = nil
  check(obj?.nested?.val == 42, "?. non-nil")
  check(nilobj?.nested?.val == nil, "?. nil")
  check(obj?.missing?.val == nil, "?. missing")
  check(obj?.nested?.["val"] == 42, "?.[ non-nil")
  check(nilobj?.["val"] == nil, "?.[ nil")
  check(obj?.nested?.fn(obj.nested, 8) == 50, "?.fn non-nil")
  check(nilobj?.fn == nil, "?.fn nil")

  -- Nullish coalescing: ??
  local a = nil
  local b = false
  check((a ?? 99) == 99, "?? nil")
  check((b ?? 99) == false, "?? false stays false")
  a = a ?? 123
  check(a == 123, "?? assigns on nil")
  b = b ?? 456
  check(b == false, "?? does not overwrite false")

  -- continue in while, repeat, numeric for, generic for
  local sum = 0
  for i = 1, 10 do
    if i % 2 == 0 then continue end
    sum += i
  end
  check(sum == 25, "continue in numeric for")

  local sum2 = 0
  local items = { 1, 2, 3, 4, 5 }
  for _, v in ipairs(items) do
    if v == 3 then continue end
    sum2 += v
  end
  check(sum2 == 12, "continue in generic for")

  local sum3, k = 0, 0
  while k < 6 do
    k += 1
    if k == 4 then continue end
    sum3 += k
  end
  check(sum3 == 17, "continue in while")

  -- Short lambda syntax: |x| -> expr
  local sq = |n| -> n * n
  check(sq(7) == 49, "lambda 1 arg")
  local add = |u, v| -> u + v
  check(add(3, 4) == 7, "lambda 2 args")
  local zero = || -> 42
  check(zero() == 42, "lambda 0 args")
  local mapped = (|_, key| -> key .. "!")(nil, "ok")
  check(mapped == "ok!", "lambda expression")

  -- Bitwise operators (LuaJIT 3.0 backport)
  check((~0) == -1, "BNOT")
  check((0xff & 0x0f) == 0x0f, "BAND")
  check((0xf0 | 0x0f) == 0xff, "BOR")
  check((0xff ~ 0x0f) == 0xf0, "BXOR")
  check((1 << 10) == 1024, "BSHL")
  check((1024 >> 3) == 128, "BSHR")
  check(((-16) >> 2) == 0x3ffffffc, "BSHR unsigned")
  check(((-16) ~>> 2) == -4, "BSAR signed")
  check((true && 1 != 2) and (false || 3 == 3), "&& || !=")
end

-- 2. Nested pcall / xpcall + metamethod errors + tracebacks
do
  local mt = {
    __add = function(a, b)
      if b == 0 then error("add zero boom") end
      return a.v + b
    end,
    __index = function(t, k)
      if k == "bad" then error("index boom") end
      return "idx:" .. k
    end,
    __newindex = function(t, k, v)
      if k == "bad" then error("newindex boom") end
      rawset(t, k, v * 2)
    end,
    __concat = function(a, b)
      if b == "bad" then error("concat boom") end
      return tostring(a.v) .. ":" .. tostring(b)
    end,
    __call = function(self, x, ...)
      if x == "boom" then error("call boom") end
      return self.v + x, ...
    end,
    __lt = function(a, b)
      if b.v == -1 then error("lt boom") end
      return a.v < b.v
    end,
    __eq = function(a, b)
      if b.v == -2 then error("eq boom") end
      return a.v == b.v
    end,
    __tostring = function(self)
      if self.v == -3 then error("tostring boom") end
      return "Obj(" .. self.v .. ")"
    end,
  }
  local o = setmetatable({ v = 10 }, mt)
  check(o + 5 == 15, "__add ok")
  check(o.foo == "idx:foo", "__index ok")
  o.bar = 21; check(o.bar == 42, "__newindex ok")
  check((o .. "x") == "10:x", "__concat ok")
  local r1, r2, r3 = o(5, "a", "b")
  check(r1 == 15 and r2 == "a" and r3 == "b", "__call ok")
  check(o < setmetatable({ v = 20 }, mt), "__lt ok")
  check(o == setmetatable({ v = 10 }, mt), "__eq ok")
  check(tostring(o) == "Obj(10)", "__tostring ok")

  local ok, err
  ok, err = pcall(function() return o + 0 end)
  check(not ok and err:find("add zero boom"), "pcall __add error")
  ok, err = pcall(function() return o.bad end)
  check(not ok and err:find("index boom"), "pcall __index error")
  ok, err = pcall(function() o.bad = 1 end)
  check(not ok and err:find("newindex boom"), "pcall __newindex error")
  ok, err = pcall(function() return "a" .. o .. "bad" end)
  check(not ok and err:find("concat boom"), "pcall __concat error")
  ok, err = pcall(function() return o("boom") end)
  check(not ok and err:find("call boom"), "pcall __call error")
  ok, err = pcall(function() return o < setmetatable({ v = -1 }, mt) end)
  check(not ok and err:find("lt boom"), "pcall __lt error")
  ok, err = pcall(function() return o == setmetatable({ v = -2 }, mt) end)
  check(not ok and err:find("eq boom"), "pcall __eq error")
  ok, err = pcall(tostring, setmetatable({ v = -3 }, mt))
  check(not ok and err:find("tostring boom"), "pcall __tostring error")

  -- Nested pcall(pcall, pcall, ...)
  local a, b, c, d = pcall(pcall, pcall, function(x) return x + 1, x + 2 end, 40)
  check(a == true and b == true and c == true and d == 41, "triple nested pcall ok")
  local e1, e2, e3 = pcall(pcall, error, "deep")
  check(e1 == true and e2 == false and e3:find("deep"), "nested pcall error")

  -- xpcall with custom handler
  local xok, xerr = xpcall(function() error("xboom") end, function(e) return "HANDLED:" .. e end)
  check(not xok and xerr:find("HANDLED:") and xerr:find("xboom"), "xpcall handler")
end

-- 3. Coroutines + pcall + metamethods + yield from hooks
do
  -- Yield inside metamethod and pcall inside coroutine
  local co = coroutine.create(function(a)
    local ok, err = pcall(function()
      error("inner co err")
    end)
    check(not ok and err:find("inner co err"), "pcall inside coroutine")
    local y = coroutine.yield(a + 1, a + 2)
    return y * 10
  end)
  local ok1, v1, v2 = coroutine.resume(co, 5)
  check(ok1 and v1 == 6 and v2 == 7, "co yield values")
  local ok2, v3 = coroutine.resume(co, 9)
  check(ok2 and v3 == 90, "co return value")

  -- pcall(coroutine.resume, co)
  local co2 = coroutine.create(function() coroutine.yield("hi"); return "bye" end)
  local p1, r1, val1 = pcall(coroutine.resume, co2)
  check(p1 == true and r1 == true and val1 == "hi", "pcall(coroutine.resume)")

  -- Yield inside metamethod (supported in LuaJIT)
  local ymt = {
    __add = function(a, b)
      local d = coroutine.yield(a.v + b)
      return d * 2
    end
  }
  local co3 = coroutine.create(function()
    local x = setmetatable({ v = 10 }, ymt)
    return x + 5
  end)
  local ok3a, v3a = coroutine.resume(co3)
  check(ok3a and v3a == 15, "yield inside __add")
  local ok3b, v3b = coroutine.resume(co3, 21)
  check(ok3b and v3b == 42, "resume after yield inside __add")

  -- Yield inside Lua hook fails with C-call boundary error (matching LuaJIT)
  local co4
  co4 = coroutine.create(function()
    local s = 0
    for i = 1, 5 do s += i end
    return s
  end)
  debug.sethook(function()
    if coroutine.running() == co4 then coroutine.yield("from_hook") end
  end, "", 3)
  local ok4, err4 = coroutine.resume(co4)
  debug.sethook()
  check(not ok4 and tostring(err4):find("C%-call boundary"), "Lua hook yield rejected")
end

-- 4. Tail calls + varargs + callable tables
do
  local function vtail(n, ...)
    if n == 0 then return ... end
    return vtail(n - 1, ...)
  end
  local a, b, c = vtail(1000, "x", "y", "z")
  check(a == "x" and b == "y" and c == "z", "deep vararg tailcall")

  local callable = setmetatable({ base = 100 }, {
    __call = function(self, n)
      if n <= 0 then return self.base end
      return self(n - 1)
    end
  })
  local function tail_to_meta(n)
    return callable(n)
  end
  check(tail_to_meta(50) == 100, "tailcall to __call metamethod")

  local function tail_to_ff(x)
    return math.abs(x)
  end
  check(tail_to_ff(-42) == 42, "tailcall to fast function")
end

-- 5. Debug hooks (call, return, line, count)
do
  local events = { call = 0, ["return"] = 0, line = 0, count = 0 }
  local function work(n)
    local t = 0
    for i = 1, n do t = t + i end
    return t
  end
  debug.sethook(function(ev) events[ev] = (events[ev] or 0) + 1 end, "crl", 5)
  local r = work(10)
  debug.sethook()
  check(r == 55, "work under hooks")
  check(events.call > 0 and events["return"] > 0 and events.line > 0 and events.count > 0,
    "all hook types fired")
end

print("ALL EXTRA TESTS PASSED")
