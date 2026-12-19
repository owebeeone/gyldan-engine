#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include <gyldan/engine/merge.h>

namespace {
using namespace gyldan;
using core::Key;
using core::Uuid;
using core::Value;
using core::PropertyRef;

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

Value integer(int number) {
    return Value::integer(core::NumericCodec::integer(number));
}

struct World {
    struct Instance {
        Uuid concept_id;
        std::map<std::pair<std::string, Key>, Value> values;
        friend bool operator==(const Instance &, const Instance &) = default;
    };

    std::map<Uuid, Instance> instances;
    std::vector<Uuid> created;
    std::vector<PropertyRef> touched;
    Uuid unit = id(500);
    std::optional<Uuid> parent;
    int owner = 1;
    bool pinned = false, is_closed = false, in_transaction = false;

    World() {
        for (const auto &instance : core::builtins::instances()) {
            add(instance.identity, instance.concept_identity);
            for (const auto &property : instance.properties) {
                set(instance.identity, property.property, property.key, property.value);
            }
        }
    }

    static World child_of(const World &parent) {
        World child(parent);
        child.parent = parent.unit;
        child.unit = id(501);
        child.created.clear();
        child.touched.clear();
        return child;
    }

    Uuid unit_uuid() const {
        return unit;
    }

    std::optional<Uuid> parent_uuid() const {
        return parent;
    }

    int database_identity() const {
        return owner;
    }

    bool fixed() const {
        return pinned;
    }

    bool closed() const {
        return is_closed;
    }

    bool transaction_open() const {
        return in_transaction;
    }

    const std::vector<Uuid> &own_creations() const {
        return created;
    }

    std::vector<PropertyRef> own_slots(Uuid instance) const {
        std::vector<PropertyRef> result;
        for (const auto &slot : touched) {
            if (slot.instance == instance) {
                result.push_back(slot);
            }
        }
        return result;
    }

    template <class Visitor> void for_each_own_slot(Visitor &&visitor) const {
        for (auto position = touched.rbegin(); position != touched.rend(); ++position) {
            visitor(*position);
        }
    }

    std::vector<Uuid> visible_concepts() const {
        std::vector<Uuid> result;
        for (const auto &[identity, instance] : instances) {
            if (instance.concept_id == core::builtins::concept_id) {
                result.push_back(identity);
            }
        }
        return result;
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
        return found == values.end() ? std::nullopt : std::optional<Value>{found->second};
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
        return result;
    }

    void add(Uuid identity, Uuid concept_id) {
        instances.emplace(identity, Instance{concept_id, {}});
        created.push_back(identity);
    }

    void touch(Uuid identity, std::string_view name, const Key &key) {
        const PropertyRef slot{identity, std::string(name), key};
        if (std::ranges::none_of(touched, [&](const auto &previous) {
                return engine::merge::detail::same_slot(previous, slot);
            })) {
            touched.push_back(slot);
        }
    }

    void set(Uuid identity, std::string_view name, const Key &key, const Value &value) {
        instances.at(identity).values.insert_or_assign({std::string(name), key}, value);
        touch(identity, name, key);
    }

    void set(Uuid identity, std::string_view name, const Value &value) {
        set(identity, name, Key::none(), value);
    }

    void remove(Uuid identity, std::string_view name, const Key &key = Key::none()) {
        instances.at(identity).values.erase({std::string(name), key});
        touch(identity, name, key);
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

    void apply(const engine::MergePlan &plan) {
        for (const auto &creation : plan.creates) {
            add(creation.instance, creation.concept_id);
        }
        for (const auto &write : plan.writes) {
            if (write.value) {
                set(write.slot.instance, write.slot.property, write.slot.key, *write.value);
            } else {
                remove(write.slot.instance, write.slot.property, write.slot.key);
            }
        }
    }
};

World parent_world() {
    World result;
    result.concept_type(id(1), "Thing");
    result.definition(id(2), "number", core::PropertyType::number);
    result.attach(id(1), "number", id(2));
    result.definition(id(3), "ref", core::PropertyType::concept_instance);
    result.attach(id(1), "ref", id(3));
    result.add(id(4), id(1));
    result.set(id(4), "number", integer(10));
    return result;
}

std::vector<PropertyRef> selection(Uuid instance, std::string name) {
    return {{instance, std::move(name), Key::none()}};
}

void replay_reuses_only_definitions_and_revalidates_each_value() {
    auto parent = parent_world();
    engine::merge::detail::ReplaySchema cache;
    engine::MergePlan plan;
    plan.writes.push_back({{id(4), "number", Key::none()}, integer(11)});
    engine::merge::validate_replayed_transaction(plan, parent, &cache);
    require(cache.verified && cache.definitions.size() == 1, "missing replay definition");
    parent.apply(plan);
    plan.writes.front().value = Value::string("bad");
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        engine::merge::validate_replayed_transaction(plan, parent, &cache);
    });

