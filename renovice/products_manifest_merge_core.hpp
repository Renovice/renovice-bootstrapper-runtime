#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "content_overlay_core.hpp"
#include "packages_merge_core.hpp"

namespace renovice::products_manifest_merge
{
inline constexpr std::string_view kProductsManifestVirtualPath = "/Lotus/Types/Game/Store/ProductsManifest";
inline constexpr std::size_t kHeaderSize = 24; // 16-byte hash + u32 dep_count + u32 text_len

inline std::string_view trim_ws(std::string_view s)
{
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
	{
		s.remove_prefix(1);
	}
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
	{
		s.remove_suffix(1);
	}
	return s;
}

inline bool starts_with_icase(std::string_view value, std::string_view prefix)
{
	if (value.size() < prefix.size()) return false;
	for (std::size_t i = 0; i < prefix.size(); ++i)
	{
		if (content_overlay::ascii_lower_char(value[i]) != content_overlay::ascii_lower_char(prefix[i]))
		{
			return false;
		}
	}
	return true;
}

inline bool contains_icase(std::string_view haystack, std::string_view needle)
{
	if (needle.empty()) return true;
	if (haystack.size() < needle.size()) return false;
	for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i)
	{
		bool match = true;
		for (std::size_t j = 0; j < needle.size(); ++j)
		{
			if (content_overlay::ascii_lower_char(haystack[i + j])
				!= content_overlay::ascii_lower_char(needle[j]))
			{
				match = false;
				break;
			}
		}
		if (match) return true;
	}
	return false;
}

// Identify any custom .type that declares a Warframe StoreItem (skin, helmet, auxiliary,
// syandana, armor, weapon, deco, bundle, etc.) so it is automatically registered in
// /Lotus/Types/Game/Store/ProductsManifest (H.AnimRetarget).
inline bool is_custom_store_item_type(const packages_merge::CustomTypeSpec& spec)
{
	if (spec.full_path.empty()) return false;
	if (starts_with_icase(spec.full_path, "/Lotus/StoreItems/")
		|| starts_with_icase(spec.full_path, "/Lotus/Types/StoreItems/"))
	{
		return true;
	}
	if (!spec.parent_path.empty() && contains_icase(spec.parent_path, "StoreItem"))
	{
		return true;
	}
	return false;
}

struct ProductsManifestMergeReport
{
	std::size_t existing_item_count = 0;
	std::size_t added_item_count = 0;
	std::size_t skipped_duplicate_count = 0;
	std::size_t old_text_len = 0;
	std::size_t new_text_len = 0;
};

