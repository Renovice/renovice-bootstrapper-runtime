#pragma once
// RENOVICE_NATIVE_PLUGIN_ABI_V1 (2026-12-19)
// Pure C ABI shared between WTSAPI32.dll (host) and standalone C/C++/Rust
// native plugins loaded from:
//   - OpenWF/NativeCode/Addons/*.dll        (chainable hooks & API providers)
//   - OpenWF/NativeCode/Replacements/*.dll  (exclusive 1-per-target replacements)
//   - OpenWF/LuaScripts/Packages/<Mod>/*.native.dll (bundled package plugins)
//
// Plugins export:
//   extern "C" __declspec(dllexport)
//   bool renovice_native_plugin_init(const RenoviceNativeApiV1* api, RenoviceNativePluginInfo* out_info);

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RENOVICE_NATIVE_API_VERSION 1u

typedef enum RenoviceNativeLane
{
	RENOVICE_NATIVE_LANE_ADDON = 1,
	RENOVICE_NATIVE_LANE_REPLACEMENT = 2,
	RENOVICE_NATIVE_LANE_PACKAGE = 3,
} RenoviceNativeLane;

typedef enum RenoviceNativeDetourMode
{
	RENOVICE_DETOUR_HOOK = 1,        // Cooperative hook (calls out_original; allowed in Addons/Replacements/Packages)
	RENOVICE_DETOUR_REPLACEMENT = 2, // Full replacement (may omit out_original; allowed only in Replacements/Packages)
} RenoviceNativeDetourMode;

typedef int (*RenoviceLuaCFunction)(void* luau_state);
typedef void (*RenoviceLifecycleCallback)(void* user_data);

typedef struct RenoviceLuaReg
{
	const char* name;
	RenoviceLuaCFunction fn;
} RenoviceLuaReg;

typedef struct RenoviceNativePluginInfo
{
	uint32_t struct_size;     // Set by host to sizeof(RenoviceNativePluginInfo)
	const char* id;           // Unique short plugin identifier (e.g. "RenoviceAiTokens")
	const char* display_name; // Human-readable name shown in logs/UI
	const char* version;      // Semantic version string (e.g. "1.0.0")
} RenoviceNativePluginInfo;

typedef struct RenoviceNativeApiV1
{
	uint32_t api_version;     // == RENOVICE_NATIVE_API_VERSION
	uint32_t struct_size;     // == sizeof(RenoviceNativeApiV1)
	uint32_t plugin_lane;     // RenoviceNativeLane this DLL was loaded from

	// Target executable identity
	uintptr_t exe_base;
	size_t exe_size;
	const char* exe_sha256;   // 64-char lowercase hex (empty if unavailable)

	// PE & memory helpers
	bool (*find_section)(const char* name, uintptr_t* out_start, size_t* out_size);
	uintptr_t (*scan_pattern)(uintptr_t start, size_t size, const char* ida_pattern);

	// Centralized process-owned detour & replacement manager
	// Returns opaque handle (>0) on success, 0 on conflict or failure.
	uint64_t (*register_detour)(
		const char* plugin_id,
		const char* hook_name,
		void* target,
		void* detour,
		uint32_t mode,
		void** out_original
	);
	bool (*set_detour_enabled)(uint64_t handle, bool enabled);

	// DE Luau `_T.RENOVICE.<namespace>` registration + version-independent value helpers
	bool (*register_lua_namespace)(
		const char* plugin_id,
		const char* namespace_name,
		const RenoviceLuaReg* entries,
		size_t count
	);
	int (*lua_arg_count)(void* luau_state);
	bool (*lua_arg_bool)(void* luau_state, int idx, bool default_val);
	bool (*lua_arg_number)(void* luau_state, int idx, double* out_val);
	bool (*lua_arg_string)(void* luau_state, int idx, char* buf, size_t buf_cap, size_t* out_len);
	bool (*lua_arg_object_ptr)(void* luau_state, int idx, void** out_obj);
	bool (*lua_arg_object_instance_id)(void* luau_state, int idx, uint32_t* out_id);
	bool (*lua_push_bool)(void* luau_state, bool val);
	bool (*lua_push_number)(void* luau_state, double val);
	bool (*lua_push_string)(void* luau_state, const char* str);

	// Lifecycle callbacks (F9 reload clears per-generation plugin state)
	bool (*register_f9_callback)(const char* plugin_id, RenoviceLifecycleCallback cb, void* user_data);

	// Logging
	void (*log_info)(const char* plugin_id, const char* message);
	void (*log_error)(const char* plugin_id, const char* message);

	// Extended ABI v1.1 fields (check api->struct_size >= offsetof(...) + sizeof(...) before use):
	uint32_t game_version_major; // e.g. 45
	uint32_t game_version_minor; // e.g. 0
	uint32_t game_version_patch; // e.g. 2

	// Safe memory probes (VirtualQuery / SEH-safe)
	bool (*is_readable)(const void* ptr, size_t size);
	bool (*is_writable)(void* ptr, size_t size);

	// Unique IDA pattern scan across the full executable image (returns 0 if 0 or >1 matches)
	uintptr_t (*scan_unique)(const char* ida_pattern);

	// Host directories & async OpenWF server HTTP POST
	bool (*get_openwf_dir)(char* buf, size_t buf_cap, size_t* out_len);
	bool (*get_scripts_dir)(char* buf, size_t buf_cap, size_t* out_len);
	bool (*http_post_server)(
		const char* plugin_id,
		const char* path,
		const char* content_type,
		const char* body,
		size_t body_len
	);
} RenoviceNativeApiV1;

typedef bool (*RenoviceNativePluginInitFn)(
	const RenoviceNativeApiV1* api,
	RenoviceNativePluginInfo* out_info
);

#ifdef __cplusplus
}
#endif