    engine::MergePlan edit;
    edit.writes.push_back({{id(2), "property_type", Key::none()},
                           Value::string(std::string(core::type_name(core::PropertyType::string)))});
    engine::merge::validate_replayed_transaction(edit, parent, &cache);
    require(!cache.verified && cache.definitions.empty(), "metadata edit retained definitions");
    parent.apply(edit);
    engine::merge::validate_replayed_transaction(plan, parent, &cache);
    plan.writes.front().value = integer(12);
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        engine::merge::validate_replayed_transaction(plan, parent, &cache);
    });
}

void selected_child_wins_only_selected_slots_and_preserves_child() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.set(id(4), "number", integer(20));
    child.set(id(4), "ref", Value::null_reference());
    parent.set(id(4), "number", integer(30));
    const auto before_child = child.instances;
    const auto before_parent = parent.instances;
    const auto plan = engine::merge::plan_selected(child, parent, selection(id(4), "number"));
    require(plan.creates.empty() && plan.writes.size() == 1 && plan.writes[0].value == integer(20),
            "ordinary write conflict prevented child win");
    require(child.instances == before_child && parent.instances == before_parent,
            "planning changed a captured endpoint");
    parent.apply(plan);
    require(parent.try_get(id(4), "number", Key::none()) == integer(20),
            "selected value not copied");
    require(!parent.try_get(id(4), "ref", Key::none()), "unselected value copied");
}

void tombstones_compare_effective_values_and_second_merge_is_empty() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.remove(id(4), "number");
    const auto first = engine::merge::plan_all(child, parent);
    require(first.writes.size() == 1 && !first.writes[0].value, "tombstone was lost");
    parent.apply(first);
    require(engine::merge::plan_all(child, parent).empty(), "second merge was not a no-op");
    // A selected inherited slot uses the child's captured effective value,
    // even though the child's own unit has no slot for it.
    child = World::child_of(parent);
    parent.set(id(4), "number", integer(40));
    const auto selected = engine::merge::plan_selected(child, parent, selection(id(4), "number"));
    require(selected.writes.size() == 1 && !selected.writes[0].value,
            "effective child absence not retained");
}

void duplicate_selection_and_absent_slot_do_not_create_extra_owners() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.add(id(8), id(1));
    auto slots = selection(id(8), "number");
    slots.push_back(slots.front());
    require(engine::merge::plan_selected(child, parent, slots).empty(),
            "absent selected slot introduced an unnecessary owner");
    child.set(id(4), "number", integer(50));
    slots = selection(id(4), "number");
    slots.push_back(slots.front());
    require(engine::merge::plan_selected(child, parent, slots).writes.size() == 1,
            "duplicate selection duplicated write");
}

void selected_reference_imports_only_needed_closure_in_child_creation_order() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    // Deliberately reverse UUID order and dependency discovery order.
    child.add(id(30), id(1));
    child.set(id(30), "number", integer(30));
    child.add(id(20), id(1));
    child.set(id(20), "ref", Value::reference(id(30)));
    child.add(id(10), id(1));
    child.set(id(10), "number", integer(999));
    child.set(id(4), "ref", Value::reference(id(20)));
    const auto plan = engine::merge::plan_selected(child, parent, selection(id(4), "ref"));
    require(plan.creates.size() == 2 && plan.creates[0].instance == id(30) &&
                plan.creates[1].instance == id(20),
            "dependency creation order differs from child");
    require(plan.writes.size() == 3, "needed closure missing or unrelated instance imported");
    parent.apply(plan);
    refuses<core::KeyError>(core::KeyFault::unknown_instance, [&] { parent.concept_of(id(10)); });
    require(engine::merge::plan_selected(child, parent, selection(id(4), "ref")).empty(),
            "repeated closure merge introduced extra data");
}

