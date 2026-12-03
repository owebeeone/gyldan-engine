#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include <gyldan/engine/schema.h>

namespace {
using namespace gyldan;
using core::Key;
using core::Uuid;
using core::Value;
namespace schema = engine::schema;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Reason, class Function>
void refuses(Reason reason, Function &&function) {
    try {
        function();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong named refusal");
        return;
    }
    throw std::runtime_error("expected named refusal");
}

Uuid id(std::uint16_t number) {
    Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(number >> 8);
    bytes[15] = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

// Deliberately simple semantic fixture, not an Engine storage implementation.
struct World {
    struct Instance {
        Uuid concept_id;
        std::map<std::pair<std::string, Key>, Value> values;
    };

    std::map<Uuid, Instance> instances;

    World() {
        for (const auto &instance : core::builtins::instances()) {
            add(instance.identity, instance.concept_identity);
            for (const auto &property : instance.properties) {
                set(instance.identity, property.property, property.key, property.value);
            }
        }
    }

    void add(Uuid identity, Uuid concept_id) {
        instances.emplace(identity, Instance{concept_id, {}});
    }

    Uuid concept_of(Uuid identity) const {
        const auto found = instances.find(identity);
        if (found == instances.end()) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        return found->second.concept_id;
    }

    std::optional<Value> try_get(Uuid identity, std::string_view name, const Key &key) const {
        (void)concept_of(identity);
        const auto &values = instances.at(identity).values;
        const auto found = values.find({std::string(name), key});
        if (found == values.end()) {
            return std::nullopt;
        }
        return found->second;
    }

    std::vector<Key> keys(Uuid identity, std::string_view name) const {
        (void)concept_of(identity);
        std::vector<Key> result;
        for (const auto &[slot, value] : instances.at(identity).values) {
            (void)value;
            if (slot.first == name) {
                result.push_back(slot.second);
            }
        }
        // Reader keys need not happen to be sorted for the schema algorithm.
        std::ranges::reverse(result);
        return result;
    }

    void set(Uuid identity, std::string_view name, const Key &key, const Value &value) {
        instances.at(identity).values.insert_or_assign({std::string(name), key}, value);
    }

    void set(Uuid identity, std::string_view name, const Value &value) {
        set(identity, name, Key::none(), value);
    }

    void concept_type(Uuid identity, std::string_view name) {
        add(identity, core::builtins::concept_id);
        set(identity, "name", Value::string(std::string(name)));
    }

    void definition(Uuid identity, std::string_view name, core::PropertyType type) {
        add(identity, core::builtins::property_id);
        set(identity, "name", Value::string(std::string(name)));
        set(identity, "property_type", Value::string(std::string(core::type_name(type))));
    }

    void attach(Uuid concept_id, std::string_view name, Uuid definition_id) {
        set(concept_id, "properties", Key::text(std::string(name)),
            Value::reference(definition_id));
    }

    void extend(Uuid child, Uuid parent) {
        set(child, "extends", Key::text(parent.text()), Value::reference(parent));
    }
};

void builtin_metadata_comes_from_ordinary_values() {
    World world;
    const auto definitions = schema::own_property_definitions(world, core::builtins::concept_id);
    require(definitions.size() == 4, "wrong builtin concept definitions");
    require(definitions[0].name == "extends" && definitions[1].name == "name" &&
                definitions[2].name == "properties" && definitions[3].name == "python_name",
            "metadata is not key ordered");
    const auto target = schema::property_definition(world, core::builtins::concept_id, "extends");
    require(target && target->target_concept == core::builtins::concept_id, "builtin target lost");
    require(schema::concept_is_a(world, core::builtins::concept_id, core::builtins::concept_id),
            "concept is not itself");
}

void depth_first_key_order_and_shared_diamond() {
    World world;
    for (unsigned n = 1; n <= 4; ++n) {
        world.concept_type(id(static_cast<std::uint16_t>(n)), std::to_string(n));
    }
    for (unsigned n = 1; n <= 4; ++n) {
        const auto definition_id = id(static_cast<std::uint16_t>(100 + n));
        world.definition(definition_id, std::to_string(n), core::PropertyType::number);
        world.attach(id(static_cast<std::uint16_t>(n)), std::to_string(n), definition_id);
    }
    world.extend(id(4), id(2));
    world.extend(id(4), id(1));
    world.extend(id(1), id(3));
    world.extend(id(2), id(3));
    // The same named definition may also be reached through a separate path.
    world.attach(id(2), "3", id(103));
    const auto all = schema::all_property_definitions(world, id(4));
    require(all.size() == 4 && all[0].name == "4" && all[1].name == "1" && all[2].name == "3" &&
                all[3].name == "2",
            "wrong DFS/key order or diamond duplication");
    require(schema::concept_is_a(world, id(4), id(3)), "transitive ancestry missing");
    require(!schema::concept_is_a(world, id(3), id(4)), "ancestry reversed");
}

void alias_key_is_the_operative_property_name() {
    World world;
    world.concept_type(id(1), "Thing");
    world.definition(id(2), "informative name", core::PropertyType::number);
    world.attach(id(1), "actual slot", id(2));
    world.add(id(3), id(1));
    schema::validate_value(world, id(3), "actual slot",
                           Value::integer(core::NumericCodec::integer(5)));
    require(!schema::property_definition(world, id(1), "informative name"),
            "definition label became slot name");
    refuses<core::ValueError>(core::ValueFault::empty_property_name,
                              [&] { schema::property_definition(world, id(1), ""); });
}

void ordinary_type_unknown_and_missing_definition_refusals() {
    World world;
    world.concept_type(id(1), "Thing");
    world.add(id(2), id(1));
    world.definition(id(3), "number", core::PropertyType::number);
    world.attach(id(1), "number", id(3));
    world.definition(id(4), "anything", core::PropertyType::unknown);
    world.attach(id(1), "anything", id(4));
    schema::validate_value(world, id(2), "number", Value::real(3.0));
    schema::validate_value(world, id(2), "anything", Value::null());
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_value(world, id(2), "number", Value::boolean(true));
    });
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_value(world, id(2), "absent", Value::null());
    });
    refuses<core::ValueError>(core::ValueFault::empty_property_name,
                              [&] { schema::validate_value(world, id(2), "", Value::null()); });
    world.add(id(5), core::builtins::property_id);
    world.attach(id(1), "unfinished", id(5));
    refuses<core::ValueError>(core::ValueFault::unknown_property_type, [&] {
        schema::validate_value(world, id(2), "unfinished", Value::null());
    });
}

