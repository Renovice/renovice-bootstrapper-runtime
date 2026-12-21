#include <winsock2.h>
#include <windows.h>

#include "injection_extensions.hpp"

#include "config.hpp"
#include "diagnostic_read_probe.hpp"
#include "engine_damage.hpp"
#include "injection.hpp"
#include "topmenu_layout_core.hpp"
#include "../owf_config.hpp"
#include "../owf_label_replacements.hpp"

#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>

#include <HttpRequest.hpp>

namespace renovice::injection
{
namespace
{
constexpr int deployed_string_tag = 6;

ExtensionVmHooks g_ext_hooks{};

std::mutex g_dynamic_topmenu_mutex;
// `std::deque` keeps element addresses stable across pushes so callers can
// safely hold `const PauseTopMenuLayout*` for the process lifetime.
std::deque<PauseTopMenuLayout> g_dynamic_topmenu_layouts;
std::unordered_set<std::uint64_t> g_dynamic_topmenu_attempted;

int server_api_execute(luau_State* state, const char* method)
{
	if (state == nullptr || state->intop == nullptr || luau_gettop(state) < 1
		|| g_ext_hooks.check_stack == nullptr || g_ext_hooks.push_stack_value == nullptr
		|| luau_pushstring == nullptr
		|| g_ext_hooks.check_stack(state, 3) == 0)
	{
		return 0;
	}
	std::string path;
	std::string body;
	bool valid = labels_api_read_string_arg(state->intop[0], 512, path)
		&& path.rfind("/custom/", 0) == 0
		&& path.find_first_of("\r\n ") == std::string::npos;
	if (valid && luau_gettop(state) >= 2 && state->intop[1].type != LUAU_NIL)
	{
		valid = labels_api_read_string_arg(state->intop[1], 16384, body);
	}
	bool ok = false;
	std::string response_body;
	if (!valid)
	{
		response_body = "invalid-path-or-body";
	}
	else
	{
		try
		{
			const auto host = server_host + ":"
				+ std::to_string(secure_connections ? https_port : http_port);
			soup::HttpRequest request(method, host, path);
			request.use_tls = secure_connections;
			if (!body.empty() || std::strcmp(method, "POST") == 0)
			{
				request.setHeader("Content-Type", "application/json");
				request.setPayload(body);
			}
			const auto response = request.execute();
			if (response.has_value())
			{
				ok = response->status_code >= 200 && response->status_code < 300;
				if (response->body.size() > 65536)
				{
					response_body.assign(response->body.data(), 65536);
				}
				else
				{
					response_body = response->body;
				}
			}
			else
			{
				response_body = "no-response";
			}
		}
		catch (const std::exception& e)
		{
			response_body = e.what();
		}
		catch (...)
		{
			response_body = "unknown-exception";
		}
	}
	luau_TValue ok_val{};
	ok_val.type = LUAU_BOOL;
	ok_val.value.as_bool = ok ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, ok_val);
	if (luau_pushstring(state, response_body.c_str()) == nullptr)
	{
		return 1;
	}
	return 2;
}
} // namespace

void bind_extension_vm_hooks(const ExtensionVmHooks& hooks) noexcept
{
	g_ext_hooks = hooks;
}

const PauseTopMenuLayout* resolve_pause_top_menu_layout(std::uint64_t body_key) noexcept
{
	if (const auto* static_layout = pause_top_menu_layout(body_key))
	{
		return static_layout;
	}
	std::lock_guard<std::mutex> lock(g_dynamic_topmenu_mutex);
	for (const auto& entry : g_dynamic_topmenu_layouts)
	{
		if (entry.top_menu_key == body_key)
		{
			return &entry;
		}
	}
	return nullptr;
}

