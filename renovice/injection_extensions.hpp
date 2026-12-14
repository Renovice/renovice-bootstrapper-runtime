#pragma once
// Extracted RENOVICE Lua extension APIs (`_T.RENOVICE.{labels, server, damage}`)
// and dynamic `TopMenu` layout cache, decoupled from the main `injection.cpp` VM core.
#include "injection_core.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

#include <base.hpp>
#include "../owf_luau.hpp"

namespace renovice::injection
{
struct ExtensionVmHooks
{
	int(*check_stack)(luau_State* state, int slots) = nullptr;
	void(*setfield)(luau_State* state, int index, const char* key) = nullptr;
	void(*push_stack_value)(luau_State* state, luau_TValue value) = nullptr;
	std::string(*resolve_damage_object_type)(std::uintptr_t address) = nullptr;
};

void bind_extension_vm_hooks(const ExtensionVmHooks& hooks) noexcept;

// Dynamic TopMenu layout resolution (static `pause_top_menu_layouts[]` fast-path
// + fail-closed bytecode auto-derivation for future hotfixes).
const PauseTopMenuLayout* resolve_pause_top_menu_layout(std::uint64_t body_key) noexcept;
void ensure_dynamic_pause_top_menu_layout(
	std::uint64_t body_key,
	const unsigned char* body,
	std::size_t size
) noexcept;

// Shared string reader helper for `_T.RENOVICE.*` C-functions.
bool labels_api_read_string_arg(
	const luau_TValue& value,
	std::size_t max_len,
	std::string& out
) noexcept;

// `_T.RENOVICE.labels.{set, clear, clearAll}`
int labels_api_set(luau_State* state);
int labels_api_clear(luau_State* state);
int labels_api_clear_all(luau_State* state);

// `_T.RENOVICE.server.{get, post}`
int server_api_get(luau_State* state);
int server_api_post(luau_State* state);

// `_T.RENOVICE.damage.{setCapture, clear, isActive, drain, saveRun}`
int damage_api_set_capture(luau_State* state);
int damage_api_clear(luau_State* state);
int damage_api_is_active(luau_State* state);
int damage_api_drain(luau_State* state);
int damage_api_save_run(luau_State* state);
} // namespace renovice::injection
