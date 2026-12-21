#include <winsock2.h>
#include <windows.h>

#include "native_plugins.hpp"
#include "config.hpp"
#include "diagnostic_read_probe.hpp"
#include "../owf_config.hpp"
#include "../owf_structs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <DetourHook.hpp>
#include <HttpRequest.hpp>
#include <json.hpp>
#include <Module.hpp>
#include <Pattern.hpp>
#include <Pointer.hpp>
#include <Range.hpp>

namespace renovice::native_plugins
{
namespace
{
constexpr std::size_t object_instance_offset = 0x18;
struct ManagedDetour
{
	std::uint64_t handle = 0;
	std::uintptr_t target = 0;
	soup::DetourHook hook;
	bool enabled = false;
};

struct F9CallbackEntry
{
	std::string plugin_id;
	RenoviceLifecycleCallback fn = nullptr;
	void* user_data = nullptr;
};

struct LoadedPlugin
{
	std::string id;
	std::string display_name;
	std::string version;
	std::string state_key;
	RenoviceNativeLane lane = RENOVICE_NATIVE_LANE_ADDON;
	HMODULE module = nullptr;
};

HostVmHooks g_vm_hooks{};
std::mutex g_host_mutex;
bool g_initialised = false;
std::string g_exe_sha256;
std::uintptr_t g_exe_base = 0;
std::size_t g_exe_size = 0;

DetourConflictTracker g_detour_tracker;
std::unordered_map<std::uint64_t, std::unique_ptr<ManagedDetour>> g_detours;
std::unordered_set<std::uintptr_t> g_detoured_targets;
LuaNamespaceRegistry g_lua_namespaces;
std::vector<F9CallbackEntry> g_f9_callbacks;
std::vector<LoadedPlugin> g_loaded_plugins;

// Current lane during synchronous `renovice_native_plugin_init` call.
thread_local RenoviceNativeLane tl_init_lane = RENOVICE_NATIVE_LANE_ADDON;

bool api_find_section(const char* name, std::uintptr_t* out_start, std::size_t* out_size)
{
	if (name == nullptr || out_start == nullptr || out_size == nullptr || g_exe_base == 0)
	{
		return false;
	}
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_exe_base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_exe_base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
	const auto* sections = IMAGE_FIRST_SECTION(nt);
	const std::size_t name_len = std::strlen(name);
	if (name_len == 0 || name_len > 8) return false;
	for (std::uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i)
	{
		const auto& s = sections[i];
		char sec_name[9]{};
		std::memcpy(sec_name, s.Name, 8);
		if (std::strcmp(sec_name, name) == 0)
		{
			*out_start = g_exe_base + s.VirtualAddress;
			*out_size = s.Misc.VirtualSize;
			return true;
		}
	}
	return false;
}

std::uintptr_t api_scan_pattern(std::uintptr_t start, std::size_t size, const char* ida_pattern)
{
	if (start == 0 || size == 0 || ida_pattern == nullptr || ida_pattern[0] == '\0')
	{
		return 0;
	}
	try
	{
		const soup::Range range(reinterpret_cast<void*>(start), size);
		const soup::Pattern pat(ida_pattern);
		const auto hit = range.scan(pat);
		return hit.as<std::uintptr_t>();
	}
	catch (...)
	{
		return 0;
	}
}

std::uint64_t api_register_detour(
	const char* plugin_id,
	const char* hook_name,
	void* target,
	void* detour,
	std::uint32_t mode_raw,
	void** out_original
)
{
	if (out_original != nullptr) *out_original = nullptr;
	if (plugin_id == nullptr || hook_name == nullptr || target == nullptr || detour == nullptr)
	{
		return 0;
	}
	std::lock_guard lock(g_host_mutex);
	const auto target_addr = reinterpret_cast<std::uintptr_t>(target);
	const auto mode = static_cast<RenoviceNativeDetourMode>(mode_raw);
	if (g_detoured_targets.find(target_addr) != g_detoured_targets.end())
	{
		config::error(std::string("RENOVICE NATIVE_PLUGIN detour REJECT plugin=") + plugin_id
			+ " hook=" + hook_name + " reason=target-already-detoured");
		return 0;
	}
	std::uint64_t handle = 0;
	const auto admit = g_detour_tracker.admit(plugin_id, hook_name, target_addr, tl_init_lane, mode, handle);
	if (admit != DetourAdmitResult::ok)
	{
		const char* reason = "invalid-args";
		if (admit == DetourAdmitResult::replacement_conflict) reason = "replacement-conflict";
		else if (admit == DetourAdmitResult::lane_forbids_replacement) reason = "lane-forbids-replacement";
		else if (admit == DetourAdmitResult::limit_reached) reason = "limit-reached";
		config::error(std::string("RENOVICE NATIVE_PLUGIN detour REJECT plugin=") + plugin_id
			+ " hook=" + hook_name + " reason=" + reason);
		return 0;
	}
	auto managed = std::make_unique<ManagedDetour>();
	managed->handle = handle;
	managed->target = target_addr;
	try
	{
		managed->hook.target = target;
		managed->hook.detour = detour;
		managed->hook.create();
		if (!managed->hook.isCreated() || !managed->hook.original)
		{
			throw std::runtime_error("trampoline-create-failed");
		}
		if (out_original != nullptr)
		{
			*out_original = managed->hook.original;
		}
		managed->hook.enable();
		managed->enabled = true;
	}
	catch (...)
	{
		if (managed->hook.isCreated())
		{
			managed->hook.disable();
			managed->hook.destroy();
		}
		if (out_original != nullptr) *out_original = nullptr;
		config::error(std::string("RENOVICE NATIVE_PLUGIN detour FAIL plugin=") + plugin_id
			+ " hook=" + hook_name + " reason=trampoline-or-enable-failed");
		return 0;
	}
	g_detoured_targets.insert(target_addr);
	g_detours.emplace(handle, std::move(managed));
	return handle;
}

bool api_set_detour_enabled(std::uint64_t handle, bool enabled)
{
	std::lock_guard lock(g_host_mutex);
	const auto it = g_detours.find(handle);
	if (it == g_detours.end() || !it->second || !it->second->hook.isCreated()) return false;
	if (it->second->enabled == enabled) return true;
	try
	{
		if (enabled) it->second->hook.enable();
		else it->second->hook.disable();
		it->second->enabled = enabled;
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool api_register_lua_namespace(
	const char* plugin_id,
	const char* namespace_name,
	const RenoviceLuaReg* entries,
	std::size_t count
)
{
	if (plugin_id == nullptr || namespace_name == nullptr) return false;
	std::lock_guard lock(g_host_mutex);
	const bool ok = g_lua_namespaces.register_namespace(plugin_id, namespace_name, entries, count);
	if (!ok)
	{
		config::error(std::string("RENOVICE NATIVE_PLUGIN lua-namespace REJECT plugin=") + plugin_id
			+ " ns=" + namespace_name);
	}
	return ok;
}

int api_lua_arg_count(void* raw_state)
{
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || state->outtop == nullptr) return 0;
	return luau_gettop(state);
}

bool api_lua_arg_bool(void* raw_state, int idx, bool default_val)
{
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || idx < 0 || idx >= luau_gettop(state))
	{
		return default_val;
	}
	const auto& arg = state->intop[idx];
	if (arg.type == LUAU_BOOL) return arg.value.as_bool != 0u;
	return arg.type != LUAU_NIL;
}

bool api_lua_arg_number(void* raw_state, int idx, double* out_val)
{
	if (out_val == nullptr) return false;
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || idx < 0 || idx >= luau_gettop(state))
	{
		return false;
	}
	const auto& arg = state->intop[idx];
	if (arg.type != LUAU_NUMBER) return false;
	const float f = arg.value.as_float;
	if (!std::isfinite(f)) return false;
	*out_val = static_cast<double>(f);
	return true;
}

bool api_lua_arg_string(void* raw_state, int idx, char* buf, std::size_t buf_cap, std::size_t* out_len)
{
	if (buf == nullptr || buf_cap == 0 || g_vm_hooks.read_string_arg == nullptr) return false;
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || idx < 0 || idx >= luau_gettop(state))
	{
		return false;
	}
	std::string s;
	if (!g_vm_hooks.read_string_arg(state->intop[idx], buf_cap - 1, s)) return false;
	std::memcpy(buf, s.data(), s.size());
	buf[s.size()] = '\0';
	if (out_len != nullptr) *out_len = s.size();
	return true;
}

