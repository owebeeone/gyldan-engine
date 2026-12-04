#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <gyldan/engine/model_view.h>

namespace {
using namespace gyldan;
using Base = generations::GenerationStore<>;
using Storage = engine::UnitStorage<Base>;
using Layout = engine::ModelLayout<Storage>;
using View = engine::ModelView<Storage>;
using core::Uuid;
using core::Key;
using core::Value;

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

Value integer(int value) {
    return Value::integer(core::NumericCodec::integer(value));
}

Key index(int value) {
    return Key::integer(core::BigInt::from_int64(value));
}

core::PropertyRef slot(Uuid instance, std::string name, Key key = Key::none()) {
    return {instance, std::move(name), std::move(key)};
}

void write(Storage::Writer &writer, Uuid instance, std::string name, Value value,
           Key key = Key::none()) {
    Layout::write(writer, slot(instance, std::move(name), std::move(key)), value);
}

struct Unit {
    std::shared_ptr<Base> base = std::make_shared<Base>(generations::SegmentSize::smallest());
    Storage storage{base};
};

void concept_type(Storage::Writer &writer, Uuid identity, std::string name) {
    Layout::create(writer, identity, core::builtins::concept_id);
    write(writer, identity, "name", Value::string(std::move(name)));
}

void definition(Storage::Writer &writer, Uuid identity, std::string name, core::PropertyType type) {
    Layout::create(writer, identity, core::builtins::property_id);
    write(writer, identity, "name", Value::string(std::move(name)));
    write(writer, identity, "property_type", Value::string(std::string(core::type_name(type))));
}

Storage::View baseline(Unit &unit) {
    auto writer = unit.storage.begin();
    for (const auto &instance : core::builtins::instances()) {
        Layout::create(*writer, instance.identity, instance.concept_identity);
        for (const auto &property : instance.properties) {
            Layout::write(*writer, slot(instance.identity, property.property, property.key),
                          property.value);
        }
    }
    concept_type(*writer, id(1), "Thing");
    definition(*writer, id(2), "number", core::PropertyType::number);
    write(*writer, id(1), "properties", Value::reference(id(2)), Key::text("number"));
    definition(*writer, id(9), "ref", core::PropertyType::concept_instance);
    write(*writer, id(1), "properties", Value::reference(id(9)), Key::text("ref"));
    concept_type(*writer, id(7), "Derived");
    write(*writer, id(7), "extends", Value::reference(id(1)), Key::text(id(1).text()));
    Layout::create(*writer, id(8), id(7));
    write(*writer, id(8), "number", integer(8));
    Layout::create(*writer, id(3), id(1));
    write(*writer, id(3), "number", integer(3));
    Layout::create(*writer, id(6), id(1));
    write(*writer, id(6), "number", integer(6));
    return writer->commit();
}

View single(Storage::View view, const core::DatabaseIdentity &database) {
    return View({{id(500), core::ChangeNumber::before_first(), std::move(view)}}, database);
}

void real_storage_baseline_and_schema_round_trip() {
    Unit unit;
    const auto database = core::DatabaseIdentity::create();
    const auto first = baseline(unit);
    const auto view = single(first, database);
    require(view.concept_of(id(3)) == id(1), "instance concept not found in indexed row");
    require(view.try_get(id(3), "number") == integer(3), "value not read from indexed slot");
    require(engine::schema::concept_is_a(view, id(7), id(1)),
            "stored transitive schema unavailable");
    const auto property = engine::schema::property_definition(view, id(7), "number");
    require(property && property->definition == id(2),
            "inherited definition not resolved from canonical IDs");
    require(view.instances_of(id(1)) == std::vector<Uuid>{id(3), id(6), id(8)},
            "concept grouping used global instance order");
    Storage reopened(unit.base);
    const auto fresh = single(reopened.latest(), database);
    require(fresh.try_get(id(8), "number") == integer(8),
            "reopened view depended on process model caches");
    require(fresh.view_identity().database == database &&
                fresh.view_identity().version.layers().size() == 1,
            "captured identity incomplete");
}

void independent_unit_local_ids_and_tombstones_obey_layer_precedence() {
    Unit parent, child;
    auto parent_first = baseline(parent);
    auto update = parent.storage.begin();
    write(*update, id(3), "number", integer(11), Key::flag(false));
    write(*update, id(3), "number", integer(12), index(1));
    write(*update, id(3), "number", integer(13), Key::real(1.0));
    write(*update, id(3), "number", integer(14), Key::text("1"));
    parent_first = update->commit();
    auto writer = child.storage.begin();
    // Force identical logical UUIDs/names to acquire different local ordinals.
    const std::string noise = "not a model pool entry";
    (void)writer->intern(std::as_bytes(std::span(noise.data(), noise.size())));
    Layout::write(*writer, slot(id(3), "number", Key::flag(false)), std::nullopt);
    write(*writer, id(3), "number", integer(20));
    write(*writer, id(3), "number", integer(15), Key::flag(true));
    Layout::create(*writer, id(4), id(1));
    write(*writer, id(4), "ref", Value::reference(id(3)));
    const auto child_first = writer->commit();
    const auto database = core::DatabaseIdentity::create();
    const View view({{id(501), core::ChangeNumber::first(), child_first},
                     {id(500), core::ChangeNumber::first(), parent_first}},
                    database);
    require(Layout::find_uuid(parent_first, id(3)) != Layout::find_uuid(child_first, id(3)),
            "test did not vary unit IDs");
    require(view.concept_of(id(3)) == id(1) && view.concept_of(id(4)) == id(1),
            "layer-local IDs escaped unit ownership");
    require(view.try_get(id(3), "number") == integer(20), "child scalar failed to shadow parent");
    require(!view.try_get(id(3), "number", Key::flag(false)),
            "child tombstone failed to hide parent");
    require(view.try_get(id(4), "ref") == Value::reference(id(3)),
            "reference intern ID resolved in wrong unit");
    require(view.keys(id(3), "number") ==
                std::vector<Key>{Key::flag(true), index(1), Key::real(1.0), Key::text("1")},
            "key kinds/removals/order leaked across layers");
    require(view.own_creations() == std::vector<Uuid>{id(4)},
            "inherited override became a local creation");
    require(view.instances_of(id(1)) == std::vector<Uuid>{id(4), id(3), id(6), id(8)},
            "nearest-layer creation presentation is wrong");
    require(view.own_slots(id(3)).size() == 3, "local tombstone not included in merge selectors");
}

void pending_views_keep_old_roots_and_creation_order_without_snapshots() {
    Unit unit;
    const auto first = baseline(unit);
    const auto database = core::DatabaseIdentity::create();
    engine::PendingDelta delta;
    delta = delta.with_instance(id(5), id(1));
    delta = delta.with_slot(slot(id(5), "number"), integer(50));
    delta = delta.with_slot(slot(id(3), "number"), std::nullopt);
    auto captured = std::make_shared<const engine::PendingDelta>(delta);
    const View first_pending({{id(500), core::ChangeNumber::before_first(), first}}, database,
                             captured, id(700));
    delta = delta.with_slot(slot(id(5), "number"), integer(51));
    delta = delta.with_instance(id(10), id(1));
    const View second_pending({{id(500), core::ChangeNumber::before_first(), first}}, database,
                              std::make_shared<const engine::PendingDelta>(delta), id(701));
    require(first_pending.try_get(id(5), "number") == integer(50) &&
                second_pending.try_get(id(5), "number") == integer(51),
            "later pending mutation changed captured trie root");
    require(!first_pending.try_get(id(3), "number"),
            "pending tombstone did not mask committed value");
    require(first_pending.instances_of(id(1)) == std::vector<Uuid>{id(3), id(6), id(5), id(8)},
            "pending creation not last within concept");
    require(second_pending.instances_of(id(1)) ==
                std::vector<Uuid>{id(3), id(6), id(5), id(10), id(8)},
            "pending reverse-chain ordering lost");
    require(first_pending.view_identity().pending_revision == id(700) &&
                second_pending.view_identity().pending_revision == id(701),
            "pending identities conflated");
    const auto committed = first_pending.committed();
    require(committed.try_get(id(3), "number") == integer(3) &&
                !committed.view_identity().pending_revision,
            "committed class view retained pending state");
    refuses<core::KeyError>(core::KeyFault::unknown_instance, [&] { committed.concept_of(id(5)); });
    require(!delta.without_slot(slot(id(3), "number")).slots.empty(),
            "without_slot damaged unrelated pending edits");
}

void interned_reference_cells_and_binary_names_have_canonical_layout() {
    Unit unit;
    const auto first = baseline(unit);
    auto writer = unit.storage.begin();
    write(*writer, id(3), "ref", Value::reference(id(6)));
    const std::string binary_name("n\0ame", 5);
    write(*writer, id(3), binary_name, Value::string(std::string("v\0alue", 6)),
          Key::text(std::string("k\0ey", 4)));
    write(*writer, id(3), "payload", Value::bytes({0x00, 0x80, 0xff}));
    write(*writer, id(6), "payload", Value::bytes({}));
    const auto second = writer->commit();
    const auto owner = *Layout::find_uuid(second, id(3));
    const auto property = *Layout::find_name(second, "ref");
    const auto key = Layout::slot_key(owner, property, Key::none());
    const auto reference = second.get(engine::model_detail::storage_bytes(key));
    require(reference && reference->size() == 9 && reference->front() == std::byte{3},
            "reference cell duplicated logical UUID bytes");
    const auto target_id = engine::InternIdCodec::from_external(
        engine::model_detail::word(engine::model_detail::model_bytes(*reference).subspan(1)));
    require(Layout::uuid(second, target_id) == id(6), "reference local ID lost canonical UUID");
    const auto view = single(second, core::DatabaseIdentity::create());
    require(view.try_get(id(3), binary_name, Key::text(std::string("k\0ey", 4))) ==
                Value::string(std::string("v\0alue", 6)),
            "binary property/key/value was truncated");
    Storage reopened(unit.base);
    const auto reopened_view = single(reopened.latest(), core::DatabaseIdentity::create());
    require(reopened_view.try_get(id(3), "payload") == Value::bytes({0x00, 0x80, 0xff}) &&
                reopened_view.try_get(id(6), "payload") == Value::bytes({}) &&
                !reopened_view.try_get(id(8), "payload"),
            "reopened byte strings lost content or collapsed with an absent slot");
    require(!single(first, core::DatabaseIdentity::create()).try_get(id(3), "ref"),
            "new cell changed held generation");
}

void held_generations_and_deduplication_preserve_original_layer_place() {
    Unit parent, child;
    const auto parent_first = baseline(parent);
    auto writer = child.storage.begin();
    Layout::create(*writer, id(4), id(1));
    write(*writer, id(4), "number", integer(4));
    const auto child_first = writer->commit();
    const auto database = core::DatabaseIdentity::create();
    const View held({{id(501), core::ChangeNumber::first(), child_first},
                     {id(500), core::ChangeNumber::before_first(), parent_first}},
                    database);
    auto merged = parent.storage.begin();
    Layout::create(*merged, id(4), id(1));
    write(*merged, id(4), "number", integer(40));
    const auto parent_second = merged->commit();
    const View latest({{id(501), core::ChangeNumber::first(), child_first},
                       {id(500), core::ChangeNumber::first(), parent_second}},
                      database);
    require(latest.instances_of(id(1)) == std::vector<Uuid>{id(4), id(3), id(6), id(8)},
            "duplicate identity moved to parent's append place");
    require(latest.try_get(id(4), "number") == integer(4) &&
                held.try_get(id(3), "number") == integer(3),
            "held/mixed captured read rebound");
    require(Layout::own_creations(parent_second).back() == id(4),
            "destination-introduced identity did not append");
}

void damage_and_normal_absence_have_named_distinct_results() {
    Unit unit;
    const auto first = baseline(unit);
    const auto view = single(first, core::DatabaseIdentity::create());
    refuses<core::KeyError>(core::KeyFault::unknown_instance,
                            [&] { view.try_get(id(99), "number"); });
    refuses<core::ValueError>(core::ValueFault::empty_property_name,
                              [&] { view.try_get(id(3), ""); });
    require(!view.try_get(id(3), "not defined"), "raw read required property still be defined");
    auto writer = unit.storage.begin();
    const auto owner = Layout::intern_uuid(*writer, id(3));
    const auto property = Layout::intern_name(*writer, "number");
    const auto key = Layout::slot_key(owner, property, Key::none());
    const base::Bytes invalid{255};
    writer->put(engine::model_detail::storage_bytes(key),
                engine::model_detail::storage_bytes(invalid));
    const auto bad = writer->commit();
    const auto damaged = single(bad, core::DatabaseIdentity::create());
    refuses<base::Damaged>(base::Damage::unknown_kind, [&] { damaged.try_get(id(3), "number"); });
    require(view.try_get(id(3), "number") == integer(3),
            "damaged successor affected held valid view");
}
} // namespace

int main() {
    try {
        real_storage_baseline_and_schema_round_trip();
        independent_unit_local_ids_and_tombstones_obey_layer_precedence();
        pending_views_keep_old_roots_and_creation_order_without_snapshots();
        interned_reference_cells_and_binary_names_have_canonical_layout();
        held_generations_and_deduplication_preserve_original_layer_place();
        damage_and_normal_absence_have_named_distinct_results();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
