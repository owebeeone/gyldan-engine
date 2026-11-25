// PROBE ONLY. Included by model_view.h after model_detail.
// A process-private, on-demand read index per layer (per handle). An entry is
// the stored state of one slot, instance row or key listing in one layer, kept
// per segment between the changes that touched it. New changes append touch
// marks; nothing is invalidated, and an older version inside the absorbed range
// selects its own segment.
namespace probe {
struct Counters {
    std::atomic<std::uint64_t> slot_hits{0}, slot_fetches{0}, instance_hits{0},
        instance_fetches{0}, keys_hits{0}, keys_fetches{0}, bypassed{0}, absorbed{0}, touches{0},
        resets{0}, concept_scans{0}, unindexed_views{0};
};

inline Counters &counters() {
    static Counters value;
    return value;
}

inline std::atomic<int> &enabled() {
    static std::atomic<int> value{0};
    return value;
}

struct CachedSlot {
    bool found = false;
    bool tombstone = false;
    std::optional<core::Value> value;
};

struct CachedKeyRow {
    core::PropertyRef slot;
    bool tombstone = false;
};

template <class Value> struct Versioned {
    std::vector<std::uint64_t> touches; // ascending changes that rewrote this entry
    std::map<std::uint64_t, Value> values; // by segment start; 0 is the segment before any touch

    std::uint64_t segment(std::uint64_t change) const {
        const auto after = std::upper_bound(touches.begin(), touches.end(), change);
        return after == touches.begin() ? 0 : *(after - 1);
    }

    void touch(std::uint64_t change) {
        if (touches.empty() || touches.back() < change) {
            touches.push_back(change);
        }
    }
};

inline std::string text(const base::Bytes &bytes) {
    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

// (handle, change) -> that change's created instances and touched slots; false when unknown.
using Creations = std::vector<std::pair<core::Uuid, core::Uuid>>; // instance, concept
using History = std::function<bool(const core::Uuid &, std::uint64_t, Creations &,
                                   std::vector<core::PropertyRef> &)>;

struct LayerIndex {
    std::mutex mutex;
    bool started = false;
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    std::unordered_map<std::string, Versioned<CachedSlot>> slots;
    std::unordered_map<std::string, Versioned<std::optional<core::Uuid>>> instances;
    std::unordered_map<std::string, Versioned<std::vector<CachedKeyRow>>> keys;
    std::unordered_map<std::string, Versioned<std::vector<core::Uuid>>> concepts;
    // Absorbed changes not yet classified as schema or data, with their instances.
    std::vector<std::pair<std::uint64_t, std::vector<core::Uuid>>> unclassified;
    std::vector<std::uint64_t> schema_changes; // ascending
    std::uint64_t generation = 0;

    // True when `change` lies inside the absorbed range after absorbing forward.
    bool reach(const History &history, const core::Uuid &handle, std::uint64_t change) {
        if (!started) {
            started = true;
            low = high = change;
            return true;
        }
        if (change < low) {
            return false;
        }
        while (high < change) {
            Creations creations;
            std::vector<core::PropertyRef> touched;
            if (!history || !history(handle, high + 1, creations, touched)) {
                ++counters().resets;
                slots.clear();
                instances.clear();
                keys.clear();
                concepts.clear();
                unclassified.clear();
                schema_changes.clear();
                ++generation;
                low = high = change;
                return true;
            }
            ++high;
            ++counters().absorbed;
            std::vector<core::Uuid> changed;
            for (const auto &slot : touched) {
                changed.push_back(slot.instance);
            }
            for (const auto &created : creations) {
                changed.push_back(created.first);
                concepts[text(model_detail::pending_instance_key(created.second))].touch(high);
            }
            unclassified.emplace_back(high, std::move(changed));
            for (const auto &slot : touched) {
                ++counters().touches;
                slots[text(model_detail::pending_slot_key(slot))].touch(high);
                keys[text(model_detail::pending_slot_prefix(slot.instance, slot.property))].touch(
                    high);
                instances[text(model_detail::pending_instance_key(slot.instance))].touch(high);
            }
            for (const auto &created : creations) {
                ++counters().touches;
                instances[text(model_detail::pending_instance_key(created.first))].touch(high);
            }
        }
        return true;
    }
};

struct ReadIndex {
    std::mutex mutex;
    std::map<core::Uuid, std::shared_ptr<LayerIndex>> layers;
    std::unordered_map<std::string, std::shared_ptr<Derived>> derived;
    History history;

    std::shared_ptr<Derived> state(const std::string &key) {
        const std::lock_guard lock(mutex);
        auto &slot = derived[key];
        if (!slot) {
            ++derived_counters().states;
            slot = std::make_shared<Derived>();
        }
        return slot;
    }

    std::shared_ptr<LayerIndex> layer(const core::Uuid &handle) {
        const std::lock_guard lock(mutex);
        auto &slot = layers[handle];
        if (!slot) {
            slot = std::make_shared<LayerIndex>();
        }
        return slot;
    }

    std::size_t entries() {
        const std::lock_guard lock(mutex);
        std::size_t total = 0;
        for (const auto &layer : layers) {
            const std::lock_guard held(layer.second->mutex);
            for (const auto &entry : layer.second->slots) {
                total += entry.second.values.size();
            }
            for (const auto &entry : layer.second->instances) {
                total += entry.second.values.size();
            }
            for (const auto &entry : layer.second->keys) {
                total += entry.second.values.size();
            }
        }
        return total;
    }
};

// One index per open database, found by the identity every view carries.
inline std::shared_ptr<ReadIndex> registry(const core::DatabaseIdentity &database) {
    static std::mutex mutex;
    static std::vector<std::pair<core::DatabaseIdentity, std::shared_ptr<ReadIndex>>> known;
    thread_local std::optional<std::pair<core::DatabaseIdentity, std::shared_ptr<ReadIndex>>> last;
    if (last && last->first == database) {
        return last->second;
    }
    const std::lock_guard lock(mutex);
    for (const auto &entry : known) {
        if (entry.first == database) {
            last = entry;
            return entry.second;
        }
    }
    known.emplace_back(database, std::make_shared<ReadIndex>());
    last = known.back();
    return known.back().second;
}

// The entry for `key` at `change`, fetched on first use; nullopt when the
// change is outside the absorbed range and the caller must read storage.
template <class Value, class Fetch>
std::optional<Value> lookup(ReadIndex &index, const core::Uuid &handle, core::ChangeNumber at,
                            std::unordered_map<std::string, Versioned<Value>> LayerIndex::*table,
                            const base::Bytes &key, std::atomic<std::uint64_t> &hits,
                            std::atomic<std::uint64_t> &fetches, Fetch &&fetch) {
    const auto change = core::ChangeNumberCodec::to_external(at);
    const auto layer = index.layer(handle);
    const std::lock_guard lock(layer->mutex);
    if (!layer->reach(index.history, handle, change)) {
        ++counters().bypassed;
        return std::nullopt;
    }
    auto &entry = ((*layer).*table)[text(key)];
    const auto segment = entry.segment(change);
    const auto found = entry.values.find(segment);
    if (found != entry.values.end()) {
        ++hits;
        return found->second;
    }
    ++fetches;
    return entry.values.emplace(segment, fetch()).first->second;
}
} // namespace probe
