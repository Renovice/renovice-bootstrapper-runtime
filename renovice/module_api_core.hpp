#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>

namespace renovice::module_api
{
inline constexpr const char* registry_closures_key = "RENOVICE.module-closures.v1";
inline constexpr const char* shared_module_field = "module";
inline constexpr std::size_t max_captured_closures_per_root = 128;
inline constexpr std::int32_t max_valid_proto_id = 65535;

enum class PublishFailure : std::uint8_t
{
	none = 0,
	prerequisite,
	api_table_missing,
	stack_capacity,
	readback_mismatch,
};

inline constexpr const char* publish_failure_label(PublishFailure failure) noexcept
{
	switch (failure)
	{
	case PublishFailure::none: return "none";
	case PublishFailure::prerequisite: return "prerequisite";
	case PublishFailure::api_table_missing: return "api-table-missing";
	case PublishFailure::stack_capacity: return "stack-capacity";
	case PublishFailure::readback_mismatch: return "readback-mismatch";
	}
	return "unknown";
}

inline bool is_lower_hex_digit(char ch) noexcept
{
	return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

/// Parse an exact 16-character lowercase hex content key.
inline bool parse_content_key(const char* text, std::size_t length, std::uint64_t& out) noexcept
{
	if (text == nullptr || length != 16) return false;
	std::uint64_t acc = 0;
	for (std::size_t i = 0; i != 16; ++i)
	{
		const char ch = text[i];
		if (!is_lower_hex_digit(ch)) return false;
		const std::uint64_t nibble = (ch >= '0' && ch <= '9')
			? static_cast<std::uint64_t>(ch - '0')
			: static_cast<std::uint64_t>(10 + (ch - 'a'));
		acc = (acc << 4) | nibble;
	}
	out = acc;
	return true;
}

inline void format_content_key(std::uint64_t key, char (&out)[17]) noexcept
{
	static constexpr char digits[] = "0123456789abcdef";
	for (std::size_t i = 0; i != 16; ++i)
	{
		const unsigned shift = static_cast<unsigned>((15 - i) * 4);
		out[i] = digits[(key >> shift) & 0xFu];
	}
	out[16] = '\0';
}

/// Validate a prototype ID passed from Lua (`0..=65535`, exact integer; in Luau bytecode post-order, proto 0 is the first child function).
inline bool parse_proto_id(float raw, std::int32_t& out) noexcept
{
	if (!std::isfinite(raw)) return false;
	if (raw < 0.0f || raw > static_cast<float>(max_valid_proto_id)) return false;
	const auto truncated = static_cast<std::int32_t>(raw);
	if (static_cast<float>(truncated) != raw) return false;
	out = truncated;
	return true;
}

struct ProtoAddressBinding
{
	std::uintptr_t address = 0;
	std::int32_t bytecode_id = -1;
};
static_assert(std::is_trivially_copyable_v<ProtoAddressBinding>);

/// Resolve a live `Proto*` address against a module's prototype bindings (excluding `root_address`).
/// Returns `-1` when not found or when the matched prototype is the root chunk.
inline std::int32_t resolve_child_proto_id(
	std::uintptr_t proto_address,
	std::uintptr_t root_address,
	const ProtoAddressBinding* bindings,
	std::size_t binding_count) noexcept
{
	if (proto_address == 0 || proto_address == root_address || bindings == nullptr || binding_count == 0)
		return -1;
	for (std::size_t i = 0; i != binding_count; ++i)
	{
		if (bindings[i].address == proto_address)
		{
			return bindings[i].bytecode_id >= 0 ? bindings[i].bytecode_id : -1;
		}
	}
	return -1;
}

/// Deduplicated bounded append for captured `(proto_id, register_index)` slots.
inline bool record_unique_capture_id(
	std::int32_t proto_id,
	std::int32_t* ids,
	std::size_t& count,
	std::size_t capacity) noexcept
{
	if (proto_id < 0 || ids == nullptr || count >= capacity) return false;
	for (std::size_t i = 0; i != count; ++i)
	{
		if (ids[i] == proto_id) return false;
	}
	ids[count++] = proto_id;
	return true;
}
}