bool api_lua_arg_object_ptr(void* raw_state, int idx, void** out_obj)
{
	if (out_obj == nullptr) return false;
	*out_obj = nullptr;
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || idx < 0 || idx >= luau_gettop(state))
	{
		return false;
	}
	const auto& arg = state->intop[idx];
	if (arg.type != owf_game_tag(LUAU_USERDATA)) return false;
	Object* obj = arg.getObject();
	if (obj == nullptr) return false;
	*out_obj = obj;
	return true;
}

bool api_lua_arg_object_instance_id(void* raw_state, int idx, std::uint32_t* out_id)
{
	if (out_id == nullptr) return false;
	*out_id = 0;
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || state->intop == nullptr || idx < 0 || idx >= luau_gettop(state))
	{
		return false;
	}
	const auto& arg = state->intop[idx];
	if (arg.type == owf_game_tag(LUAU_USERDATA))
	{
		const Object* obj = arg.getObject();
		if (obj == nullptr
			|| diagnostics::bad_read_ptr(obj, object_instance_offset + sizeof(std::uint32_t)))
		{
			return false;
		}
		std::uint32_t id = 0;
		std::memcpy(
			&id,
			reinterpret_cast<const std::uint8_t*>(obj) + object_instance_offset,
			sizeof(id)
		);
		if (id == 0) return false;
		*out_id = id;
		return true;
	}
	if (arg.type == LUAU_NUMBER)
	{
		const float f = arg.value.as_float;
		if (std::isfinite(f) && f >= 1.0f && f <= 16777216.0f)
		{
			*out_id = static_cast<std::uint32_t>(f);
			return true;
		}
	}
	return false;
}

