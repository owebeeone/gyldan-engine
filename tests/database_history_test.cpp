#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/engine/database_history.h>
#include <gyldan/engine/storage.h>
#include <gyldan/engine/unit_metadata.h>

namespace {
using namespace gyldan;
using Base = generations::GenerationStore<>;
using Storage = engine::UnitStorage<Base>;
using Layout = engine::ModelLayout<Storage>;
using View = engine::ModelView<Storage>;
using core::Uuid;
using core::Key;
using core::Value;
using core::ChangeNumber;
using core::LayerChange;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Reason, class Operation>
void refuses(Reason reason, Operation &&operation) {
    try {
        operation();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong real-history refusal");
        return;
    }
    throw std::runtime_error("expected real-history refusal");
}

Uuid id(std::uint16_t number) {
    Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(number >> 8);
    bytes[15] = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

ChangeNumber number(unsigned value) {
    return core::NumericCodec::from_external<ChangeNumber>(value);
}

const Uuid parent_unit_id = id(500), overlay_unit_id = id(501), cow = id(502),
           test_concept_id = id(100), document = id(200), unrelated_instance_id = id(201);

LayerChange point(Uuid layer, unsigned change) {
    return {layer, number(change)};
}

core::PropertyRef slot(Uuid instance, std::string property, Key key = Key::none()) {
    return {instance, std::move(property), std::move(key)};
}

struct Publication {
    Storage::View storage;
    ChangeNumber change;
    std::vector<View::Layer> base;
    std::vector<Uuid> creations;
    std::vector<core::PropertyRef> touched;
};

struct Archive {
    std::map<std::pair<Uuid, ChangeNumber>, std::shared_ptr<const Publication>> points;

    std::shared_ptr<const Publication> get(LayerChange coordinate) const {
        const auto found = points.find({coordinate.handle, coordinate.change});
        if (found == points.end()) {
            throw core::KeyError(core::KeyFault::unknown_change);
        }
        return found->second;
    }

    View::Layer layer(Uuid owner, unsigned change) const {
        return {owner, number(change), get(point(owner, change))->storage};
    }

    void add(Uuid owner, unsigned change, Storage::View storage, std::vector<View::Layer> base,
             std::vector<Uuid> created, std::vector<core::PropertyRef> touched) {
        points.emplace(std::pair{owner, number(change)},
                       std::make_shared<const Publication>(
                           Publication{std::move(storage), number(change), std::move(base),
                                       std::move(created), std::move(touched)}));
    }
};

using Lookup = std::function<std::shared_ptr<const Publication>(LayerChange)>;

struct Unit {
    std::shared_ptr<Base> base = std::make_shared<Base>(generations::SegmentSize::smallest());
    Storage storage{base};
};

struct Fixture {
    Unit parent, child, frozen;
    std::shared_ptr<Archive> archive = std::make_shared<Archive>();
    core::DatabaseIdentity database = core::DatabaseIdentity::create();

    Fixture() {
        auto baseline = parent.storage.begin();
        for (const auto &instance : core::builtins::instances()) {
            Layout::create(*baseline, instance.identity, instance.concept_identity);
            for (const auto &property : instance.properties) {
                Layout::write(*baseline, slot(instance.identity, property.property, property.key),
                              property.value);
            }
        }
        archive->add(parent_unit_id, 0, baseline->commit(), {}, {}, {});
        auto first = parent.storage.begin();
        Layout::create(*first, test_concept_id, core::builtins::concept_id);
        Layout::write(*first, slot(test_concept_id, "name"), Value::string("Document"));
        Layout::create(*first, document, test_concept_id);
        Layout::create(*first, unrelated_instance_id, test_concept_id);
        Layout::write(*first, slot(document, "title"), Value::string("A1"));
        Layout::write(*first, slot(document, "author"), Value::string("Alice"));
        archive->add(parent_unit_id, 1, first->commit(), {},
                     {test_concept_id, document, unrelated_instance_id},
                     {slot(document, "title"), slot(document, "author")});
        auto noise = parent.storage.begin();
        Layout::write(*noise, slot(unrelated_instance_id, "noise"), Value::string("A2"));
        archive->add(parent_unit_id, 2, noise->commit(), {}, {},
                     {slot(unrelated_instance_id, "noise")});
        auto author = parent.storage.begin();
        Layout::write(*author, slot(document, "author"), Value::string("Bob"));
        archive->add(parent_unit_id, 3, author->commit(), {}, {}, {slot(document, "author")});
        archive->add(overlay_unit_id, 0, child.storage.latest(),
                     {archive->layer(parent_unit_id, 1)}, {}, {});
        auto title = child.storage.begin();
        Layout::write(*title, slot(document, "title"), Value::string("B1"));
        archive->add(overlay_unit_id, 1, title->commit(), {archive->layer(parent_unit_id, 1)}, {},
                     {slot(document, "title")});
        auto child_noise = child.storage.begin();
        Layout::write(*child_noise, slot(unrelated_instance_id, "noise"), Value::string("B2"));
        archive->add(overlay_unit_id, 2, child_noise->commit(), {archive->layer(parent_unit_id, 3)},
                     {}, {slot(unrelated_instance_id, "noise")});
        auto last = child.storage.begin();
        Layout::write(*last, slot(document, "title"), Value::string("B3"));
        archive->add(overlay_unit_id, 3, last->commit(), {archive->layer(parent_unit_id, 3)}, {},
                     {slot(document, "title")});
        archive->add(cow, 0, frozen.storage.latest(), {archive->layer(parent_unit_id, 1)}, {}, {});
        auto cow_first = frozen.storage.begin();
        Layout::write(*cow_first, slot(document, "title"), Value::string("C1"));
        archive->add(cow, 1, cow_first->commit(), {archive->layer(parent_unit_id, 1)}, {},
                     {slot(document, "title")});
        auto cow_last = frozen.storage.begin();
        Layout::write(*cow_last, slot(document, "title"), Value::string("C2"));
        archive->add(cow, 2, cow_last->commit(), {archive->layer(parent_unit_id, 1)}, {},
                     {slot(document, "title")});
    }

    Lookup lookup() const {
        return [owned = archive](LayerChange coordinate) { return owned->get(coordinate); };
    }

    View overlay() const {
        return View({archive->layer(overlay_unit_id, 3), archive->layer(parent_unit_id, 3)},
                    database);
    }

    View copied() const {
        return View({archive->layer(cow, 2), archive->layer(parent_unit_id, 1)}, database);
    }
};

template <class Cursor> std::vector<LayerChange> sources(Cursor &cursor) {
    std::vector<LayerChange> result;
    while (auto entry = cursor.next()) {
        result.push_back(entry->source_change());
    }
    return result;
}

void repeated_ancestor_history_obeys_the_intermediate_begin_anchor() {
    for (unsigned scenario = 0; scenario != 3; ++scenario) {
        Unit root, frozen, branch, receiver;
        auto archive = std::make_shared<Archive>();
        const auto database = core::DatabaseIdentity::create();
        const auto root_id = id(710), frozen_id = id(711), branch_id = id(712),
                   receiver_id = id(713);
        const engine::UnitDefinition root_definition{root_id, {}, "root"};
        const auto root_graph = [&](unsigned change) {
            return core::Version::compose(point(root_id, change));
        };
        const auto root_one = root_graph(1);
        const engine::UnitDefinition frozen_definition{
            frozen_id, {{root_id, core::HandleMode::cow, root_one}}, "root.1"};
        const auto frozen_zero = frozen_definition.birth();
        const auto frozen_one = engine::capture::at_change(frozen_zero, number(1));
        const engine::UnitDefinition branch_definition{
            branch_id,
            {{root_id, core::HandleMode::overlay, root_one},
             {frozen_id, core::HandleMode::overlay, scenario == 2 ? frozen_one : frozen_zero}},
            "root.2"};
        const auto save = [&](Unit &unit, const engine::UnitDefinition &definition,
                              const core::Version &graph, engine::capture::Frontier prior,
                              std::vector<Uuid> created, std::vector<core::PropertyRef> touched,
                              auto write) {
            auto writer = unit.storage.begin();
            write(*writer);
            const auto owner = graph.layers().front();
            engine::UnitMetadata<Storage>::write(*writer,
                                                 {id(700), definition, owner.change, graph});
            engine::UnitMetadata<Storage>::write_frontier(*writer, prior);
            std::vector<View::Layer> base;
            for (const auto index : engine::capture::precedence(graph)) {
                if (index == graph.graph().nodes.size() - 1) {
                    continue;
                }
                const auto coordinate = graph.layer(index);
                base.push_back({coordinate.handle,
                                coordinate.change,
                                archive->get(coordinate)->storage,
                                {},
                                engine::capture::Subview(graph, index)});
            }
            archive->add(owner.handle,
                         static_cast<unsigned>(core::ChangeNumberCodec::to_external(owner.change)),
                         writer->commit(), std::move(base), std::move(created), std::move(touched));
        };
        save(root, root_definition, root_graph(0), {}, {}, {}, [](auto &writer) {
            for (const auto &instance : core::builtins::instances()) {
                Layout::create(writer, instance.identity, instance.concept_identity);
                for (const auto &property : instance.properties) {
                    Layout::write(writer, slot(instance.identity, property.property, property.key),
                                  property.value);
                }
            }
        });
        save(root, root_definition, root_one, {{root_id, number(0)}}, {test_concept_id, document},
             {slot(document, "x")}, [](auto &writer) {
                 Layout::create(writer, test_concept_id, core::builtins::concept_id);
                 Layout::write(writer, slot(test_concept_id, "name"), Value::string("Document"));
                 Layout::create(writer, document, test_concept_id);
                 Layout::write(writer, slot(document, "x"), Value::string("0"));
             });
        save(frozen, frozen_definition, frozen_zero, {}, {}, {}, [](auto &) {});
        save(frozen, frozen_definition, frozen_one, {{root_id, number(1)}, {frozen_id, number(0)}},
             {}, {slot(document, "x")},
             [](auto &writer) { Layout::write(writer, slot(document, "x"), Value::string("1")); });
        save(branch, branch_definition, branch_definition.birth(), {}, {}, {}, [](auto &) {});
        const auto branch_one =
            core::Version::compose(point(branch_id, 1), {{core::HandleMode::overlay, root_one},
                                                         {core::HandleMode::overlay, frozen_one}});
        if (scenario != 2) {
            save(branch, branch_definition, branch_one,
                 {{branch_id, number(0)}, {root_id, number(1)}, {frozen_id, number(1)}}, {},
                 {slot(document, scenario == 1 ? "x" : "z")}, [&](auto &writer) {
                     Layout::write(writer, slot(document, scenario == 1 ? "x" : "z"),
                                   Value::string(scenario == 1 ? "2" : "unrelated"));
                 });
        }
        save(root, root_definition, root_graph(2), {{root_id, number(1)}}, {},
             {slot(document, "x")}, [&](auto &writer) {
                 Layout::write(writer, slot(document, "x"),
                               Value::string(scenario == 1 ? "1" : "2"));
             });
        const auto live_branch = core::Version::compose(
            point(branch_id, scenario == 2 ? 0u : 1u),
            {{core::HandleMode::overlay, root_graph(2)}, {core::HandleMode::overlay, frozen_one}});
        auto receiver_links =
            std::vector<core::ParentLink>{{branch_id, core::HandleMode::overlay, live_branch},
                                          {root_id, core::HandleMode::overlay, root_graph(2)}};
        if (scenario == 1) {
            std::ranges::reverse(receiver_links);
        }
        const engine::UnitDefinition receiver_definition{receiver_id, receiver_links, "receiver"};
        const auto graph = receiver_definition.birth();
        save(receiver, receiver_definition, graph, {}, {}, {}, [](auto &) {});
        std::vector<View::Layer> layers;
        for (const auto index : engine::capture::precedence(graph)) {
            const auto coordinate = graph.layer(index);
            layers.push_back({coordinate.handle,
                              coordinate.change,
                              archive->get(coordinate)->storage,
                              {},
                              engine::capture::Subview(graph, index)});
        }
        const auto lookup = [archive](LayerChange coordinate) { return archive->get(coordinate); };
        auto cursor = engine::make_property_history(View(std::move(layers), database), lookup,
                                                    slot(document, "x"));
        std::vector<LayerChange> changes;
        std::vector<std::optional<Value>> values;
        std::vector<engine::DatabaseHistoryItem<Storage>> retained;
        std::vector<core::Version> captures;
        while (auto entry = cursor.next()) {
            changes.push_back(entry->source_change());
            values.push_back(entry->state().value());
            retained.push_back(entry->state());
            captures.push_back(entry->state().version());
            if (scenario == 1 && entry->source_change() == point(root_id, 2)) {
                require(entry->state().version().layers() ==
                            std::vector{point(receiver_id, 0), point(root_id, 2),
                                        point(branch_id, 0), point(root_id, 1),
                                        point(frozen_id, 0)},
                        "direct first occurrence advanced another branch past its Begin anchor");
            }
            if (entry->source_change() == point(frozen_id, 1)) {
                require(entry->state().version().layers() ==
                                std::vector{point(receiver_id, 0), point(branch_id, 0),
                                            point(root_id, 1), point(frozen_id, 1)} &&
                            !entry->state().try_get("z"),
                        "history state bypassed the intermediate Begin capture");
            }
        }
        if (scenario == 1) {
            require(changes == std::vector{point(root_id, 2), point(root_id, 1)} &&
                        values == std::vector{std::optional(Value::string("1")),
                                              std::optional(Value::string("0"))},
                    "direct first occurrence was blocked by another branch's anchor");
        } else {
            require(
                changes == std::vector{point(root_id, 2), point(frozen_id, 1), point(root_id, 1)} &&
                    values == std::vector{std::optional(Value::string("2")),
                                          std::optional(Value::string("1")),
                                          std::optional(Value::string("0"))},
                "repeated ancestor history skipped the intermediate Begin or birth anchor");
        }
        save(root, root_definition, root_graph(3), {{root_id, number(2)}}, {},
             {slot(document, "x")}, [](auto &writer) {
                 Layout::write(writer, slot(document, "x"), Value::string("later"));
             });
        for (std::size_t i = 0; i < retained.size(); ++i) {
            require(retained[i].value() == values[i] && retained[i].version() == captures[i],
                    "later ancestor publication retargeted a retained history entry");
        }
    }
}

void actual_generations_storage_projects_mixed_history_and_cow_cutoffs() {
    Fixture fixture;
    auto cursor = engine::make_instance_history(fixture.overlay(), fixture.lookup(), document);
    auto newest = cursor.next();
    require(newest && newest->source_change() == point(overlay_unit_id, 3) &&
                newest->state().try_get("title") == Value::string("B3") &&
                newest->state().try_get("author") == Value::string("Bob"),
            "latest real stored item state is wrong");
    auto parent = cursor.next();
    require(parent && parent->source_change() == point(parent_unit_id, 3) &&
                parent->state().try_get("title") == Value::string("B1") &&
                parent->state().try_get("author") == Value::string("Bob"),
            "actual stored roots did not reconstruct parent_unit_id mixed view");
    auto child = cursor.next();
    require(child && child->source_change() == point(overlay_unit_id, 1) &&
                child->state().try_get("author") == Value::string("Alice"),
            "non-touching checkpoint bases were skipped");
    auto creation = cursor.next();
    require(creation && creation->source_change() == point(parent_unit_id, 1) &&
                creation->state().version().layers().size() == 1 &&
                creation->state().concept_uuid() == test_concept_id && !cursor.next(),
            "pre-child creation was not an ancestor-only projection");
    auto copied = engine::make_instance_history(fixture.copied(), fixture.lookup(), document);
    require(sources(copied) == std::vector{point(cow, 2), point(cow, 1), point(parent_unit_id, 1)},
            "actual storage COW history crossed its recorded cutoff");
}

void core_convenience_history_uses_all_anchors_and_preserves_ascending_legacy_order() {
    Fixture fixture;
    require(engine::history_last_change(fixture.overlay(), fixture.lookup(), document) ==
                point(overlay_unit_id, 3),
            "Core last_change missed parent_unit_id local override");
    require(engine::history_change_before(fixture.overlay(), fixture.lookup(), document,
                                          point(overlay_unit_id, 2)) == point(parent_unit_id, 3),
            "nontouching local anchor was clamped to an item event or lost parent chronology");
    require(engine::history_change_before(fixture.overlay(), fixture.lookup(), document,
                                          point(parent_unit_id, 3)) == point(overlay_unit_id, 1),
            "qualified parent anchor was reinterpreted as parent_unit_id local number");
    require(!engine::history_change_before(fixture.overlay(), fixture.lookup(), document,
                                           point(parent_unit_id, 1)),
            "history continued before object creation");
    const auto selected = engine::history_changes_touching(
        fixture.overlay(), fixture.lookup(),
        {slot(document, "title"), slot(document, "author"), slot(document, "title")});
    require(selected == std::vector{point(parent_unit_id, 1), point(overlay_unit_id, 1),
                                    point(parent_unit_id, 3), point(overlay_unit_id, 3)},
            "legacy changes_touching order/deduplication changed");
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        static_cast<void>(engine::history_change_before(fixture.copied(), fixture.lookup(),
                                                        document, point(parent_unit_id, 3)));
    });
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        static_cast<void>(engine::history_change_before(fixture.overlay(), fixture.lookup(),
                                                        document, point(id(900), 1)));
    });
    refuses<core::KeyError>(core::KeyFault::unknown_instance, [&] {
        static_cast<void>(
            engine::history_last_change(fixture.overlay(), fixture.lookup(), id(999)));
    });
}

