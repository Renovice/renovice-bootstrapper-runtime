#pragma once

#include <cstddef>

namespace renovice::content_overlay
{
enum class InitialiseResult
{
	Disabled,
	Enabled,
	Failed,
};

// Scans OpenWF/ContentReplacements/ and OpenWF/Content/ once at process startup.
// Installs Warframe.x64.exe KERNEL32 IAT hooks ONLY if at least one valid overlay
// asset exists; otherwise returns Disabled with zero hooks and zero runtime cost.
InitialiseResult initialise();

// Re-reads on-disk bytes for already-registered overlay spans whose size matches
// their startup TOC length and atomically publishes the refreshed snapshot.
// Never fails F9 Lua reload; newly added or resized entries log a restart notice.
void reload_live_entries();

std::size_t active_archive_count() noexcept;
std::size_t active_entry_count() noexcept;
}
