#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "content_overlay_core.hpp"
#include "packages_merge_core.hpp"

namespace renovice::cache_manifest_merge
{
inline constexpr std::string_view kCacheManifestVirtualPath = "/B.Cache.Windows.bin";
inline constexpr std::size_t kHeaderSize = 20; // 16-byte CommonHeader hash + u32 version (0x0E in U45)

// Verified U45.0.1 B.Cache.Windows.bin flags_size bitfield:
//   bit 29 (0x20000000): H stream present
//   bit 30 (0x40000000): B stream present
//   bit 31 (0x80000000): F stream present
//   bits 0..28 (0x1FFFFFFF): combined byte size
inline constexpr std::uint32_t kFlagHasH = 0x20000000u;
inline constexpr std::uint32_t kFlagHasB = 0x40000000u;
inline constexpr std::uint32_t kFlagHasF = 0x80000000u;
inline constexpr std::uint32_t kSizeMask = 0x1FFFFFFFu;

struct CustomManifestEntry
{
	std::string virtual_path;
	std::array<std::uint8_t, 16> hash16{};
	bool has_h = true;
	bool has_b = false;
	bool has_f = false;
	std::uint64_t total_size = 0;

	std::uint32_t encode_flags_size() const
	{
		const std::uint32_t clamped_sz = static_cast<std::uint32_t>(
			total_size > kSizeMask ? kSizeMask : total_size);
		std::uint32_t v = clamped_sz;
		if (has_h) v |= kFlagHasH;
		if (has_b) v |= kFlagHasB;
		if (has_f) v |= kFlagHasF;
		return v;
	}
};

struct CacheManifestMergeReport
{
	std::size_t stock_entry_count = 0;
	std::size_t chunk_count = 0;
	std::size_t updated_entry_count = 0;
	std::size_t added_entry_count = 0;
};

// Surgically merge custom/replaced asset entries into a decompressed Warframe U45
// H.Misc:/B.Cache.Windows.bin manifest buffer.
//
// Preserves the leading 20-byte header ([0..16) hash + u32 version) verbatim so the
// manifest hash continues to match H.Cache.bin without triggering network re-downloads.
// Existing stock entries matching a custom entry are updated in-place (hash16 + flags_size);
// brand-new custom entries are appended to Chunk 1 (or the last non-empty chunk if < 2 chunks).
inline bool merge_entries_into_cache_manifest(
	std::span<const std::uint8_t> stock_manifest,
	std::span<const CustomManifestEntry> custom_entries,
	std::vector<std::uint8_t>& out_manifest,
	CacheManifestMergeReport& report,
	std::string& error_out)
{
	out_manifest.clear();
	report = CacheManifestMergeReport{};
	error_out.clear();

	if (stock_manifest.size() < kHeaderSize)
	{
		error_out = "B.Cache.Windows.bin smaller than 20-byte header";
		return false;
	}

	if (custom_entries.empty())
	{
		out_manifest.assign(stock_manifest.begin(), stock_manifest.end());
		return true;
	}

	// Deduplicate incoming entries deterministically (last wins for identical lowercase path).
	std::vector<CustomManifestEntry> deduped;
	deduped.reserve(custom_entries.size());
	std::unordered_map<std::string, std::size_t> custom_by_lower;
	custom_by_lower.reserve(custom_entries.size());

	for (const auto& entry : custom_entries)
	{
		if (entry.virtual_path.empty() || entry.virtual_path.front() != '/')
		{
			error_out = "invalid CacheManifest virtual path: " + entry.virtual_path;
			return false;
		}
		const std::string lower = content_overlay::ascii_lower_copy(entry.virtual_path);
		const auto it = custom_by_lower.find(lower);
		if (it == custom_by_lower.end())
		{
			custom_by_lower.emplace(lower, deduped.size());
			deduped.push_back(entry);
		}
		else
		{
			deduped[it->second] = entry;
		}
	}

	struct ChunkSpan
	{
		std::size_t count_off = 0;
		std::uint32_t count = 0;
		std::size_t end_off = 0;
	};
	struct InPlacePatch
	{
		std::size_t hash_off = 0;
		std::size_t custom_idx = 0;
	};

	std::vector<ChunkSpan> chunks;
	std::vector<InPlacePatch> patches;
	std::vector<bool> matched_stock(deduped.size(), false);

	std::size_t p = kHeaderSize;
	std::size_t total_stock_entries = 0;
	while (p < stock_manifest.size())
	{
		if (p + 4 > stock_manifest.size())
		{
			error_out = "B.Cache.Windows.bin truncated before chunk count";
			return false;
		}
		const std::size_t count_off = p;
		const std::uint32_t count = packages_merge::read_u32_le(stock_manifest.data() + p);
		p += 4;

		for (std::uint32_t i = 0; i < count; ++i)
		{
			if (p + 4 > stock_manifest.size())
			{
				error_out = "B.Cache.Windows.bin truncated in entry path_len";
				return false;
			}
			const std::uint32_t plen = packages_merge::read_u32_le(stock_manifest.data() + p);
			p += 4;
			if (p + static_cast<std::size_t>(plen) + 20 > stock_manifest.size())
			{
				error_out = "B.Cache.Windows.bin truncated in entry body";
				return false;
			}
			const std::string_view path_sv(
				reinterpret_cast<const char*>(stock_manifest.data() + p), plen);
			const std::size_t hash_off = p + plen;
			const auto cit = custom_by_lower.find(content_overlay::ascii_lower_copy(path_sv));
			if (cit != custom_by_lower.end())
			{
				patches.push_back(InPlacePatch{ hash_off, cit->second });
				matched_stock[cit->second] = true;
			}
			p += static_cast<std::size_t>(plen) + 20;
			++total_stock_entries;
		}

		chunks.push_back(ChunkSpan{ count_off, count, p });
	}

	if (chunks.empty())
	{
		error_out = "B.Cache.Windows.bin contains zero chunks";
		return false;
	}

	// Collect brand-new entries not present in stock manifest, sorted deterministically.
	std::vector<const CustomManifestEntry*> to_add;
	for (std::size_t i = 0; i < deduped.size(); ++i)
	{
		if (!matched_stock[i])
		{
			to_add.push_back(&deduped[i]);
		}
	}
	std::sort(to_add.begin(), to_add.end(),
		[](const CustomManifestEntry* a, const CustomManifestEntry* b)
		{
			return content_overlay::ascii_lower_copy(a->virtual_path)
				< content_overlay::ascii_lower_copy(b->virtual_path);
		});

	// Append new entries to Chunk 1 (regular asset pool) if present, else Chunk 0.
	const std::size_t target_chunk_idx = (chunks.size() >= 2) ? 1u : 0u;
	const ChunkSpan& target_chunk = chunks[target_chunk_idx];
	const std::uint64_t new_chunk_count =
		static_cast<std::uint64_t>(target_chunk.count) + to_add.size();
	if (new_chunk_count > (std::numeric_limits<std::uint32_t>::max)())
	{
		error_out = "B.Cache.Windows.bin target chunk entry count overflow";
		return false;
	}

	std::vector<std::uint8_t> appended_bytes;
	std::size_t est_add = 0;
	for (const CustomManifestEntry* e : to_add)
	{
		est_add += 4 + e->virtual_path.size() + 20;
	}
	appended_bytes.reserve(est_add);
	for (const CustomManifestEntry* e : to_add)
	{
		packages_merge::append_u32_le(appended_bytes, static_cast<std::uint32_t>(e->virtual_path.size()));
		appended_bytes.insert(appended_bytes.end(), e->virtual_path.begin(), e->virtual_path.end());
		appended_bytes.insert(appended_bytes.end(), e->hash16.begin(), e->hash16.end());
		packages_merge::append_u32_le(appended_bytes, e->encode_flags_size());
	}

	// Assemble output buffer: copy prefix up to target_chunk.end_off, splice appended_bytes, copy suffix.
	out_manifest.reserve(stock_manifest.size() + appended_bytes.size());
	out_manifest.insert(out_manifest.end(),
		stock_manifest.data(),
		stock_manifest.data() + target_chunk.end_off);
	out_manifest.insert(out_manifest.end(), appended_bytes.begin(), appended_bytes.end());
	out_manifest.insert(out_manifest.end(),
		stock_manifest.data() + target_chunk.end_off,
		stock_manifest.data() + stock_manifest.size());

	// Update target chunk's u32 entry count in-place.
	const std::uint32_t new_cnt_u32 = static_cast<std::uint32_t>(new_chunk_count);
	std::memcpy(out_manifest.data() + target_chunk.count_off, &new_cnt_u32, sizeof(new_cnt_u32));

	// Apply in-place patches for replaced stock entries (adjust offset if after target_chunk.end_off).
	const std::size_t shift = appended_bytes.size();
	for (const auto& patch : patches)
	{
		const std::size_t out_off = (patch.hash_off >= target_chunk.end_off)
			? (patch.hash_off + shift)
			: patch.hash_off;
		const CustomManifestEntry& ce = deduped[patch.custom_idx];
		std::memcpy(out_manifest.data() + out_off, ce.hash16.data(), 16);
		const std::uint32_t fs = ce.encode_flags_size();
		std::memcpy(out_manifest.data() + out_off + 16, &fs, sizeof(fs));
	}

	report.stock_entry_count = total_stock_entries;
	report.chunk_count = chunks.size();
	report.updated_entry_count = patches.size();
	report.added_entry_count = to_add.size();
	return true;
}
}