void reference_targets_accept_transitive_derived_and_null_only() {
    World world;
    world.concept_type(id(1), "Base");
    world.concept_type(id(2), "Middle");
    world.concept_type(id(3), "Derived");
    world.concept_type(id(4), "Unrelated");
    world.extend(id(2), id(1));
    world.extend(id(3), id(2));
    world.definition(id(5), "reference", core::PropertyType::concept_instance);
    world.set(id(5), "target_concept", Value::reference(id(1)));
    world.attach(id(4), "reference", id(5));
    world.add(id(6), id(3));
    world.add(id(7), id(4));
    schema::validate_value(world, id(7), "reference", Value::reference(id(6)));
    schema::validate_value(world, id(7), "reference", Value::null_reference());
    refuses<core::ValueError>(core::ValueFault::wrong_reference_target, [&] {
        schema::validate_value(world, id(7), "reference", Value::reference(id(7)));
    });
    refuses<core::ValueError>(core::ValueFault::wrong_reference_target, [&] {
        schema::validate_value(world, id(7), "reference", Value::reference(id(99)));
    });
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_value(world, id(7), "reference", Value::null());
    });
}

void pending_schema_is_visible_and_defaults_are_not_materialized() {
    World world;
    world.concept_type(id(1), "Thing");
    world.add(id(2), id(1));
    require(!schema::property_definition(world, id(1), "optional"), "unexpected definition");
    world.definition(id(3), "optional", core::PropertyType::string);
    world.set(id(3), "default", Value::string("fallback"));
    world.set(id(3), "required", Value::boolean(true));
    world.attach(id(1), "optional", id(3));
    const auto definition = schema::property_definition(world, id(1), "optional");
    require(definition && definition->default_value == Value::string("fallback") &&
                definition->required == core::Required::required,
            "metadata missing pending changes");
    require(!world.try_get(id(2), "optional", Key::none()), "default was materialized");
    schema::validate_value(world, id(2), "optional", Value::string("explicit"));
    require(!world.try_get(id(2), "optional", Key::none()), "validation mutated state");
}

void cycle_conflict_and_wrong_extends_key_are_atomic_refusals() {
    World world;
    world.concept_type(id(1), "First");
    world.concept_type(id(2), "Second");
    world.extend(id(2), id(1));
    refuses<core::ValueError>(core::ValueFault::inheritance_cycle, [&] {
        schema::validate_slot(world, id(1), "extends", Key::text(id(2).text()),
                              Value::reference(id(2)));
    });
    require(world.keys(id(1), "extends").empty(), "rejected cycle changed state");
    refuses<core::ValueError>(core::ValueFault::invalid_key, [&] {
        schema::validate_slot(world, id(1), "extends", Key::text("wrong"), Value::reference(id(2)));
    });
    world.definition(id(3), "same", core::PropertyType::string);
    world.attach(id(1), "same", id(3));
    world.definition(id(4), "same", core::PropertyType::string);
    refuses<core::ValueError>(core::ValueFault::conflicting_definition, [&] {
        schema::validate_slot(world, id(2), "properties", Key::text("same"),
                              Value::reference(id(4)));
    });
    require(world.keys(id(2), "properties").empty(), "rejected attachment changed state");
}