bool api_lua_push_bool(void* raw_state, bool val)
{
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || g_vm_hooks.check_stack == nullptr || g_vm_hooks.push_stack_value == nullptr
		|| g_vm_hooks.check_stack(state, 1) == 0)
	{
		return false;
	}
	luau_TValue out{};
	out.type = LUAU_BOOL;
	out.value.as_bool = val ? 1u : 0u;
	g_vm_hooks.push_stack_value(state, out);
	return true;
}

bool api_lua_push_number(void* raw_state, double val)
{
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || g_vm_hooks.check_stack == nullptr || g_vm_hooks.push_stack_value == nullptr
		|| g_vm_hooks.check_stack(state, 1) == 0)
	{
		return false;
	}
	luau_TValue out{};
	out.type = LUAU_NUMBER;
	out.value.as_float = static_cast<float>(val);
	g_vm_hooks.push_stack_value(state, out);
	return true;
}

bool api_lua_push_string(void* raw_state, const char* str)
{
	auto* state = static_cast<luau_State*>(raw_state);
	if (state == nullptr || str == nullptr || luau_pushstring == nullptr
		|| g_vm_hooks.check_stack == nullptr || g_vm_hooks.check_stack(state, 1) == 0)
	{
		return false;
	}
	return luau_pushstring(state, str) != nullptr;
}

bool api_register_f9_callback(const char* plugin_id, RenoviceLifecycleCallback cb, void* user_data)
{
	if (plugin_id == nullptr || cb == nullptr) return false;
	std::lock_guard lock(g_host_mutex);
	g_f9_callbacks.push_back(F9CallbackEntry{ std::string(plugin_id), cb, user_data });
	return true;
}