void actual_tombstones_and_hidden_parent_writes_keep_exact_property_history() {
    Fixture fixture;
    auto parent = fixture.parent.storage.begin();
    Layout::write(*parent, slot(document, "title"), Value::string("hidden"));
    fixture.archive->add(parent_unit_id, 4, parent->commit(), {}, {}, {slot(document, "title")});
    auto remove = fixture.child.storage.begin();
    Layout::write(*remove, slot(document, "title"), std::nullopt);
    Layout::write(*remove, slot(document, "title", Key::text("entry")), Value::null());
    fixture.archive->add(overlay_unit_id, 4, remove->commit(),
                         {fixture.archive->layer(parent_unit_id, 4)}, {},
                         {slot(document, "title"), slot(document, "title", Key::text("entry"))});
    const View captured(
        {fixture.archive->layer(overlay_unit_id, 4), fixture.archive->layer(parent_unit_id, 4)},
        fixture.database);
    auto cursor =
        engine::make_property_history(captured, fixture.lookup(), slot(document, "title"));
    const auto tombstone = cursor.next();
    require(tombstone && tombstone->source_change() == point(overlay_unit_id, 4) &&
                !tombstone->state().present() && !tombstone->state().value(),
            "stored tombstone was mistaken for null or cursor exhaustion");
    require(sources(cursor) == std::vector{point(overlay_unit_id, 3), point(overlay_unit_id, 1),
                                           point(parent_unit_id, 1)},
            "hidden parent write escaped exact-slot history");
    auto keyed = engine::make_property_history(captured, fixture.lookup(),
                                               slot(document, "title", Key::text("entry")));
    const auto explicit_null = keyed.next();
    require(explicit_null && explicit_null->state().present() &&
                explicit_null->state().value() == Value::null() && !keyed.next(),
            "keyed explicit null became scalar absence or inherited another entry");
}

