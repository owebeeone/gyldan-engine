// Schema is ordinary model data. Readers may include a transaction's pending
// overlay; these algorithms neither cache schema nor materialize default values.
#pragma once
#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/base/error.h>
#include <gyldan/core/builtins.h>
#include <gyldan/core/definition.h>

namespace gyldan::engine::schema {
using core::Key;
using core::Uuid;
using core::Value;
using core::PropertyDefinition;

// Reader: concept_of(Uuid) -> Uuid, try_get(Uuid, name, Key) -> optional<Value>,
// keys(Uuid, name) -> vector<Key>. Returned values are owned. The reader, rather
// than a hidden current transaction, determines the complete state being read.
namespace detail {
enum class Purpose { reading, candidate };

[[noreturn]] inline void malformed(base::Damage reason, std::string_view context) {
    throw base::Damaged(reason, context);
}

[[noreturn]] inline void conflict(Purpose purpose, core::ValueFault reason) {
    if (purpose == Purpose::candidate) {
        throw core::ValueError(reason);
    }
    malformed(base::Damage::inconsistent, "concept inheritance or property definitions");
}

template <class Reader> Uuid concept_identity(const Reader &view, Uuid id) {
    return view.concept_of(id);
}

template <class Reader> void require_concept(const Reader &view, Uuid id) {
    Uuid actual;
    try {
        actual = concept_identity(view, id);
    } catch (const core::KeyError &) {
        throw core::KeyError(core::KeyFault::unknown_concept);
    }
    if (actual != core::builtins::concept_id) {
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
}

template <class Reader> void require_reached_kind(const Reader &view, Uuid id, Uuid kind) {
    Uuid actual;
    try {
        actual = concept_identity(view, id);
    } catch (const core::KeyError &) {
        malformed(base::Damage::missing, "schema reference target");
    }
    if (actual != kind) {
        malformed(base::Damage::invalid_value, "schema reference target kind");
    }
}

template <class Reader>
std::vector<Key> ordered_keys(const Reader &view, Uuid id, std::string_view property) {
    auto result = view.keys(id, property);
    std::ranges::sort(result);
    if (std::adjacent_find(result.begin(), result.end()) != result.end()) {
        malformed(base::Damage::not_canonical, "duplicate schema key");
    }
    return result;
}

template <class Reader> std::vector<Uuid> parents(const Reader &view, Uuid id) {
    std::vector<Uuid> result;
    for (const auto &key : ordered_keys(view, id, "extends")) {
        const auto value = view.try_get(id, "extends", key);
        if (!value) {
            malformed(base::Damage::missing, "extends entry");
        }
        if (key.kind() != core::KeyKind::text || !value->is_reference() ||
            value->is_null_reference()) {
            malformed(base::Damage::invalid_value, "extends entry");
        }
        const auto target = *value->as_reference();
        if (key.as_text() != target.text()) {
            malformed(base::Damage::inconsistent, "extends key and target");
        }
        require_reached_kind(view, target, core::builtins::concept_id);
        result.push_back(target);
    }
    return result;
}

template <class Reader> std::vector<Uuid> ancestry(const Reader &view, Uuid id, Purpose purpose) {
    require_concept(view, id);

    struct Frame {
        Uuid id;
        std::vector<Uuid> parents;
        std::size_t next = 0;
    };

    std::vector<Uuid> result{id};
    std::vector<Frame> stack;
    stack.push_back({id, parents(view, id)});
    while (!stack.empty()) {
        auto &frame = stack.back();
        if (frame.next == frame.parents.size()) {
            stack.pop_back();
            continue;
        }
        const auto next = frame.parents[frame.next++];
        if (std::ranges::any_of(stack, [&](const Frame &active) { return active.id == next; })) {
            conflict(purpose, core::ValueFault::inheritance_cycle);
        }
        if (std::ranges::find(result, next) != result.end()) {
            continue;
        }
        result.push_back(next);
        stack.push_back({next, parents(view, next)});
    }
    return result;
}

template <class Reader>
std::vector<std::pair<std::string, Uuid>> own_refs(const Reader &view, Uuid id) {
    std::vector<std::pair<std::string, Uuid>> result;
    for (const auto &key : ordered_keys(view, id, "properties")) {
        const auto value = view.try_get(id, "properties", key);
        if (!value) {
            malformed(base::Damage::missing, "properties entry");
        }
        if (key.kind() != core::KeyKind::text || key.as_text().empty() || !value->is_reference() ||
            value->is_null_reference()) {
            malformed(base::Damage::invalid_value, "properties entry");
        }
        const auto target = *value->as_reference();
        require_reached_kind(view, target, core::builtins::property_id);
        result.emplace_back(key.as_text(), target);
    }
    return result;
}

template <class Reader>
core::PropertyType declared_type(const Reader &view, Uuid definition, bool for_write = false) {
    const auto value = view.try_get(definition, "property_type", Key::none());
    if (!value) {
        if (for_write) {
            throw core::ValueError(core::ValueFault::unknown_property_type);
        }
        malformed(base::Damage::missing, "property definition type");
    }
    if (!value->is_string()) {
        malformed(base::Damage::invalid_value, "property definition type");
    }
    try {
        return core::parse_type(value->as_string());
    } catch (const core::ValueError &) {
        malformed(base::Damage::invalid_value, "property definition type");
    }
}

template <class Reader>
PropertyDefinition definition(const Reader &view, Uuid id, std::string name,
                              bool for_write = false) {
    const auto type = declared_type(view, id, for_write);
    auto required = core::Required::optional;
    if (const auto value = view.try_get(id, "required", Key::none())) {
        if (!value->is_boolean()) {
            malformed(base::Damage::invalid_value, "property required flag");
        }
        required = value->as_boolean() ? core::Required::required : core::Required::optional;
    }
    const auto default_value = view.try_get(id, "default", Key::none());
    if (default_value && (type == core::PropertyType::unknown || default_value->type() != type)) {
        malformed(base::Damage::inconsistent, "property type and default");
    }
    std::optional<Uuid> target;
    if (const auto value = view.try_get(id, "target_concept", Key::none())) {
        if (!value->is_reference()) {
            malformed(base::Damage::invalid_value, "property target concept");
        }
        if (!value->is_null_reference()) {
            target = *value->as_reference();
            require_reached_kind(view, *target, core::builtins::concept_id);
        }
    }
    const auto text = [&](std::string_view property) -> std::optional<std::string> {
        const auto value = view.try_get(id, property, Key::none());
        if (!value) {
            return std::nullopt;
        }
        if (!value->is_string()) {
            malformed(base::Damage::invalid_value, "property metadata text");
        }
        return value->as_string();
    };
    return {id,
            std::move(name),
            type,
            required,
            default_value,
            target,
            text("python_name"),
            text("shape"),
            text("element_type"),
            text("value_type")};
}

template <class Reader>
std::vector<std::pair<std::string, Uuid>> definition_refs(const Reader &view, Uuid id,
                                                          Purpose purpose) {
    std::vector<std::pair<std::string, Uuid>> result;
    for (const auto ancestor : ancestry(view, id, purpose)) {
        for (auto [name, reference] : own_refs(view, ancestor)) {
            const auto previous =
                std::ranges::find_if(result, [&](const auto &item) { return item.first == name; });
            if (previous != result.end()) {
                if (previous->second != reference) {
                    conflict(purpose, core::ValueFault::conflicting_definition);
                }
                continue;
            }
            result.emplace_back(std::move(name), reference);
        }
    }
    return result;
}

template <class Reader>
std::vector<PropertyDefinition> definitions(const Reader &view, Uuid id, Purpose purpose,
                                            bool for_write = false) {
    std::vector<PropertyDefinition> result;
    for (auto [name, reference] : definition_refs(view, id, purpose)) {
        result.push_back(definition(view, reference, std::move(name), for_write));
    }
    return result;
}

template <class Reader> class WithSlot {
  public:
    WithSlot(const Reader &reader, Uuid id, std::string_view property, const Key &key,
             const Value &value)
        : reader_(reader), id_(id), property_(property), key_(key), value_(value) {}

    Uuid concept_of(Uuid id) const {
        return reader_.concept_of(id);
    }

    std::optional<Value> try_get(Uuid id, std::string_view property, const Key &key) const {
        if (id == id_ && property == property_ && key == key_) {
            return value_;
        }
        return reader_.try_get(id, property, key);
    }

    std::vector<Key> keys(Uuid id, std::string_view property) const {
        auto result = reader_.keys(id, property);
        if (id == id_ && property == property_ && std::ranges::find(result, key_) == result.end()) {
            result.push_back(key_);
        }
        return result;
    }

  private:
    const Reader &reader_;
    Uuid id_;
    std::string_view property_;
    Key key_;
    Value value_;
};
} // namespace detail

template <class Reader> bool concept_is_a(const Reader &view, Uuid actual, Uuid target) {
    detail::require_concept(view, target);
    const auto ancestors = detail::ancestry(view, actual, detail::Purpose::reading);
    return std::ranges::find(ancestors, target) != ancestors.end();
}

template <class Reader>
std::vector<PropertyDefinition> own_property_definitions(const Reader &view, Uuid id) {
    detail::require_concept(view, id);
    std::vector<PropertyDefinition> result;
    for (auto [name, reference] : detail::own_refs(view, id)) {
        result.push_back(detail::definition(view, reference, std::move(name)));
    }
    return result;
}

template <class Reader>
std::vector<PropertyDefinition> all_property_definitions(const Reader &view, Uuid id) {
    return detail::definitions(view, id, detail::Purpose::reading);
}

template <class Reader>
std::optional<PropertyDefinition> property_definition(const Reader &view, Uuid id,
                                                      std::string_view name) {
    core::require_property_name(name);
    for (auto [slot, reference] : detail::definition_refs(view, id, detail::Purpose::reading)) {
        if (slot == name) {
            return detail::definition(view, reference, std::move(slot));
        }
    }
    return std::nullopt;
}

// Checks one ordinary value; it never changes the reader. Required/default are
// metadata only (ENG-56). A null reference is different from explicit null.
template <class Reader>
void validate_value(const Reader &view, Uuid instance, std::string_view property,
                    const Value &value) {
    core::require_property_name(property);
    const auto concept_id = view.concept_of(instance);
    const auto references = detail::definition_refs(view, concept_id, detail::Purpose::reading);
    const auto reference =
        std::ranges::find_if(references, [&](const auto &item) { return item.first == property; });
    if (reference == references.end()) {
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
    const auto definition = detail::definition(view, reference->second, reference->first, true);
    if (definition.type != core::PropertyType::unknown && definition.type != value.type()) {
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
    if (!value.is_reference() || value.is_null_reference()) {
        return;
    }
    Uuid actual;
    try {
        actual = view.concept_of(*value.as_reference());
    } catch (const core::KeyError &) {
        throw core::ValueError(core::ValueFault::wrong_reference_target);
    }
    if (definition.target_concept && !concept_is_a(view, actual, *definition.target_concept)) {
        throw core::ValueError(core::ValueFault::wrong_reference_target);
    }
}

// These extra checks apply to schema writes, still made through ordinary set.
// The caller checks affected descendants/global concept names against its full
// prospective view with validate_schema before installing a compound change.
template <class Reader>
void validate_slot(const Reader &view, Uuid instance, std::string_view property, const Key &key,
                   const Value &value) {
    validate_value(view, instance, property, value);
    const auto kind = view.concept_of(instance);
    if (kind == core::builtins::concept_id) {
        if (property == "name" && value.as_string().empty()) {
            throw core::ValueError(core::ValueFault::empty_property_name);
        }
        if (property == "extends" || property == "properties") {
            if (key.kind() != core::KeyKind::text || !value.is_reference() ||
                value.is_null_reference()) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
            if (key.as_text().empty()) {
                throw core::ValueError(core::ValueFault::empty_property_name);
            }
            if (property == "extends" && key.as_text() != value.as_reference()->text()) {
                throw core::ValueError(core::ValueFault::invalid_key);
            }
            const detail::WithSlot candidate(view, instance, property, key, value);
            // The just-supplied reference and key have been checked above;
            // existing reached metadata remains subject to damage checking.
            (void)detail::definitions(candidate, instance, detail::Purpose::candidate, true);
        }
    }
    if (kind != core::builtins::property_id) {
        return;
    }
    if (!key.is_none()) {
        throw core::ValueError(core::ValueFault::wrong_key_kind);
    }
    if (property == "name" && value.as_string().empty()) {
        throw core::ValueError(core::ValueFault::empty_property_name);
    }
    if (property == "property_type") {
        const auto type = core::parse_type(value.as_string());
        if (const auto current = view.try_get(instance, "default", Key::none())) {
            if (type == core::PropertyType::unknown || current->type() != type) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
        }
    }
    if (property == "default") {
        const auto type = detail::declared_type(view, instance, true);
        if (type == core::PropertyType::unknown || value.type() != type) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
    }
}

// Concepts are supplied in the handle's visible order. Iterating their IDs is
// sufficient; this does not copy values or scan ordinary model instances.
template <class Reader> void validate_schema(const Reader &view, std::span<const Uuid> concepts) {
    std::vector<std::string> names;
    for (const auto id : concepts) {
        detail::require_concept(view, id);
        const auto name = view.try_get(id, "name", Key::none());
        if (!name || !name->is_string() || name->as_string().empty()) {
            throw core::ValueError(core::ValueFault::empty_property_name);
        }
        if (std::ranges::find(names, name->as_string()) != names.end()) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        names.push_back(name->as_string());
        (void)detail::definitions(view, id, detail::Purpose::candidate, true);
    }
}
} // namespace gyldan::engine::schema
