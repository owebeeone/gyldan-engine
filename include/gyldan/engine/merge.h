// A merge is planned from two already captured views. No authority, mutation,
// UUID generation, journal delivery or publication occurs in this module.
#pragma once
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/core/map_order.h>
#include <gyldan/core/migration.h>
#include <gyldan/engine/schema.h>

namespace gyldan::engine {
struct MergeCreation {
    core::Uuid instance;
    core::Uuid concept_id;
};

struct MergeWrite {
    core::PropertyRef slot;
    std::optional<core::Value> value;
    std::optional<core::MapPlacement> transfer = std::nullopt;
    std::optional<core::KeyedPlacement> placement = std::nullopt;
    std::optional<core::MigrationSlotPatch::PlacementIntent> intent = std::nullopt;
};

struct MergePlan {
    std::vector<MergeCreation> creates;
    std::vector<MergeWrite> writes;

    bool empty() const noexcept {
        return creates.empty() && writes.empty();
    }
};

namespace merge {
// Both captured readers supply schema's concept_of/try_get/keys protocol and
// endpoint metadata: unit_uuid(), parent_uuid(), database_identity(), fixed(),
// closed(), transaction_open(). Their database identities compare runtime
// owners, not merely the logical UUID of potentially independent databases.
// Child additionally supplies own_creations() in creation order,
// own_slots(id) including tombstones, and for_each_own_slot(visitor).
// Parent supplies visible_concepts() in its concept listing order.
// The assembly captures each view once and owns writer exclusion separately.
namespace detail {
inline bool same_slot(const core::PropertyRef &a, const core::PropertyRef &b) {
    return a.instance == b.instance && a.property == b.property && a.key == b.key;
}

inline bool slot_less(const core::PropertyRef &a, const core::PropertyRef &b) {
    if (a.instance != b.instance) {
        return a.instance < b.instance;
    }
    if (a.property != b.property) {
        return std::lexicographical_compare(
            a.property.begin(), a.property.end(), b.property.begin(), b.property.end(),
            [](char x, char y) {
                return static_cast<unsigned char>(x) < static_cast<unsigned char>(y);
            });
    }
    return a.key < b.key;
}

template <class Reader> bool contains(const Reader &view, core::Uuid instance) {
    try {
        (void)view.concept_of(instance);
        return true;
    } catch (const core::KeyError &error) {
        if (error.reason() == core::KeyFault::unknown_instance) {
            return false;
        }
        throw;
    }
}

template <class Child, class Parent> void endpoints(const Child &child, const Parent &parent) {
    if (!child.parent_uuid()) {
        throw core::StateError(core::StateFault::read_only);
    }
    if (child.fixed() || parent.fixed()) {
        throw core::StateError(core::StateFault::fixed_handle);
    }
    if (child.closed() || parent.closed()) {
        throw core::StateError(core::StateFault::closed_handle);
    }
    if (child.transaction_open() || parent.transaction_open()) {
        throw core::StateError(core::StateFault::transaction_open);
    }
    if (child.unit_uuid() == parent.unit_uuid() || *child.parent_uuid() != parent.unit_uuid() ||
        child.database_identity() != parent.database_identity()) {
        throw core::ValueError(core::ValueFault::invalid_version);
    }
}
} // namespace detail

// A private prospective delta view: reads fall back to the captured parent.
// It owns no mutable model snapshot and remains valid only while plan/parent
// live and are unchanged. It is also useful to the caller's pending builder.
template <class Parent> class ProspectiveReader {
  public:
    ProspectiveReader(const Parent &parent, const MergePlan &plan) : parent_(parent), plan_(plan) {
        for (const auto &item : plan.creates) {
            types_.try_emplace(item.instance, item.concept_id);
        }
    }

    void use_definitions(schema::detail::WriteDefinitions &cache) {
        definitions_ = &cache;
    }

    schema::detail::WriteDefinitions *write_definitions() const {
        return definitions_;
    }

    core::Uuid concept_of(core::Uuid instance) const {
        if (const auto it = types_.find(instance); it != types_.end()) {
            return it->second;
        }
        return types_.emplace(instance, parent_.concept_of(instance)).first->second;
    }

    std::optional<core::Value> try_get(core::Uuid instance, std::string_view property,
                                       const core::Key &key) const {
        (void)concept_of(instance);
        const auto found = std::ranges::find_if(plan_.writes, [&](const auto &item) {
            return item.slot.instance == instance && item.slot.property == property &&
                   item.slot.key == key;
        });
        if (found != plan_.writes.end()) {
            return found->value;
        }
        if (!detail::contains(parent_, instance)) {
            return std::nullopt;
        }
        return parent_.try_get(instance, property, key);
    }

    std::vector<core::Key> keys(core::Uuid instance, std::string_view property) const {
        (void)concept_of(instance);
        auto result = detail::contains(parent_, instance) ? parent_.keys(instance, property)
                                                          : std::vector<core::Key>{};
        for (const auto &write : plan_.writes) {
            if (write.slot.instance != instance || write.slot.property != property) {
                continue;
            }
            const auto found = std::ranges::find(result, write.slot.key);
            if (write.value) {
                if (found == result.end()) {
                    result.push_back(write.slot.key);
                }
            } else if (found != result.end()) {
                result.erase(found);
            }
        }
        std::ranges::sort(result);
        return result;
    }

  private:
    const Parent &parent_;
    const MergePlan &plan_;
    mutable std::map<core::Uuid, core::Uuid> types_;
    schema::detail::WriteDefinitions *definitions_ = nullptr;
};

namespace detail {
enum class Validation { merge, ordinary_replay };

// A replay receiver supplies the cache only for ordinary transactions. The
// previous capture must match in full, including every inherited coordinate.
struct ReplaySchema {
    schema::detail::WriteDefinitions definitions;
    bool verified = false;
};

template <class Parent>
void validate_plan(const MergePlan &plan, const Parent &parent, Validation purpose,
                   ReplaySchema *replay = nullptr) {
    const auto less = [](const auto *a, const auto *b) { return slot_less(*a, *b); };
    std::set<const core::PropertyRef *, decltype(less)> slots;
    for (const auto &write : plan.writes) {
        if (!slots.insert(&write.slot).second) {
            throw base::Damaged(base::Damage::not_canonical, "duplicate merge slot");
        }
    }
    ProspectiveReader candidate(parent, plan);
    const auto metadata = [](core::Uuid kind) {
        return kind == core::builtins::concept_id || kind == core::builtins::property_id;
    };
    const bool stable = replay &&
        std::ranges::none_of(plan.creates, [&](const auto &item) { return metadata(item.concept_id); }) &&
        std::ranges::none_of(plan.writes, [&](const auto &item) {
            return metadata(candidate.concept_of(item.slot.instance));
        });
    const bool reuse = stable && replay->verified;
    if (replay) {
        replay->verified = false;
        if (!reuse) {
            replay->definitions.clear();
        }
    }
    if (stable) {
        candidate.use_definitions(replay->definitions);
    }
    auto concepts = reuse ? std::vector<core::Uuid>{} : parent.visible_concepts();
    // Distinguish damaged reached destination schema from an incompatible
    // combination introduced by this selection. This visits schema metadata,
    // never the old ordinary instances/values that migrations would inspect.
    std::vector<std::string> existing_names;
    for (const auto concept_id : concepts) {
        (void)schema::all_property_definitions(parent, concept_id);
        const auto name = parent.try_get(concept_id, "name", core::Key::none());
        if (!name) {
            throw base::Damaged(base::Damage::missing, "destination concept name");
        }
        if (!name->is_string() || name->as_string().empty()) {
            throw base::Damaged(base::Damage::invalid_value, "destination concept name");
        }
        if (purpose == Validation::merge) {
            if (std::ranges::find(existing_names, name->as_string()) != existing_names.end()) {
                throw base::Damaged(base::Damage::inconsistent, "destination concept names");
            }
            existing_names.push_back(name->as_string());
        }
    }
    std::set<core::Uuid> introduced;
    auto naming = purpose == Validation::merge ? schema::ConceptNames::unique
                                               : schema::ConceptNames::inherited_duplicates;
    for (const auto &creation : plan.creates) {
        if (detail::contains(parent, creation.instance) ||
            !introduced.insert(creation.instance).second) {
            throw base::Damaged(base::Damage::inconsistent, "duplicate merge creation");
        }
        if (creation.concept_id == core::builtins::concept_id) {
            concepts.push_back(creation.instance);
            naming = schema::ConceptNames::unique;
        }
    }
    try {
        for (const auto &creation : plan.creates) {
            // The concept can be created later in physical creation order;
            // validation always uses the complete prospective logical state.
            (void)schema::concept_is_a(candidate, creation.concept_id, creation.concept_id);
        }
        // A live overlay may inherit a collision from a later ancestor commit.
        // Ordinary transactions can keep that state until a schema edit checks
        // the names in the prospective view, including when repairing a name.
        if (naming == schema::ConceptNames::inherited_duplicates &&
            std::ranges::any_of(plan.writes, [&](const auto &write) {
                return schema::changes_concept_schema(candidate, write.slot.instance,
                                                      write.slot.property) ||
                       schema::changes_write_validation(candidate, write.slot);
            })) {
            naming = schema::ConceptNames::unique;
        }
        if (!reuse) {
            schema::validate_schema(candidate, concepts, naming);
        }
        for (const auto &write : plan.writes) {
            core::require_property_name(write.slot.property);
            if (write.value) {
                schema::validate_slot(candidate, write.slot.instance, write.slot.property,
                                      write.slot.key, *write.value);
            } else {
                schema::validate_removal(candidate, write.slot);
            }
        }
        if (replay) {
            replay->verified = stable;
        }
    } catch (const base::Damaged &) {
        // Destination metadata was already verified. A logical mismatch in
        // the prospective combination is a refused merge, not damaged bytes.
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
}
} // namespace detail

template <class Parent> void validate(const MergePlan &plan, const Parent &parent) {
    detail::validate_plan(plan, parent, detail::Validation::merge);
}

template <class Parent>
void validate_replayed_transaction(const MergePlan &plan, const Parent &parent,
                                   detail::ReplaySchema *cache = nullptr) {
    detail::validate_plan(plan, parent, detail::Validation::ordinary_replay, cache);
}

namespace detail {
template <class Child, class Parent> class Planner {
  public:
    Planner(const Child &child, const Parent &parent, bool inspect_equal = false)
        : child_(child), parent_(parent), inspect_equal_(inspect_equal) {
        endpoints(child, parent);
    }

    void select(core::PropertyRef slot, bool inspect_absence = false) {
        core::require_property_name(slot.property);
        (void)child_.concept_of(
            slot.instance); // Named unknown owner is a KeyError even if its slot is absent.
        if (inspect_absence) {
            logical_slots_.push_back(slot);
        }
        if (std::ranges::none_of(slots_,
                                 [&](const auto &previous) { return same_slot(previous, slot); })) {
            slots_.push_back(std::move(slot));
        }
    }

    void require_instance(core::Uuid instance) {
        const auto concept_id = child_.concept_of(instance);
        if (contains(parent_, instance)) {
            if (parent_.concept_of(instance) != concept_id) {
                throw base::Damaged(base::Damage::inconsistent, "merge instance concept");
            }
            return;
        }
        if (std::ranges::none_of(plan_.creates,
                                 [&](const auto &item) { return item.instance == instance; })) {
            plan_.creates.push_back({instance, concept_id});
        }
    }

    MergePlan finish() {
        std::size_t expanded_creations = 0;
        std::size_t evaluated_slots = 0;
        // Each newly required identity/slot is visited once. References may be
        // cyclic; they never cause recursive expansion or duplicate creation.
        while (expanded_creations != plan_.creates.size() || evaluated_slots != slots_.size()) {
            while (expanded_creations != plan_.creates.size()) {
                const auto creation = plan_.creates[expanded_creations++];
                require_instance(creation.concept_id);
                for (auto slot : child_.own_slots(creation.instance)) {
                    if (slot.instance != creation.instance) {
                        throw base::Damaged(base::Damage::inconsistent,
                                            "merge owner slot directory");
                    }
                    select(std::move(slot));
                }
            }
            while (evaluated_slots != slots_.size()) {
                const auto slot = slots_[evaluated_slots++];
                auto value = child_.try_get(slot.instance, slot.property, slot.key);
                const bool receiving_record = contains(parent_, slot.instance);
                const auto previous = receiving_record
                                          ? parent_.try_get(slot.instance, slot.property, slot.key)
                                          : std::nullopt;
                std::optional<core::MapPlacement> transfer;
                bool order_changed = false;
                if constexpr (requires { child_.map_placement(slot); parent_.map_placement(slot); }) {
                    if (value && !slot.key.is_none()) {
                        transfer = child_.map_placement(slot);
                        order_changed = transfer && previous && receiving_record &&
                                        transfer != parent_.map_placement(slot);
                    }
                }
                if (!inspect_equal_ && value == previous && !order_changed) {
                    continue;
                }
                if (!value && !receiving_record &&
                    std::ranges::none_of(logical_slots_, [&](const auto &input) {
                        return same_slot(input, slot);
                    })) {
                    continue;
                }
                require_instance(slot.instance);
                if (value && value->is_reference() && !value->is_null_reference()) {
                    try {
                        require_instance(*value->as_reference());
                    } catch (const core::KeyError &) {
                        throw core::ValueError(core::ValueFault::wrong_reference_target);
                    }
                }
                plan_.writes.push_back({slot, std::move(value), transfer});
            }
        }
        // A source identity absent from its own parent is necessarily one of
        // the child's own creations. Filter the recorded order instead of
        // inventing an ordering from dependency traversal or UUID spelling.
        std::vector<MergeCreation> ordered;
        for (const auto instance : child_.own_creations()) {
            const auto found = std::ranges::find_if(
                plan_.creates, [&](const auto &item) { return item.instance == instance; });
            if (found == plan_.creates.end()) {
                continue;
            }
            if (std::ranges::any_of(ordered,
                                    [&](const auto &item) { return item.instance == instance; })) {
                throw base::Damaged(base::Damage::inconsistent, "duplicate child creation order");
            }
            ordered.push_back(*found);
        }
        if (ordered.size() != plan_.creates.size()) {
            throw base::Damaged(base::Damage::missing, "required child creation order");
        }
        plan_.creates = std::move(ordered);
        std::ranges::sort(plan_.writes,
                          [](const auto &a, const auto &b) { return slot_less(a.slot, b.slot); });
        return std::move(plan_);
    }

  private:
    const Child &child_;
    const Parent &parent_;
    bool inspect_equal_;
    std::vector<core::PropertyRef> slots_;
    std::vector<core::PropertyRef> logical_slots_;
    MergePlan plan_;
};

template <class Child, class Parent>
MergePlan collect(const Child &child, const Parent &parent,
                  std::span<const core::PropertyRef> selection, bool all, bool inspect_equal,
                  const std::set<core::Uuid> &logical_owners = {}) {
    Planner planner(child, parent, inspect_equal);
    if (all) {
        for (const auto instance : child.own_creations()) {
            planner.require_instance(instance);
        }
        child.for_each_own_slot([&](const core::PropertyRef &slot) { planner.select(slot); });
    } else {
        for (const auto &slot : selection) {
            planner.select(slot, logical_owners.contains(slot.instance));
        }
    }
    return planner.finish();
}
} // namespace detail

template <class Child, class Parent>
MergePlan plan_selected(const Child &child, const Parent &parent,
                        std::span<const core::PropertyRef> selection) {
    auto result = detail::collect(child, parent, selection, false, false);
    validate(result, parent);
    return result;
}

template <class Child, class Parent> MergePlan plan_all(const Child &child, const Parent &parent) {
    auto result = detail::collect(child, parent, {}, true, false);
    validate(result, parent);
    return result;
}
} // namespace merge
} // namespace gyldan::engine
