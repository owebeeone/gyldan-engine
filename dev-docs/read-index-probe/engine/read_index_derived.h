// PROBE ONLY. Derived schema facts for one schema state, shared by every view
// whose layers are in that state. Included by schema.h.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gyldan::engine::probe {
struct Derived {
    std::mutex mutex;
    std::unordered_map<core::Uuid, std::vector<core::Uuid>> ancestry;
    std::unordered_map<core::Uuid, std::vector<std::pair<std::string, core::Uuid>>> refs;
    std::unordered_map<core::Uuid, std::vector<core::PropertyDefinition>> definitions;
    std::unordered_map<std::string, std::optional<core::Uuid>> names;
};

struct DerivedCounters {
    std::atomic<std::uint64_t> hits{0}, misses{0}, states{0}, unavailable{0};
};

inline DerivedCounters &derived_counters() {
    static DerivedCounters value;
    return value;
}

template <class Reader> Derived *derived_of(const Reader &view) {
    if constexpr (requires { view.derived(); }) {
        return view.derived();
    } else {
        return nullptr;
    }
}

// The kept fact for `key`, or the result of `compute`, which is then kept.
template <class Map, class Key, class Compute>
auto derived_fact(Derived *kept, Map Derived::*table, const Key &key, Compute &&compute) {
    if (!kept) {
        return compute();
    }
    {
        const std::lock_guard lock(kept->mutex);
        const auto found = (kept->*table).find(key);
        if (found != (kept->*table).end()) {
            ++derived_counters().hits;
            return found->second;
        }
    }
    ++derived_counters().misses;
    auto value = compute();
    const std::lock_guard lock(kept->mutex);
    (kept->*table).emplace(key, value);
    return value;
}
} // namespace gyldan::engine::probe