void ensure_dynamic_pause_top_menu_layout(
	std::uint64_t body_key,
	const unsigned char* body,
	std::size_t size
) noexcept
{
	if (body_key == 0 || body == nullptr || size < 16)
	{
		return;
	}
	if (pause_top_menu_layout(body_key) != nullptr)
	{
		return;
	}
	{
		std::lock_guard<std::mutex> lock(g_dynamic_topmenu_mutex);
		if (!g_dynamic_topmenu_attempted.insert(body_key).second)
		{
			return;
		}
	}
	const auto derived = derive_pause_top_menu_layout(body_key, body, size);
	if (derived.ok)
	{
		{
			std::lock_guard<std::mutex> lock(g_dynamic_topmenu_mutex);
			g_dynamic_topmenu_layouts.push_back(derived.layout);
		}
		try
		{
			std::ostringstream msg;
			msg << "RENOVICE TopMenu layout AUTO-DERIVED key=" << std::hex << body_key << std::dec
				<< " init_uv=" << derived.layout.initialize_upvalues
				<< " init_builder=" << derived.layout.initialize_builder_upvalue
				<< " builder_uv=" << derived.layout.builder_upvalues
				<< " builder_dispatch=" << derived.layout.builder_dispatch_upvalue;
			config::info(msg.str());
		}
		catch (...)
		{
		}
	}
	else
	{
		try
		{
			std::ostringstream msg;
			msg << "RENOVICE TopMenu layout AUTO-DERIVE FAIL key=" << std::hex << body_key << std::dec
				<< " reason=" << derived.reason;
			config::log(msg.str());
		}
		catch (...)
		{
		}
	}
}

bool labels_api_read_string_arg(
	const luau_TValue& value,
	std::size_t max_len,
	std::string& out
) noexcept
{
	if ((value.type != LUAU_STRING && value.type != deployed_string_tag)
		|| value.value.as_uintptr == 0
		|| diagnostics::bad_read_ptr(reinterpret_cast<void*>(value.value.as_uintptr), 0x18))
	{
		return false;
	}
	std::uint32_t length = 0;
	std::memcpy(&length, reinterpret_cast<const void*>(value.value.as_uintptr + 0x14), 4);
	if (length > max_len
		|| diagnostics::bad_read_ptr(
			reinterpret_cast<void*>(value.value.as_uintptr), 0x18 + length))
	{
		return false;
	}
	try
	{
		out.assign(reinterpret_cast<const char*>(value.value.as_uintptr + 0x18), length);
		return true;
	}
	catch (...)
	{
		return false;
	}
}

int labels_api_set(luau_State* state)
{
	if (state == nullptr || state->intop == nullptr || luau_gettop(state) < 2
		|| g_ext_hooks.push_stack_value == nullptr)
	{
		return 0;
	}
	std::string tag;
	std::string text;
	const bool ok = labels_api_read_string_arg(state->intop[0], 256, tag)
		&& !tag.empty()
		&& labels_api_read_string_arg(state->intop[1], 4096, text)
		&& set_renovice_label_override(tag, text);
	luau_TValue res{};
	res.type = LUAU_BOOL;
	res.value.as_bool = ok ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, res);
	return 1;
}

int labels_api_clear(luau_State* state)
{
	if (state == nullptr || state->intop == nullptr || luau_gettop(state) < 1
		|| g_ext_hooks.push_stack_value == nullptr)
	{
		return 0;
	}
	std::string tag;
	const bool ok = labels_api_read_string_arg(state->intop[0], 256, tag)
		&& !tag.empty()
		&& clear_renovice_label_override(tag);
	luau_TValue res{};
	res.type = LUAU_BOOL;
	res.value.as_bool = ok ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, res);
	return 1;
}

int labels_api_clear_all(luau_State* state)
{
	if (state == nullptr || g_ext_hooks.push_stack_value == nullptr) return 0;
	clear_all_renovice_label_overrides();
	luau_TValue res{};
	res.type = LUAU_BOOL;
	res.value.as_bool = 1u;
	g_ext_hooks.push_stack_value(state, res);
	return 1;
}

int server_api_get(luau_State* state)
{
	return server_api_execute(state, "GET");
}

int server_api_post(luau_State* state)
{
	return server_api_execute(state, "POST");
}

int damage_api_set_capture(luau_State* state)
{
	if (state == nullptr || state->intop == nullptr || state->outtop == nullptr
		|| g_ext_hooks.check_stack == nullptr || g_ext_hooks.push_stack_value == nullptr
		|| g_ext_hooks.check_stack(state, 2) == 0)
	{
		return 0;
	}
	bool want = false;
	if (luau_gettop(state) >= 1)
	{
		const auto& arg = state->intop[0];
		want = (arg.type == LUAU_BOOL) ? (arg.value.as_bool != 0u)
			: (arg.type != LUAU_NIL);
	}
	if (want && g_ext_hooks.resolve_damage_object_type != nullptr)
	{
		engine_damage::set_type_resolver(g_ext_hooks.resolve_damage_object_type);
	}
	const bool ok = engine_damage::set_stream_capture(want);
	luau_TValue out{};
	out.type = LUAU_BOOL;
	out.value.as_bool = ok ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, out);
	return 1;
}