void api_log_info(const char* plugin_id, const char* message)
{
	if (plugin_id == nullptr || message == nullptr) return;
	config::info(std::string("RENOVICE NATIVE_PLUGIN [") + plugin_id + "] " + message);
}

void api_log_error(const char* plugin_id, const char* message)
{
	if (plugin_id == nullptr || message == nullptr) return;
	config::error(std::string("RENOVICE NATIVE_PLUGIN [") + plugin_id + "] ERROR: " + message);
}

bool api_is_readable(const void* ptr, std::size_t size)
{
	return ptr != nullptr && size > 0 && !diagnostics::bad_read_ptr(ptr, size);
}

bool api_is_writable(void* ptr, std::size_t size)
{
	return ptr != nullptr && size > 0 && !IsBadWritePtr(ptr, size);
}

std::uintptr_t api_scan_unique(const char* ida_pattern)
{
	if (ida_pattern == nullptr || ida_pattern[0] == '\0') return 0;
	try
	{
		const soup::Module game(nullptr);
		soup::Pointer matches[2]{};
		const auto count = game.range.scanWithMultipleResults(soup::Pattern(ida_pattern), matches);
		if (count != 1) return 0;
		return matches[0].as<std::uintptr_t>();
	}
	catch (...)
	{
		return 0;
	}
}

bool copy_utf8_path(const std::filesystem::path& p, char* buf, std::size_t buf_cap, std::size_t* out_len)
{
	if (p.empty()) return false;
	const auto u8 = p.u8string();
	const std::size_t len = u8.size();
	if (out_len != nullptr) *out_len = len;
	if (buf == nullptr || buf_cap == 0) return true;
	const std::size_t copy_n = (len < buf_cap - 1) ? len : (buf_cap - 1);
	if (copy_n > 0) std::memcpy(buf, u8.data(), copy_n);
	buf[copy_n] = '\0';
	return len < buf_cap;
}

bool api_get_openwf_dir(char* buf, std::size_t buf_cap, std::size_t* out_len)
{
	const auto scripts_dir = config::custom_scripts_directory();
	if (scripts_dir.empty()) return false;
	return copy_utf8_path(scripts_dir.parent_path(), buf, buf_cap, out_len);
}

bool api_get_scripts_dir(char* buf, std::size_t buf_cap, std::size_t* out_len)
{
	return copy_utf8_path(config::custom_scripts_directory(), buf, buf_cap, out_len);
}

bool api_http_post_server(
	const char* plugin_id,
	const char* path,
	const char* content_type,
	const char* body,
	std::size_t body_len
)
{
	if (plugin_id == nullptr || path == nullptr || path[0] != '/') return false;
	if (body == nullptr && body_len > 0) return false;
	try
	{
		const std::string pid(plugin_id);
		const std::string req_path(path);
		const std::string ctype = (content_type != nullptr && content_type[0] != '\0')
			? std::string(content_type)
			: std::string("application/json");
		const std::string payload = (body != nullptr && body_len > 0)
			? std::string(body, body_len)
			: std::string();
		const std::string host = server_host + ":" + std::to_string(secure_connections ? https_port : http_port);
		const bool tls = secure_connections;
		std::thread([pid, req_path, ctype, payload, host, tls]
		{
			try
			{
				soup::HttpRequest request("POST", host, req_path);
				request.use_tls = tls;
				request.setHeader("Content-Type", ctype);
				request.setPayload(payload);
				const auto response = request.execute();
				if (!response.has_value() || response->status_code < 200 || response->status_code >= 300)
				{
					config::log("RENOVICE NATIVE_PLUGIN [" + pid + "] HTTP POST " + req_path + " failed or non-2xx");
				}
				else
				{
					config::verbose_log("RENOVICE NATIVE_PLUGIN [" + pid + "] HTTP POST " + req_path + " accepted");
				}
			}
			catch (const std::exception& ex)
			{
				config::log("RENOVICE NATIVE_PLUGIN [" + pid + "] HTTP POST exception: " + ex.what());
			}
		}).detach();
		return true;
	}
	catch (...)
	{
		return false;
	}
}

