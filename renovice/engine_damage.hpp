#pragma once
#include "config_core.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace renovice::engine_damage {
struct Source {
    std::uint64_t body = 0;
    std::uint64_t caster_snapshot = 0;
    std::int32_t prototype = -1;
    std::uint32_t instruction = 0;
    void* vm = nullptr;
    std::string path, name, method;
};
// Lightweight native hit record for opt-in Lua runtime consumers (`_T.RENOVICE.damage`).
// Distinct from Diagnostics=true logging: zero JSON formatting or file output.
struct HitEvent {
    std::uint64_t tick_ms = 0;
    std::uintptr_t target = 0;
    double raw = 0.0;
    double hit_damage = 0.0;
    double health_loss = 0.0;
    double shield_loss = 0.0;
    double overguard_loss = 0.0;
    double pool_loss = 0.0;
    std::int32_t main_type = -1;
    std::int32_t source_proc_type = -1; // 33 = PT_INVALID (direct hit) in U45; other = proc DoT ID
    bool killed = false;
    bool pool_complete = false;
    bool has_raw = false;
    std::string target_type;
    std::string source_type;
    std::string source_object_type;
    std::string source_script;
};
// An ingress is context only; stock still owns area selection and damage.
class SourceScope {
    Source previous;
    bool previous_active = false;
public:
    explicit SourceScope(const Source* source) noexcept;
    ~SourceScope() noexcept;
};
// Longjmp-safe source ownership for a stock native call. The active record is
// copied into process-owned thread-local storage; no pointer to a detour stack
// frame is retained. Callers that publish explicitly must clear it on normal
// return and at the exact idle recovery boundary.
bool publish_source(const Source* source) noexcept;
void clear_source() noexcept;
// Call only at the existing accepted startup/F9 transaction boundary.
// Installed trampolines stay owned for the process lifetime: F9 publishes
// configuration and resets budgets, never retires an active damage trampoline.
bool reconcile(const config::Flags& flags);
void reset_budget() noexcept;
// Generic opt-in native hit stream (`_T.RENOVICE.damage`). Process-owned hooks
// install lazily on first activation and fail closed on unregistered builds.
bool set_stream_capture(bool active);
bool is_stream_capture_active() noexcept;
void clear_stream() noexcept;
std::uint64_t stream_epoch_ms() noexcept;
std::vector<HitEvent> drain_stream(std::size_t max_events = 256);
using TypeResolver = std::string(*)(std::uintptr_t);
void set_type_resolver(TypeResolver resolver) noexcept;
void set_executable_digest(std::string_view digest) noexcept;
}
