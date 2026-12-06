#pragma once

#include <cstddef>
#include <cstdint>

namespace renovice::export_hook {

inline constexpr std::size_t max_export_name_length = 128;
inline constexpr std::size_t max_export_hooks_per_addon = 32;
inline constexpr std::size_t max_export_wrappers_per_call = 16;

inline constexpr const char* runtime_registry_key =
    "RENOVICE.export-hook.runtime.v1";

inline bool is_valid_export_name(const char* name, std::size_t len) noexcept
{
    if (name == nullptr || len == 0 || len > max_export_name_length)
    {
        return false;
    }
    const auto first = static_cast<unsigned char>(name[0]);
    const bool first_ok =
        (first >= 'A' && first <= 'Z')
        || (first >= 'a' && first <= 'z')
        || first == '_';
    if (!first_ok)
    {
        return false;
    }
    for (std::size_t i = 1; i != len; ++i)
    {
        const auto c = static_cast<unsigned char>(name[i]);
        const bool ok =
            (c >= 'A' && c <= 'Z')
            || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9')
            || c == '_';
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

inline bool export_hook_table_shape_valid(
    bool exports_present,
    bool exports_is_table,
    std::size_t entry_count,
    bool all_entries_valid) noexcept
{
    if (!exports_present)
    {
        return true;
    }
    return exports_is_table
        && entry_count <= max_export_hooks_per_addon
        && all_entries_valid;
}

inline std::size_t clamp_wrapper_count(std::size_t count) noexcept
{
    return count > max_export_wrappers_per_call
        ? max_export_wrappers_per_call
        : count;
}

} // namespace renovice::export_hook