struct Guard final : core::ViewGuard {
    bool open = true;

    void check() const override {
        if (!open) {
            throw core::StateError(core::StateFault::closed_handle);
        }
    }
};

void pins_pending_and_guards_are_connected_to_real_stored_history() {
    using Cursor = decltype(engine::make_instance_history(std::declval<View>(),
                                                          std::declval<Lookup>(), document));
    std::optional<typename Cursor::Entry> retained;
    std::weak_ptr<Archive> pinned;
    auto guard = std::make_shared<Guard>();
    {
        Fixture fixture;
        pinned = fixture.archive;
        auto cursor =
            engine::make_instance_history(fixture.overlay(), fixture.lookup(), document, guard);
        retained = cursor.next();
        auto next = fixture.parent.storage.begin();
        Layout::write(*next, slot(document, "author"), Value::string("Later"));
        fixture.archive->add(parent_unit_id, 4, next->commit(), {}, {}, {slot(document, "author")});
        require(sources(cursor) == std::vector{point(parent_unit_id, 3), point(overlay_unit_id, 1),
                                               point(parent_unit_id, 1)},
                "real publication appended after capture retargeted history");
        engine::PendingDelta pending;
        pending = pending.with_instance(id(900), test_concept_id)
                      .with_slot(slot(id(900), "title"), Value::string("pending"));
        const View staged(fixture.overlay().layers(), fixture.database,
                          std::make_shared<const engine::PendingDelta>(pending), id(901));
        refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
            static_cast<void>(engine::history_last_change(staged, fixture.lookup(), id(900)));
        });
        auto pending_history = engine::make_instance_history(staged, fixture.lookup(), id(900));
        require(!pending_history.next(), "pending-only creation invented committed history");
    }
    require(!pinned.expired() && retained->state().try_get("title") == Value::string("B3"),
            "owned historical item lost actual storage pins");
    guard->open = false;
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { static_cast<void>(retained->state().try_get("title")); });
    retained.reset();
    require(pinned.expired(), "historical entry leaked its archive after release");
}

