// Schema is ordinary model data. Readers may include a transaction's pending
// overlay; these algorithms do not materialize default values. They hold no
// cache themselves: ENG-48 permits the engine's read index to keep what they
// derive from published state.
#pragma once
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/base/error.h>
#include <gyldan/core/builtins.h>
#include <gyldan/core/definition.h>
#include <gyldan/validator/validator.h>
#include <gyldan/engine/read_index_derived.h>

namespace gyldan::engine::schema {
using core::Key;
using core::Uuid;
using core::Value;
using core::PropertyDefinition;

inline core::PropertyType entry_type(const PropertyDefinition &definition) {
    if (definition.type != core::PropertyType::unknown || !definition.shape) {
        return definition.type;
    }
    const auto &type =
        *definition.shape == "list" ? definition.element_type : definition.value_type;
    return type ? core::parse_type(*type) : definition.type;
}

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

template <class Reader>
std::vector<Uuid> ancestry_direct(const Reader &view, Uuid id, Purpose purpose);

// Reading derivations are kept in the reader's derived set, when it has one
// (ENG-48). Checks made for a write are always computed.
template <class Reader> std::vector<Uuid> ancestry(const Reader &view, Uuid id, Purpose purpose) {
    return read_index::derived_fact(
        view, purpose == Purpose::reading ? read_index::derived_of(view) : nullptr,
        read_index::DerivedSet::ancestry(), id, [&] { return ancestry_direct(view, id, purpose); });
}

template <class Reader>
std::vector<Uuid> ancestry_direct(const Reader &view, Uuid id, Purpose purpose) {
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

inline bool matches_value_type(core::PropertyType type, const Value &value) {
    if (core::storage_type(type) != value.type()) {
        return false;
    }
    if (type == core::PropertyType::handle) {
        try {
            static_cast<void>(Uuid::parse(value.as_string()));
        } catch (const base::InvalidArgument &) {
            return false;
        }
    }
    return true;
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
    if (default_value && !matches_value_type(type, *default_value)) {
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
            text("value_type"),
            text("validator")};
}

inline validator::Domain validator_domain(core::PropertyType type) {
    switch (type) {
    case core::PropertyType::string:
    case core::PropertyType::handle:
        return validator::Domain::text;
    case core::PropertyType::bytes:
        return validator::Domain::bytes;
    case core::PropertyType::number:
        return validator::Domain::number;
    case core::PropertyType::bigint:
        return validator::Domain::bigint;
    case core::PropertyType::boolean:
        return validator::Domain::boolean;
    case core::PropertyType::null:
        return validator::Domain::null;
    case core::PropertyType::concept_instance:
        return validator::Domain::reference;
    case core::PropertyType::unknown:
        return validator::Domain::any;
    }
    throw core::ValueError(core::ValueFault::unknown_property_type);
}

inline validator::Value validator_value(const Value &value) {
    switch (value.kind()) {
    case core::ValueKind::text:
        return value.as_string();
    case core::ValueKind::bytes:
        return value.as_bytes();
    case core::ValueKind::integer:
        return core::NumericCodec::to_external(value.as_integer());
    case core::ValueKind::real:
        return value.as_real();
    case core::ValueKind::bigint:
        return validator::BigInteger{value.as_bigint().to_string()};
    case core::ValueKind::boolean:
        return value.as_boolean();
    case core::ValueKind::null:
        return validator::Null{};
    case core::ValueKind::reference:
        if (const auto id = value.as_reference()) {
            return validator::Reference{id->text()};
        }
        return validator::Reference{std::nullopt};
    }
    throw core::ValueError(core::ValueFault::wrong_value_kind);
}

inline validator::Rule prepare_validator(std::string_view json, core::PropertyType type) {
    try {
        auto rule = validator::Rule::from_json(json);
        if (!rule.fields().empty()) {
            throw core::ValueError(core::ValueFault::unsupported_validator);
        }
        rule.check_types(validator_domain(type));
        return rule;
    } catch (const validator::InvalidRule &) {
        throw core::ValueError(core::ValueFault::invalid_validator);
    }
}

inline void require_validated(const validator::Rule &rule, const Value &value) {
    if (rule.evaluate(validator_value(value)) != validator::Result::pass) {
        throw core::ValueError(core::ValueFault::validator_failed);
    }
}

// A reader can supply this cache only for a stable schema. The rule is
// parsed lazily to preserve type and name error precedence on invalid inputs.
struct WriteDefinition {
    std::shared_ptr<const PropertyDefinition> definition;
    std::optional<validator::Rule> rule;
};

using WriteDefinitions = std::map<read_index::DerivedSet::PropertyKey, WriteDefinition>;

inline void validate_definition_value(const PropertyDefinition &definition, const Value &value,
                                      std::optional<validator::Rule> *prepared = nullptr) {
    if (definition.type != core::PropertyType::unknown && !matches_value_type(definition.type, value)) {
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
    if (!definition.validator) {
        return;
    }
    if (definition.definition == core::builtins::name_id && value.is_string() &&
        value.as_string().empty()) {
        throw core::ValueError(core::ValueFault::empty_property_name);
    }
    if (prepared) {
        if (!*prepared) {
            prepared->emplace(prepare_validator(*definition.validator, definition.type));
        }
        require_validated(**prepared, value);
    } else {
        require_validated(prepare_validator(*definition.validator, definition.type), value);
    }
}

template <class Reader>
std::optional<validator::Rule> read_validator(const Reader &view, Uuid id,
                                              core::PropertyType type) {
    const auto stored = view.try_get(id, "validator", Key::none());
    if (!stored) {
        return std::nullopt;
    }
    if (!stored->is_string()) {
        malformed(base::Damage::invalid_value, "property validator text");
    }
    return prepare_validator(stored->as_string(), type);
}

template <class Reader> void validate_slot_name(const Reader &view, std::string_view name) {
    if (name.empty()) {
        throw core::ValueError(core::ValueFault::empty_property_name);
    }
    const auto rule = read_validator(view, core::builtins::name_id, core::PropertyType::string);
    if (!rule) {
        malformed(base::Damage::missing, "builtin name validator");
    }
    require_validated(*rule, Value::string(std::string(name)));
}

inline std::optional<Uuid> builtin_validator_binding(Uuid owner, const Key &key) {
    if (key.kind() != core::KeyKind::text) {
        return std::nullopt;
    }
    const auto name = key.as_text();
    if ((owner == core::builtins::concept_id || owner == core::builtins::property_id) &&
        name == "name") {
        return core::builtins::name_id;
    }
    if (owner == core::builtins::property_id && name == "validator") {
        return core::builtins::validator_id;
    }
    return std::nullopt;
}

inline bool builtin_validator_type(Uuid id) {
    return id == core::builtins::name_id || id == core::builtins::validator_id;
}

template <class Reader>
std::vector<std::pair<std::string, Uuid>> definition_refs_direct(const Reader &view, Uuid id,
                                                                 Purpose purpose);

template <class Reader>
std::vector<std::pair<std::string, Uuid>> definition_refs(const Reader &view, Uuid id,
                                                          Purpose purpose) {
    return read_index::derived_fact(
        view, purpose == Purpose::reading ? read_index::derived_of(view) : nullptr,
        read_index::DerivedSet::definition_refs(), id,
        [&] { return definition_refs_direct(view, id, purpose); });
}

template <class Reader>
std::vector<std::pair<std::string, Uuid>> definition_refs_direct(const Reader &view, Uuid id,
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
std::vector<PropertyDefinition> definitions_direct(const Reader &view, Uuid id, Purpose purpose,
                                                   bool for_write) {
    std::vector<PropertyDefinition> result;
    for (auto [name, reference] : definition_refs(view, id, purpose)) {
        result.push_back(definition(view, reference, std::move(name), for_write));
    }
    return result;
}

template <class Reader>
std::vector<PropertyDefinition> definitions(const Reader &view, Uuid id, Purpose purpose,
                                            bool for_write = false) {
    auto *set = purpose == Purpose::reading && !for_write ? read_index::derived_of(view) : nullptr;
    if (!set) {
        return definitions_direct(view, id, purpose, for_write);
    }
    return *read_index::derived_fact(view, set, read_index::DerivedSet::definitions(), id, [&] {
        return std::make_shared<const std::vector<PropertyDefinition>>(
            definitions_direct(view, id, purpose, for_write));
    });
}

template <class Reader>
std::optional<PropertyDefinition> named_definition(const Reader &view, Uuid id,
                                                   std::string_view name, bool for_write) {
    for (const auto &[slot, reference] : definition_refs(view, id, Purpose::reading)) {
        if (slot == name) {
            return definition(view, reference, slot, for_write);
        }
    }
    return std::nullopt;
}

template <class Reader>
std::shared_ptr<const PropertyDefinition> named_definition_shared(
    const Reader &view, read_index::DerivedSet &set, Uuid id, std::string_view name, bool for_write) {
    // An unfinished definition keeps the direct read/write error, and
    // arbitrary requests for absent names do not fill the cache.
    return set.fact(
        read_index::DerivedSet::property_definitions(),
        read_index::DerivedSet::PropertyKey{id, std::string(name)}, [&] {
            auto found = named_definition(view, id, name, for_write);
            return found ? std::make_shared<const PropertyDefinition>(std::move(*found))
                         : std::shared_ptr<const PropertyDefinition>{};
        }, [&](auto source) { read_index::report_derived(view, source); },
        [](const auto &found) { return static_cast<bool>(found); });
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
    if (auto *set = read_index::derived_of(view)) {
        const auto found = detail::named_definition_shared(view, *set, id, name, false);
        return found ? std::optional(*found) : std::nullopt;
    }
    return detail::named_definition(view, id, name, false);
}

// Checks one ordinary value; it never changes the reader. Required/default are
// metadata only (ENG-56). A null reference is different from explicit null.
template <class Reader>
void validate_value(const Reader &view, Uuid instance, std::string_view property,
                    const Value &value) {
    core::require_property_name(property);
    const auto concept_id = view.concept_of(instance);
    detail::WriteDefinitions *cache = nullptr;
    if constexpr (requires { view.write_definitions(); }) {
        cache = view.write_definitions();
    }
    std::shared_ptr<const PropertyDefinition> shared;
    std::optional<PropertyDefinition> direct;
    const PropertyDefinition *definition = nullptr;
    detail::WriteDefinition *cached = nullptr;
    if (cache) {
        const auto it = cache->find({concept_id, std::string(property)});
        if (it != cache->end()) {
            cached = &it->second;
        }
    }
    if (!cached) {
        if (auto *set = read_index::derived_of(view)) {
            shared = detail::named_definition_shared(view, *set, concept_id, property, true);
            definition = shared.get();
        } else {
            direct = detail::named_definition(view, concept_id, property, true);
            definition = direct ? &*direct : nullptr;
        }
        if (!definition) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        if (cache) {
            if (direct) {
                shared = std::make_shared<const PropertyDefinition>(std::move(*direct));
            }
            cached = &cache
                          ->try_emplace({concept_id, std::string(property)},
                                        detail::WriteDefinition{std::move(shared), {}})
                          .first->second;
        }
    }
    if (cached) {
        definition = cached->definition.get();
    }
    detail::validate_definition_value(*definition, value, cached ? &cached->rule : nullptr);
    if (!value.is_reference() || value.is_null_reference()) {
        return;
    }
    Uuid actual;
    try {
        actual = view.concept_of(*value.as_reference());
    } catch (const core::KeyError &) {
        throw core::ValueError(core::ValueFault::wrong_reference_target);
    }
    if (definition->target_concept && !concept_is_a(view, actual, *definition->target_concept)) {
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
            if (property == "properties") {
                detail::validate_slot_name(view, key.as_text());
                const auto binding = detail::builtin_validator_binding(instance, key);
                if (binding && binding != value.as_reference()) {
                    throw core::ValueError(core::ValueFault::unsupported_validator);
                }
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
        if (detail::builtin_validator_type(instance) && type != core::PropertyType::string) {
            throw core::ValueError(core::ValueFault::unsupported_validator);
        }
        const auto rule = detail::read_validator(view, instance, type);
        if (const auto current = view.try_get(instance, "default", Key::none())) {
            if (!detail::matches_value_type(type, *current)) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
            if (rule) {
                detail::require_validated(*rule, *current);
            }
        }
    }
    if (property == "default") {
        const auto type = detail::declared_type(view, instance, true);
        if (!detail::matches_value_type(type, value)) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        if (const auto rule = detail::read_validator(view, instance, type)) {
            detail::require_validated(*rule, value);
        }
    }
    if (property == "validator") {
        if (!value.is_string()) {
            throw core::ValueError(core::ValueFault::invalid_validator);
        }
        const auto rule = detail::prepare_validator(value.as_string(),
                                                    detail::declared_type(view, instance, true));
        if (instance == core::builtins::name_id &&
            rule.to_json() != core::builtins::name_validator) {
            throw core::ValueError(core::ValueFault::unsupported_validator);
        }
        if (const auto current = view.try_get(instance, "default", Key::none())) {
            detail::require_validated(rule, *current);
        }
    }
}

template <class Reader> void validate_removal(const Reader &view, const core::PropertyRef &slot) {
    const auto kind = view.concept_of(slot.instance);
    if (kind == core::builtins::property_id) {
        if (!slot.key.is_none()) {
            throw core::ValueError(core::ValueFault::wrong_key_kind);
        }
        if ((slot.property == "validator" && slot.instance == core::builtins::name_id) ||
            (slot.property == "property_type" &&
             (detail::builtin_validator_type(slot.instance) ||
              view.try_get(slot.instance, "validator", Key::none())))) {
            throw core::ValueError(core::ValueFault::unsupported_validator);
        }
    }
    if (kind == core::builtins::concept_id && slot.property == "properties" &&
        detail::builtin_validator_binding(slot.instance, slot.key)) {
        throw core::ValueError(core::ValueFault::unsupported_validator);
    }
}

template <class Reader>
bool changes_concept_schema(const Reader &view, Uuid instance, std::string_view property) {
    return (property == "extends" || property == "properties" || property == "name") &&
           view.concept_of(instance) == core::builtins::concept_id;
}

template <class Reader>
bool changes_write_validation(const Reader &view, const core::PropertyRef &slot) {
    const auto &name = slot.property;
    if (name == "validator" || name == "property_type" || name == "target_concept") {
        return view.concept_of(slot.instance) == core::builtins::property_id;
    }
    if (name == "extends" || name == "properties") {
        return view.concept_of(slot.instance) == core::builtins::concept_id;
    }
    return false;
}

enum class ConceptNames { unique, inherited_duplicates };

// Concepts are supplied in the handle's visible order. Iterating their IDs is
// sufficient; this does not copy values or scan ordinary model instances.
template <class Reader>
void validate_schema(const Reader &view, std::span<const Uuid> concepts,
                     ConceptNames naming = ConceptNames::unique) {
    std::vector<std::string> names;
    for (const auto id : concepts) {
        detail::require_concept(view, id);
        const auto name = view.try_get(id, "name", Key::none());
        if (!name || !name->is_string() || name->as_string().empty()) {
            throw core::ValueError(core::ValueFault::empty_property_name);
        }
        if (naming == ConceptNames::unique) {
            if (std::ranges::find(names, name->as_string()) != names.end()) {
                throw core::ValueError(core::ValueFault::conflicting_definition);
            }
            names.push_back(name->as_string());
        }
        (void)detail::definitions(view, id, detail::Purpose::candidate, true);
    }
}
} // namespace gyldan::engine::schema
