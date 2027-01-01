-- cc98 Lua smoke test: closures, tables, strings, coroutines, errors, metatables, GC, floats
local function fib(n) if n < 2 then return n end return fib(n-1) + fib(n-2) end
print("fib(25)", fib(25))

local t = {}
for i = 1, 1000 do t[i] = i * i end
local s = 0
for _, v in ipairs(t) do s = s + v end
print("sum squares", s, #t)

local words = {}
for w in ("the quick brown fox jumps over the lazy dog"):gmatch("%a+") do words[#words + 1] = w:upper() end
table.sort(words)
print(table.concat(words, ","))
print(string.format("%5.2f|%d|%s|%x|%q", 3.14159, 42, "str", 255, "a\nb"))
print(("hello"):rep(3, "-"), ("abc"):reverse(), ("Lua"):byte(1, -1))

local function counter()
  local c = 0
  return function() c = c + 1; return c end
end
local c1, c2 = counter(), counter()
print("closures", c1(), c1(), c2())

local co = coroutine.create(function(a, b)
  local x = coroutine.yield(a + b)
  local y = coroutine.yield(x * 2)
  return x + y
end)
print("coro", coroutine.resume(co, 1, 2))
print("coro", coroutine.resume(co, 10))
print("coro", coroutine.resume(co, 5))

local ok, err = pcall(function() error({code = 7}) end)
print("pcall", ok, type(err), err.code)
print("pcall2", pcall(function() local x = nil; return x.y end))

local V = {}
V.__index = V
V.__add = function(a, b) return setmetatable({x = a.x + b.x, y = a.y + b.y}, V) end
V.__tostring = function(v) return "(" .. v.x .. "," .. v.y .. ")" end
local v = setmetatable({x = 1, y = 2}, V) + setmetatable({x = 3, y = 4}, V)
print("meta", tostring(v))

print("math", math.floor(3.7), math.ceil(3.2), math.max(1, 9, 3), math.sqrt(2), 7 // 2, 7 % 3, -7 // 2, 2^0.5)
print("int/float", 1 == 1.0, math.type(1), math.type(1.0), 0x7fffffffffffffff, math.mininteger, 1e100)
print("tonumber", tonumber("0x10"), tonumber("  12.5  "), tonumber("1e3"), tonumber("z", 36))

local big = {}
for i = 1, 20000 do big[i] = {i, tostring(i)} end
big = nil
collectgarbage()
print("gc ok", collectgarbage("count") > 0)

local utf = utf8.char(72, 228, 8364, 128512)
print("utf8", #utf, utf8.len(utf))
print("string.pack", string.unpack("<i4", string.pack("<i4", -123456)))
print("goto/varargs", select("#", 1, nil, 3), (function(...) return select(2, ...) end)(9, 8, 7))
print("done")