void cyclic_references_are_finite_and_new_concept_brings_definitions() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.concept_type(id(10), "New");
    child.definition(id(11), "link", core::PropertyType::concept_instance);
    child.attach(id(10), "link", id(11));
    child.add(id(12), id(10));
    child.add(id(13), id(10));
    child.set(id(12), "link", Value::reference(id(13)));
    child.set(id(13), "link", Value::reference(id(12)));
    child.set(id(4), "ref", Value::reference(id(12)));
    const auto plan = engine::merge::plan_selected(child, parent, selection(id(4), "ref"));
    require(plan.creates.size() == 4 && plan.creates[0].instance == id(10) &&
                plan.creates[1].instance == id(11) && plan.creates[2].instance == id(12) &&
                plan.creates[3].instance == id(13),
            "schema/reference closure missing or duplicated");
    parent.apply(plan);
    require(parent.try_get(id(13), "link", Key::none()) == Value::reference(id(12)),
            "reference cycle not installed");
}

void merge_all_includes_empty_creations_and_ignores_equal_rewrites() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.add(id(20), id(1));
    child.add(id(10), id(1));
    child.set(id(4), "number", integer(10));
    const auto plan = engine::merge::plan_all(child, parent);
    require(plan.writes.empty() && plan.creates.size() == 2 && plan.creates[0].instance == id(20) &&
                plan.creates[1].instance == id(10),
            "empty creation or ordering lost");
    parent.apply(plan);
    require(engine::merge::plan_all(child, parent).empty(), "already present identities recreated");
}

void missing_attachment_or_incompatible_schema_refuses_whole_plan() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.definition(id(10), "new", core::PropertyType::number);
    child.attach(id(1), "new", id(10));
    child.set(id(4), "new", integer(1));
    child.set(id(4), "number", integer(99));
    const auto before_child = child.instances;
    const auto before_parent = parent.instances;
    auto slots = selection(id(4), "number");
    slots.push_back({id(4), "new", Key::none()});
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind,
                              [&] { engine::merge::plan_selected(child, parent, slots); });
    require(child.instances == before_child && parent.instances == before_parent,
            "refused plan installed partial effects");
    // Full merge carries the explicit schema attachment and its definition.
    const auto plan = engine::merge::plan_all(child, parent);
    require(plan.creates.size() == 1 && plan.creates.front().instance == id(10),
            "explicit required definition not brought");
    parent.apply(plan);
    require(parent.try_get(id(4), "new", Key::none()) == integer(1),
            "full compatible schema merge failed");
}

void prospective_name_and_inherited_definition_conflicts_refuse() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.concept_type(id(10), "Thing");
    refuses<core::ValueError>(core::ValueFault::conflicting_definition,
                              [&] { engine::merge::plan_all(child, parent); });
    child = World::child_of(parent);
    child.concept_type(id(11), "Derived");
    child.set(id(11), "extends", Key::text(id(1).text()), Value::reference(id(1)));
    child.definition(id(12), "number", core::PropertyType::string);
    child.attach(id(11), "number", id(12));
    refuses<core::ValueError>(core::ValueFault::conflicting_definition,
                              [&] { engine::merge::plan_all(child, parent); });
}

void reference_target_failure_is_strong_and_no_old_data_scan_is_added() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.set(id(4), "ref", Value::reference(id(99)));
    const auto before = parent.instances;
    refuses<core::ValueError>(core::ValueFault::wrong_reference_target,
                              [&] { engine::merge::plan_all(child, parent); });
    require(parent.instances == before, "bad reference partially installed");
    // Schema edits do not retrospectively migrate/check all ordinary values.
    child = World::child_of(parent);
    child.set(id(2), "property_type", Value::string("string"));
    const auto plan = engine::merge::plan_all(child, parent);
    require(plan.writes.size() == 1, "schema-only change scanned/rejected existing values");
}

void selected_type_default_mismatch_is_value_error_but_existing_damage_stays_damage() {
    auto parent = parent_world();
    parent.set(id(2), "default", integer(7));
    auto child = World::child_of(parent);
    child.remove(id(2), "default");
    child.set(id(2), "property_type", Value::string("string"));
    const auto before = parent.instances;
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        engine::merge::plan_selected(child, parent, selection(id(2), "property_type"));
    });
    require(parent.instances == before, "incompatible metadata selection mutated destination");
    require(!engine::merge::plan_all(child, parent).empty(),
            "complete compatible metadata change refused");
    parent.set(id(2), "default", Value::boolean(true));
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::merge::plan_all(child, parent); });
}