void descendant_conflicts_are_checked_in_complete_candidate_schema() {
    World world;
    world.concept_type(id(1), "First");
    world.concept_type(id(2), "Second");
    world.concept_type(id(3), "Child");
    world.extend(id(3), id(1));
    world.extend(id(3), id(2));
    world.definition(id(4), "same", core::PropertyType::string);
    world.attach(id(1), "same", id(4));
    world.definition(id(5), "same", core::PropertyType::string);
    const std::vector<Uuid> concepts{id(1), id(2), id(3)};
    schema::validate_schema(world, concepts);
    const schema::detail::WithSlot candidate(world, id(2), "properties", Key::text("same"),
                                             Value::reference(id(5)));
    refuses<core::ValueError>(core::ValueFault::conflicting_definition,
                              [&] { schema::validate_schema(candidate, concepts); });
}

void definition_writes_check_key_name_type_and_default_in_either_order() {
    World world;
    world.definition(id(1), "value", core::PropertyType::string);
    refuses<core::ValueError>(core::ValueFault::wrong_key_kind, [&] {
        schema::validate_slot(world, id(1), "name", Key::text("entry"), Value::string("x"));
    });
    refuses<core::ValueError>(core::ValueFault::empty_property_name, [&] {
        schema::validate_slot(world, id(1), "name", Key::none(), Value::string(""));
    });
    refuses<core::ValueError>(core::ValueFault::unknown_property_type, [&] {
        schema::validate_slot(world, id(1), "property_type", Key::none(),
                              Value::string("invented"));
    });
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_slot(world, id(1), "default", Key::none(), Value::boolean(true));
    });
    world.set(id(1), "default", Value::string("saved"));
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_slot(world, id(1), "property_type", Key::none(), Value::string("boolean"));
    });
    world.definition(id(2), "any", core::PropertyType::unknown);
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_slot(world, id(2), "default", Key::none(), Value::null());
    });
}

void validator_metadata_refuses_invalid_rules_values_and_names() {
    World world;
    world.concept_type(id(1), "Thing");
    world.definition(id(2), "amount", core::PropertyType::number);
    world.attach(id(1), "amount", id(2));
    world.add(id(3), id(1));
    const auto rule = Value::string(
        R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})");
    const auto validate_rule = [&](const Value &candidate) {
        schema::validate_slot(world, id(2), "validator", Key::none(), candidate);
    };
    refuses<core::ValueError>(core::ValueFault::invalid_validator,
                              [&] { validate_rule(Value::string("{}")); });
    refuses<core::ValueError>(core::ValueFault::invalid_validator, [&] {
        validate_rule(Value::string(std::string(core::builtins::name_validator)));
    });
    refuses<core::ValueError>(core::ValueFault::unsupported_validator, [&] {
        validate_rule(Value::string(
            R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"field","property_id":"e470b9aa-3089-5cf8-a103-06d497f91c29"}})"));
    });
    const auto negative = Value::integer(core::NumericCodec::integer(-1));
    world.set(id(2), "default", negative);
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] { validate_rule(rule); });
    const auto positive = Value::integer(core::NumericCodec::integer(2));
    world.set(id(2), "default", positive);
    validate_rule(rule);
    world.set(id(2), "validator", rule);
    const auto definition = schema::property_definition(world, id(1), "amount");
    require(definition && definition->validator == rule.as_string(), "validator metadata lost");
    schema::validate_value(world, id(3), "amount", positive);
    refuses<core::ValueError>(core::ValueFault::validator_failed,
                              [&] { schema::validate_value(world, id(3), "amount", negative); });
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] {
        schema::validate_slot(world, id(2), "default", Key::none(), negative);
    });
    refuses<core::ValueError>(core::ValueFault::invalid_validator, [&] {
        schema::validate_slot(world, id(2), "property_type", Key::none(), Value::string("string"));
    });

    const auto nul_name = std::string("a\0b", 3);
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] {
        schema::validate_slot(world, id(1), "name", Key::none(), Value::string(nul_name));
    });
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] {
        schema::validate_slot(world, id(2), "name", Key::none(), Value::string("class"));
    });
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] {
        schema::validate_slot(world, id(1), "properties", Key::text(nul_name),
                              Value::reference(id(2)));
    });
    refuses<core::ValueError>(core::ValueFault::unsupported_validator, [&] {
        schema::validate_removal(world, {core::builtins::name_id, "validator", Key::none()});
    });
    world.definition(id(4), "description", core::PropertyType::string);
    world.attach(id(1), "description", id(4));
    schema::validate_value(world, id(3), "description", Value::string(nul_name));
}