int damage_api_clear(luau_State* state)
{
	if (state == nullptr || g_ext_hooks.check_stack == nullptr
		|| g_ext_hooks.push_stack_value == nullptr
		|| g_ext_hooks.check_stack(state, 2) == 0)
	{
		return 0;
	}
	engine_damage::clear_stream();
	luau_TValue out{};
	out.type = LUAU_BOOL;
	out.value.as_bool = 1u;
	g_ext_hooks.push_stack_value(state, out);
	return 1;
}

int damage_api_is_active(luau_State* state)
{
	if (state == nullptr || g_ext_hooks.check_stack == nullptr
		|| g_ext_hooks.push_stack_value == nullptr
		|| g_ext_hooks.check_stack(state, 2) == 0)
	{
		return 0;
	}
	luau_TValue out{};
	out.type = LUAU_BOOL;
	out.value.as_bool = engine_damage::is_stream_capture_active() ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, out);
	return 1;
}

int damage_api_drain(luau_State* state)
{
	if (state == nullptr || state->outtop == nullptr
		|| g_ext_hooks.check_stack == nullptr || g_ext_hooks.setfield == nullptr
		|| g_ext_hooks.push_stack_value == nullptr
		|| luau_createtable == nullptr || luau_settable == nullptr || luau_pushstring == nullptr
		|| g_ext_hooks.check_stack(state, 12) == 0)
	{
		return 0;
	}
	std::size_t max_events = 256;
	if (luau_gettop(state) >= 1 && state->intop != nullptr && state->intop[0].type == LUAU_NUMBER)
	{
		const float requested = state->intop[0].value.as_float;
		if (requested >= 1.0f && requested <= 512.0f)
		{
			max_events = static_cast<std::size_t>(requested);
		}
	}
	const auto events = engine_damage::drain_stream(max_events);
	const auto epoch = engine_damage::stream_epoch_ms();
	const auto base_offset = luau_savestack(state, state->outtop);
	luau_createtable(state, static_cast<int>(events.size()), 0);
	const auto push_bool = [&](bool v) {
		luau_TValue tv{};
		tv.type = LUAU_BOOL;
		tv.value.as_bool = v ? 1u : 0u;
		g_ext_hooks.push_stack_value(state, tv);
	};
	for (std::size_t i = 0; i < events.size(); ++i)
	{
		const auto& ev = events[i];
		if (g_ext_hooks.check_stack(state, 8) == 0)
		{
			break;
		}
		if (!luau_push_number(state, static_cast<float>(i + 1)))
		{
			break;
		}
		luau_createtable(state, 0, 16);
		const double rel_sec = (ev.tick_ms >= epoch)
			? static_cast<double>(ev.tick_ms - epoch) / 1000.0
			: 0.0;
		luau_push_number(state, static_cast<float>(rel_sec));
		g_ext_hooks.setfield(state, -2, "time");
		luau_push_number(state, static_cast<float>(ev.pool_loss));
		g_ext_hooks.setfield(state, -2, "poolLoss");
		luau_push_number(state, static_cast<float>(ev.hit_damage));
		g_ext_hooks.setfield(state, -2, "hitDamage");
		luau_push_number(state, static_cast<float>(ev.health_loss));
		g_ext_hooks.setfield(state, -2, "healthLoss");
		luau_push_number(state, static_cast<float>(ev.shield_loss));
		g_ext_hooks.setfield(state, -2, "shieldLoss");
		luau_push_number(state, static_cast<float>(ev.overguard_loss));
		g_ext_hooks.setfield(state, -2, "overguardLoss");
		luau_push_number(state, static_cast<float>(ev.raw));
		g_ext_hooks.setfield(state, -2, "raw");
		luau_push_number(state, static_cast<float>(ev.main_type));
		g_ext_hooks.setfield(state, -2, "mainType");
		luau_push_number(state, static_cast<float>(ev.source_proc_type));
		g_ext_hooks.setfield(state, -2, "procType");
		push_bool(ev.killed);
		g_ext_hooks.setfield(state, -2, "killed");
		push_bool(ev.pool_complete);
		g_ext_hooks.setfield(state, -2, "poolComplete");
		char ptr_buf[24]{};
		std::snprintf(ptr_buf, sizeof(ptr_buf), "0x%llx", static_cast<unsigned long long>(ev.target));
		if (luau_pushstring(state, ptr_buf) != nullptr)
		{
			g_ext_hooks.setfield(state, -2, "target");
		}
		if (luau_pushstring(state, ev.target_type.c_str()) != nullptr)
		{
			g_ext_hooks.setfield(state, -2, "targetType");
		}
		if (!ev.source_type.empty() && luau_pushstring(state, ev.source_type.c_str()) != nullptr)
		{
			g_ext_hooks.setfield(state, -2, "sourceType");
		}
		if (!ev.source_object_type.empty() && luau_pushstring(state, ev.source_object_type.c_str()) != nullptr)
		{
			g_ext_hooks.setfield(state, -2, "sourceObjectType");
		}
		if (!ev.source_script.empty() && luau_pushstring(state, ev.source_script.c_str()) != nullptr)
		{
			g_ext_hooks.setfield(state, -2, "sourceScript");
		}
		luau_settable(state, -3);
	}
	auto* const base = luau_restorestack(state, base_offset);
	const luau_TValue result_table = base[0];
	state->outtop = base;
	return append_game_vm_stack_value(state, result_table) ? 1 : 0;
}

