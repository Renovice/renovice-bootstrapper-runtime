#pragma once
// NATIVE_PLUGINS_CORE (2026-12-19): Pure, offline-testable policy & registry
// core for `OpenWF/NativeCode/{Addons,Replacements}` and bundled `*.native.dll`
// plugins:
//   - identifier & namespace validation (blocks reserved core namespaces),
//   - exclusive Replacement conflict detection vs chainable Addon hooks,
//   - ScriptStates key formatting (`native:addons/<file>`, `native:replacements/<file>`),
//   - deterministic discovery sorting.

#include "native_plugin_abi.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace renovice::native_plugins
{
inline constexpr std::size_t max_native_plugins = 64;
inline constexpr std::size_t max_native_detours = 256;
inline constexpr std::size_t max_lua_namespaces = 32;
inline constexpr std::size_t max_lua_entries_per_namespace = 64;

inline bool is_valid_identifier(std::string_view text, std::size_t max_len = 64) noexcept
{
	if (text.empty() || text.size() > max_len) return false;
	const unsigned char first = static_cast<unsigned char>(text.front());
	if (!std::isalpha(first) && first != '_') return false;
	for (const char ch : text)
	{
		const unsigned char u = static_cast<unsigned char>(ch);
		if (!std::isalnum(u) && u != '_' && u != '-') return false;
	}
	return true;
}

inline bool is_reserved_lua_namespace(std::string_view ns) noexcept
{
	return ns == "module" || ns == "labels" || ns == "server" || ns == "damage"
		|| ns == "object" || ns == "settings" || ns == "diagnostics";
}

inline std::string make_script_state_key(RenoviceNativeLane lane, std::string_view filename)
{
	std::string prefix;
	switch (lane)
	{
		case RENOVICE_NATIVE_LANE_ADDON: prefix = "native:addons/"; break;
		case RENOVICE_NATIVE_LANE_REPLACEMENT: prefix = "native:replacements/"; break;
		case RENOVICE_NATIVE_LANE_PACKAGE: prefix = "native:packages/"; break;
		default: prefix = "native:unknown/"; break;
	}
	prefix.append(filename);
	return prefix;
}

inline bool is_native_dll_filename(const std::filesystem::path& path, RenoviceNativeLane lane)
{
	const auto ext = path.extension().wstring();
	std::wstring lower_ext;
	lower_ext.reserve(ext.size());
	for (wchar_t ch : ext)
	{
		lower_ext.push_back(static_cast<wchar_t>(std::towlower(ch)));
	}
	if (lower_ext != L".dll") return false;
	if (lane == RENOVICE_NATIVE_LANE_PACKAGE)
	{
		// Inside LuaScripts/Packages/<Mod>/, require explicit `.native.dll` suffix
		// so unrelated support DLLs are never auto-loaded as plugins.
		const auto fname = path.filename().wstring();
		std::wstring lower_name;
		lower_name.reserve(fname.size());
		for (wchar_t ch : fname)
		{
			lower_name.push_back(static_cast<wchar_t>(std::towlower(ch)));
		}
		static constexpr std::wstring_view suffix = L".native.dll";
		return lower_name.size() > suffix.size()
			&& lower_name.compare(lower_name.size() - suffix.size(), suffix.size(), suffix) == 0;
	}
	return true;
}

enum class DetourAdmitResult
{
	ok,
	invalid_args,
	limit_reached,
	replacement_conflict,
	lane_forbids_replacement,
};

struct DetourRegistryEntry
{
	std::uint64_t handle = 0;
	std::string plugin_id;
	std::string hook_name;
	std::uintptr_t target = 0;
	RenoviceNativeDetourMode mode = RENOVICE_DETOUR_HOOK;
};

class DetourConflictTracker
{
public:
	DetourAdmitResult admit(
		std::string_view plugin_id,
		std::string_view hook_name,
		std::uintptr_t target,
		RenoviceNativeLane plugin_lane,
		RenoviceNativeDetourMode mode,
		std::uint64_t& out_handle
	)
	{
		out_handle = 0;
		if (!is_valid_identifier(plugin_id) || hook_name.empty() || hook_name.size() > 128 || target == 0)
		{
			return DetourAdmitResult::invalid_args;
		}
		if (mode != RENOVICE_DETOUR_HOOK && mode != RENOVICE_DETOUR_REPLACEMENT)
		{
			return DetourAdmitResult::invalid_args;
		}
		// Only Replacement-lane plugins may claim exclusive function replacement ownership.
		if (mode == RENOVICE_DETOUR_REPLACEMENT && plugin_lane != RENOVICE_NATIVE_LANE_REPLACEMENT)
		{
			return DetourAdmitResult::lane_forbids_replacement;
		}
		if (entries_.size() >= max_native_detours)
		{
			return DetourAdmitResult::limit_reached;
		}
		// Exclusive replacement conflict rule:
		//   - At most ONE RENOVICE_DETOUR_REPLACEMENT per target address.
		//   - Multiple RENOVICE_DETOUR_HOOKs may cleanly chain on the same target.
		if (mode == RENOVICE_DETOUR_REPLACEMENT)
		{
			for (const auto& existing : entries_)
			{
				if (existing.target == target && existing.mode == RENOVICE_DETOUR_REPLACEMENT)
				{
					return DetourAdmitResult::replacement_conflict;
				}
			}
		}
		const std::uint64_t handle = ++next_handle_;
		entries_.push_back(DetourRegistryEntry{
			handle,
			std::string(plugin_id),
			std::string(hook_name),
			target,
			mode,
		});
		out_handle = handle;
		return DetourAdmitResult::ok;
	}

	std::size_t count() const noexcept { return entries_.size(); }

private:
	std::uint64_t next_handle_ = 0;
	std::vector<DetourRegistryEntry> entries_;
};

struct RegisteredLuaNamespace
{
	std::string plugin_id;
	std::string namespace_name;
	struct Entry
	{
		std::string name;
		RenoviceLuaCFunction fn = nullptr;
	};
	std::vector<Entry> entries;
};

class LuaNamespaceRegistry
{
public:
	bool register_namespace(
		std::string_view plugin_id,
		std::string_view namespace_name,
		const RenoviceLuaReg* entries,
		std::size_t count
	)
	{
		if (!is_valid_identifier(plugin_id) || !is_valid_identifier(namespace_name, 48)) return false;
		if (is_reserved_lua_namespace(namespace_name)) return false;
		if (entries == nullptr || count == 0 || count > max_lua_entries_per_namespace) return false;
		if (namespaces_.size() >= max_lua_namespaces) return false;
		for (const auto& existing : namespaces_)
		{
			if (existing.namespace_name == namespace_name) return false; // no duplicate namespace owner
		}
		RegisteredLuaNamespace ns{};
		ns.plugin_id = std::string(plugin_id);
		ns.namespace_name = std::string(namespace_name);
		ns.entries.reserve(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			if (entries[i].name == nullptr || entries[i].fn == nullptr) return false;
			if (!is_valid_identifier(entries[i].name, 64)) return false;
			for (const auto& prev : ns.entries)
			{
				if (prev.name == entries[i].name) return false;
			}
			ns.entries.push_back({ std::string(entries[i].name), entries[i].fn });
		}
		namespaces_.push_back(std::move(ns));
		return true;
	}

	const std::vector<RegisteredLuaNamespace>& namespaces() const noexcept { return namespaces_; }

private:
	std::vector<RegisteredLuaNamespace> namespaces_;
};
} // namespace renovice::native_plugins
