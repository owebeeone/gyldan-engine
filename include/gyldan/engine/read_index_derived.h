// Derived schema facts of the read index (ENG-48, READ_INDEX_DESIGN.md).
//
// A fact here depends only on concept and property-definition instances, so
// it is the same for every view whose layers are in the same schema state.
// A commit that changes only data leaves the state, and every fact, as it was.
#pragma once
#include <compare>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <gyldan/base/number.h>
#include <gyldan/core/definition.h>
#include <gyldan/core/identities.h>
#include <gyldan/core/numbers.h>

namespace gyldan::engine::read_index {
// How many kept values or touch marks one layer index holds, or how many
// derived sets one database's index holds, before it sheds them. The index is
// bounded by counts of entries: what an entry weighs depends on the values
// read.
class EntryLimit : public base::TypedNumber<EntryLimit, std::uint64_t> {
  public:
    static constexpr EntryLimit standard_values() noexcept {
        return EntryLimit(1U << 20);
    }

    static constexpr EntryLimit standard_marks() noexcept {
        return EntryLimit(1U << 22);
    }

    static constexpr EntryLimit standard_derived_sets() noexcept {
        return EntryLimit(256);
    }

    constexpr bool below(std::uint64_t held) const noexcept {
        return raw() < held;
    }

  private:
    friend struct base::NumberAccess;

    explicit constexpr EntryLimit(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr EntryLimit from_representation(std::uint64_t value) noexcept {
        return EntryLimit(value);
    }
};

class DerivedSet {
    struct KeepAll {
        constexpr bool operator()(const auto &) const noexcept { return true; }
    };

  public:
    template <class Value> using ByConcept = std::unordered_map<core::Uuid, Value>;
    using PropertyKey = std::pair<core::Uuid, std::string>;
    using PropertyDefinitions =
        std::map<PropertyKey, std::shared_ptr<const core::PropertyDefinition>>;

    static constexpr ByConcept<std::vector<core::Uuid>> DerivedSet::*ancestry() noexcept {
        return &DerivedSet::ancestry_;
    }

    static constexpr ByConcept<std::vector<std::pair<std::string, core::Uuid>>> DerivedSet::*
    definition_refs() noexcept {
        return &DerivedSet::definition_refs_;
    }

    static constexpr ByConcept<std::shared_ptr<const std::vector<core::PropertyDefinition>>>
        DerivedSet::*definitions() noexcept {
        return &DerivedSet::definitions_;
    }

    static constexpr PropertyDefinitions DerivedSet::*property_definitions() noexcept {
        return &DerivedSet::property_definitions_;
    }

    static constexpr std::unordered_map<std::string, std::optional<core::Uuid>> DerivedSet::*
    concepts_by_name() noexcept {
        return &DerivedSet::concepts_by_name_;
    }

    enum class Source { kept, computed };

    // The kept fact for `key`, or the result of `compute`, which is then kept.
    // A computation that throws or is declined by `keep` retains nothing. Two
    // readers may compute one fact at once and keep the first result.
    template <class Map, class Key, class Compute, class Report, class Keep = KeepAll>
    auto fact(Map DerivedSet::*table, const Key &key, Compute &&compute, Report &&report,
              Keep keep = {}) {
        {
            const std::lock_guard lock(mutex_);
            const auto found = (this->*table).find(key);
            if (found != (this->*table).end()) {
                report(Source::kept);
                return found->second;
            }
        }
        auto value = compute();
        report(Source::computed);
        if (!keep(value)) {
            return value;
        }
        const std::lock_guard lock(mutex_);
        return (this->*table).try_emplace(key, std::move(value)).first->second;
    }

  private:
    std::mutex mutex_;
    ByConcept<std::vector<core::Uuid>> ancestry_;
    ByConcept<std::vector<std::pair<std::string, core::Uuid>>> definition_refs_;
    ByConcept<std::shared_ptr<const std::vector<core::PropertyDefinition>>> definitions_;
    PropertyDefinitions property_definitions_;
    std::unordered_map<std::string, std::optional<core::Uuid>> concepts_by_name_;
};

// One layer's part of a schema state. `generation` is the layer index's
// restart generation as a comparable token, and `epoch` the layer's latest
// schema-touching change at or below the view's change.
template <class Generation> struct LayerSchemaState {
    core::Uuid handle;
    Generation generation;
    core::ChangeNumber epoch;
    std::string capture{};

    friend auto operator<=>(const LayerSchemaState &, const LayerSchemaState &) = default;
};

template <class Generation> class DerivedStore {
  public:
    using State = std::vector<LayerSchemaState<Generation>>;

    std::shared_ptr<DerivedSet> select(const State &state) {
        const std::lock_guard lock(mutex_);
        if (const auto found = sets_.find(state); found != sets_.end()) {
            return found->second;
        }
        if (limit_.below(sets_.size() + 1)) {
            // Over the bound: forget every set. A view that selected one keeps
            // it alive; states still in use are selected again on demand.
            sets_.clear();
        }
        return sets_.emplace(state, std::make_shared<DerivedSet>()).first->second;
    }

    void limit(EntryLimit sets) {
        const std::lock_guard lock(mutex_);
        limit_ = sets;
    }

    std::size_t size() const {
        const std::lock_guard lock(mutex_);
        return sets_.size();
    }

    void clear() {
        const std::lock_guard lock(mutex_);
        sets_.clear();
    }

  private:
    mutable std::mutex mutex_;
    std::map<State, std::shared_ptr<DerivedSet>> sets_;
    EntryLimit limit_ = EntryLimit::standard_derived_sets();
};

// The derived set a reader selected, if it has one. Readers without a read
// index, and views that selected none, compute every fact directly.
template <class Reader> DerivedSet *derived_of(const Reader &view) {
    if constexpr (requires { view.derived_set(); }) {
        return view.derived_set();
    } else {
        return nullptr;
    }
}

template <class Reader> void report_derived(const Reader &view, DerivedSet::Source source) {
    if constexpr (requires { view.report_derived(source); }) {
        view.report_derived(source);
    }
}

// The fact for `key` in the reader's derived set, or computed directly when
// `set` is null.
template <class Reader, class Map, class Key, class Compute>
auto derived_fact(const Reader &view, DerivedSet *set, Map DerivedSet::*table, const Key &key,
                  Compute &&compute) {
    if (!set) {
        return compute();
    }
    return set->fact(table, key, compute,
                     [&](DerivedSet::Source source) { report_derived(view, source); });
}
} // namespace gyldan::engine::read_index