void schema_names_and_malformed_reached_data_are_distinct() {
    World world;
    world.concept_type(id(1), "same");
    world.concept_type(id(2), "same");
    const std::vector<Uuid> concepts{id(1), id(2)};
    refuses<core::ValueError>(core::ValueFault::conflicting_definition,
                              [&] { schema::validate_schema(world, concepts); });
    world.set(id(1), "properties", Key::text("broken"), Value::reference(id(99)));
    refuses<base::Damaged>(base::Damage::missing,
                           [&] { schema::all_property_definitions(world, id(1)); });
    refuses<core::KeyError>(core::KeyFault::unknown_concept,
                            [&] { schema::concept_is_a(world, id(99), id(2)); });
    world.add(id(3), id(2));
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind,
                              [&] { schema::own_property_definitions(world, id(3)); });
}

void malformed_cycle_default_and_parent_kind_are_detected() {
    World world;
    world.concept_type(id(1), "First");
    world.concept_type(id(2), "Second");
    world.extend(id(1), id(2));
    world.extend(id(2), id(1));
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { schema::all_property_definitions(world, id(1)); });
    world.concept_type(id(3), "Third");
    world.definition(id(4), "value", core::PropertyType::string);
    world.attach(id(3), "value", id(4));
    world.set(id(4), "default", Value::boolean(true));
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { schema::all_property_definitions(world, id(3)); });
    world.set(id(3), "extends", Key::text(id(4).text()), Value::reference(id(4)));
    refuses<base::Damaged>(base::Damage::invalid_value,
                           [&] { schema::concept_is_a(world, id(3), id(2)); });
}

void indexed_single_property_lookups_do_not_expand_siblings() {
    struct IndexedWorld : World {
        mutable engine::read_index::DerivedSet derived;
        mutable std::map<Uuid, std::size_t> type_reads;

        engine::read_index::DerivedSet *derived_set() const { return &derived; }

        std::optional<Value> try_get(Uuid identity, std::string_view name, const Key &key) const {
            if (name == "property_type") {
                ++type_reads[identity];
            }
            return World::try_get(identity, name, key);
        }
    } world;

    world.concept_type(id(1), "First");
    world.add(id(2), id(1));
    world.definition(id(3), "active", core::PropertyType::string);
    world.definition(id(4), "sibling", core::PropertyType::string);
    world.add(id(5), core::builtins::property_id);
    world.attach(id(1), "active", id(3));
    world.attach(id(1), "sibling", id(4));
    world.attach(id(1), "unfinished", id(5));

    schema::validate_value(world, id(2), "active", Value::string("first"));
    schema::validate_value(world, id(2), "active", Value::string("second"));
    const auto active = schema::property_definition(world, id(1), "active");
    require(active && active->definition == id(3), "indexed property lookup lost its definition");
    require(world.type_reads[id(3)] == 1 && world.type_reads[id(4)] == 0 &&
                world.type_reads[id(5)] == 0,
            "single-property lookup expanded siblings or did not reuse the definition");

    world.concept_type(id(6), "Second");
    world.add(id(7), id(6));
    world.definition(id(8), "active", core::PropertyType::boolean);
    world.attach(id(6), "active", id(8));
    schema::validate_value(world, id(7), "active", Value::boolean(true));
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        schema::validate_value(world, id(7), "active", Value::string("wrong concept"));
    });
    refuses<core::ValueError>(core::ValueFault::unknown_property_type, [&] {
        schema::validate_value(world, id(2), "unfinished", Value::null());
    });
    refuses<base::Damaged>(base::Damage::missing, [&] {
        schema::property_definition(world, id(1), "unfinished");
    });
    refuses<base::Damaged>(base::Damage::missing, [&] {
        schema::all_property_definitions(world, id(1));
    });
}
} // namespace

int main() {
    try {
        builtin_metadata_comes_from_ordinary_values();
        depth_first_key_order_and_shared_diamond();
        alias_key_is_the_operative_property_name();
        ordinary_type_unknown_and_missing_definition_refusals();
        reference_targets_accept_transitive_derived_and_null_only();
        pending_schema_is_visible_and_defaults_are_not_materialized();
        cycle_conflict_and_wrong_extends_key_are_atomic_refusals();
        descendant_conflicts_are_checked_in_complete_candidate_schema();
        definition_writes_check_key_name_type_and_default_in_either_order();
        validator_metadata_refuses_invalid_rules_values_and_names();
        schema_names_and_malformed_reached_data_are_distinct();
        malformed_cycle_default_and_parent_kind_are_detected();
        indexed_single_property_lookups_do_not_expand_siblings();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
