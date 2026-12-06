-- Offline semantics & coroutine-yield test for export_hook_runtime.luau
local runtime = require("./export_hook_runtime")

assert(type(runtime) == "table", "runtime must be table")
assert(type(runtime.activate) == "function", "activate must be function")
assert(type(runtime.cleanup) == "function", "cleanup must be function")
assert(type(runtime.wrap) == "function", "wrap must be function")

local activeWrappers = nil
local function getWrappers(keyHex, exportName)
	assert(keyHex == "0123456789abcdef", "key mismatch")
	assert(exportName == "ActivateAbility", "exportName mismatch")
	return activeWrappers
end

local stockCalls = 0
local env = {
	ActivateAbility = function(a, b)
		stockCalls = stockCalls + 1
		return a + b, "stock"
	end,
}

-- 1. Wrap installs cleanly and is idempotent
assert(runtime.wrap(env, getWrappers, "0123456789abcdef", "ActivateAbility") == true)
local wrappedFn = env.ActivateAbility
assert(runtime.wrap(env, getWrappers, "0123456789abcdef", "ActivateAbility") == true)
assert(env.ActivateAbility == wrappedFn, "must not double-wrap")

-- 2. Missing export returns false
assert(runtime.wrap(env, getWrappers, "0123456789abcdef", "NonExistent") == false)

-- 3. No active wrappers -> passthrough with multi-return
local r1, r2 = env.ActivateAbility(3, 4)
assert(r1 == 7 and r2 == "stock" and stockCalls == 1)

-- 4. Single wrapper modifies args and return values
activeWrappers = {
	function(orig, a, b)
		local s, tag = orig(a * 10, b * 10)
		return s + 1, tag .. "+mod1"
	end,
}
r1, r2 = env.ActivateAbility(3, 4)
assert(r1 == 71 and r2 == "stock+mod1" and stockCalls == 2)

-- 5. Stacked wrappers (2 addons compose cleanly)
activeWrappers = {
	function(orig, a, b)
		local s, tag = orig(a + 1, b)
		return s * 2, tag .. "+A"
	end,
	function(orig, a, b)
		local s, tag = orig(a, b + 2)
		return s + 5, tag .. "+B"
	end,
}
-- (3+1) + (4+2) = 10 -> +5 = 15 -> *2 = 30, tag = "stock+B+A"
r1, r2 = env.ActivateAbility(3, 4)
assert(r1 == 30 and r2 == "stock+B+A" and stockCalls == 3)

-- 6. Replace (skip orig completely)
activeWrappers = {
	function(_orig, _a, _b)
		return 999, "replaced"
	end,
}
r1, r2 = env.ActivateAbility(3, 4)
assert(r1 == 999 and r2 == "replaced" and stockCalls == 3)

-- 7. F9 disable (wrappers -> nil) restores stock immediately
activeWrappers = nil
r1, r2 = env.ActivateAbility(5, 6)
assert(r1 == 11 and r2 == "stock" and stockCalls == 4)

-- 8. Coroutine yield safety (simulates Sleep() inside Warframe ability!)
local yieldEnv = {
	Cast = function(x)
		local resumed = coroutine.yield(x * 2)
		return resumed + 1
	end,
}
local yieldWrappers = {
	function(orig, x)
		local out = orig(x + 10)
		return out * 3
	end,
}
assert(runtime.wrap(yieldEnv, function() return yieldWrappers end, "0123456789abcdef", "Cast") == true)
local co = coroutine.create(function()
	return yieldEnv.Cast(5)
end)
local ok1, yval = coroutine.resume(co)
assert(ok1 and yval == 30, "expected yield value 30")
local ok2, finalVal = coroutine.resume(co, 100)
assert(ok2 and finalVal == 303, "expected final value 303")

print("EXPORT_HOOK_RUNTIME LUAU PASS")