void local_transaction_navigation_and_initial_baseline_are_not_item_events() {
    Fixture fixture;
    auto cursor = engine::make_instance_history(fixture.overlay(), fixture.lookup(), document);
    const auto &capture = cursor.captured_reader();
    using Traits = engine::DatabaseHistoryTraits<Storage>;
    require(engine::previous_transaction<Traits>(capture, point(overlay_unit_id, 3)) ==
                    point(overlay_unit_id, 2) &&
                engine::next_transaction<Traits>(capture, point(overlay_unit_id, 1)) ==
                    point(overlay_unit_id, 2),
            "local navigation filtered nontouching transactions");
    require(!engine::previous_transaction<Traits>(capture, point(overlay_unit_id, 1)),
            "local transaction navigation crossed into parent_unit_id parent");
    const View initial({fixture.archive->layer(parent_unit_id, 0)}, fixture.database);
    auto guard = std::make_shared<Guard>();
    auto baseline_history =
        engine::make_instance_history(initial, fixture.lookup(), core::builtins::concept_id, guard);
    require(!baseline_history.next(),
            "direct baseline was reported as parent_unit_id synthetic transaction");
    guard->open = false;
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { static_cast<void>(baseline_history.next()); });
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        static_cast<void>(
            engine::history_last_change(initial, fixture.lookup(), core::builtins::concept_id));
    });
}

