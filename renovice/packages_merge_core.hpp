#pragma once

#include "content_overlay_core.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace renovice::packages_merge
{
inline constexpr std::uint32_t kPackagesHeaderSize = 20u;
inline constexpr std::uint32_t kPackagesVersion = 46u; // 0x2E (U45.0.1+)
inline constexpr std::uint32_t kPackagesFlags = 1u;
inline constexpr std::uint64_t kLcgMul = 0x5851F42D4C957F2Dull;
inline constexpr std::uint64_t kLcgAdd = 0x14057B7EF767814Full;
inline constexpr std::uint64_t kLcgTailMul = 0xFFFFFFFD4C957F2Dull;
inline constexpr std::uint64_t kLcgTailSub = 0x108987EB1ull;

inline std::uint32_t read_u32_le(const std::uint8_t* p) noexcept
{
	return static_cast<std::uint32_t>(p[0])
		| (static_cast<std::uint32_t>(p[1]) << 8)
		| (static_cast<std::uint32_t>(p[2]) << 16)
		| (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint32_t read_u32_be(const std::uint8_t* p) noexcept
{
	return (static_cast<std::uint32_t>(p[0]) << 24)
		| (static_cast<std::uint32_t>(p[1]) << 16)
		| (static_cast<std::uint32_t>(p[2]) << 8)
		| static_cast<std::uint32_t>(p[3]);
}

inline void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v)
{
	out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
	out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
	out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
	out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

inline void write_u32_le(std::uint8_t* p, std::uint32_t v) noexcept
{
	p[0] = static_cast<std::uint8_t>(v & 0xFFu);
	p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
	p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
	p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

inline bool read_uleb128(
	std::span<const std::uint8_t> buf,
	std::size_t& offset,
	std::uint64_t& value_out) noexcept
{
	std::uint64_t result = 0;
	unsigned shift = 0;
	while (offset < buf.size())
	{
		const std::uint8_t b = buf[offset++];
		if (shift >= 64) return false;
		result |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
		if ((b & 0x80u) == 0u)
		{
			value_out = result;
			return true;
		}
		shift += 7;
	}
	return false;
}

inline void append_uleb128(std::vector<std::uint8_t>& out, std::uint64_t value)
{
	do
	{
		std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7Fu);
		value >>= 7;
		if (value != 0) byte |= 0x80u;
		out.push_back(byte);
	} while (value != 0);
}

inline std::string_view trim_ascii(std::string_view sv) noexcept
{
	while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
	{
		sv.remove_prefix(1);
	}
	while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
	{
		sv.remove_suffix(1);
	}
	return sv;
}

inline bool parse_hex_byte(std::string_view token, std::uint8_t& out) noexcept
{
	if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
	{
		token.remove_prefix(2);
	}
	if (token.empty() || token.size() > 2) return false;
	std::uint32_t val = 0;
	for (char ch : token)
	{
		val <<= 4;
		if (ch >= '0' && ch <= '9') val |= static_cast<std::uint32_t>(ch - '0');
		else if (ch >= 'a' && ch <= 'f') val |= static_cast<std::uint32_t>(10 + (ch - 'a'));
		else if (ch >= 'A' && ch <= 'F') val |= static_cast<std::uint32_t>(10 + (ch - 'A'));
		else return false;
	}
	out = static_cast<std::uint8_t>(val);
	return true;
}

// Check if a filename ends with ".type" (case-insensitive).
inline bool has_type_extension(std::string_view path) noexcept
{
	constexpr std::string_view kExt = ".type";
	return path.size() > kExt.size()
		&& content_overlay::ascii_iequals(path.substr(path.size() - kExt.size()), kExt);
}

// Convert a relative path under OpenWF/Content/ (with or without leading "H.Misc/")
// ending in ".type" into a canonical Warframe type path (e.g. "/Lotus/Custom/Belt/MyBelt").
inline bool normalize_custom_type_path(std::string_view rel_path, std::string& type_path_out)
{
	type_path_out.clear();
	if (!has_type_extension(rel_path)) return false;

	std::string_view without_ext = rel_path.substr(0, rel_path.size() - 5);
	std::string canonical;
	if (!content_overlay::normalize_virtual_asset_path(without_ext, canonical))
	{
		return false;
	}

	// Optional "H.Misc/" prefix (when modders place .type inside OpenWF/Content/H.Misc/Lotus/...)
	constexpr std::string_view kHMiscPrefix = "/h.misc/";
	if (canonical.size() > kHMiscPrefix.size()
		&& content_overlay::ascii_iequals(std::string_view(canonical.data(), kHMiscPrefix.size()), kHMiscPrefix))
	{
		canonical.erase(0, kHMiscPrefix.size() - 1); // keep leading '/'
	}

	// Must have at least "/<Dir>/<TypeName>" (at least two '/' characters).
	const std::size_t last_slash = canonical.rfind('/');
	if (last_slash == std::string::npos || last_slash == 0 || last_slash + 1 >= canonical.size())
	{
		return false;
	}

	type_path_out = std::move(canonical);
	return true;
}

struct CustomTypeSpec
{
	std::string full_path;                  // e.g. "/Lotus/Custom/Belt/MyBelt"
	std::string dir_path;                   // e.g. "/Lotus/Custom/Belt/"
	std::string name;                       // e.g. "MyBelt"
	std::string parent_path;                // e.g. "/Lotus/Upgrades/Skins/Armor/DefaultBelt" (or empty if Parent=NONE)
	std::string own_text;                   // LF-normalized own property text (empty => hasText=0)
	bool has_explicit_flags = false;
	std::array<std::uint8_t, 3> flags = { 0x01u, 0x00u, 0x01u };
	std::uint8_t dir_marker = 0x01u;
};

// Parse a modder-authored .type text file into a validated CustomTypeSpec.
// Format:
//   # optional comments (starting with # or //)
//   Parent=/Lotus/Fx/SomeStockParent
//   # optional: Flags=09 20 02
//   # optional: DirMarker=01
//   ---               (optional explicit separator)
//   PropertyA=1
//   PropertyB={1, 2, 3}
inline bool parse_custom_type_file(
	std::string_view virtual_type_path,
	std::string_view raw_text,
	CustomTypeSpec& out,
	std::string& error_out)
{
	out = CustomTypeSpec{};
	error_out.clear();

	std::string canonical_path;
	if (has_type_extension(virtual_type_path))
	{
		if (!normalize_custom_type_path(virtual_type_path, canonical_path))
		{
			error_out = "invalid custom .type virtual path: " + std::string(virtual_type_path);
			return false;
		}
	}
	else
	{
		if (!content_overlay::normalize_virtual_asset_path(virtual_type_path, canonical_path))
		{
			error_out = "invalid custom type virtual path: " + std::string(virtual_type_path);
			return false;
		}
		const std::size_t ls = canonical_path.rfind('/');
		if (ls == std::string::npos || ls == 0 || ls + 1 >= canonical_path.size())
		{
			error_out = "custom type path must contain at least one directory segment: " + canonical_path;
			return false;
		}
	}

	const std::size_t last_slash = canonical_path.rfind('/');
	out.full_path = canonical_path;
	out.dir_path = canonical_path.substr(0, last_slash + 1);
	out.name = canonical_path.substr(last_slash + 1);

	// Strip optional UTF-8 BOM.
	if (raw_text.size() >= 3
		&& static_cast<unsigned char>(raw_text[0]) == 0xEFu
		&& static_cast<unsigned char>(raw_text[1]) == 0xBBu
		&& static_cast<unsigned char>(raw_text[2]) == 0xBFu)
	{
		raw_text.remove_prefix(3);
	}

	bool in_header = true;
	bool saw_parent = false;
	std::string body;
	body.reserve(raw_text.size());

	std::size_t pos = 0;
	while (pos <= raw_text.size())
	{
		const std::size_t nl = raw_text.find('\n', pos);
		const bool has_nl = (nl != std::string_view::npos);
		std::string_view line = has_nl
			? raw_text.substr(pos, nl - pos)
			: raw_text.substr(pos);
		if (!line.empty() && line.back() == '\r')
		{
			line.remove_suffix(1);
		}
		const std::size_t next_pos = has_nl ? (nl + 1) : (raw_text.size() + 1);

		if (in_header)
		{
			const std::string_view trimmed = trim_ascii(line);
			if (trimmed.empty()
				|| trimmed[0] == '#'
				|| (trimmed.size() >= 2 && trimmed[0] == '/' && trimmed[1] == '/'))
			{
				pos = next_pos;
				continue;
			}
			if (trimmed == "---")
			{
				in_header = false;
				pos = next_pos;
				continue;
			}

			const std::size_t eq = trimmed.find('=');
			if (eq != std::string_view::npos)
			{
				const std::string_view key = trim_ascii(trimmed.substr(0, eq));
				const std::string_view val = trim_ascii(trimmed.substr(eq + 1));

				if (content_overlay::ascii_iequals(key, "Parent")
					|| content_overlay::ascii_iequals(key, "ParentType")
					|| content_overlay::ascii_iequals(key, "BaseType"))
				{
					saw_parent = true;
					if (val.empty() || content_overlay::ascii_iequals(val, "NONE"))
					{
						out.parent_path.clear();
					}
					else
					{
						std::string norm_parent;
						if (!content_overlay::normalize_virtual_asset_path(val, norm_parent))
						{
							error_out = "invalid Parent path in " + out.full_path + ": " + std::string(val);
							return false;
						}
						out.parent_path = std::move(norm_parent);
					}
					pos = next_pos;
					continue;
				}
				if (content_overlay::ascii_iequals(key, "Flags"))
				{
					// Expect 3 hex bytes separated by spaces or commas (e.g. "09 20 02").
					std::array<std::uint8_t, 3> parsed{};
					std::size_t count = 0;
					std::size_t cur = 0;
					while (cur < val.size() && count < 3)
					{
						while (cur < val.size() && (val[cur] == ' ' || val[cur] == '\t' || val[cur] == ','))
						{
							++cur;
						}
						const std::size_t start = cur;
						while (cur < val.size() && val[cur] != ' ' && val[cur] != '\t' && val[cur] != ',')
						{
							++cur;
						}
						if (cur > start)
						{
							if (!parse_hex_byte(val.substr(start, cur - start), parsed[count]))
							{
								error_out = "invalid hex byte in Flags directive of " + out.full_path;
								return false;
							}
							++count;
						}
					}
					while (cur < val.size() && (val[cur] == ' ' || val[cur] == '\t' || val[cur] == ','))
					{
						++cur;
					}
					if (count != 3 || cur != val.size())
					{
						error_out = "Flags directive must specify exactly 3 hex bytes in " + out.full_path;
						return false;
					}
					out.has_explicit_flags = true;
					out.flags = parsed;
					pos = next_pos;
					continue;
				}
				if (content_overlay::ascii_iequals(key, "DirMarker"))
				{
					std::uint8_t marker = 0;
					if (!parse_hex_byte(val, marker))
					{
						error_out = "invalid hex byte in DirMarker directive of " + out.full_path;
						return false;
					}
					out.dir_marker = marker;
					pos = next_pos;
					continue;
				}
			}

			// First non-directive line begins the property text body.
			in_header = false;
		}

		if (!line.empty() || !body.empty())
		{
			body.append(line.data(), line.size());
			if (has_nl) body.push_back('\n');
		}
		pos = next_pos;
	}

	if (!saw_parent)
	{
		error_out = "missing required Parent=/... directive in " + out.full_path;
		return false;
	}
	if (out.parent_path.empty() && !out.has_explicit_flags)
	{
		error_out = "Parent=NONE requires explicit Flags=XX YY ZZ in " + out.full_path;
		return false;
	}

	// Trim trailing blank lines; if non-empty, ensure single trailing '\n' (matching stock Packages.bin).
	while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ' || body.back() == '\t'))
	{
		body.pop_back();
	}
	if (!body.empty())
	{
		body.push_back('\n');
	}
	out.own_text = std::move(body);
	return true;
}

struct StockDirSpan
{
	std::string dir_lower;
	std::size_t type_count_off = 0;
	std::uint32_t type_count = 0;
	std::size_t dir_end_off = 0;
	std::size_t bit_end_pos = 0;
	std::size_t cs_end_off = 0;
	std::size_t cz_end_off = 0;
};

struct PackagesBinLayout
{
	std::uint32_t seed = 0;
	std::size_t dir_count_off = 0;
	std::uint32_t dir_count = 0;
	std::size_t cf_off = 0;
	std::uint32_t cf_len = 0;
	std::size_t cs_off = 0;
	std::uint32_t cs_len = 0;
	std::uint32_t dict_size = 0;
	std::size_t cz_off = 0;
	std::uint32_t cz_len = 0;
	std::size_t entity_off = 0;
	std::uint32_t entity_count = 0;
	std::size_t table_off = 0;
	std::size_t stock_bits_used = 0;
	std::size_t stock_text_count = 0;
	std::unordered_map<std::string, std::array<std::uint8_t, 3>> stock_type_flags_lower;
	std::vector<StockDirSpan> stock_dirs;
	std::unordered_map<std::string, std::size_t> stock_dir_index_lower;
};

// Exact deterministic parser matching Warframe.x64.exe TypeMgr::LoadPackagesBin @ 0xF0BC0 (U45.0.1).
inline bool parse_packages_bin_layout(
	std::span<const std::uint8_t> data,
	PackagesBinLayout& out,
	std::string& error_out)
{
	out = PackagesBinLayout{};
	error_out.clear();

	if (data.size() < 32)
	{
		error_out = "Packages.bin smaller than 32-byte header";
		return false;
	}

	std::size_t p = 16;
	const std::uint32_t hdr_size = read_u32_le(data.data() + p); p += 4;
	const std::uint32_t ver = read_u32_le(data.data() + p); p += 4;
	const std::uint32_t flags = read_u32_le(data.data() + p); p += 4;
	const std::uint32_t seed = read_u32_le(data.data() + p); p += 4;

	if (hdr_size != kPackagesHeaderSize || ver != kPackagesVersion || flags != kPackagesFlags)
	{
		error_out = "Packages.bin header mismatch (expected hdrSize=20, ver=46, flags=1)";
		return false;
	}
	out.seed = seed;

	std::uint64_t lcg = static_cast<std::uint64_t>(seed) * kLcgMul + kLcgAdd;
	const std::size_t skip1 = static_cast<std::size_t>((lcg >> 32) & 0xFFu);
	if (p + skip1 + 4 > data.size())
	{
		error_out = "Packages.bin truncated in skip1/manifest header";
		return false;
	}
	p += skip1;

	const std::uint32_t manifest_cnt = read_u32_le(data.data() + p); p += 4;
	for (std::uint32_t m = 0; m < manifest_cnt; ++m)
	{
		if (p + 4 > data.size())
		{
			error_out = "Packages.bin truncated in manifest entry length";
			return false;
		}
		const std::uint32_t sl = read_u32_le(data.data() + p); p += 4;
		if (p + sl + 2 > data.size())
		{
			error_out = "Packages.bin truncated in manifest entry body";
			return false;
		}
		p += static_cast<std::size_t>(sl) + 2;
	}

	if (p + 4 > data.size())
	{
		error_out = "Packages.bin truncated before dir_count";
		return false;
	}
	out.dir_count_off = p;
	out.dir_count = read_u32_le(data.data() + p); p += 4;

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip2 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	if (p + skip2 + 4 > data.size())
	{
		error_out = "Packages.bin truncated before comFlags";
		return false;
	}
	p += skip2;
	out.cf_off = p;
	out.cf_len = read_u32_le(data.data() + p); p += 4;
	if (p + out.cf_len > data.size())
	{
		error_out = "Packages.bin truncated inside comFlags";
		return false;
	}
	const std::span<const std::uint8_t> com_flags(data.data() + p, out.cf_len);
	p += out.cf_len;

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip3 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	if (p + skip3 + 4 > data.size())
	{
		error_out = "Packages.bin truncated before comSize";
		return false;
	}
	p += skip3;
	out.cs_off = p;
	out.cs_len = read_u32_le(data.data() + p); p += 4;
	if (out.cs_len < 4 || p + out.cs_len > data.size())
	{
		error_out = "Packages.bin truncated inside comSize";
		return false;
	}
	const std::span<const std::uint8_t> com_size(data.data() + p, out.cs_len);
	out.dict_size = read_u32_le(com_size.data());
	p += out.cs_len;

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip4 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	if (p + skip4 + 4 > data.size())
	{
		error_out = "Packages.bin truncated before comZ";
		return false;
	}
	p += skip4;
	out.cz_off = p;
	out.cz_len = read_u32_le(data.data() + p); p += 4;
	if (out.dict_size > out.cz_len || p + out.cz_len > data.size())
	{
		error_out = "Packages.bin truncated inside comZ";
		return false;
	}
	p += out.cz_len;

	if (p + 4 > data.size())
	{
		error_out = "Packages.bin truncated before entity_count";
		return false;
	}
	out.entity_off = p;
	out.entity_count = read_u32_le(data.data() + p); p += 4;

	const std::uint64_t lcg5 = lcg * kLcgTailMul - kLcgTailSub;
	const std::size_t skip5 = static_cast<std::size_t>((lcg5 >> 32) & 0x0Fu);
	if (p + skip5 > data.size())
	{
		error_out = "Packages.bin truncated in skip5";
		return false;
	}
	p += skip5;
	out.table_off = p;

	// Walk all directories and entities to verify exact stream alignment and index stock types + 3-byte flags.
	std::size_t bit_pos = 0;
	auto read_bit = [&](std::uint8_t& bit_out) -> bool
	{
		const std::size_t byte_idx = bit_pos >> 3;
		if (byte_idx >= com_flags.size()) return false;
		bit_out = static_cast<std::uint8_t>((com_flags[byte_idx] >> (bit_pos & 7u)) & 1u);
		++bit_pos;
		return true;
	};

	std::size_t cs_pos = 4; // skip leading dict_size u32
	std::uint64_t frame_bytes_sum = 0;
	std::size_t seen_entities = 0;
	std::size_t text_count = 0;

	out.stock_type_flags_lower.reserve(out.entity_count);
	out.stock_dirs.reserve(out.dir_count);
	out.stock_dir_index_lower.reserve(out.dir_count);

	for (std::uint32_t d = 0; d < out.dir_count; ++d)
	{
		if (p + 4 > data.size())
		{
			error_out = "Packages.bin truncated in directory length";
			return false;
		}
		const std::uint32_t dir_len = read_u32_le(data.data() + p); p += 4;
		if (p + dir_len + 1 + 4 > data.size())
		{
			error_out = "Packages.bin truncated in directory header";
			return false;
		}
		const std::string_view dir_sv(reinterpret_cast<const char*>(data.data() + p), dir_len);
		const std::string dir_lower = content_overlay::ascii_lower_copy(dir_sv);
		p += dir_len + 1; // + dir_marker
		const std::size_t type_count_off = p;
		const std::uint32_t type_count = read_u32_le(data.data() + p); p += 4;

		for (std::uint32_t t = 0; t < type_count; ++t)
		{
			if (p + 4 > data.size())
			{
				error_out = "Packages.bin truncated in entity name length";
				return false;
			}
			const std::uint32_t name_len = read_u32_le(data.data() + p); p += 4;
			if (p + name_len + 3 + 4 > data.size())
			{
				error_out = "Packages.bin truncated in entity record";
				return false;
			}
			const std::string_view name_sv(reinterpret_cast<const char*>(data.data() + p), name_len);
			p += name_len;
			const std::array<std::uint8_t, 3> f3 = { data[p], data[p + 1], data[p + 2] };
			p += 3;
			const std::uint32_t parent_len = read_u32_le(data.data() + p); p += 4;
			if (p + parent_len > data.size())
			{
				error_out = "Packages.bin truncated in entity parent string";
				return false;
			}
			p += parent_len;

			std::string full_lower;
			full_lower.reserve(dir_lower.size() + name_len);
			full_lower.append(dir_lower);
			for (char ch : name_sv)
			{
				full_lower.push_back(content_overlay::ascii_lower_char(ch));
			}
			out.stock_type_flags_lower.emplace(std::move(full_lower), f3);

			std::uint8_t has_text = 0;
			if (!read_bit(has_text))
			{
				error_out = "Packages.bin comFlags exhausted while reading hasText";
				return false;
			}
			if (has_text != 0)
			{
				++text_count;
				std::uint8_t is_comp = 0;
				if (!read_bit(is_comp))
				{
					error_out = "Packages.bin comFlags exhausted while reading isCompressed";
					return false;
				}
				std::uint64_t frame_sz = 0;
				if (!read_uleb128(com_size, cs_pos, frame_sz))
				{
					error_out = "Packages.bin comSize exhausted";
					return false;
				}
				frame_bytes_sum += frame_sz;
			}
			++seen_entities;
		}

		StockDirSpan dspan;
		dspan.dir_lower = dir_lower;
		dspan.type_count_off = type_count_off;
		dspan.type_count = type_count;
		dspan.dir_end_off = p;
		dspan.bit_end_pos = bit_pos;
		dspan.cs_end_off = cs_pos;
		dspan.cz_end_off = static_cast<std::size_t>(out.dict_size) + static_cast<std::size_t>(frame_bytes_sum);
		out.stock_dir_index_lower.emplace(dir_lower, out.stock_dirs.size());
		out.stock_dirs.push_back(std::move(dspan));
	}

	if (seen_entities != out.entity_count)
	{
		error_out = "Packages.bin entity count mismatch (walked "
			+ std::to_string(seen_entities) + " != header " + std::to_string(out.entity_count) + ")";
		return false;
	}
	if (p != data.size())
	{
		error_out = "Packages.bin trailing bytes after directory table ("
			+ std::to_string(data.size() - p) + " bytes)";
		return false;
	}
	if (cs_pos != com_size.size())
	{
		error_out = "Packages.bin comSize trailing bytes after ULEB stream";
		return false;
	}
	if (frame_bytes_sum != static_cast<std::uint64_t>(out.cz_len - out.dict_size))
	{
		error_out = "Packages.bin comZ frame byte sum mismatch";
		return false;
	}

	out.stock_bits_used = bit_pos;
	out.stock_text_count = text_count;
	return true;
}

struct MergeReport
{
	std::uint32_t stock_entity_count = 0;
	std::uint32_t stock_dir_count = 0;
	std::size_t added_type_count = 0;
	std::size_t added_dir_block_count = 0;
	std::size_t merged_existing_dir_count = 0;
	std::size_t added_text_count = 0;
};

// Surgically merge custom .type records into a decompressed Warframe U45 /Packages.bin buffer.
// Preserves 100% of stock types, ZSTD dictionary, ZSTD frames, and LCG padding verbatim.
// New types with own property text are appended as Warframe-native uncompressed NUL-terminated
// slices (hasText=1, isCompressed=0), matching Warframe.x64.exe @ 0xF1292.
inline bool merge_custom_types_into_packages_bin(
	std::span<const std::uint8_t> stock_packages,
	std::span<const CustomTypeSpec> raw_types,
	std::vector<std::uint8_t>& out_packages,
	MergeReport& report,
	std::string& error_out)
{
	out_packages.clear();
	report = MergeReport{};
	error_out.clear();

	PackagesBinLayout layout;
	if (!parse_packages_bin_layout(stock_packages, layout, error_out))
	{
		return false;
	}
	report.stock_entity_count = layout.entity_count;
	report.stock_dir_count = layout.dir_count;

	if (raw_types.empty())
	{
		out_packages.assign(stock_packages.begin(), stock_packages.end());
		return true;
	}

	// 1. Deduplicate and reject collisions with existing stock types.
	std::unordered_map<std::string, std::size_t> custom_index_lower;
	custom_index_lower.reserve(raw_types.size());
	std::vector<CustomTypeSpec> specs;
	specs.reserve(raw_types.size());

	for (const auto& t : raw_types)
	{
		if (t.full_path.empty() || t.dir_path.empty() || t.name.empty()
			|| t.dir_path.front() != '/' || t.dir_path.back() != '/')
		{
			error_out = "malformed CustomTypeSpec path: " + t.full_path;
			return false;
		}
		const std::string lower = content_overlay::ascii_lower_copy(t.full_path);
		if (layout.stock_type_flags_lower.find(lower) != layout.stock_type_flags_lower.end())
		{
			error_out = "custom type already exists in stock Packages.bin (use OpenWF/Metadata Patches to modify stock types): "
				+ t.full_path;
			return false;
		}
		if (!custom_index_lower.emplace(lower, specs.size()).second)
		{
			error_out = "duplicate custom .type path: " + t.full_path;
			return false;
		}
		specs.push_back(t);
	}

	// 2. Resolve inheritance and inherit 3-byte flags from parent (topological / multi-pass, cycle-safe).
	std::unordered_map<std::string, std::array<std::uint8_t, 3>> resolved_flags = layout.stock_type_flags_lower;
	std::vector<bool> resolved(specs.size(), false);
	std::size_t remaining = specs.size();

	while (remaining > 0)
	{
		std::size_t progressed = 0;
		for (std::size_t i = 0; i < specs.size(); ++i)
		{
			if (resolved[i]) continue;
			auto& spec = specs[i];
			if (spec.parent_path.empty())
			{
				if (!spec.has_explicit_flags)
				{
					error_out = "custom type with empty Parent requires explicit Flags: " + spec.full_path;
					return false;
				}
				resolved_flags.emplace(content_overlay::ascii_lower_copy(spec.full_path), spec.flags);
				resolved[i] = true;
				--remaining;
				++progressed;
				continue;
			}

			const std::string parent_lower = content_overlay::ascii_lower_copy(spec.parent_path);
			const auto pit = resolved_flags.find(parent_lower);
			if (pit != resolved_flags.end())
			{
				if (!spec.has_explicit_flags)
				{
					// Derive concrete leaf type flags from parent (verified across U45.0.1 /Packages.bin):
					// - flags[0] |= 0x01: concrete instantiable/file-backed type (e.g. SkeletalMesh 80->81)
					// - flags[1] &= ~0x02: clear HAS_CHILDREN/IS_ABSTRACT_PARENT bit on leaf types
					//   (e.g. LotusWarframeCustomization / StoreItem 01 02 01 -> 01 00 01,
					//    WarframeHelmetDeco 09 02 02 -> 09 00 02, SkeletalMesh 80 02 01 -> 81 00 01).
					spec.flags = pit->second;
					spec.flags[0] |= 0x01u;
					spec.flags[1] = static_cast<std::uint8_t>(spec.flags[1] & ~0x02u);
				}
				resolved_flags.emplace(content_overlay::ascii_lower_copy(spec.full_path), spec.flags);
				resolved[i] = true;
				--remaining;
				++progressed;
			}
		}

		if (progressed == 0)
		{
			for (std::size_t i = 0; i < specs.size(); ++i)
			{
				if (!resolved[i])
				{
					const std::string pl = content_overlay::ascii_lower_copy(specs[i].parent_path);
					if (custom_index_lower.find(pl) != custom_index_lower.end())
					{
						error_out = "cyclic Parent inheritance detected involving: " + specs[i].full_path;
					}
					else
					{
						error_out = "unknown Parent type '" + specs[i].parent_path
							+ "' referenced by " + specs[i].full_path;
					}
					return false;
				}
			}
		}
	}

	// Mark custom types that themselves act as Parent for another custom type with HAS_CHILDREN (0x02).
	for (const auto& spec : specs)
	{
		if (spec.parent_path.empty()) continue;
		const auto cit = custom_index_lower.find(content_overlay::ascii_lower_copy(spec.parent_path));
		if (cit != custom_index_lower.end() && !specs[cit->second].has_explicit_flags)
		{
			specs[cit->second].flags[1] |= 0x02u;
		}
	}

	// 3. Group custom types deterministically by lowercase directory path, and partition
	//    between existing stock directories (merged in-place so Packages.bin has zero duplicate
	//    directory blocks) and brand-new directories (appended at the end).
	struct DirBucket
	{
		std::string dir_lower;
		std::string dir_path;
		std::uint8_t dir_marker = 0x01u;
		std::vector<const CustomTypeSpec*> members;
	};
	std::unordered_map<std::string, std::size_t> bucket_idx;
	std::vector<DirBucket> buckets;

	for (const auto& spec : specs)
	{
		const std::string dl = content_overlay::ascii_lower_copy(spec.dir_path);
		auto it = bucket_idx.find(dl);
		if (it == bucket_idx.end())
		{
			bucket_idx.emplace(dl, buckets.size());
			DirBucket b;
			b.dir_lower = dl;
			b.dir_path = spec.dir_path;
			b.dir_marker = spec.dir_marker;
			b.members.push_back(&spec);
			buckets.push_back(std::move(b));
		}
		else
		{
			buckets[it->second].members.push_back(&spec);
		}
	}

	std::sort(buckets.begin(), buckets.end(), [](const DirBucket& a, const DirBucket& b)
	{
		return a.dir_lower < b.dir_lower;
	});
	for (auto& b : buckets)
	{
		std::sort(b.members.begin(), b.members.end(), [](const CustomTypeSpec* a, const CustomTypeSpec* b)
		{
			return content_overlay::ascii_lower_copy(a->name) < content_overlay::ascii_lower_copy(b->name);
		});
	}

	struct ExistingDirInsert
	{
		std::size_t stock_dir_idx = 0;
		const DirBucket* bucket = nullptr;
	};
	std::vector<ExistingDirInsert> existing_inserts;
	std::vector<const DirBucket*> new_dir_buckets;
	for (const auto& b : buckets)
	{
		const auto dit = layout.stock_dir_index_lower.find(b.dir_lower);
		if (dit != layout.stock_dir_index_lower.end())
		{
			existing_inserts.push_back(ExistingDirInsert{ dit->second, &b });
		}
		else
		{
			new_dir_buckets.push_back(&b);
		}
	}
	std::sort(existing_inserts.begin(), existing_inserts.end(),
		[](const ExistingDirInsert& a, const ExistingDirInsert& b)
		{
			return a.stock_dir_idx < b.stock_dir_idx;
		});

	// 4. Rebuild comFlags, comSize, comZ, and directory table in exact synchronized traversal order.
	//    Every stock ZSTD compressed frame stays 100% bit-for-bit untouched.
	const std::span<const std::uint8_t> stock_cf(
		stock_packages.data() + layout.cf_off + 4, layout.cf_len);
	const std::span<const std::uint8_t> stock_cs(
		stock_packages.data() + layout.cs_off + 4, layout.cs_len);
	const std::span<const std::uint8_t> stock_cz(
		stock_packages.data() + layout.cz_off + 4, layout.cz_len);

	std::vector<std::uint8_t> new_com_flags;
	new_com_flags.reserve(layout.cf_len + (specs.size() * 2 + 7) / 8 + 4);
	std::size_t out_bit_cursor = 0;
	auto push_bit = [&](std::uint8_t bit)
	{
		const std::size_t byte_idx = out_bit_cursor >> 3;
		if (byte_idx >= new_com_flags.size())
		{
			new_com_flags.resize(byte_idx + 1, 0u);
		}
		if (bit != 0u)
		{
			new_com_flags[byte_idx] |= static_cast<std::uint8_t>(1u << (out_bit_cursor & 7u));
		}
		++out_bit_cursor;
	};
	auto copy_stock_bits = [&](std::size_t begin_bit, std::size_t end_bit)
	{
		std::size_t b = begin_bit;
		// Fast byte-aligned bulk copy whenever both cursors are byte-aligned.
		if ((b & 7u) == 0u && (out_bit_cursor & 7u) == 0u && end_bit >= b + 8u)
		{
			const std::size_t whole_bytes = (end_bit - b) >> 3;
			const std::size_t src_byte = b >> 3;
			const std::size_t dst_byte = out_bit_cursor >> 3;
			if (dst_byte == new_com_flags.size())
			{
				new_com_flags.insert(new_com_flags.end(),
					stock_cf.data() + src_byte,
					stock_cf.data() + src_byte + whole_bytes);
				b += whole_bytes << 3;
				out_bit_cursor += whole_bytes << 3;
			}
		}
		while (b < end_bit)
		{
			const std::uint8_t bit = static_cast<std::uint8_t>((stock_cf[b >> 3] >> (b & 7u)) & 1u);
			push_bit(bit);
			++b;
		}
	};

	std::vector<std::uint8_t> new_com_size;
	new_com_size.reserve(layout.cs_len + specs.size() * 4);
	new_com_size.insert(new_com_size.end(), stock_cs.data(), stock_cs.data() + 4); // dict_size u32

	std::vector<std::uint8_t> new_com_z;
	std::size_t est_text_bytes = 0;
	for (const auto& s : specs)
	{
		if (!s.own_text.empty()) est_text_bytes += s.own_text.size() + 1;
	}
	new_com_z.reserve(layout.cz_len + est_text_bytes);
	new_com_z.insert(new_com_z.end(), stock_cz.data(), stock_cz.data() + layout.dict_size);

	std::vector<std::uint8_t> new_table;
	new_table.reserve((stock_packages.size() - layout.table_off) + specs.size() * 96 + new_dir_buckets.size() * 64);

	std::size_t added_text_count = 0;
	auto emit_spec_streams_and_record = [&](const CustomTypeSpec* spec)
	{
		append_u32_le(new_table, static_cast<std::uint32_t>(spec->name.size()));
		new_table.insert(new_table.end(), spec->name.begin(), spec->name.end());
		new_table.push_back(spec->flags[0]);
		new_table.push_back(spec->flags[1]);
		new_table.push_back(spec->flags[2]);
		append_u32_le(new_table, static_cast<std::uint32_t>(spec->parent_path.size()));
		new_table.insert(new_table.end(), spec->parent_path.begin(), spec->parent_path.end());

		if (!spec->own_text.empty())
		{
			// Warframe.x64.exe @ 0xF1288..0xF1298:
			// hasText=1, isCompressed=0 -> raw NUL-terminated bytes, size = text.size() + 1.
			push_bit(1u);
			push_bit(0u);
			const std::uint64_t frame_len = static_cast<std::uint64_t>(spec->own_text.size()) + 1ull;
			append_uleb128(new_com_size, frame_len);
			new_com_z.insert(new_com_z.end(), spec->own_text.begin(), spec->own_text.end());
			new_com_z.push_back(0u);
			++added_text_count;
		}
		else
		{
			push_bit(0u);
		}
	};

	std::size_t prev_bit = 0;
	std::size_t prev_cs = 4;
	std::size_t prev_cz = layout.dict_size;
	std::size_t prev_tbl = layout.table_off;

	for (const auto& ins : existing_inserts)
	{
		const StockDirSpan& d = layout.stock_dirs[ins.stock_dir_idx];
		const std::uint64_t updated_type_count =
			static_cast<std::uint64_t>(d.type_count) + ins.bucket->members.size();
		if (updated_type_count > (std::numeric_limits<std::uint32_t>::max)())
		{
			error_out = "directory type_count overflow on " + d.dir_lower;
			return false;
		}

		copy_stock_bits(prev_bit, d.bit_end_pos);
		new_com_size.insert(new_com_size.end(), stock_cs.data() + prev_cs, stock_cs.data() + d.cs_end_off);
		new_com_z.insert(new_com_z.end(), stock_cz.data() + prev_cz, stock_cz.data() + d.cz_end_off);

		new_table.insert(new_table.end(),
			stock_packages.data() + prev_tbl,
			stock_packages.data() + d.type_count_off);
		append_u32_le(new_table, static_cast<std::uint32_t>(updated_type_count));
		new_table.insert(new_table.end(),
			stock_packages.data() + d.type_count_off + 4,
			stock_packages.data() + d.dir_end_off);

		for (const CustomTypeSpec* spec : ins.bucket->members)
		{
			emit_spec_streams_and_record(spec);
		}

		prev_bit = d.bit_end_pos;
		prev_cs = d.cs_end_off;
		prev_cz = d.cz_end_off;
		prev_tbl = d.dir_end_off;
	}

	// Copy remaining stock tail across all 4 streams.
	copy_stock_bits(prev_bit, layout.stock_bits_used);
	new_com_size.insert(new_com_size.end(), stock_cs.data() + prev_cs, stock_cs.data() + layout.cs_len);
	new_com_z.insert(new_com_z.end(), stock_cz.data() + prev_cz, stock_cz.data() + layout.cz_len);
	new_table.insert(new_table.end(),
		stock_packages.data() + prev_tbl,
		stock_packages.data() + stock_packages.size());

	// Append brand-new directories at the end.
	for (const DirBucket* bucket : new_dir_buckets)
	{
		append_u32_le(new_table, static_cast<std::uint32_t>(bucket->dir_path.size()));
		new_table.insert(new_table.end(), bucket->dir_path.begin(), bucket->dir_path.end());
		new_table.push_back(bucket->dir_marker);
		append_u32_le(new_table, static_cast<std::uint32_t>(bucket->members.size()));

		for (const CustomTypeSpec* spec : bucket->members)
		{
			emit_spec_streams_and_record(spec);
		}
	}

	const std::uint64_t new_dir_count = static_cast<std::uint64_t>(layout.dir_count) + new_dir_buckets.size();
	const std::uint64_t new_entity_count = static_cast<std::uint64_t>(layout.entity_count) + specs.size();
	const std::uint64_t new_cs_len = new_com_size.size();
	const std::uint64_t new_cz_len = new_com_z.size();
	if (new_dir_count > (std::numeric_limits<std::uint32_t>::max)()
		|| new_entity_count > (std::numeric_limits<std::uint32_t>::max)()
		|| new_com_flags.size() > (std::numeric_limits<std::uint32_t>::max)()
		|| new_cs_len > (std::numeric_limits<std::uint32_t>::max)()
		|| new_cz_len > (std::numeric_limits<std::uint32_t>::max)())
	{
		error_out = "merged Packages.bin section exceeds u32 size limit";
		return false;
	}

	// 5. Assemble final merged Packages.bin preserving every stock header and LCG skip gap verbatim.
	const std::size_t cf_end = layout.cf_off + 4 + layout.cf_len;
	const std::size_t cs_end = layout.cs_off + 4 + layout.cs_len;

	const std::size_t total_size = layout.table_off
		+ (new_com_flags.size() - layout.cf_len)
		+ (new_com_size.size() - layout.cs_len)
		+ (new_com_z.size() - layout.cz_len)
		+ new_table.size();
	out_packages.reserve(total_size);

	auto copy_range = [&](std::size_t begin, std::size_t end)
	{
		out_packages.insert(out_packages.end(),
			stock_packages.data() + begin,
			stock_packages.data() + end);
	};

	// [0 .. dir_count_off) + updated dir_count + [dir_count_off + 4 .. cf_off)
	copy_range(0, layout.dir_count_off);
	append_u32_le(out_packages, static_cast<std::uint32_t>(new_dir_count));
	copy_range(layout.dir_count_off + 4, layout.cf_off);

	// updated comFlags + skip3
	append_u32_le(out_packages, static_cast<std::uint32_t>(new_com_flags.size()));
	out_packages.insert(out_packages.end(), new_com_flags.begin(), new_com_flags.end());
	copy_range(cf_end, layout.cs_off);

	// updated comSize + skip4
	append_u32_le(out_packages, static_cast<std::uint32_t>(new_cs_len));
	out_packages.insert(out_packages.end(), new_com_size.begin(), new_com_size.end());
	copy_range(cs_end, layout.cz_off);

	// updated comZ
	append_u32_le(out_packages, static_cast<std::uint32_t>(new_cz_len));
	out_packages.insert(out_packages.end(), new_com_z.begin(), new_com_z.end());

	// updated entity_count + skip5 + rebuilt directory table
	append_u32_le(out_packages, static_cast<std::uint32_t>(new_entity_count));
	copy_range(layout.entity_off + 4, layout.table_off);
	out_packages.insert(out_packages.end(), new_table.begin(), new_table.end());

	report.added_type_count = specs.size();
	report.added_dir_block_count = new_dir_buckets.size();
	report.merged_existing_dir_count = existing_inserts.size();
	report.added_text_count = added_text_count;
	return true;
}

struct StockTocEntryInfo
{
	std::uint64_t cache_offset = 0;
	std::uint32_t comp_len = 0;
	std::uint32_t raw_len = 0;
};

// Locate a live stock entry (e.g. "/Packages.bin") inside a Cache.Windows .toc buffer.
inline bool find_live_stock_toc_entry(
	std::span<const std::uint8_t> toc_bytes,
	std::string_view target_virtual_path,
	StockTocEntryInfo& out,
	std::string& error_out)
{
	out = StockTocEntryInfo{};
	error_out.clear();

	if (toc_bytes.size() < sizeof(content_overlay::TocHeader))
	{
		error_out = "stock TOC smaller than header";
		return false;
	}
	content_overlay::TocHeader hdr{};
	std::memcpy(&hdr, toc_bytes.data(), sizeof(hdr));
	if (hdr.magic != content_overlay::kTocMagic || hdr.version != content_overlay::kTocVersion)
	{
		error_out = "stock TOC magic/version mismatch";
		return false;
	}
	const std::size_t body_bytes = toc_bytes.size() - sizeof(hdr);
	if ((body_bytes % sizeof(content_overlay::TocDiskEntry)) != 0)
	{
		error_out = "stock TOC has partial trailing record";
		return false;
	}

	const std::string target_lower = content_overlay::ascii_lower_copy(target_virtual_path);
	const std::size_t count = body_bytes / sizeof(content_overlay::TocDiskEntry);
	std::vector<std::string> dirs;
	dirs.reserve(count / 8 + 16);
	dirs.emplace_back("/");

	bool found = false;
	for (std::size_t i = 0; i < count; ++i)
	{
		content_overlay::TocDiskEntry e{};
		std::memcpy(&e, toc_bytes.data() + sizeof(hdr) + i * sizeof(e), sizeof(e));
		const void* nul = std::memchr(e.name, 0, content_overlay::kTocNameCapacity);
		if (nul == nullptr) continue;
		const std::string_view name_sv(e.name, static_cast<std::size_t>(
			static_cast<const char*>(nul) - e.name));
		if (e.parent_dir < 0 || static_cast<std::size_t>(e.parent_dir) >= dirs.size()) continue;
		const std::string& parent = dirs[static_cast<std::size_t>(e.parent_dir)];

		if (e.cache_offset == -1)
		{
			std::string full_dir = parent;
			full_dir.append(content_overlay::ascii_lower_copy(name_sv));
			full_dir.push_back('/');
			dirs.push_back(std::move(full_dir));
		}
		else if (e.timestamp != 0 && e.cache_offset >= 0 && e.comp_len >= 0 && e.raw_len >= 0)
		{
			std::string full = parent;
			full.append(content_overlay::ascii_lower_copy(name_sv));
			if (full == target_lower)
			{
				out.cache_offset = static_cast<std::uint64_t>(e.cache_offset);
				out.comp_len = static_cast<std::uint32_t>(e.comp_len);
				out.raw_len = static_cast<std::uint32_t>(e.raw_len);
				found = true;
			}
		}
	}

	if (!found)
	{
		error_out = "entry not found in stock TOC: " + std::string(target_virtual_path);
		return false;
	}
	return true;
}

// Decompress an Evolution Engine cache blob (uncompressed, 0x80-chunked Oodle, or single 0x8C Oodle).
// `oodle_block_fn(comp_ptr, comp_len, dst_ptr, raw_len) -> bool` decompresses one Oodle LZ block.
template <typename OodleBlockFn>
inline bool decompress_cache_blob(
	std::span<const std::uint8_t> comp_blob,
	std::uint32_t raw_len,
	std::vector<std::uint8_t>& out_raw,
	OodleBlockFn&& oodle_block_fn,
	std::string& error_out)
{
	out_raw.clear();
	error_out.clear();

	if (comp_blob.size() == raw_len)
	{
		out_raw.assign(comp_blob.begin(), comp_blob.end());
		return true;
	}

	if (comp_blob.size() >= 8 && comp_blob[0] == 0x80u && (comp_blob[7] & 0x0Fu) == 0x01u)
	{
		out_raw.resize(raw_len);
		std::size_t off = 0;
		std::size_t out_pos = 0;
		while (out_pos < raw_len)
		{
			if (off + 8 > comp_blob.size()
				|| comp_blob[off] != 0x80u
				|| (comp_blob[off + 7] & 0x0Fu) != 0x01u)
			{
				error_out = "bad Evolution Engine Oodle chunk header";
				out_raw.clear();
				return false;
			}
			const std::uint32_t num1 = read_u32_be(comp_blob.data() + off);
			const std::uint32_t num2 = read_u32_be(comp_blob.data() + off + 4);
			off += 8;
			const std::size_t csize = static_cast<std::size_t>((num1 >> 2) & 0x00FFFFFFu);
			const std::size_t bdec = static_cast<std::size_t>((num2 >> 5) & 0x00FFFFFFu);
			if (off + csize > comp_blob.size() || out_pos + bdec > raw_len)
			{
				error_out = "Oodle chunk payload exceeds buffer bounds";
				out_raw.clear();
				return false;
			}
			if (csize == bdec)
			{
				std::memcpy(out_raw.data() + out_pos, comp_blob.data() + off, bdec);
			}
			else if (!oodle_block_fn(comp_blob.data() + off, csize, out_raw.data() + out_pos, bdec))
			{
				error_out = "OodleLZ_Decompress failed on chunk";
				out_raw.clear();
				return false;
			}
			off += csize;
			out_pos += bdec;
		}
		return true;
	}

	if (!comp_blob.empty() && comp_blob[0] == 0x8Cu)
	{
		out_raw.resize(raw_len);
		if (!oodle_block_fn(comp_blob.data(), comp_blob.size(), out_raw.data(), raw_len))
		{
			error_out = "OodleLZ_Decompress failed on single block";
			out_raw.clear();
			return false;
		}
		return true;
	}

	error_out = "unsupported cache blob compression framing";
	return false;
}
}
