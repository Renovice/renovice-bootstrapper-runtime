#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace renovice::content_overlay
{
inline constexpr std::uint32_t kTocMagic = 0x1867C64Eu;
inline constexpr std::uint32_t kTocVersion = 20u;
inline constexpr std::size_t kTocNameCapacity = 64u;
// Align the virtual cache region start to 64 KiB so sector-aligned
// FILE_FLAG_NO_BUFFERING reads of virtual overlay assets never straddle
// the real stock_cache_size boundary.
inline constexpr std::uint64_t kVirtualBaseAlign = 65536ull;
inline constexpr std::uint64_t kVirtualEntryAlign = 4096ull;
// Valid non-zero Windows FILETIME (2025-01-01T00:00:00Z) so Evolution Engine's
// CacheToc_ParseBuffer classifies newly appended entries as live (timestamp != 0).
inline constexpr std::uint64_t kVirtualDefaultTimestamp = 0x01DB5C624A340000ull;

#pragma pack(push, 1)
struct TocHeader
{
	std::uint32_t magic = 0;
	std::uint32_t version = 0;
};

struct TocDiskEntry
{
	std::int64_t cache_offset = 0;
	std::uint64_t timestamp = 0;
	std::int32_t comp_len = 0;
	std::int32_t raw_len = 0;
	std::uint32_t reserved = 0;
	std::int32_t parent_dir = 0;
	char name[kTocNameCapacity]{};
};
#pragma pack(pop)

static_assert(sizeof(TocHeader) == 8, "TocHeader must match Evolution Engine 8-byte header");
static_assert(sizeof(TocDiskEntry) == 96, "TocDiskEntry must match Evolution Engine 96-byte record");

enum class CacheFileKind : std::uint8_t
{
	None = 0,
	Toc = 1,
	Cache = 2,
};

enum class OverlayMode : std::uint8_t
{
	// OpenWF/ContentReplacements/<Archive>/<virtual_path>:
	// must match an existing live stock TOC entry (typos fail closed).
	ReplaceExisting = 0,
	// OpenWF/Content/<Archive>/<virtual_path>:
	// may add brand-new virtual directories & entries (or override if stock exists).
	AddNew = 1,
};

inline std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) noexcept
{
	if (alignment <= 1ull) return value;
	const std::uint64_t rem = value % alignment;
	return rem == 0ull ? value : (value + (alignment - rem));
}

