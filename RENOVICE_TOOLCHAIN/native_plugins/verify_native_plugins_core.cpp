#include "../../renovice/native_plugins_core.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace renovice::native_plugins;

static int dummy_fn_a(void*) { return 0; }
static int dummy_fn_b(void*) { return 1; }

int main()
{
	// 1. Identifier & reserved namespace validation
	assert(is_valid_identifier("RenoviceAiTokens"));
	assert(is_valid_identifier("ai"));
	assert(is_valid_identifier("my_mod-1"));
	assert(!is_valid_identifier(""));
	assert(!is_valid_identifier("1bad"));
	assert(!is_valid_identifier("bad space"));
	assert(!is_valid_identifier("bad.dot"));

	assert(is_reserved_lua_namespace("module"));
	assert(is_reserved_lua_namespace("labels"));
	assert(is_reserved_lua_namespace("server"));
	assert(is_reserved_lua_namespace("damage"));
	assert(!is_reserved_lua_namespace("ai"));
	assert(!is_reserved_lua_namespace("custom_mod"));

	// 2. ScriptStates key formatting & DLL filename filter
	assert(make_script_state_key(RENOVICE_NATIVE_LANE_ADDON, "RenoviceAiTokens.dll") == "native:addons/RenoviceAiTokens.dll");
	assert(make_script_state_key(RENOVICE_NATIVE_LANE_REPLACEMENT, "CustomAi.dll") == "native:replacements/CustomAi.dll");
	assert(make_script_state_key(RENOVICE_NATIVE_LANE_PACKAGE, "RivenLock/riven.native.dll") == "native:packages/RivenLock/riven.native.dll");

	assert(is_native_dll_filename("RenoviceAiTokens.dll", RENOVICE_NATIVE_LANE_ADDON));
	assert(is_native_dll_filename("CustomAi.DLL", RENOVICE_NATIVE_LANE_REPLACEMENT));
	assert(!is_native_dll_filename("readme.txt", RENOVICE_NATIVE_LANE_ADDON));
	assert(is_native_dll_filename("riven.native.dll", RENOVICE_NATIVE_LANE_PACKAGE));
	assert(!is_native_dll_filename("helper.dll", RENOVICE_NATIVE_LANE_PACKAGE));

	// 3. Detour conflict & lane enforcement
	DetourConflictTracker tracker;
	std::uint64_t h1 = 0, h2 = 0, h3 = 0;

	// Addon lane cannot register an exclusive Replacement
	assert(tracker.admit("PluginA", "Hook1", 0x1408D92D0, RENOVICE_NATIVE_LANE_ADDON, RENOVICE_DETOUR_REPLACEMENT, h1)
		== DetourAdmitResult::lane_forbids_replacement);
	assert(h1 == 0);

	// Addon lane CAN register hook
	assert(tracker.admit("PluginA", "Hook1", 0x1408D92D0, RENOVICE_NATIVE_LANE_ADDON, RENOVICE_DETOUR_HOOK, h1)
		== DetourAdmitResult::ok);
	assert(h1 == 1);

	// Replacement lane CAN claim exclusive replacement on a fresh target
	assert(tracker.admit("ReplA", "Fn1", 0x1405C95B0, RENOVICE_NATIVE_LANE_REPLACEMENT, RENOVICE_DETOUR_REPLACEMENT, h2)
		== DetourAdmitResult::ok);
	assert(h2 == 2);

	// Second exclusive Replacement on SAME target MUST fail closed with replacement_conflict
	assert(tracker.admit("ReplB", "Fn1", 0x1405C95B0, RENOVICE_NATIVE_LANE_REPLACEMENT, RENOVICE_DETOUR_REPLACEMENT, h3)
		== DetourAdmitResult::replacement_conflict);
	assert(h3 == 0);

	// 4. Lua namespace registration rules
	LuaNamespaceRegistry ns_reg;
	const RenoviceLuaReg regs[] = {
		{ "setIgnoreAttackTokens", &dummy_fn_a },
		{ "isAvailable", &dummy_fn_b },
	};
	// Reserved namespace rejected
	assert(!ns_reg.register_namespace("PluginA", "damage", regs, 2));
	// Valid namespace accepted
	assert(ns_reg.register_namespace("RenoviceAiTokens", "ai", regs, 2));
	// Duplicate namespace owner rejected
	assert(!ns_reg.register_namespace("OtherPlugin", "ai", regs, 2));
	// Duplicate function entry rejected
	const RenoviceLuaReg dup_regs[] = {
		{ "foo", &dummy_fn_a },
		{ "foo", &dummy_fn_b },
	};
	assert(!ns_reg.register_namespace("PluginC", "custom", dup_regs, 2));
	assert(ns_reg.namespaces().size() == 1);

	std::puts("NATIVE_PLUGINS CORE VERIFY PASS");
	return 0;
}