std::string ascii_lower_str(std::string_view text)
{
	std::string out(text);
	for (char& c : out)
	{
		if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
	}
	return out;
}

// Parse ScriptStates.json `"scripts"` object cleanly (case-insensitive key match);
// returns false ONLY if the plugin's state key is explicitly set to `false` (default = enabled).
bool is_plugin_enabled_in_states(const std::string& json_text, const std::string& state_key)
{
	if (json_text.empty() || state_key.empty()) return true;
	try
	{
		auto root = soup::json::decode(json_text.data(), json_text.size());
		if (!root || !root->isObj()) return true;
		auto* scripts = root->reinterpretAsObj().find("scripts");
		if (scripts == nullptr || !scripts->isObj()) return true;
		const std::string want = ascii_lower_str(state_key);
		for (const auto& [k, v] : scripts->reinterpretAsObj().children)
		{
			if (!k || !v || !k->isStr() || !v->isBool()) continue;
			if (ascii_lower_str(k->reinterpretAsStr().value) == want)
			{
				return v->asBool().value;
			}
		}
	}
	catch (...) {}
	return true;
}

std::string read_script_states_raw()
{
	std::error_code ec;
	const auto path = config::script_states_path();
	if (path.empty() || !std::filesystem::is_regular_file(path, ec)) return {};
	std::ifstream in(path, std::ios::binary);
	if (!in) return {};
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

struct DiscoveredDll
{
	std::filesystem::path path;
	RenoviceNativeLane lane = RENOVICE_NATIVE_LANE_ADDON;
	std::string state_key;
};

void discover_lane_dir(
	const std::filesystem::path& dir,
	RenoviceNativeLane lane,
	const std::string& key_prefix_extra,
	std::vector<DiscoveredDll>& out
)
{
	std::error_code ec;
	if (!std::filesystem::is_directory(dir, ec)) return;
	std::vector<std::filesystem::path> files;
	for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
	{
		if (ec) break;
		if (!entry.is_regular_file(ec)) continue;
		if (is_native_dll_filename(entry.path(), lane))
		{
			files.push_back(entry.path());
		}
	}
	std::sort(files.begin(), files.end());
	for (const auto& file : files)
	{
		const std::string fname = file.filename().string();
		const std::string rel = key_prefix_extra.empty() ? fname : (key_prefix_extra + "/" + fname);
		out.push_back(DiscoveredDll{ file, lane, make_script_state_key(lane, rel) });
	}
}

RenoviceNativeApiV1 make_api_for_lane(RenoviceNativeLane lane) noexcept
{
	RenoviceNativeApiV1 api{};
	api.api_version = RENOVICE_NATIVE_API_VERSION;
	api.struct_size = sizeof(RenoviceNativeApiV1);
	api.plugin_lane = static_cast<std::uint32_t>(lane);
	api.exe_base = g_exe_base;
	api.exe_size = g_exe_size;
	api.exe_sha256 = g_exe_sha256.c_str();
	api.find_section = &api_find_section;
	api.scan_pattern = &api_scan_pattern;
	api.register_detour = &api_register_detour;
	api.set_detour_enabled = &api_set_detour_enabled;
	api.register_lua_namespace = &api_register_lua_namespace;
	api.lua_arg_count = &api_lua_arg_count;
	api.lua_arg_bool = &api_lua_arg_bool;
	api.lua_arg_number = &api_lua_arg_number;
	api.lua_arg_string = &api_lua_arg_string;
	api.lua_arg_object_ptr = &api_lua_arg_object_ptr;
	api.lua_arg_object_instance_id = &api_lua_arg_object_instance_id;
	api.lua_push_bool = &api_lua_push_bool;
	api.lua_push_number = &api_lua_push_number;
	api.lua_push_string = &api_lua_push_string;
	api.register_f9_callback = &api_register_f9_callback;
	api.log_info = &api_log_info;
	api.log_error = &api_log_error;
	api.game_version_major = game_version / 10000u;
	api.game_version_minor = (game_version / 100u) % 100u;
	api.game_version_patch = game_version % 100u;
	api.is_readable = &api_is_readable;
	api.is_writable = &api_is_writable;
	api.scan_unique = &api_scan_unique;
	api.get_openwf_dir = &api_get_openwf_dir;
	api.get_scripts_dir = &api_get_scripts_dir;
	api.http_post_server = &api_http_post_server;
	return api;
}
} // namespace