void endpoint_and_selection_refusals_are_named() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    refuses<core::StateError>(core::StateFault::read_only,
                              [&] { engine::merge::plan_all(parent, parent); });
    child.pinned = true;
    refuses<core::StateError>(core::StateFault::fixed_handle,
                              [&] { engine::merge::plan_all(child, parent); });
    child.pinned = false;
    parent.is_closed = true;
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { engine::merge::plan_all(child, parent); });
    parent.is_closed = false;
    child.in_transaction = true;
    refuses<core::StateError>(core::StateFault::transaction_open,
                              [&] { engine::merge::plan_all(child, parent); });
    child.in_transaction = false;
    child.owner = 2;
    refuses<core::ValueError>(core::ValueFault::invalid_version,
                              [&] { engine::merge::plan_all(child, parent); });
    child.owner = 1;
    child.parent = id(99);
    refuses<core::ValueError>(core::ValueFault::invalid_version,
                              [&] { engine::merge::plan_all(child, parent); });
    child.parent = parent.unit;
    refuses<core::KeyError>(core::KeyFault::unknown_instance, [&] {
        engine::merge::plan_selected(child, parent, selection(id(99), "number"));
    });
    refuses<core::ValueError>(core::ValueFault::empty_property_name, [&] {
        engine::merge::plan_selected(child, parent, selection(id(4), ""));
    });
}

void writes_are_deterministic_and_core_value_identity_is_preserved() {
    auto parent = parent_world();
    auto child = World::child_of(parent);
    child.set(id(4), "number", Value::real(10.0));
    child.set(id(4), "ref", Value::null_reference());
    auto first_selection = selection(id(4), "ref");
    first_selection.push_back({id(4), "number", Key::none()});
    auto second_selection = first_selection;
    std::ranges::reverse(second_selection);
    const auto first = engine::merge::plan_selected(child, parent, first_selection);
    const auto second = engine::merge::plan_selected(child, parent, second_selection);
    require(first.writes.size() == 2 && second.writes.size() == 2,
            "equal numeric float was incorrectly a model no-op");
    for (std::size_t i = 0; i != first.writes.size(); ++i) {
        require(engine::merge::detail::same_slot(first.writes[i].slot, second.writes[i].slot) &&
                    first.writes[i].value == second.writes[i].value,
                "selection order changed deterministic plan");
    }
}

void byte_string_merge_compares_payloads_and_preserves_empty_values() {
    auto parent = parent_world();
    parent.definition(id(9), "payload", core::PropertyType::bytes);
    parent.attach(id(1), "payload", id(9));
    parent.set(id(4), "payload", Value::bytes({0x00, 0xff}));
    auto child = World::child_of(parent);
    child.set(id(4), "payload", Value::bytes({0x00, 0xff}));
    require(engine::merge::plan_all(child, parent).empty(),
            "equal byte strings created a merge write");
    child.set(id(4), "payload", Value::bytes({}));
    const auto plan = engine::merge::plan_all(child, parent);
    require(plan.writes.size() == 1 && plan.writes.front().value == Value::bytes({}),
            "empty byte string merge became a removal");
    parent.apply(plan);
    require(parent.try_get(id(4), "payload", Key::none()) == Value::bytes({}),
            "applied byte string merge lost the new value");
}
} // namespace

int main() {
    try {
        replay_reuses_only_definitions_and_revalidates_each_value();
        selected_child_wins_only_selected_slots_and_preserves_child();
        tombstones_compare_effective_values_and_second_merge_is_empty();
        duplicate_selection_and_absent_slot_do_not_create_extra_owners();
        selected_reference_imports_only_needed_closure_in_child_creation_order();
        cyclic_references_are_finite_and_new_concept_brings_definitions();
        merge_all_includes_empty_creations_and_ignores_equal_rewrites();
        missing_attachment_or_incompatible_schema_refuses_whole_plan();
        prospective_name_and_inherited_definition_conflicts_refuse();
        reference_target_failure_is_strong_and_no_old_data_scan_is_added();
        selected_type_default_mismatch_is_value_error_but_existing_damage_stays_damage();
        endpoint_and_selection_refusals_are_named();
        writes_are_deterministic_and_core_value_identity_is_preserved();
        byte_string_merge_compares_payloads_and_preserves_empty_values();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
