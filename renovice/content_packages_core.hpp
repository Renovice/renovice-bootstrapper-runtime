#pragma once

#include "content_overlay_core.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace renovice::content_packages
{
inline constexpr std::string_view kPackagesDirName = "Packages";
inline constexpr std::string_view kManifestFileName = "content_package.json";
inline constexpr std::size_t kMaxManifestBytes = 512u * 1024u;
inline constexpr std::size_t kMaxJsonDepth = 16u;
inline constexpr std::size_t kMaxPartsPerPackage = 256u;
inline constexpr std::size_t kMaxFolderNameLen = 64u;

enum class PartCategory : std::uint8_t
{
	Skin = 0,
	Helmet,
	Auxiliary,
	Syandana,
	Signa,
	Armor,
	Weapon,
	Physics,
	Shader,
	Vfx,
	Texture,
	Mesh,
	Misc,
};

inline bool parse_part_category(std::string_view raw, PartCategory& out) noexcept
{
	if (content_overlay::ascii_iequals(raw, "skin")) { out = PartCategory::Skin; return true; }
	if (content_overlay::ascii_iequals(raw, "helmet")) { out = PartCategory::Helmet; return true; }
	if (content_overlay::ascii_iequals(raw, "auxiliary")) { out = PartCategory::Auxiliary; return true; }
	if (content_overlay::ascii_iequals(raw, "syandana")) { out = PartCategory::Syandana; return true; }
	if (content_overlay::ascii_iequals(raw, "signa")) { out = PartCategory::Signa; return true; }
	if (content_overlay::ascii_iequals(raw, "armor")) { out = PartCategory::Armor; return true; }
	if (content_overlay::ascii_iequals(raw, "weapon")) { out = PartCategory::Weapon; return true; }
	if (content_overlay::ascii_iequals(raw, "physics")) { out = PartCategory::Physics; return true; }
	if (content_overlay::ascii_iequals(raw, "shader")) { out = PartCategory::Shader; return true; }
	if (content_overlay::ascii_iequals(raw, "vfx")) { out = PartCategory::Vfx; return true; }
	if (content_overlay::ascii_iequals(raw, "texture")) { out = PartCategory::Texture; return true; }
	if (content_overlay::ascii_iequals(raw, "mesh")) { out = PartCategory::Mesh; return true; }
	if (content_overlay::ascii_iequals(raw, "misc")) { out = PartCategory::Misc; return true; }
	return false;
}

inline const char* part_category_name(PartCategory cat) noexcept
{
	switch (cat)
	{
	case PartCategory::Skin: return "skin";
	case PartCategory::Helmet: return "helmet";
	case PartCategory::Auxiliary: return "auxiliary";
	case PartCategory::Syandana: return "syandana";
	case PartCategory::Signa: return "signa";
	case PartCategory::Armor: return "armor";
	case PartCategory::Weapon: return "weapon";
	case PartCategory::Physics: return "physics";
	case PartCategory::Shader: return "shader";
	case PartCategory::Vfx: return "vfx";
	case PartCategory::Texture: return "texture";
	case PartCategory::Mesh: return "mesh";
	case PartCategory::Misc: return "misc";
	}
	return "misc";
}

inline bool is_valid_package_folder_name(std::string_view name) noexcept
{
	if (name.empty() || name.size() > kMaxFolderNameLen) return false;
	if (name.front() == '.' || name.front() == ' ' || name.back() == '.' || name.back() == ' ')
	{
		return false;
	}
	for (char c : name)
	{
		const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
			|| (c >= '0' && c <= '9') || c == ' ' || c == '_' || c == '-'
			|| c == '.' || c == '(' || c == ')';
		if (!ok) return false;
	}
	return true;
}

// Normalize a package-relative path (e.g. "assets\\H.Misc\\Lotus/..." -> "assets/H.Misc/Lotus/...").
// Preserves optional trailing '/' for directory-prefix rules; rejects traversal ("..") and ':'.
inline bool normalize_package_rel_path(std::string_view raw, std::string& out)
{
	out.clear();
	if (raw.empty()) return false;
	std::string built;
	built.reserve(raw.size());
	for (char ch : raw)
	{
		if (ch == '\\' || ch == '/')
		{
			if (!built.empty() && built.back() != '/') built.push_back('/');
		}
		else if (ch == ':' || static_cast<unsigned char>(ch) < 0x20u)
		{
			return false;
		}
		else
		{
			built.push_back(ch);
		}
	}
	if (built.empty()) return false;

	const bool is_dir_prefix = (built.back() == '/');
	const std::size_t scan_end = is_dir_prefix ? (built.size() - 1) : built.size();
	if (scan_end == 0) return false;

	std::size_t pos = 0;
	while (pos < scan_end)
	{
		const std::size_t next = built.find('/', pos);
		const std::size_t end = (next == std::string::npos || next > scan_end) ? scan_end : next;
		const std::string_view seg(built.data() + pos, end - pos);
		if (seg.empty() || seg == "." || seg == "..")
		{
			return false;
		}
		if (next == std::string::npos || next >= scan_end) break;
		pos = next + 1;
	}

	out = std::move(built);
	return true;
}

struct ContentPartManifest
{
	std::string id;
	std::string name;
	PartCategory category = PartCategory::Misc;
	std::string slot;        // e.g. "Skin", "Helmet", "Auxiliary", "Syandana", "Signa"
	bool enabled = true;
	std::string type_path;   // optional canonical "/Lotus/..."
	bool has_physics = false;
	std::string cloth_asset; // optional "/Lotus/...Cloth"
	std::string shader;      // optional descriptive shader tag
	std::vector<std::string> paths; // normalized package-relative file or dir/ paths
};

struct ContentPackageManifest
{
	std::uint32_t schema_version = 1;
	std::string id;
	std::string name;
	std::string author;
	std::string version;
	std::string target;      // e.g. "Excalibur", "Ember", "Universal"
	std::string description;
	bool enabled = true;
	std::vector<ContentPartManifest> parts;
};

namespace detail
{
struct JsonCursor
{
	std::string_view src;
	std::size_t pos = 0;
	std::string error;

	void skip_ws() noexcept
	{
		while (pos < src.size())
		{
			const char c = src[pos];
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
			else break;
		}
	}

	bool fail(std::string msg)
	{
		if (error.empty())
		{
			error = std::move(msg) + " at byte " + std::to_string(pos);
		}
		return false;
	}

	bool consume(char expected)
	{
		skip_ws();
		if (pos >= src.size() || src[pos] != expected)
		{
			return fail(std::string("expected '") + expected + "'");
		}
		++pos;
		return true;
	}

	bool peek(char ch) noexcept
	{
		skip_ws();
		return pos < src.size() && src[pos] == ch;
	}

	bool parse_string(std::string& out)
	{
		out.clear();
		skip_ws();
		if (pos >= src.size() || src[pos] != '"')
		{
			return fail("expected JSON string");
		}
		++pos;
		while (pos < src.size())
		{
			const char c = src[pos++];
			if (c == '"') return true;
			if (static_cast<unsigned char>(c) < 0x20u)
			{
				return fail("unescaped control character in JSON string");
			}
			if (c == '\\')
			{
				if (pos >= src.size()) return fail("truncated escape in JSON string");
				const char esc = src[pos++];
				switch (esc)
				{
				case '"': out.push_back('"'); break;
				case '\\': out.push_back('\\'); break;
				case '/': out.push_back('/'); break;
				case 'b': out.push_back('\b'); break;
				case 'f': out.push_back('\f'); break;
				case 'n': out.push_back('\n'); break;
				case 'r': out.push_back('\r'); break;
				case 't': out.push_back('\t'); break;
				case 'u':
				{
					if (pos + 4 > src.size()) return fail("truncated \\u escape");
					std::uint32_t cp = 0;
					for (int i = 0; i < 4; ++i)
					{
						const char h = src[pos++];
						cp <<= 4;
						if (h >= '0' && h <= '9') cp |= static_cast<std::uint32_t>(h - '0');
						else if (h >= 'a' && h <= 'f') cp |= static_cast<std::uint32_t>(10 + (h - 'a'));
						else if (h >= 'A' && h <= 'F') cp |= static_cast<std::uint32_t>(10 + (h - 'A'));
						else return fail("invalid hex digit in \\u escape");
					}
					if (cp <= 0x7Fu)
					{
						out.push_back(static_cast<char>(cp));
					}
					else if (cp <= 0x7FFu)
					{
						out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
						out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
					}
					else
					{
						out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
						out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
						out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
					}
					break;
				}
				default:
					return fail("unknown escape sequence in JSON string");
				}
			}
			else
			{
				out.push_back(c);
			}
		}
		return fail("unterminated JSON string");
	}

	bool parse_bool(bool& out)
	{
		skip_ws();
		if (src.substr(pos, 4) == "true")
		{
			pos += 4;
			out = true;
			return true;
		}
		if (src.substr(pos, 5) == "false")
		{
			pos += 5;
			out = false;
			return true;
		}
		return fail("expected JSON boolean");
	}

	bool parse_u32(std::uint32_t& out)
	{
		skip_ws();
		if (pos >= src.size() || src[pos] < '0' || src[pos] > '9')
		{
			return fail("expected unsigned JSON integer");
		}
		std::uint64_t val = 0;
		while (pos < src.size() && src[pos] >= '0' && src[pos] <= '9')
		{
			val = val * 10u + static_cast<std::uint64_t>(src[pos++] - '0');
			if (val > 0xFFFFFFFFull) return fail("JSON integer overflow");
		}
		out = static_cast<std::uint32_t>(val);
		return true;
	}

	bool skip_value(std::size_t depth)
	{
		if (depth > kMaxJsonDepth) return fail("JSON nesting depth exceeded");
		skip_ws();
		if (pos >= src.size()) return fail("unexpected end of JSON");
		const char c = src[pos];
		if (c == '"')
		{
			std::string ignored;
			return parse_string(ignored);
		}
		if (c == '{')
		{
			++pos;
			if (peek('}')) { ++pos; return true; }
			for (;;)
			{
				std::string k;
				if (!parse_string(k)) return false;
				if (!consume(':')) return false;
				if (!skip_value(depth + 1)) return false;
				if (peek(',')) { ++pos; continue; }
				return consume('}');
			}
		}
		if (c == '[')
		{
			++pos;
			if (peek(']')) { ++pos; return true; }
			for (;;)
			{
				if (!skip_value(depth + 1)) return false;
				if (peek(',')) { ++pos; continue; }
				return consume(']');
			}
		}
		if (src.substr(pos, 4) == "true") { pos += 4; return true; }
		if (src.substr(pos, 5) == "false") { pos += 5; return true; }
		if (src.substr(pos, 4) == "null") { pos += 4; return true; }
		if (c == '-' || (c >= '0' && c <= '9'))
		{
			if (c == '-') ++pos;
			if (pos >= src.size() || src[pos] < '0' || src[pos] > '9') return fail("invalid JSON number");
			while (pos < src.size() && src[pos] >= '0' && src[pos] <= '9') ++pos;
			if (pos < src.size() && src[pos] == '.')
			{
				++pos;
				if (pos >= src.size() || src[pos] < '0' || src[pos] > '9') return fail("invalid JSON fraction");
				while (pos < src.size() && src[pos] >= '0' && src[pos] <= '9') ++pos;
			}
			if (pos < src.size() && (src[pos] == 'e' || src[pos] == 'E'))
			{
				++pos;
				if (pos < src.size() && (src[pos] == '+' || src[pos] == '-')) ++pos;
				if (pos >= src.size() || src[pos] < '0' || src[pos] > '9') return fail("invalid JSON exponent");
				while (pos < src.size() && src[pos] >= '0' && src[pos] <= '9') ++pos;
			}
			return true;
		}
		return fail("unexpected JSON token");
	}
};
} // namespace detail

inline bool parse_content_package_manifest(
	std::string_view folder_name,
	std::string_view raw_json,
	ContentPackageManifest& out,
	std::string& error_out)
{
	out = ContentPackageManifest{};
	error_out.clear();

	if (!is_valid_package_folder_name(folder_name))
	{
		error_out = "invalid content package folder name: " + std::string(folder_name);
		return false;
	}
	if (raw_json.size() > kMaxManifestBytes)
	{
		error_out = "content_package.json exceeds 512 KiB size limit";
		return false;
	}

	// Strip optional UTF-8 BOM.
	if (raw_json.size() >= 3
		&& static_cast<unsigned char>(raw_json[0]) == 0xEFu
		&& static_cast<unsigned char>(raw_json[1]) == 0xBBu
		&& static_cast<unsigned char>(raw_json[2]) == 0xBFu)
	{
		raw_json.remove_prefix(3);
	}

	out.id = content_overlay::ascii_lower_copy(folder_name);
	out.name = std::string(folder_name);

	detail::JsonCursor cur{ raw_json, 0, {} };
	if (!cur.consume('{'))
	{
		error_out = cur.error;
		return false;
	}

	std::unordered_set<std::string> seen_part_ids;

	if (!cur.peek('}'))
	{
		for (;;)
		{
			std::string key;
			if (!cur.parse_string(key) || !cur.consume(':'))
			{
				error_out = cur.error;
				return false;
			}

			if (key == "schemaVersion")
			{
				if (!cur.parse_u32(out.schema_version))
				{
					error_out = cur.error;
					return false;
				}
				if (out.schema_version != 1u)
				{
					error_out = "unsupported content_package.json schemaVersion: "
						+ std::to_string(out.schema_version);
					return false;
				}
			}
			else if (key == "id")
			{
				if (!cur.parse_string(out.id)) { error_out = cur.error; return false; }
			}
			else if (key == "name")
			{
				if (!cur.parse_string(out.name)) { error_out = cur.error; return false; }
			}
			else if (key == "author")
			{
				if (!cur.parse_string(out.author)) { error_out = cur.error; return false; }
			}
			else if (key == "version")
			{
				if (!cur.parse_string(out.version)) { error_out = cur.error; return false; }
			}
			else if (key == "target")
			{
				if (!cur.parse_string(out.target)) { error_out = cur.error; return false; }
			}
			else if (key == "description")
			{
				if (!cur.parse_string(out.description)) { error_out = cur.error; return false; }
			}
			else if (key == "enabled")
			{
				if (!cur.parse_bool(out.enabled)) { error_out = cur.error; return false; }
			}
			else if (key == "parts")
			{
				if (!cur.consume('[')) { error_out = cur.error; return false; }
				if (!cur.peek(']'))
				{
					for (;;)
					{
						if (out.parts.size() >= kMaxPartsPerPackage)
						{
							error_out = "content_package.json exceeds max parts limit (256)";
							return false;
						}
						if (!cur.consume('{')) { error_out = cur.error; return false; }
						ContentPartManifest part;
						if (!cur.peek('}'))
						{
							for (;;)
							{
								std::string pkey;
								if (!cur.parse_string(pkey) || !cur.consume(':'))
								{
									error_out = cur.error;
									return false;
								}
								if (pkey == "id")
								{
									if (!cur.parse_string(part.id)) { error_out = cur.error; return false; }
								}
								else if (pkey == "name")
								{
									if (!cur.parse_string(part.name)) { error_out = cur.error; return false; }
								}
								else if (pkey == "category")
								{
									std::string cat_str;
									if (!cur.parse_string(cat_str)) { error_out = cur.error; return false; }
									if (!parse_part_category(cat_str, part.category))
									{
										error_out = "unknown part category in content_package.json: " + cat_str;
										return false;
									}
								}
								else if (pkey == "slot")
								{
									if (!cur.parse_string(part.slot)) { error_out = cur.error; return false; }
								}
								else if (pkey == "enabled")
								{
									if (!cur.parse_bool(part.enabled)) { error_out = cur.error; return false; }
								}
								else if (pkey == "typePath")
								{
									std::string tp;
									if (!cur.parse_string(tp)) { error_out = cur.error; return false; }
									if (!tp.empty())
									{
										std::string norm_tp;
										if (!content_overlay::normalize_virtual_asset_path(tp, norm_tp))
										{
											error_out = "invalid typePath in content_package.json: " + tp;
											return false;
										}
										part.type_path = std::move(norm_tp);
									}
								}
								else if (pkey == "hasPhysics")
								{
									if (!cur.parse_bool(part.has_physics)) { error_out = cur.error; return false; }
								}
								else if (pkey == "clothAsset")
								{
									if (!cur.parse_string(part.cloth_asset)) { error_out = cur.error; return false; }
								}
								else if (pkey == "shader")
								{
									if (!cur.parse_string(part.shader)) { error_out = cur.error; return false; }
								}
								else if (pkey == "paths")
								{
									if (!cur.consume('[')) { error_out = cur.error; return false; }
									if (!cur.peek(']'))
									{
										for (;;)
										{
											std::string raw_p;
											if (!cur.parse_string(raw_p)) { error_out = cur.error; return false; }
											std::string norm_p;
											if (!normalize_package_rel_path(raw_p, norm_p))
											{
												error_out = "invalid path entry in content_package.json: " + raw_p;
												return false;
											}
											part.paths.push_back(std::move(norm_p));
											if (cur.peek(',')) { ++cur.pos; continue; }
											if (!cur.consume(']')) { error_out = cur.error; return false; }
											break;
										}
									}
									else
									{
										++cur.pos;
									}
								}
								else
								{
									if (!cur.skip_value(2)) { error_out = cur.error; return false; }
								}

								if (cur.peek(',')) { ++cur.pos; continue; }
								if (!cur.consume('}')) { error_out = cur.error; return false; }
								break;
							}
						}
						else
						{
							++cur.pos;
						}

						if (part.id.empty())
						{
							error_out = "part entry missing required non-empty 'id' in content_package.json";
							return false;
						}
						const std::string lower_pid = content_overlay::ascii_lower_copy(part.id);
						if (!seen_part_ids.insert(lower_pid).second)
						{
							error_out = "duplicate part id in content_package.json: " + part.id;
							return false;
						}
						if (part.name.empty()) part.name = part.id;
						out.parts.push_back(std::move(part));

						if (cur.peek(',')) { ++cur.pos; continue; }
						if (!cur.consume(']')) { error_out = cur.error; return false; }
						break;
					}
				}
				else
				{
					++cur.pos;
				}
			}
			else
			{
				if (!cur.skip_value(1))
				{
					error_out = cur.error;
					return false;
				}
			}

			if (cur.peek(',')) { ++cur.pos; continue; }
			if (!cur.consume('}'))
			{
				error_out = cur.error;
				return false;
			}
			break;
		}
	}
	else
	{
		++cur.pos;
	}

	cur.skip_ws();
	if (cur.pos != raw_json.size())
	{
		error_out = "trailing data after content_package.json root object";
		return false;
	}
	return true;
}

// Match a normalized package-relative file path against a part's rule (exact file or "dir/" prefix).
inline bool part_path_rule_matches(std::string_view file_rel_lower, std::string_view rule_lower) noexcept
{
	if (rule_lower.empty()) return false;
	if (rule_lower.back() == '/')
	{
		return file_rel_lower.size() >= rule_lower.size()
			&& file_rel_lower.substr(0, rule_lower.size()) == rule_lower;
	}
	return file_rel_lower == rule_lower;
}

// Determine whether a file or .type inside a Content Package should be loaded.
// Rules:
//  - If manifest.enabled == false -> false.
//  - If no part claims this file/type -> true (undeclared shared assets load by default).
//  - If at least one enabled part claims this file/type -> true (shared assets stay alive!).
//  - If only disabled part(s) claim this file/type -> false.
inline bool is_package_member_enabled(
	const ContentPackageManifest& manifest,
	std::string_view pkg_rel_path,
	std::string_view optional_type_path = {})
{
	if (!manifest.enabled) return false;
	if (manifest.parts.empty()) return true;

	std::string norm_rel;
	if (!normalize_package_rel_path(pkg_rel_path, norm_rel)) return false;
	const std::string rel_lower = content_overlay::ascii_lower_copy(norm_rel);
	const std::string tp_lower = optional_type_path.empty()
		? std::string{}
		: content_overlay::ascii_lower_copy(optional_type_path);

	bool claimed_by_enabled = false;
	bool claimed_by_disabled = false;

	for (const auto& part : manifest.parts)
	{
		bool matches = false;
		if (!tp_lower.empty() && !part.type_path.empty()
			&& content_overlay::ascii_lower_copy(part.type_path) == tp_lower)
		{
			matches = true;
		}
		if (!matches)
		{
			for (const auto& rule : part.paths)
			{
				if (part_path_rule_matches(rel_lower, content_overlay::ascii_lower_copy(rule)))
				{
					matches = true;
					break;
				}
			}
		}
		if (matches)
		{
			if (part.enabled) claimed_by_enabled = true;
			else claimed_by_disabled = true;
		}
	}

	if (claimed_by_enabled) return true;
	if (claimed_by_disabled) return false;
	return true;
}

inline bool package_folder_order_less(std::string_view lhs, std::string_view rhs)
{
	const std::string ll = content_overlay::ascii_lower_copy(lhs);
	const std::string rr = content_overlay::ascii_lower_copy(rhs);
	if (ll != rr) return ll < rr;
	return lhs < rhs;
}
}