void bind_vm_hooks(const HostVmHooks& hooks) noexcept
{
	g_vm_hooks = hooks;
}

void set_executable_digest(std::string_view sha256_hex) noexcept
{
	try
	{
		std::lock_guard lock(g_host_mutex);
		g_exe_sha256.assign(sha256_hex);
	}
	catch (...) {}
}

void initialise() noexcept
{
	try
	{
		{
			std::lock_guard lock(g_host_mutex);
			if (g_initialised) return;
			g_initialised = true;
			const auto mod = soup::Module(nullptr);
			g_exe_base = mod.range.base.as<std::uintptr_t>();
			g_exe_size = mod.range.size;
		}

		const auto scripts_dir = config::custom_scripts_directory();
		if (scripts_dir.empty()) return;
		const auto openwf_root = scripts_dir.parent_path();
		const auto native_root = openwf_root / L"NativeCode";
		const auto addons_dir = native_root / L"Addons";
		const auto replacements_dir = native_root / L"Replacements";

		std::error_code ec;
		std::filesystem::create_directories(addons_dir, ec);
		std::filesystem::create_directories(replacements_dir, ec);

		std::vector<DiscoveredDll> discovered;
		discover_lane_dir(addons_dir, RENOVICE_NATIVE_LANE_ADDON, "", discovered);
		discover_lane_dir(replacements_dir, RENOVICE_NATIVE_LANE_REPLACEMENT, "", discovered);

		// Also scan OpenWF/LuaScripts/Packages/<Pkg>/*.native.dll
		const auto pkgs_dir = config::packages_directory();
		if (!pkgs_dir.empty() && std::filesystem::is_directory(pkgs_dir, ec))
		{
			std::vector<std::filesystem::path> pkg_dirs;
			for (const auto& entry : std::filesystem::directory_iterator(pkgs_dir, ec))
			{
				if (ec) break;
				if (entry.is_directory(ec)) pkg_dirs.push_back(entry.path());
			}
			std::sort(pkg_dirs.begin(), pkg_dirs.end());
			for (const auto& pkg : pkg_dirs)
			{
				discover_lane_dir(pkg, RENOVICE_NATIVE_LANE_PACKAGE, pkg.filename().string(), discovered);
			}
		}

		if (discovered.empty())
		{
			config::verbose("RENOVICE NATIVE_PLUGIN discovery complete count=0");
			return;
		}

		const std::string states_json = read_script_states_raw();
		for (const auto& item : discovered)
		{
			if (g_loaded_plugins.size() >= max_native_plugins)
			{
				config::error("RENOVICE NATIVE_PLUGIN limit reached; skipping remaining DLLs");
				break;
			}
			if (!is_plugin_enabled_in_states(states_json, item.state_key))
			{
				config::info("RENOVICE NATIVE_PLUGIN skipped (disabled) key=" + item.state_key);
				continue;
			}
			HMODULE mod = LoadLibraryExW(item.path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (mod == nullptr)
			{
				config::error("RENOVICE NATIVE_PLUGIN LoadLibraryExW FAIL file=" + item.path.filename().string()
					+ " winerr=" + std::to_string(GetLastError()));
				continue;
			}
			const auto init_fn = reinterpret_cast<RenoviceNativePluginInitFn>(
				GetProcAddress(mod, "renovice_native_plugin_init")
			);
			if (init_fn == nullptr)
			{
				config::error("RENOVICE NATIVE_PLUGIN missing export renovice_native_plugin_init file="
					+ item.path.filename().string());
				FreeLibrary(mod);
				continue;
			}
			const RenoviceNativeApiV1 api = make_api_for_lane(item.lane);
			RenoviceNativePluginInfo info{};
			info.struct_size = sizeof(info);
			tl_init_lane = item.lane;
			bool ok = false;
			try
			{
				ok = init_fn(&api, &info);
			}
			catch (...)
			{
				ok = false;
			}
			tl_init_lane = RENOVICE_NATIVE_LANE_ADDON;
			if (!ok)
			{
				config::error("RENOVICE NATIVE_PLUGIN init returned false file=" + item.path.filename().string());
				continue;
			}
			LoadedPlugin rec{};
			rec.id = (info.id != nullptr && info.id[0] != '\0') ? info.id : item.path.stem().string();
			rec.display_name = (info.display_name != nullptr && info.display_name[0] != '\0') ? info.display_name : rec.id;
			rec.version = (info.version != nullptr && info.version[0] != '\0') ? info.version : "1.0.0";
			rec.state_key = item.state_key;
			rec.lane = item.lane;
			rec.module = mod;
			g_loaded_plugins.push_back(std::move(rec));
			const auto& back = g_loaded_plugins.back();
			config::info("RENOVICE NATIVE_PLUGIN LOAD PASS id=" + back.id
				+ " version=" + back.version + " key=" + back.state_key);
		}
	}
	catch (...)
	{
		config::error("RENOVICE NATIVE_PLUGIN initialise exception");
	}
}

std::size_t publish_lua_namespaces(luau_State* state) noexcept
{
	if (state == nullptr || g_vm_hooks.setfield == nullptr || g_vm_hooks.check_stack == nullptr
		|| luau_createtable == nullptr || luau_pushcclosurek == nullptr)
	{
		return 0;
	}
	std::size_t published = 0;
	std::lock_guard lock(g_host_mutex);
	for (const auto& ns : g_lua_namespaces.namespaces())
	{
		if (g_vm_hooks.check_stack(state, 4) == 0) break;
		luau_createtable(state, 0, static_cast<int>(ns.entries.size()));
		for (const auto& entry : ns.entries)
		{
			luau_pushcclosurek(
				state,
				reinterpret_cast<luau_CFunction>(entry.fn),
				entry.name.c_str(),
				0,
				nullptr
			);
			g_vm_hooks.setfield(state, -2, entry.name.c_str());
		}
		g_vm_hooks.setfield(state, -2, ns.namespace_name.c_str());
		++published;
	}
	return published;
}

void notify_f9_reload() noexcept
{
	std::vector<F9CallbackEntry> snapshot;
	{
		std::lock_guard lock(g_host_mutex);
		snapshot = g_f9_callbacks;
	}
	for (const auto& cb : snapshot)
	{
		if (cb.fn == nullptr) continue;
		try
		{
			cb.fn(cb.user_data);
		}
		catch (...)
		{
			config::error("RENOVICE NATIVE_PLUGIN f9 callback exception plugin=" + cb.plugin_id);
		}
	}
}

bool has_lua_namespace(std::string_view namespace_name) noexcept
{
	std::lock_guard lock(g_host_mutex);
	for (const auto& ns : g_lua_namespaces.namespaces())
	{
		if (ns.namespace_name == namespace_name) return true;
	}
	return false;
}

std::size_t loaded_plugin_count() noexcept
{
	std::lock_guard lock(g_host_mutex);
	return g_loaded_plugins.size();
}
} // namespace renovice::native_plugins
