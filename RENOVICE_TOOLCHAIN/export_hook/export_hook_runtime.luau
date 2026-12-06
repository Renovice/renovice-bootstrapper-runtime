-- Pure-Luau yield-safe trampoline runtime for RENOVICE target-addon `hooks.exports`.
-- Installed once per (env, exportName); looks up the current committed generation's
-- active wrappers on every call via a non-yielding C helper so F9 hot-reload,
-- multi-addon stacking, multiple return values, and coroutine yields (Sleep) all
-- work natively with zero C-call boundary on the stack.

local wrappedEnvs = setmetatable({}, { __mode = "k" })

local function wrap(env, getWrappers, keyHex, exportName)
	if type(env) ~= "table" or type(getWrappers) ~= "function" then
		return false
	end
	if type(keyHex) ~= "string" or type(exportName) ~= "string" then
		return false
	end
	local perEnv = wrappedEnvs[env]
	if perEnv and perEnv[exportName] then
		return true
	end
	local stockOrig = env[exportName]
	if type(stockOrig) ~= "function" then
		return false
	end
	if not perEnv then
		perEnv = {}
		wrappedEnvs[env] = perEnv
	end
	perEnv[exportName] = true
	env[exportName] = function(...)
		local wrappers = getWrappers(keyHex, exportName)
		if not wrappers then
			return stockOrig(...)
		end
		local count = #wrappers
		if count == 0 then
			return stockOrig(...)
		end
		local function dispatch(idx, ...)
			if idx > count then
				return stockOrig(...)
			end
			local fn = wrappers[idx]
			if type(fn) ~= "function" then
				return dispatch(idx + 1, ...)
			end
			local function nextFn(...)
				return dispatch(idx + 1, ...)
			end
			return fn(nextFn, ...)
		end
		return dispatch(1, ...)
	end
	return true
end

return {
	activate = function() end,
	cleanup = function() end,
	wrap = wrap,
}
