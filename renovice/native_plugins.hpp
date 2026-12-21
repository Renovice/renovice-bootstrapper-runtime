#pragma once
// NATIVE_PLUGINS_V1 (2026-12-19): Process-owned native C/C++/Rust plugin host
// for `OpenWF/NativeCode/{Addons,Replacements}` and bundled `*.native.dll`
// package plugins.

#include "native_plugin_abi.h"
#include "native_plugins_core.hpp"
#include <base.hpp>
#include "../owf_luau.hpp"

#include <cstdint>
#include <string_view>

namespace renovice::native_plugins
{
struct HostVmHooks
{
	int(*check_stack)(luau_State* state, int slots) = nullptr;
	void(*setfield)(luau_State* state, int index, const char* key) = nullptr;
	void(*push_stack_value)(luau_State* state, luau_TValue value) = nullptr;
	bool(*read_string_arg)(const luau_TValue& value, std::size_t max_len, std::string& out) = nullptr;
};

void bind_vm_hooks(const HostVmHooks& hooks) noexcept;
void set_executable_digest(std::string_view sha256_hex) noexcept;

// Initializes OpenWF/NativeCode/{Addons,Replacements} directories, discovers
// enabled DLLs, and invokes `renovice_native_plugin_init` once per process.
void initialise() noexcept;

// Publishes all plugin-registered `_T.RENOVICE.<namespace>` tables onto the
// table currently at stack top (`_T.RENOVICE`) during `module_api_publish_leaf`.
// Returns the number of namespaces published.
std::size_t publish_lua_namespaces(luau_State* state) noexcept;

// Notifies loaded plugins that an F9 script generation reload occurred.
void notify_f9_reload() noexcept;

// True if a plugin has already registered the given `_T.RENOVICE.<namespace>`.
bool has_lua_namespace(std::string_view namespace_name) noexcept;

// Returns the number of loaded native plugins.
std::size_t loaded_plugin_count() noexcept;
} // namespace renovice::native_plugins
