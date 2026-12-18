#include <iostream>
#include <stdexcept>
#include <gyldan/base/uuid_source.h>
#include <gyldan/core/graph.h>
#include <gyldan/engine/database.h>

namespace {
using namespace gyldan;

struct Factory {
    using Provider = generations::GenerationStore<generations::HeapSegments>;
    using Storage = engine::UnitStorage<Provider>;

    Storage make(core::Uuid) const {
        return Storage(std::make_shared<Provider>());
    }
};

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Book {
    core::Uuid concept_id;
    core::Uuid instance;
    core::ChangeNumber created;
};

Book populate(core::Handle &handle) {
    handle.start_transaction();
    const std::vector<core::InitialProperty> definition{
        {"property_type", core::Key::none(), core::Value::string("string")}};
    const auto title = handle.create_instance(core::builtins::property_id, "title", definition);
    const auto author = handle.create_instance(core::builtins::property_id, "author", definition);
    const auto concept_id = handle.create_instance(core::builtins::concept_id, "Book");
    handle.set(concept_id, "properties", core::Key::text("title"), core::Value::reference(title));
    handle.set(concept_id, "properties", core::Key::text("author"), core::Value::reference(author));
    const auto book = handle.create_instance(
        concept_id, "",
        {{"title", core::Key::none(), core::Value::string("original")},
         {"author", core::Key::none(), core::Value::string("first author")}});
    return {concept_id, book, handle.commit()};
}

void public_mixed_history_is_bidirectional_and_owned() {
    engine::BasicDatabase<Factory> database(
        core::Uuid::parse("12345678-0000-4000-8000-000000000001"), Factory{});
    auto storage = database.open(base::CountingUuidSource{});
    auto parent = storage->get_handle("main");
    const auto book = populate(parent);
    auto child = parent.create_handle(core::HandleMode::overlay);
    auto cow = parent.create_handle(core::HandleMode::cow);
    child.start_transaction();
    child.set(book.instance, "title", core::Key::none(), core::Value::string("child title one"));
    const auto first = child.commit();
    parent.start_transaction();
    parent.set(book.instance, "author", core::Key::none(), core::Value::string("second author"));
    const auto author = parent.commit();
    child.start_transaction();
    child.set(book.instance, "title", core::Key::none(), core::Value::string("child title two"));
    const auto second = child.commit();
    // Every delivered coordinate remains a valid edit precondition.
    // An update outside the projected fields must still invalidate a summary.
    auto ids = std::make_shared<core::graph::Node>();
    ids->items.push_back({book.instance, {}});
    const core::graph::Selection summary{{{"book", ids, core::graph::Detail::summary}},
                                         {{"Book", {"title"}}}};
    const core::graph::Selection full{{{"book", ids, core::graph::Detail::full}}, {}};
    const auto snapshot = child.fixed();
    const auto tracked = core::graph::evaluate_tracked(snapshot, summary);
    using Coordinates = std::vector<core::LayerChange>;
    const Coordinates expected{{child.uuid(), second}, {parent.uuid(), author}};
    require(tracked.result.records.at(book.instance).changes == expected,
            "summary lost a local or inherited change");
    require(core::graph::evaluate(cow, full).records.at(book.instance).changes ==
                Coordinates{{parent.uuid(), book.created}},
            "full projection crossed the copy-on-write cutoff");
    require(core::graph::evaluate(child.at(first), full).records.at(book.instance).changes ==
                Coordinates{{child.uuid(), first}, {parent.uuid(), book.created}},
            "historical projection crossed its captured frontier");

    auto history = child.instance_history(book.instance);
    const auto latest = history.current();
    require(latest && latest->source == core::LayerChange{child.uuid(), second},
            "latest title provenance wrong");
    require(history.previous(), "parent author event missing");
    const auto mixed = history.current();
    require(mixed && mixed->source == core::LayerChange{parent.uuid(), author},
            "parent author ordering wrong");
    require(mixed->state.get("title") == core::Value::string("child title one"),
            "parent event lost child title override");
    require(mixed->state.get("author") == core::Value::string("second author"),
            "parent event missing effective author");
    require(mixed->state.instance_uuid() == book.instance &&
                mixed->state.concept_uuid() == book.concept_id,
            "snapshot identity wrong");
    require(mixed->state.reading("title").definition.has_value(),
            "snapshot schema reading unavailable");
    require(history.previous() &&
                history.current()->source == core::LayerChange{child.uuid(), first},
            "earlier local title missing");
    require(history.previous() &&
                history.current()->source == core::LayerChange{parent.uuid(), book.created},
            "creation missing");
    require(!history.previous() && history.current()->source.change == book.created,
            "begin boundary moved");
    require(history.next() && history.current()->source.change == first,
            "forward local navigation wrong");
    require(history.next() && history.current()->source.change == author,
            "forward parent navigation wrong");
    require(history.next() && history.current()->source.change == second && !history.next(),
            "present boundary wrong");

    auto title_history = child.property_history({book.instance, "title", core::Key::none()});
    require(title_history.previous() &&
                title_history.current()->source == core::LayerChange{child.uuid(), first},
            "title history included unrelated author event");
    auto cow_history = cow.instance_history(book.instance);
    require(cow_history.current()->source == core::LayerChange{parent.uuid(), book.created} &&
                !cow_history.previous(),
            "COW history advanced parent cutoff");
    require(child.previous_transaction(second) == core::LayerChange{child.uuid(), first},
            "local previous crossed handles");
    require(!child.previous_transaction(first), "initial local state became a transaction");
    require(child.next_transaction(core::ChangeNumber::before_first()) ==
                core::LayerChange{child.uuid(), first},
            "local next omitted first change");

    parent.start_transaction();
    parent.set(book.instance, "author", core::Key::none(), core::Value::string("later author"));
    const auto later = parent.commit();
    const auto advanced = core::graph::advance(child, summary, {}, tracked);
    require(advanced.delta.updated.at(book.instance).changes ==
                Coordinates{{child.uuid(), second}, {parent.uuid(), later}},
            "unprojected property write failed to advance the precondition");
    require(core::graph::evaluate(snapshot, full).records.at(book.instance).changes == expected,
            "fixed projection changed after a newer write");
    require(history.current()->state.get("author") == core::Value::string("second author"),
            "later commit retargeted captured cursor");
    storage.reset();
    bool refused = false;
    try {
        static_cast<void>(mixed->state.get("title"));
    } catch (const core::StateError &) {
        refused = true;
    }
    require(refused, "snapshot skipped closed-session guard");
}

void graph_history_preserves_inherited_creations_and_local_removals() {
    engine::BasicDatabase<Factory> database(
        core::Uuid::parse("12345678-0000-4000-8000-000000000002"), Factory{});
    auto storage = database.open(base::CountingUuidSource{});
    auto parent = storage->get_handle("main");
    const auto book = populate(parent);
    auto child = parent.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    const auto empty = child.create_instance(book.concept_id, "");
    const auto created = child.commit();
    const auto inherited = child.fixed();
    child.start_transaction();
    child.remove(book.instance, "title", core::Key::none());
    const auto removed = child.commit();

    auto ids = std::make_shared<core::graph::Node>();
    ids->items.push_back({book.instance, {}});
    ids->items.push_back({empty, {}});
    const core::graph::Selection full{{{"books", ids, core::graph::Detail::full}}, {}};
    const auto before = core::graph::evaluate(inherited, full);
    const auto after = core::graph::evaluate(child.fixed(), full);
    using Coordinates = std::vector<core::LayerChange>;
    const Coordinates parent_creation{{parent.uuid(), book.created}};
    const Coordinates child_then_parent{{child.uuid(), removed}, {parent.uuid(), book.created}};
    require(before.records.at(book.instance).changes == parent_creation,
            "inherited record acquired a child change");
    require(before.records.at(empty).changes == Coordinates{{child.uuid(), created}},
            "creation without any property writes lost its change");
    require(after.records.at(book.instance).changes == child_then_parent,
            "a locally removed property did not report its last write");
}
} // namespace

int main() {
    try {
        public_mixed_history_is_bidirectional_and_owned();
        graph_history_preserves_inherited_creations_and_local_removals();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