int damage_api_save_run(luau_State* state)
{
	if (state == nullptr || state->intop == nullptr || state->outtop == nullptr
		|| luau_gettop(state) < 2 || g_ext_hooks.check_stack == nullptr
		|| g_ext_hooks.push_stack_value == nullptr || luau_pushstring == nullptr
		|| g_ext_hooks.check_stack(state, 3) == 0)
	{
		return 0;
	}
	std::string raw_slug;
	std::string payload;
	bool ok = labels_api_read_string_arg(state->intop[0], 96, raw_slug)
		&& labels_api_read_string_arg(state->intop[1], 262144, payload)
		&& !payload.empty();
	std::string detail;
	if (!ok)
	{
		detail = "invalid-arguments";
	}
	else if (!config::diagnostics_enabled())
	{
		ok = false;
		detail = "diagnostics-disabled";
	}
	else
	{
		std::string slug;
		slug.reserve(raw_slug.size());
		for (const char ch : raw_slug)
		{
			const unsigned char c = static_cast<unsigned char>(ch);
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
				|| (c >= '0' && c <= '9') || c == '_' || c == '-')
			{
				slug.push_back(ch);
			}
			else if (c == ' ' || c == '/')
			{
				if (!slug.empty() && slug.back() != '_') slug.push_back('_');
			}
		}
		if (slug.empty()) slug = "run";
		if (slug.size() > 64) slug.resize(64);

		SYSTEMTIME st{};
		GetLocalTime(&st);
		char ts[32]{};
		std::snprintf(ts, sizeof(ts), "%04u-%02u-%02u_%02u%02u%02u",
			static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
			static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
			static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));

		std::error_code ec;
		const auto root = config::custom_scripts_directory();
		if (root.empty())
		{
			ok = false;
			detail = "logs-root-unavailable";
		}
		else
		{
			const auto dir = root / "Logs" / "dps_runs";
			std::filesystem::create_directories(dir, ec);
			if (ec)
			{
				ok = false;
				detail = "mkdir-failed";
			}
			else
			{
				std::string filename = std::string(ts) + "_" + slug + ".json";
				auto full_path = dir / filename;
				for (unsigned int suffix = 2; std::filesystem::exists(full_path, ec) && suffix <= 99; ++suffix)
				{
					filename = std::string(ts) + "_" + slug + "_" + std::to_string(suffix) + ".json";
					full_path = dir / filename;
				}
				std::ofstream out(full_path, std::ios::binary | std::ios::trunc);
				if (!out)
				{
					ok = false;
					detail = "file-open-failed";
				}
				else
				{
					out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
					out.flush();
					ok = static_cast<bool>(out);
					detail = ok ? filename : "file-write-failed";
				}
			}
		}
	}
	luau_TValue ok_val{};
	ok_val.type = LUAU_BOOL;
	ok_val.value.as_bool = ok ? 1u : 0u;
	g_ext_hooks.push_stack_value(state, ok_val);
	if (luau_pushstring(state, detail.c_str()) == nullptr)
	{
		return 1;
	}
	return 2;
}
} // namespace renovice::injection