void adopted_publications_scan_indexed_selectors_without_hydration() {
    struct AdoptedPublication {
        Storage::View storage;
        ChangeNumber change;
        std::vector<View::Layer> base;
        std::vector<Uuid> creations;
        std::vector<core::PropertyRef> touched;
        bool lazy_history = true;
        std::shared_ptr<unsigned> reads = std::make_shared<unsigned>(0);

        engine::UnitHistoryMetadata history_metadata() const {
            ++*reads;
            return engine::UnitMetadata<Storage>::history_metadata(storage);
        }
    };

    using Points = std::map<ChangeNumber, std::shared_ptr<const AdoptedPublication>>;
    const auto points = std::make_shared<Points>();
    Unit unit;
    const auto save = [&](unsigned change, auto &&write, engine::UnitHistoryMetadata selectors) {
        auto writer = unit.storage.begin();
        write(*writer);
        const engine::UnitDescriptor descriptor{
            id(700),        {parent_unit_id, {}, "main"},
            number(change), core::Version::compose({parent_unit_id, number(change)}),
            false,          engine::ChildOrdinal::first()};
        engine::UnitMetadata<Storage>::write(*writer, descriptor, selectors);
        points->emplace(number(change),
                        std::make_shared<const AdoptedPublication>(
                            AdoptedPublication{writer->commit(), number(change), {}, {}, {}}));
    };
    save(0, [](auto &) {}, {});
    save(1,
         [](auto &writer) {
             for (const auto &builtin : core::builtins::instances()) {
                 Layout::create(writer, builtin.identity, builtin.concept_identity);
                 for (const auto &property : builtin.properties) {
                     Layout::write(writer, slot(builtin.identity, property.property, property.key),
                                   property.value);
                 }
             }
         },
         {});
    save(2,
         [](auto &writer) {
             Layout::create(writer, test_concept_id, core::builtins::concept_id);
             Layout::create(writer, document, test_concept_id);
             Layout::write(writer, slot(document, "title"), Value::string("created"));
         },
         {{test_concept_id, document}, {slot(document, "title")}});
    save(3,
         [](auto &writer) {
             Layout::write_store(writer, "noise", Key::none(), Value::string("unrelated"));
         },
         {});
    engine::UnitHistoryMetadata selectors;
    for (unsigned i = 0; i != 512; ++i) {
        selectors.touched.push_back(
            slot(unrelated_instance_id, "noise", Key::text(std::to_string(i))));
    }
    selectors.touched.push_back(slot(document, "title"));
    save(4,
         [](auto &writer) {
             Layout::write(writer, slot(document, "title"), Value::string("changed"));
         },
         std::move(selectors));
    auto lookup = [points](LayerChange coordinate) {
        if (coordinate.handle != parent_unit_id) {
            throw core::KeyError(core::KeyFault::unknown_change);
        }
        return points->at(coordinate.change);
    };
    const View view({{parent_unit_id, number(4), points->at(number(4))->storage}},
                    core::DatabaseIdentity::create());
    auto cursor = engine::make_instance_history(view, lookup, document);
    auto copy = cursor;
    for (const auto &[change, publication] : *points) {
        static_cast<void>(change);
        require(*publication->reads == 0,
                "history construction eagerly decoded adopted selector lists");
    }
    require(sources(cursor) == std::vector{point(parent_unit_id, 4), point(parent_unit_id, 2)} &&
                sources(copy) == std::vector{point(parent_unit_id, 4), point(parent_unit_id, 2)},
            "lazy indexed checkpoint metadata changed history membership/order");
    auto property = engine::make_property_history(view, lookup, slot(document, "title"));
    require(sources(property) == std::vector{point(parent_unit_id, 4), point(parent_unit_id, 2)},
            "point history missed a selector beyond the first block");
    for (const auto &[change, publication] : *points) {
        static_cast<void>(change);
        require(*publication->reads == 0, "point history hydrated complete selector lists");
    }
}
} // namespace

int main() {
    try {
        repeated_ancestor_history_obeys_the_intermediate_begin_anchor();
        actual_generations_storage_projects_mixed_history_and_cow_cutoffs();
        core_convenience_history_uses_all_anchors_and_preserves_ascending_legacy_order();
        actual_tombstones_and_hidden_parent_writes_keep_exact_property_history();
        pins_pending_and_guards_are_connected_to_real_stored_history();
        local_transaction_navigation_and_initial_baseline_are_not_item_events();
        adopted_publications_scan_indexed_selectors_without_hydration();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