inline char ascii_lower_char(char ch) noexcept
{
	return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

inline std::string ascii_lower_copy(std::string_view text)
{
	std::string out;
	out.reserve(text.size());
	for (char ch : text)
	{
		out.push_back(ascii_lower_char(ch));
	}
	return out;
}

inline bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept
{
	if (lhs.size() != rhs.size()) return false;
	for (std::size_t i = 0; i != lhs.size(); ++i)
	{
		if (ascii_lower_char(lhs[i]) != ascii_lower_char(rhs[i])) return false;
	}
	return true;
}

// OpenWF's local HTTP proxy (owf_web.cpp) caches CDN chunks under OpenWF/Content/
// using single-character buckets ("0", "7", "8", "9", "A") or "0_<lang>".
// Never treat those CDN cache buckets as Cache.Windows virtual asset archives.
inline bool is_openwf_cdn_bucket_name(std::string_view folder_name) noexcept
{
	if (folder_name.empty()) return false;
	if (folder_name.size() == 1)
	{
		const char c = ascii_lower_char(folder_name[0]);
		return c == '0' || c == '7' || c == '8' || c == '9' || c == 'a';
	}
	return folder_name.size() >= 2 && folder_name[0] == '0' && folder_name[1] == '_';
}

// Parse a Win32 path (relative, absolute, forward/back slashes, or \\?\) to detect
// whether it references Cache.Windows/<Archive>.toc or Cache.Windows/<Archive>.cache.
inline bool parse_cache_windows_path(
	std::wstring_view raw_path,
	std::string& archive_lower,
	CacheFileKind& kind)
{
	archive_lower.clear();
	kind = CacheFileKind::None;
	if (raw_path.empty()) return false;

	// Strip extended-length prefixes (\\?\ or \??\).
	if (raw_path.size() >= 4
		&& ((raw_path[0] == L'\\' && raw_path[1] == L'\\' && raw_path[2] == L'?' && raw_path[3] == L'\\')
			|| (raw_path[0] == L'\\' && raw_path[1] == L'?' && raw_path[2] == L'?' && raw_path[3] == L'\\')))
	{
		raw_path.remove_prefix(4);
	}

	// Normalize ASCII subset and separators to '/'.
	std::string norm;
	norm.reserve(raw_path.size());
	for (wchar_t ch : raw_path)
	{
		if (ch == L'\\' || ch == L'/')
		{
			norm.push_back('/');
		}
		else if (ch >= 0x20 && ch <= 0x7E)
		{
			norm.push_back(ascii_lower_char(static_cast<char>(ch)));
		}
		else
		{
			// Cache.Windows archive names are pure ASCII; keep a placeholder for
			// earlier parent directory segments (e.g. non-ASCII user profile dirs).
			norm.push_back('?');
		}
	}

	// Trim trailing slashes.
	while (!norm.empty() && norm.back() == '/') norm.pop_back();
	if (norm.empty()) return false;

	const std::size_t last_slash = norm.rfind('/');
	if (last_slash == std::string::npos || last_slash == 0) return false;
	const std::string_view filename(norm.data() + last_slash + 1, norm.size() - last_slash - 1);
	if (filename.empty()) return false;

	// Immediate parent directory must be "cache.windows".
	const std::size_t prev_slash = norm.rfind('/', last_slash - 1);
	const std::size_t parent_start = (prev_slash == std::string::npos) ? 0u : (prev_slash + 1u);
	const std::string_view parent(norm.data() + parent_start, last_slash - parent_start);
	if (parent != "cache.windows") return false;

	constexpr std::string_view toc_ext = ".toc";
	constexpr std::string_view cache_ext = ".cache";
	if (filename.size() > toc_ext.size()
		&& filename.substr(filename.size() - toc_ext.size()) == toc_ext)
	{
		archive_lower.assign(filename.substr(0, filename.size() - toc_ext.size()));
		kind = CacheFileKind::Toc;
		return !archive_lower.empty();
	}
	if (filename.size() > cache_ext.size()
		&& filename.substr(filename.size() - cache_ext.size()) == cache_ext)
	{
		archive_lower.assign(filename.substr(0, filename.size() - cache_ext.size()));
		kind = CacheFileKind::Cache;
		return !archive_lower.empty();
	}
	return false;
}

// Validate and normalize a relative asset path under <Archive>/ into a canonical
// Evolution Engine archive path ("/Lotus/..." or "/EE/...").
// Matches CacheToc_IsValidDirPath (no "//", no ':') and 63-char segment limit.
inline bool normalize_virtual_asset_path(std::string_view rel_path, std::string& canonical_out)
{
	canonical_out.clear();
	if (rel_path.empty()) return false;

	std::string built;
	built.reserve(rel_path.size() + 1);
	built.push_back('/');
	for (char ch : rel_path)
	{
		if (ch == '\\' || ch == '/')
		{
			if (built.back() != '/') built.push_back('/');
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

	if (built.size() <= 1 || built.back() == '/') return false;

	// Validate each path segment (non-empty, not "." or "..", fits 63 chars + NUL).
	std::size_t pos = 1;
	std::size_t segment_count = 0;
	while (pos < built.size())
	{
		const std::size_t next = built.find('/', pos);
		const std::size_t end = (next == std::string::npos) ? built.size() : next;
		const std::string_view seg(built.data() + pos, end - pos);
		if (seg.empty() || seg == "." || seg == ".." || seg.size() >= kTocNameCapacity)
		{
			return false;
		}
		++segment_count;
		if (next == std::string::npos) break;
		pos = next + 1;
	}
	if (segment_count == 0) return false;

	canonical_out = std::move(built);
	return true;
}

struct OverlayRequest
{
	std::string virtual_path; // canonical "/Lotus/..."
	OverlayMode mode = OverlayMode::AddNew;
	std::uint32_t payload_size = 0;
	std::size_t payload_id = 0; // caller-owned index/key into payload storage
};

struct VirtualSpan
{
	std::uint64_t virtual_offset = 0;
	std::uint32_t payload_size = 0;
	std::size_t payload_id = 0;
	std::string virtual_path;
	bool replaced_existing = false;
};

struct VirtualArchiveImage
{
	std::uint64_t stock_cache_size = 0;
	std::uint64_t virtual_base_offset = 0;
	std::uint64_t virtual_cache_size = 0;
	std::size_t stock_entry_count = 0;
	std::int32_t stock_dir_count = 0;
	std::vector<std::uint8_t> virtual_toc;
	std::vector<VirtualSpan> spans; // sorted ascending by virtual_offset
	std::size_t replaced_count = 0;
	std::size_t added_count = 0;
	std::size_t added_dir_count = 0;
	std::vector<std::string> skipped_missing_replacements;
};

struct DiskOverlayGeometry
{
	std::uint64_t stock_cache_size = 0;
	std::uint64_t virtual_cache_size = 0;
	std::size_t stock_entry_count = 0;
	std::size_t added_toc_entry_count = 0;
	std::int32_t stock_dir_count = 0;
	std::int32_t added_dir_count = 0;

	std::uint64_t cache_delta() const
	{
		return (virtual_cache_size >= stock_cache_size)
			? (virtual_cache_size - stock_cache_size)
			: 0;
	}
};

struct DiskCacheSegment
{
	std::size_t src_offset = 0;
	std::uint64_t disk_offset = 0;
	std::size_t length = 0;
};

// Translate a virtual TOC entry write back to its exact stock on-disk offset and
// stock-relative cache_offset / parent_dir. Returns false if the entry belongs to
// our virtual mod overlay (or references mod-only cache/dir ranges) so stock .toc
// on disk NEVER receives a mod pointer or a header (bytes 0..7) overwrite.
inline bool translate_toc_record_for_disk(
	const DiskOverlayGeometry& geom,
	std::size_t virtual_entry_idx,
	const TocDiskEntry& raw_in,
	std::uint64_t& disk_byte_offset_out,
	TocDiskEntry& disk_entry_out)
{
	disk_byte_offset_out = 0;
	// Never persist into the appended virtual mod TOC slot range [S, S + M).
	if (virtual_entry_idx >= geom.stock_entry_count
		&& virtual_entry_idx < geom.stock_entry_count + geom.added_toc_entry_count)
	{
		return false;
	}

	if (raw_in.parent_dir < 0)
	{
		return false;
	}

	const std::int32_t mod_dir_end = geom.stock_dir_count + geom.added_dir_count;
	if (raw_in.parent_dir > geom.stock_dir_count && raw_in.parent_dir <= mod_dir_end)
	{
		// Entry lives under a virtual mod directory — keep RAM-only.
		return false;
	}

	disk_entry_out = raw_in;
	if (disk_entry_out.parent_dir > mod_dir_end)
	{
		disk_entry_out.parent_dir -= geom.added_dir_count;
	}

	if (disk_entry_out.cache_offset != -1)
	{
		if (disk_entry_out.cache_offset < 0)
		{
			return false;
		}
		const std::uint64_t off = static_cast<std::uint64_t>(disk_entry_out.cache_offset);
		if (off >= geom.stock_cache_size && off < geom.virtual_cache_size)
		{
			// Entry points into our virtual mod cache payload region — keep RAM-only.
			return false;
		}
		if (off >= geom.virtual_cache_size)
		{
			disk_entry_out.cache_offset = static_cast<std::int64_t>(off - geom.cache_delta());
		}
	}

	const std::size_t disk_entry_idx = (virtual_entry_idx < geom.stock_entry_count)
		? virtual_entry_idx
		: (virtual_entry_idx - geom.added_toc_entry_count);
	disk_byte_offset_out = sizeof(TocHeader) + disk_entry_idx * sizeof(TocDiskEntry);
	return true;
}

// Split a virtual .cache write [write_offset, write_offset + len) into stock on-disk
// segments (prefix < stock_cache_size and/or suffix >= virtual_cache_size shifted by
// -cache_delta), while excluding the virtual mod gap [stock_cache_size, virtual_cache_size).
inline void split_cache_write_for_disk(
	const DiskOverlayGeometry& geom,
	std::uint64_t write_offset,
	std::size_t len,
	DiskCacheSegment out_disk[2],
	std::size_t& out_disk_count,
	bool& touches_mod_region)
{
	out_disk_count = 0;
	touches_mod_region = false;
	if (len == 0) return;

	const std::uint64_t write_end = write_offset + static_cast<std::uint64_t>(len);
	const std::uint64_t c = geom.stock_cache_size;
	const std::uint64_t v = geom.virtual_cache_size;

	if (write_offset < c)
	{
		const std::uint64_t seg_end = (std::min)(write_end, c);
		out_disk[out_disk_count++] = DiskCacheSegment{
			0u,
			write_offset,
			static_cast<std::size_t>(seg_end - write_offset)
		};
	}

	if (write_end > c && write_offset < v)
	{
		touches_mod_region = true;
	}

	if (write_end > v)
	{
		const std::uint64_t seg_start = (std::max)(write_offset, v);
		out_disk[out_disk_count++] = DiskCacheSegment{
			static_cast<std::size_t>(seg_start - write_offset),
			seg_start - geom.cache_delta(),
			static_cast<std::size_t>(write_end - seg_start)
		};
	}
}

// Map a virtual .cache read [req_start, req_end) onto the separate disk-backed
// OpenWF/ModCache/<Archive>.modcache file covering [virtual_base_offset, virtual_cache_size).
inline bool compute_modcache_read_slice(
	std::uint64_t virtual_base_offset,
	std::uint64_t virtual_cache_size,
	std::uint64_t req_start,
	std::uint64_t req_end,
	std::size_t& dst_offset_out,
	std::uint64_t& modcache_file_offset_out,
	std::size_t& length_out)
{
	dst_offset_out = 0;
	modcache_file_offset_out = 0;
	length_out = 0;
	if (virtual_cache_size <= virtual_base_offset || req_end <= req_start) return false;
	const std::uint64_t ov_start = (std::max)(req_start, virtual_base_offset);
	const std::uint64_t ov_end = (std::min)(req_end, virtual_cache_size);
	if (ov_end <= ov_start) return false;
	dst_offset_out = static_cast<std::size_t>(ov_start - req_start);
	modcache_file_offset_out = ov_start - virtual_base_offset;
	length_out = static_cast<std::size_t>(ov_end - ov_start);
	return true;
}

inline std::uint64_t fnv1a_64_update(std::uint64_t state, const void* data, std::size_t len) noexcept
{
	const auto* bytes = static_cast<const std::uint8_t*>(data);
	for (std::size_t i = 0; i < len; ++i)
	{
		state ^= static_cast<std::uint64_t>(bytes[i]);
		state *= 1099511628211ull;
	}
	return state;
}

struct BuildVirtualArchiveResult
{
	bool ok = false;
	std::string error;
	VirtualArchiveImage image;
};

inline BuildVirtualArchiveResult build_virtual_archive_image(
	std::span<const std::uint8_t> stock_toc_bytes,
	std::uint64_t stock_cache_size,
	std::span<const OverlayRequest> raw_requests)
{
	BuildVirtualArchiveResult result;
	if (stock_toc_bytes.size() < sizeof(TocHeader))
	{
		result.error = "stock TOC smaller than 8-byte header";
		return result;
	}
	TocHeader hdr{};
	std::memcpy(&hdr, stock_toc_bytes.data(), sizeof(TocHeader));
	if (hdr.magic != kTocMagic)
	{
		result.error = "stock TOC magic mismatch";
		return result;
	}
	if (hdr.version != kTocVersion)
	{
		result.error = "stock TOC version is not v20";
		return result;
	}
	const std::size_t entries_bytes = stock_toc_bytes.size() - sizeof(TocHeader);
	if ((entries_bytes % sizeof(TocDiskEntry)) != 0)
	{
		result.error = "stock TOC has trailing partial record";
		return result;
	}

	const std::size_t entry_count = entries_bytes / sizeof(TocDiskEntry);
	result.image.stock_cache_size = stock_cache_size;
	result.image.virtual_toc.assign(stock_toc_bytes.begin(), stock_toc_bytes.end());

	// 1-based directory table matching CacheToc_ParseBuffer (0 = "/").
	std::vector<std::string> dir_paths_lower;
	dir_paths_lower.reserve(entry_count / 8 + 16);
	dir_paths_lower.emplace_back("/"); // index 0 = root

	std::unordered_map<std::string, std::int32_t> dir_lookup;
	dir_lookup.emplace("/", 0);

	// Map lowercase full virtual path -> 0-based TocDiskEntry index in out_toc.
	std::unordered_map<std::string, std::size_t> live_file_lookup;
	live_file_lookup.reserve(entry_count);

	for (std::size_t i = 0; i != entry_count; ++i)
	{
		TocDiskEntry disk{};
		std::memcpy(&disk, stock_toc_bytes.data() + sizeof(TocHeader) + i * sizeof(TocDiskEntry), sizeof(TocDiskEntry));
		const void* nul = std::memchr(disk.name, 0, kTocNameCapacity);
		if (nul == nullptr)
		{
			result.error = "stock TOC contains unterminated entry name";
			return result;
		}
		const std::string_view name_sv(disk.name, static_cast<std::size_t>(
			static_cast<const char*>(nul) - disk.name));

		if (disk.parent_dir < 0 || static_cast<std::size_t>(disk.parent_dir) >= dir_paths_lower.size())
		{
			result.error = "stock TOC contains invalid parent_dir index";
			return result;
		}
		const std::string& parent_lower = dir_paths_lower[static_cast<std::size_t>(disk.parent_dir)];

		if (disk.cache_offset == -1)
		{
			std::string full_dir = parent_lower;
			full_dir.append(ascii_lower_copy(name_sv));
			full_dir.push_back('/');
			const std::int32_t new_dir_id = static_cast<std::int32_t>(dir_paths_lower.size());
			dir_paths_lower.push_back(full_dir);
			dir_lookup.emplace(std::move(full_dir), new_dir_id);
		}
		else if (disk.timestamp != 0)
		{
			std::string full_file = parent_lower;
			full_file.append(ascii_lower_copy(name_sv));
			live_file_lookup[std::move(full_file)] = i;
		}
	}

	result.image.stock_entry_count = entry_count;
	result.image.stock_dir_count = static_cast<std::int32_t>(dir_paths_lower.size() - 1u);

	// Deduplicate requests by lowercase virtual path: ReplaceExisting wins over AddNew.
	struct ResolvedRequest
	{
		OverlayRequest req;
		std::string lower_path;
	};
	std::unordered_map<std::string, std::size_t> seen_req;
	std::vector<ResolvedRequest> ordered;
	ordered.reserve(raw_requests.size());
	for (const auto& req : raw_requests)
	{
		std::string canonical;
		if (!normalize_virtual_asset_path(req.virtual_path, canonical))
		{
			result.error = "invalid overlay virtual path: " + req.virtual_path;
			return result;
		}
		if (req.payload_size > static_cast<std::uint32_t>(INT32_MAX))
		{
			result.error = "overlay payload exceeds 2 GiB TOC int32 limit: " + canonical;
			return result;
		}
		std::string lower = ascii_lower_copy(canonical);
		auto it = seen_req.find(lower);
		if (it == seen_req.end())
		{
			seen_req.emplace(lower, ordered.size());
			OverlayRequest copy = req;
			copy.virtual_path = std::move(canonical);
			ordered.push_back(ResolvedRequest{std::move(copy), std::move(lower)});
		}
		else
		{
			// ContentReplacements (ReplaceExisting) takes precedence over Content (AddNew).
			if (req.mode == OverlayMode::ReplaceExisting
				&& ordered[it->second].req.mode == OverlayMode::AddNew)
			{
				OverlayRequest copy = req;
				copy.virtual_path = std::move(canonical);
				ordered[it->second].req = std::move(copy);
			}
		}
	}

	std::sort(ordered.begin(), ordered.end(), [](const ResolvedRequest& a, const ResolvedRequest& b)
	{
		return a.lower_path < b.lower_path;
	});

	const std::uint64_t virtual_base = align_up(stock_cache_size, kVirtualBaseAlign);
	std::uint64_t next_offset = virtual_base;
	result.image.virtual_base_offset = virtual_base;

	auto append_toc_entry = [&](const TocDiskEntry& entry)
	{
		const std::size_t old_size = result.image.virtual_toc.size();
		result.image.virtual_toc.resize(old_size + sizeof(TocDiskEntry));
		std::memcpy(result.image.virtual_toc.data() + old_size, &entry, sizeof(TocDiskEntry));
	};

	for (const auto& item : ordered)
	{
		const auto& req = item.req;
		const auto stock_it = live_file_lookup.find(item.lower_path);
		if (stock_it != live_file_lookup.end())
		{
			const std::size_t byte_off = sizeof(TocHeader) + stock_it->second * sizeof(TocDiskEntry);
			TocDiskEntry disk{};
			std::memcpy(&disk, result.image.virtual_toc.data() + byte_off, sizeof(TocDiskEntry));
			disk.cache_offset = static_cast<std::int64_t>(next_offset);
			disk.comp_len = static_cast<std::int32_t>(req.payload_size);
			disk.raw_len = static_cast<std::int32_t>(req.payload_size);
			disk.reserved = 0;
			if (disk.timestamp == 0) disk.timestamp = kVirtualDefaultTimestamp;
			std::memcpy(result.image.virtual_toc.data() + byte_off, &disk, sizeof(TocDiskEntry));

			result.image.spans.push_back(VirtualSpan{
				next_offset,
				req.payload_size,
				req.payload_id,
				req.virtual_path,
				true,
			});
			++result.image.replaced_count;
			next_offset = align_up(next_offset + req.payload_size, kVirtualEntryAlign);
			continue;
		}

		if (req.mode == OverlayMode::ReplaceExisting)
		{
			result.image.skipped_missing_replacements.push_back(req.virtual_path);
			continue;
		}

		// AddNew: ensure every ancestor directory exists in the TOC before appending the file.
		const std::size_t last_slash = req.virtual_path.rfind('/');
		const std::string_view dir_part(req.virtual_path.data(), last_slash + 1); // includes trailing '/'
		const std::string_view file_name(req.virtual_path.data() + last_slash + 1,
			req.virtual_path.size() - last_slash - 1);

		std::int32_t parent_dir_id = 0;
		if (dir_part.size() > 1)
		{
			std::string accum_lower = "/";
			std::size_t pos = 1;
			while (pos < dir_part.size())
			{
				const std::size_t next = dir_part.find('/', pos);
				if (next == std::string::npos) break;
				const std::string_view seg(dir_part.data() + pos, next - pos);
				accum_lower.append(ascii_lower_copy(seg));
				accum_lower.push_back('/');

				const auto dir_it = dir_lookup.find(accum_lower);
				if (dir_it != dir_lookup.end())
				{
					parent_dir_id = dir_it->second;
				}
				else
				{
					TocDiskEntry dir_entry{};
					dir_entry.cache_offset = -1;
					dir_entry.timestamp = 0;
					dir_entry.comp_len = 0;
					dir_entry.raw_len = 0;
					dir_entry.reserved = 0;
					dir_entry.parent_dir = parent_dir_id;
					std::memcpy(dir_entry.name, seg.data(), seg.size());
					dir_entry.name[seg.size()] = '\0';
					append_toc_entry(dir_entry);

					const std::int32_t new_id = static_cast<std::int32_t>(dir_paths_lower.size());
					dir_paths_lower.push_back(accum_lower);
					dir_lookup.emplace(accum_lower, new_id);
					parent_dir_id = new_id;
					++result.image.added_dir_count;
				}
				pos = next + 1;
			}
		}

		TocDiskEntry file_entry{};
		file_entry.cache_offset = static_cast<std::int64_t>(next_offset);
		file_entry.timestamp = kVirtualDefaultTimestamp;
		file_entry.comp_len = static_cast<std::int32_t>(req.payload_size);
		file_entry.raw_len = static_cast<std::int32_t>(req.payload_size);
		file_entry.reserved = 0;
		file_entry.parent_dir = parent_dir_id;
		std::memcpy(file_entry.name, file_name.data(), file_name.size());
		file_entry.name[file_name.size()] = '\0';
		append_toc_entry(file_entry);

		const std::size_t appended_idx =
			(result.image.virtual_toc.size() - sizeof(TocHeader)) / sizeof(TocDiskEntry) - 1;
		live_file_lookup[item.lower_path] = appended_idx;

		result.image.spans.push_back(VirtualSpan{
			next_offset,
			req.payload_size,
			req.payload_id,
			req.virtual_path,
			false,
		});
		++result.image.added_count;
		next_offset = align_up(next_offset + req.payload_size, kVirtualEntryAlign);
	}

	result.image.virtual_cache_size = result.image.spans.empty()
		? stock_cache_size
		: next_offset;
	result.ok = true;
	return result;
}

// Pure virtual cache region reader for offsets >= stock_cache_size.
// Copies bytes from matching VirtualSpans into dst, zero-fills alignment gaps,
// and returns the exact number of bytes read (clamped at virtual_cache_size).
template <typename FetchPayloadBytesFn>
inline std::size_t read_virtual_cache_region(
	std::span<const VirtualSpan> spans,
	std::uint64_t virtual_cache_size,
	std::uint64_t offset,
	std::uint8_t* dst,
	std::size_t requested_len,
	FetchPayloadBytesFn&& fetch_payload)
{
	if (dst == nullptr || requested_len == 0 || offset >= virtual_cache_size) return 0;
	const std::uint64_t available = virtual_cache_size - offset;
	const std::size_t to_read = static_cast<std::size_t>(
		(std::min)(static_cast<std::uint64_t>(requested_len), available));
	std::memset(dst, 0, to_read);

	const std::uint64_t req_end = offset + to_read;
	// Binary search for the first span whose end > offset.
	auto it = std::lower_bound(spans.begin(), spans.end(), offset,
		[](const VirtualSpan& span, std::uint64_t target)
		{
			return (span.virtual_offset + span.payload_size) <= target;
		});

	for (; it != spans.end() && it->virtual_offset < req_end; ++it)
	{
		const std::uint64_t span_begin = it->virtual_offset;
		const std::uint64_t span_end = span_begin + it->payload_size;
		const std::uint64_t overlap_begin = (std::max)(offset, span_begin);
		const std::uint64_t overlap_end = (std::min)(req_end, span_end);
		if (overlap_end <= overlap_begin) continue;

		const std::span<const std::uint8_t> payload = fetch_payload(it->payload_id);
		const std::size_t src_off = static_cast<std::size_t>(overlap_begin - span_begin);
		const std::size_t dst_off = static_cast<std::size_t>(overlap_begin - offset);
		const std::size_t copy_len = static_cast<std::size_t>(overlap_end - overlap_begin);
		if (src_off < payload.size())
		{
			const std::size_t bounded = (std::min)(copy_len, payload.size() - src_off);
			std::memcpy(dst + dst_off, payload.data() + src_off, bounded);
		}
	}
	return to_read;
}

// Pure path helper for OpenWF/PlutoScripts/ <-> OpenWF/Scripts/ compatibility.
inline bool swap_pluto_scripts_prefix(std::string_view input, std::string& alternate_out)
{
	alternate_out.clear();
	constexpr std::string_view kLegacy = "OpenWF/Scripts/";
	constexpr std::string_view kPluto = "OpenWF/PlutoScripts/";

	std::string norm(input);
	for (char& ch : norm)
	{
		if (ch == '\\') ch = '/';
	}
	if (norm.size() > kLegacy.size()
		&& ascii_iequals(std::string_view(norm.data(), kLegacy.size()), kLegacy))
	{
		alternate_out.assign(kPluto);
		alternate_out.append(norm.data() + kLegacy.size(), norm.size() - kLegacy.size());
		return true;
	}
	if (norm.size() > kPluto.size()
		&& ascii_iequals(std::string_view(norm.data(), kPluto.size()), kPluto))
	{
		alternate_out.assign(kLegacy);
		alternate_out.append(norm.data() + kPluto.size(), norm.size() - kPluto.size());
		return true;
	}
	return false;
}

inline std::string strip_pluto_scripts_prefix(std::string_view input)
{
	constexpr std::string_view kLegacy = "OpenWF/Scripts/";
	constexpr std::string_view kPluto = "OpenWF/PlutoScripts/";

	std::string norm(input);
	for (char& ch : norm)
	{
		if (ch == '\\') ch = '/';
	}
	if (norm.size() > kPluto.size()
		&& ascii_iequals(std::string_view(norm.data(), kPluto.size()), kPluto))
	{
		return norm.substr(kPluto.size());
	}
	if (norm.size() > kLegacy.size()
		&& ascii_iequals(std::string_view(norm.data(), kLegacy.size()), kLegacy))
	{
		return norm.substr(kLegacy.size());
	}
	return norm;
}
}