// Surgically merge custom StoreItem paths into a decompressed Warframe U45
// H.AnimRetarget:/Lotus/Types/Game/Store/ProductsManifest blob.
//
// Verified U45.0.1 binary layout:
//   [0..16)                  16-byte CommonHeader hash
//   [16..20)                 u32 LE dep_count (0)
//   [20..24)                 u32 LE text_len
//   [24..24+text_len)        EE property text: StoreItems={...}\nFeaturedSlotItems={...}\nGiftBonusManifest={...}\n
//   [24+text_len..end)       Trailing binary footer (preserved verbatim, e.g. 00 04 00 00 00 00 00 00 00)
inline bool merge_store_items_into_products_manifest(
	std::span<const std::uint8_t> stock_blob,
	std::span<const std::string> custom_store_items,
	std::vector<std::uint8_t>& out_blob,
	ProductsManifestMergeReport& report,
	std::string& error_out)
{
	out_blob.clear();
	report = ProductsManifestMergeReport{};
	error_out.clear();

	if (stock_blob.size() < kHeaderSize)
	{
		error_out = "ProductsManifest smaller than 24-byte header";
		return false;
	}

	const std::uint32_t dep_count = packages_merge::read_u32_le(stock_blob.data() + 16);
	const std::uint32_t text_len = packages_merge::read_u32_le(stock_blob.data() + 20);
	if (dep_count != 0u)
	{
		error_out = "ProductsManifest unexpected non-zero CommonHeader dep_count=" + std::to_string(dep_count);
		return false;
	}
	if (kHeaderSize + static_cast<std::size_t>(text_len) > stock_blob.size())
	{
		error_out = "ProductsManifest text_len exceeds blob size";
		return false;
	}
	report.old_text_len = text_len;
	report.new_text_len = text_len;

	if (custom_store_items.empty())
	{
		out_blob.assign(stock_blob.begin(), stock_blob.end());
		return true;
	}

	const std::string_view text(
		reinterpret_cast<const char*>(stock_blob.data() + kHeaderSize),
		text_len);

	// Locate top-level StoreItems={ ... } block and collect existing entries for deduplication.
	bool found_open = false;
	bool found_close = false;
	std::size_t block_open_brace_pos = 0;
	std::size_t block_close_brace_pos = 0;
	std::size_t last_entry_end_pos = 0;
	bool last_entry_has_comma = false;
	bool block_has_entries = false;
	std::unordered_set<std::string> existing_lower;

	int depth = 0;
	bool in_store_items = false;
	std::size_t line_start = 0;
	while (line_start <= text.size())
	{
		std::size_t line_end = text.find('\n', line_start);
		const bool has_nl = (line_end != std::string_view::npos);
		if (!has_nl) line_end = text.size();

		const std::string_view raw_line = text.substr(line_start, line_end - line_start);
		const std::string_view trimmed = trim_ws(raw_line);

		if (!found_open && depth == 0)
		{
			if (trimmed.rfind("StoreItems=", 0) == 0)
			{
				const std::size_t brace_rel = raw_line.find('{');
				if (brace_rel != std::string_view::npos)
				{
					found_open = true;
					in_store_items = true;
					block_open_brace_pos = line_start + brace_rel;
				}
			}
		}
		else if (in_store_items && depth == 1)
		{
			if (trimmed == "}")
			{
				const std::size_t brace_rel = raw_line.find('}');
				block_close_brace_pos = line_start + brace_rel;
				found_close = true;
				in_store_items = false;
			}
			else if (!trimmed.empty() && trimmed.front() == '/')
			{
				std::string_view item = trimmed;
				bool had_comma = false;
				if (!item.empty() && item.back() == ',')
				{
					had_comma = true;
					item = trim_ws(item.substr(0, item.size() - 1));
				}
				if (!item.empty())
				{
					existing_lower.emplace(content_overlay::ascii_lower_copy(item));
					++report.existing_item_count;
					block_has_entries = true;
					last_entry_has_comma = had_comma;
					// Position right after the last non-whitespace char on this line
					std::size_t r = raw_line.size();
					while (r > 0 && (raw_line[r - 1] == ' ' || raw_line[r - 1] == '\t' || raw_line[r - 1] == '\r'))
					{
						--r;
					}
					last_entry_end_pos = line_start + r;
				}
			}
		}

		for (char ch : raw_line)
		{
			if (ch == '{') ++depth;
			else if (ch == '}') --depth;
		}

		if (found_close) break;
		if (!has_nl) break;
		line_start = line_end + 1;
	}

	if (!found_open || !found_close || block_close_brace_pos <= block_open_brace_pos)
	{
		error_out = "ProductsManifest missing valid StoreItems={...} block";
		return false;
	}

	// Deterministically sort and deduplicate incoming StoreItem paths.
	std::vector<std::string> sorted_items(custom_store_items.begin(), custom_store_items.end());
	std::sort(sorted_items.begin(), sorted_items.end(), [](const std::string& a, const std::string& b)
	{
		return content_overlay::ascii_lower_copy(a) < content_overlay::ascii_lower_copy(b);
	});

	std::vector<std::string> to_add;
	to_add.reserve(sorted_items.size());
	for (const auto& item : sorted_items)
	{
		if (item.empty() || item.front() != '/' || item.find('\n') != std::string::npos
			|| item.find('\r') != std::string::npos || item.find(',') != std::string::npos)
		{
			error_out = "invalid StoreItem path for ProductsManifest: " + item;
			return false;
		}
		const std::string lower = content_overlay::ascii_lower_copy(item);
		if (!existing_lower.insert(lower).second)
		{
			++report.skipped_duplicate_count;
			continue;
		}
		to_add.push_back(item);
	}

	if (to_add.empty())
	{
		out_blob.assign(stock_blob.begin(), stock_blob.end());
		return true;
	}

	std::string insertion;
	std::size_t insert_at = 0;
	if (block_has_entries)
	{
		insert_at = last_entry_end_pos;
		for (std::size_t i = 0; i < to_add.size(); ++i)
		{
			if (i == 0 && !last_entry_has_comma)
			{
				insertion.push_back(',');
			}
			insertion.append("\n    ");
			insertion.append(to_add[i]);
			if (i + 1 < to_add.size() || last_entry_has_comma)
			{
				insertion.push_back(',');
			}
		}
	}
	else
	{
		insert_at = block_open_brace_pos + 1;
		for (std::size_t i = 0; i < to_add.size(); ++i)
		{
			insertion.append("\n    ");
			insertion.append(to_add[i]);
			if (i + 1 < to_add.size())
			{
				insertion.push_back(',');
			}
		}
	}

	const std::uint64_t new_text_len_u64 =
		static_cast<std::uint64_t>(text_len) + static_cast<std::uint64_t>(insertion.size());
	if (new_text_len_u64 > (std::numeric_limits<std::uint32_t>::max)())
	{
		error_out = "merged ProductsManifest text_len exceeds u32 limit";
		return false;
	}

	const std::size_t tail_off = kHeaderSize + static_cast<std::size_t>(text_len);
	out_blob.reserve(stock_blob.size() + insertion.size());
	// Copy [0..20) hash + dep_count verbatim
	out_blob.insert(out_blob.end(), stock_blob.data(), stock_blob.data() + 20);
	// Updated u32 text_len
	packages_merge::append_u32_le(out_blob, static_cast<std::uint32_t>(new_text_len_u64));
	// Text prefix before insertion point
	out_blob.insert(out_blob.end(),
		stock_blob.data() + kHeaderSize,
		stock_blob.data() + kHeaderSize + insert_at);
	// Inserted StoreItems
	out_blob.insert(out_blob.end(), insertion.begin(), insertion.end());
	// Remaining text + trailing binary footer verbatim
	out_blob.insert(out_blob.end(),
		stock_blob.data() + kHeaderSize + insert_at,
		stock_blob.data() + stock_blob.size());
	(void)tail_off;

	report.added_item_count = to_add.size();
	report.new_text_len = static_cast<std::size_t>(new_text_len_u64);
	return true;
}
}
