#include <barrier>
#include <cstddef>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <source_location>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/engine/database.h>

namespace gyldan::engine::detail {
struct MigrationFixtureAccess {
    template <class Engine>
    static bool latest_history_is_lazy(const Engine &engine, core::ChangeNumber change) {
        const auto &point = engine.state_->root->history.back();
        return point->change == change && point->lazy_history &&
               point->creations.capacity() == 0 && point->touched.capacity() == 0;
    }

    template <class Engine, class Journal>
    static std::pair<core::Uuid, core::Uuid>
    store_conversion(Engine &engine, Journal journal, core::Uuid subject,
                     const core::PythonMigrationScript &script) {
        auto session = engine.make_session(base::CountingUuidSource{}, std::move(journal));
        auto unit = session->database->root;
        const auto handle = session->root(unit->label);
        const auto endpoint = session->endpoint(unit, {});
        const auto view = session->read(unit, *endpoint);
        using View = std::remove_cvref_t<decltype(view)>;
        auto graph = migration::capture_graph(view, view.visible_concepts());
        const auto prepared = handle.prepare_schema_change(
            {subject, "increment_payload", {*migration::descriptor(graph, subject)}, script,
             {}, {}, {}, core::ValidatorRetention::retain_existing});
        const auto &state = dynamic_cast<const migration::Prepared<View> &>(*prepared.state());
        const auto &pin = state.views.front();
        if (pin.topology.handle != unit->id || !pin.source || !pin.target) {
            throw std::logic_error("fixture did not capture its publishing schema");
        }
        auto target = *pin.target;
        target.anchor =
            capture::at_change(target.anchor, target.anchor.layers().front().change.next());
        const auto digest = core::migration_encoding::digest("fixture assessment");
        const migration::StoredBinding binding{
            session->next(), unit->id, *pin.source, target, pin.source->anchor,
            migration::BindingRole::publisher, false, state.topology_digest(), digest};
        const migration::StoredTransition step{
            state.migration, subject, state.proposal().name, *pin.source, target, script,
            {}, {}, {}, core::ValidatorRetention::retain_existing, {binding}, digest};
        const auto batch = migration::transition_batch(view, step);
        session->start(unit, endpoint);
        auto &transaction = *endpoint->transaction->logical;
        using Txn = std::remove_reference_t<decltype(transaction)>;
        transaction.attach_migration_batch(batch.instances, batch.slots, batch.stores,
                                           Txn::MigrationBatchKind::logical);
        session->commit(unit, endpoint, [](const auto &, auto &) { return std::shared_ptr<const void>{}; });
        session->close_session();
        return {step.id, target.id};
    }
};
} // namespace gyldan::engine::detail

namespace {
using namespace gyldan;

struct Factory {
    using Storage = engine::UnitStorage<generations::GenerationStore<>>;

    Storage make(core::Uuid) const {
        return Storage(
            std::make_shared<generations::GenerationStore<>>(generations::SegmentSize::smallest()));
    }
};

struct CountedFactory : Factory {
    std::shared_ptr<unsigned> allocations = std::make_shared<unsigned>(0);

    Storage make(core::Uuid id) const {
        ++*allocations;
        return Factory::make(id);
    }
};

const auto database_id = core::Uuid::parse("00000000-0000-4000-8000-000000000500");

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

core::Value integer(int value) {
    return core::Value::integer(core::NumericCodec::integer(value));
}

template <class Error, class Reason, class Function>
void refuses(Reason reason, Function &&function, std::source_location caller = std::source_location::current()) {
    try {
        function();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong named refusal");
        return;
    }
    throw std::runtime_error("expected named refusal at line " + std::to_string(caller.line()));
}

struct Fixture {
    core::Uuid concept_id, definition, instance;
};

Fixture populate(core::Handle &root) {
    root.start_transaction();
    const auto definition =
        root.create_instance(core::builtins::property_id, "payload",
                             {{"property_type", core::Key::none(), core::Value::string("unknown")},
                              {"required", core::Key::none(), core::Value::boolean(false)}});
    const auto concept_id = root.create_instance(core::builtins::concept_id, "Thing");
    root.set(concept_id, "properties", core::Key::text("payload"),
             core::Value::reference(definition));
    const auto instance = root.create_instance(concept_id, "");
    root.commit();
    return {concept_id, definition, instance};
}

void snapshots_retain_pending_state_and_report_selected_changes() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    const auto captured = root.snapshot();
    const auto committed = root.snapshot(core::SnapshotState::committed);
    const auto identity = captured.view_identity();
    require(identity.pending_revision.has_value(), "pending snapshot lost its revision identity");
    require(!committed.try_get(fixture.instance, "payload"),
            "committed snapshot included pending data");
    root.set(fixture.instance, "payload", core::Key::none(), integer(2));
    require(captured.get(fixture.instance, "payload") == integer(1) &&
                captured.view_identity() == identity,
            "pending snapshot retargeted after another write");
    root.rollback();
    require(captured.get(fixture.instance, "payload") == integer(1),
            "rollback invalidated captured pending data");
    refuses<core::StateError>(core::StateFault::fixed_handle, [&] {
        auto fixed = captured;
        fixed.start_transaction();
    });
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(3));
    const auto change = root.commit();
    const auto changed = root.changed_properties({root.uuid(), change});
    require(changed.size() == 1 && changed.front().instance == fixture.instance &&
                changed.front().property == "payload" && changed.front().key.is_none(),
            "changed selectors did not match publication");
    refuses<core::KeyError>(core::KeyFault::unknown_change,
                            [&] { committed.changed_properties({root.uuid(), change}); });
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    const auto cutoff = child.version();
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(4));
    const auto newer_parent = root.commit();
    std::vector<core::LayerChange> newer(cutoff.layers().begin(), cutoff.layers().end());
    newer.back().change = newer_parent;
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        child.at(core::Version::compose(
            newer.front(), {{core::HandleMode::overlay, core::Version::compose(newer.back())}}));
    });
    const auto ancestor = child.ancestor(root.uuid());
    require(ancestor.get(fixture.instance, "payload") == integer(3),
            "ancestor capture escaped the transaction's parent frontier");
    refuses<core::KeyError>(core::KeyFault::unknown_branch,
                            [&] { child.ancestor(fixture.concept_id); });
    child.rollback();
    require(root.closure() == core::ClosureState::open, "live handle reported closed");
    auto alias = root;
    root.close();
    require(alias.closure() == core::ClosureState::closed,
            "alias failed to observe persisted close");
}

void lifecycle_versions_transactions_and_reopen() {
    snapshots_retain_pending_state_and_report_selected_changes();
    engine::BasicDatabase<Factory> database(database_id, {});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    require(root.find_concept("concept") == core::builtins::concept_id, "root baseline missing");
    const auto fixture = populate(root);
    const auto before = root.fixed();
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    const auto pending = root.instances_of(fixture.concept_id);
    const auto change = root.commit();
    require(!before.try_get(fixture.instance, "payload") &&
                root.at(change).get(fixture.instance, "payload") == integer(1),
            "fixed/current publication views conflated");
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(2));
    root.rollback();
    require(root.get(fixture.instance, "payload") == integer(1),
            "rollback changed published value");
    const auto root_id = root.uuid();
    storage.reset();
    refuses<core::StateError>(core::StateFault::closed_handle, [&] { root.version(); });
    auto reopened = database.open(base::CountingUuidSource{});
    auto again = reopened->get_handle("main");
    require(again.uuid() == root_id && again.get(fixture.instance, "payload") == integer(1),
            "owner reopen lost model state");
}

void layered_modes_merge_store_and_history() {
    engine::BasicDatabase<Factory> database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    const auto first = root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    auto cow = root.create_handle(core::HandleMode::cow);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(2));
    root.commit();
    require(overlay.get(fixture.instance, "payload") == integer(2) &&
                cow.get(fixture.instance, "payload") == integer(1),
            "overlay/COW bases conflated");
    overlay.start_transaction();
    const auto base = overlay.version();
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(3));
    root.commit();
    require(overlay.version() == base && overlay.get(fixture.instance, "payload") == integer(2),
            "transaction did not pin full ancestry");
    overlay.remove(fixture.instance, "payload");
    overlay.commit();
    const auto merged = overlay.merge_all_to_parent();
    require(!root.try_get(fixture.instance, "payload") &&
                root.last_change(fixture.instance) == core::LayerChange{root.uuid(), merged},
            "merge removal/history lost");
    require(root.at(first).get(fixture.instance, "payload") == integer(1),
            "merge rewrote historical state");
    const auto previous = root.change_before(fixture.instance, {root.uuid(), merged});
    require(previous.has_value(), "predecessor history missing");
    const auto before = journal.snapshot().size();
    require(overlay.merge_all_to_parent() == merged && journal.snapshot().size() == before,
            "second merge was journalled");
    root.start_transaction();
    root.set_store("setting", core::Key::none(), core::Value::null_reference());
    const auto setting = root.commit();
    require(root.at(setting).try_get_store("setting") == core::Value::null_reference() &&
                !overlay.try_get_store("setting"),
            "store properties inherited or lost history");
}

void distinct_sessions_and_shared_handle_copies() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto one = database.open(base::CountingUuidSource{});
    auto root = one->get_handle("main");
    const auto fixture = populate(root);
    auto copy = root;
    auto child = root.create_handle(core::HandleMode::overlay);
    root.start_transaction();
    child.start_transaction();
    require(copy.in_transaction() == core::InTransaction::open,
            "copied handle has a different transaction");
    auto two = database.open(base::CountingUuidSource{});
    auto independent = two->get_handle("main");
    refuses<core::WriterBusy>(core::StateFault::writer_busy,
                              [&] { independent.start_transaction(); });
    copy.rollback();
    child.rollback();
    independent.start_transaction();
    independent.set(fixture.instance, "payload", core::Key::none(), integer(7));
    independent.commit();
    require(root.get(fixture.instance, "payload") == integer(7),
            "session commits not visible to live peers");
    auto fixed = root.fixed();
    refuses<core::StateError>(core::StateFault::fixed_handle, [&] { fixed.start_transaction(); });
    root.close();
    require(root.concept_of(fixture.instance) == fixture.concept_id, "closed handle lost reads");
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { independent.start_transaction(); });
}

void complete_capture_replays_without_historical_source_draws() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    root.commit();
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(2));
    child.commit();
    child.merge_all_to_parent();
    root.start_transaction();
    root.set_store("setting", core::Key::none(), core::Value::null());
    root.commit();
    const auto live = root.fixed();
    const auto records = journal.snapshot();
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), records);
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    auto after = replay_storage->get_handle("main");
    require(after.version() == live.version() &&
                after.get(fixture.instance, "payload") == integer(2),
            "live/replayed versions or values differ");
    require(after.try_get_store("setting") == core::Value::null() && after.children().size() == 1,
            "replay lost store or child lifecycle");
    require(after.children().front().uuid() == child.uuid(), "replay drew a new child UUID");
    after.start_transaction();
    after.set(fixture.instance, "payload", core::Key::none(), integer(3));
    after.commit();
    require(after.get(fixture.instance, "payload") == integer(3),
            "replayed database cannot continue with explicit source");
}

void ordinary_overlay_schema_commit_keeps_its_ancestor_capture() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto overlay = root.create_handle(core::HandleMode::overlay);
    const auto before = overlay.version();
    overlay.start_transaction();
    overlay.create_property_definition(
        fixture.concept_id, "overlay_note",
        {{"property_type", core::Key::none(), core::Value::string("string")}});
    const auto note = core::Value::string("local");
    overlay.set(fixture.instance, "overlay_note", core::Key::none(), note);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(17));
    root.commit();
    const auto change = overlay.commit();
    const auto captured = overlay.at(change);
    require(captured.version().layers().back() == before.layers().back() &&
                !captured.try_get(fixture.instance, "payload") &&
                captured.get(fixture.instance, "overlay_note") == note &&
                overlay.get(fixture.instance, "payload") == integer(17) &&
                overlay.get(fixture.instance, "overlay_note") == note,
            "ordinary overlay schema commit lost its pinned base or local values");
}

void guarded_publication_refuses_a_shadowing_overlay_head() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(125));
    root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    const auto proposal = [&](std::string name, std::string_view definition) {
        const auto added = core::Uuid::parse(definition);
        core::ConceptDescriptor target{
            fixture.concept_id,
            "Thing",
            {},
            {{fixture.definition, "payload", core::PropertyType::unknown,
             core::Required::optional, std::nullopt, std::nullopt},
             {added, name, core::PropertyType::string,
              core::Required::optional, std::nullopt, std::nullopt}}};
        return core::MigrationProposal{fixture.concept_id,
                                       std::move(name),
                                       {std::move(target)},
                                       {},
                                       {},
                                       {},
                                       {added},
                                       core::ValidatorRetention::require_repair};
    };
    const auto child_plan = overlay.prepare_schema_change(
        proposal("overlay_note", "00000000-0000-4000-8000-000000000771"));
    std::string failure;
    const auto child_check = overlay.check_migrations(child_plan, [&](const auto &row) {
        if (row.blocks_publication) {
            failure.append(" " + row.reason + " " + row.property);
        }
        return true;
    });
    if (!child_check.eligible()) {
        throw std::runtime_error("independent overlay proposal was ineligible:" + failure);
    }
    overlay.start_transaction();
    overlay.stage_schema_change(overlay.transaction_info()->attempt, child_plan, child_check);
    const auto note = core::Value::string("local");
    overlay.set(fixture.instance, "overlay_note", core::Key::none(), note);
    overlay.commit();
    const auto child_head = overlay.get(fixture.concept_id, "migration_head");
    const auto root_before = root.version();
    const auto child_before = overlay.fixed();
    const auto parent_plan = root.prepare_schema_change(
        proposal("parent_label", "00000000-0000-4000-8000-000000000772"));
    bool found_conflict = false;
    const auto parent_check =
        root.check_migrations(parent_plan, [&](const core::MigrationReportRow &row) {
            found_conflict =
                found_conflict || (row.handle == overlay.uuid() &&
                                   row.reason == "migration_conflict" && row.blocks_publication);
            return true;
        });
    require(parent_check.complete() && !parent_check.eligible() && found_conflict,
            "assessed an overlay whose local head would shadow the parent migration");
    root.start_transaction();
    refuses<core::StateError>(core::StateFault::migration_token_stale, [&] {
        root.stage_schema_change(root.transaction_info()->attempt, parent_plan, parent_check);
    });
    root.rollback();
    require(root.version() == root_before && overlay.version() == child_before.version() &&
                !root.try_get(fixture.concept_id, "migration_head") &&
                overlay.get(fixture.concept_id, "migration_head") == child_head &&
                child_before.get(fixture.instance, "overlay_note") == note &&
                !overlay.property_definition(fixture.concept_id, "parent_label"),
            "refused parent publication changed an existing overlay capture");

    root.start_transaction();
    root.create_property_definition(
        fixture.concept_id, "overlay_note",
        {{"property_type", core::Key::none(), core::Value::string("number")}});
    refuses<core::ValueError>(core::ValueFault::migration_conflict, [&] { root.commit(); });
    require(root.version() == root_before && !root.transaction_info() &&
                !root.property_definition(fixture.concept_id, "overlay_note") &&
                overlay.get(fixture.instance, "overlay_note") == note,
            "ordinary commit exposed incompatible fallback through a protected overlay binding");
}

void ordinary_schema_commit_refuses_to_move_existing_records_into_a_migration() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    const auto unrelated = root.create_instance(core::builtins::concept_id, "Unrelated");
    const auto intermediate = root.create_instance(core::builtins::concept_id, "Intermediate");
    const auto work = root.create_instance(core::builtins::concept_id, "Work");
    const auto vacant = root.create_instance(core::builtins::concept_id, "Vacant");
    const auto vacant_early = root.create_instance(core::builtins::concept_id, "VacantEarly");
    const auto vacant_overlay = root.create_instance(core::builtins::concept_id, "VacantOverlay");
    const auto extend = [&](core::Uuid derived, core::Uuid parent) {
        root.set(derived, "extends", core::Key::text(parent.text()),
                 core::Value::reference(parent));
    };
    extend(work, intermediate);
    root.create_property_definition(
        work, "caption", {{"property_type", core::Key::none(), core::Value::string("string")}});
    root.create_property_definition(
        vacant_early, "caption",
        {{"property_type", core::Key::none(), core::Value::string("string")}});
    root.create_property_definition(
        vacant_overlay, "caption",
        {{"property_type", core::Key::none(), core::Value::string("string")}});
    const auto caption = core::Value::string("prior caption");
    const auto record = root.create_instance(work, "", {{"caption", core::Key::none(), caption}});
    root.commit();

    const auto note = core::Uuid::parse("00000000-0000-4000-8000-000000000774");
    const core::ConceptDescriptor target{
        fixture.concept_id,
        "Thing",
        {},
        {{fixture.definition, "payload", core::PropertyType::unknown,
         core::Required::optional, std::nullopt, std::nullopt},
         {note, "note", core::PropertyType::string,
          core::Required::optional, std::nullopt, std::nullopt}}};
    const auto proposal = root.prepare_schema_change({fixture.concept_id,
                                                      "add_note",
                                                      {target},
                                                      {},
                                                      {},
                                                      {},
                                                      {note},
                                                      core::ValidatorRetention::require_repair});
    const auto checked = root.check_migrations(proposal, {});
    require(checked.eligible(), "independent identity proposal was ineligible");
    root.start_transaction();
    root.stage_schema_change(root.transaction_info()->attempt, proposal, checked);
    root.commit();

    const auto fixed = root.fixed();
    for (const auto derived : {intermediate, work}) {
        root.start_transaction();
        extend(derived, fixture.concept_id);
        refuses<core::StateError>(core::StateFault::schema_changed, [&] { root.commit(); });
        require(!root.transaction_info() && root.version() == fixed.version() &&
                    !root.concept_is_a(work, fixture.concept_id) &&
                    root.get(record, "caption") == caption &&
                    fixed.get(record, "caption") == caption,
                "refused inheritance changed the existing record or committed ancestry");
    }

    root.start_transaction();
    extend(intermediate, unrelated);
    const auto early =
        root.create_instance(vacant_early, "", {{"caption", core::Key::none(), caption}});
    extend(vacant_early, fixture.concept_id);
    extend(vacant, fixture.concept_id);
    const auto current_note = core::Value::string("current note");
    const auto current =
        root.create_instance(vacant, "", {{"note", core::Key::none(), current_note}});
    root.commit();
    require(root.concept_is_a(work, unrelated) && root.concept_is_a(vacant, fixture.concept_id) &&
                root.get(current, "note") == current_note &&
                root.get(early, "caption") == caption && !root.transaction_info(),
            "ordinary extension failed for unrelated or empty initial data");

    auto overlay = root.create_handle(core::HandleMode::overlay);
    overlay.start_transaction();
    const auto late =
        overlay.create_instance(vacant_overlay, "", {{"caption", core::Key::none(), caption}});
    overlay.set(vacant_overlay, "extends", core::Key::text(fixture.concept_id.text()),
                core::Value::reference(fixture.concept_id));
    overlay.commit();
    require(overlay.get(late, "caption") == caption && !overlay.transaction_info() &&
                !root.concept_is_a(vacant_overlay, fixture.concept_id),
            "late overlay applied an inherited migration predating its own record");

    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto reopened = replayed.open(base::CountingUuidSource{});
    const auto after = reopened->get_handle("main");
    require(after.version() == root.version() && after.get(record, "caption") == caption &&
                after.at(fixed.version()).get(record, "caption") == caption &&
                !after.concept_is_a(work, fixture.concept_id) &&
                after.get(current, "note") == current_note &&
                after.get(early, "caption") == caption && !after.transaction_info(),
            "replay lost a valid extension or recovered a refused inheritance edit");
    const auto recovered_overlay = after.children().front();
    require(recovered_overlay.get(late, "caption") == caption &&
                !recovered_overlay.transaction_info(),
            "replay applied a pre-birth migration to a late overlay's new record");
}

void ordinary_schema_commit_keeps_empty_concepts_on_one_valid_path() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    root.start_transaction();
    root.install_migrations();
    const auto left = root.create_instance(core::builtins::concept_id, "Left");
    const auto right = root.create_instance(core::builtins::concept_id, "Right");
    const auto local_left = root.create_instance(core::builtins::concept_id, "LocalLeft");
    const auto local_right = root.create_instance(core::builtins::concept_id, "LocalRight");
    const auto competing = root.create_instance(core::builtins::concept_id, "Competing");
    const auto departing = root.create_instance(core::builtins::concept_id, "Departing");
    const auto stale = root.create_instance(core::builtins::concept_id, "Stale");
    const auto populated = root.create_instance(core::builtins::concept_id, "Populated");
    const auto extend = [&](core::Uuid derived, core::Uuid parent) {
        root.set(derived, "extends", core::Key::text(parent.text()),
                 core::Value::reference(parent));
    };
    extend(departing, left);
    extend(stale, left);
    extend(populated, left);
    root.commit();

    const auto publish = [&](core::Handle &receiver, core::Uuid subject, std::string name,
                             std::string field, std::string_view identity) {
        const auto definition = core::Uuid::parse(identity);
        const core::ConceptDescriptor target{
            subject,
            std::move(name),
            {},
            {{definition, std::move(field), core::PropertyType::string,
             core::Required::optional, std::nullopt, std::nullopt}}};
        const auto proposal =
            receiver.prepare_schema_change({subject,
                                            "add_note",
                                            {target},
                                            {},
                                            {},
                                            {},
                                            {definition},
                                            core::ValidatorRetention::require_repair});
        const auto checked = receiver.check_migrations(proposal, {});
        require(checked.eligible(), "independent guarded identity proposal was ineligible");
        receiver.start_transaction();
        receiver.stage_schema_change(receiver.transaction_info()->attempt, proposal, checked);
        receiver.commit();
        return *receiver.get(subject, "migration_head").as_reference();
    };
    const auto left_head =
        publish(root, left, "Left", "left_note", "00000000-0000-4000-8000-000000000775");
    publish(root, right, "Right", "right_note", "00000000-0000-4000-8000-000000000776");
    const auto left_target = *root.get(left_head, "target_schema").as_reference();
    const auto note = core::Value::string("owned");
    root.start_transaction();
    const auto existing =
        root.create_instance(populated, "", {{"left_note", core::Key::none(), note}});
    root.commit();
    const auto before = root.version();

    root.start_transaction();
    const auto rejected = root.create_instance(competing, "");
    extend(competing, left);
    extend(competing, right);
    refuses<core::ValueError>(core::ValueFault::migration_conflict, [&] { root.commit(); });
    refuses<core::KeyError>(core::KeyFault::unknown_instance,
                            [&] { (void)root.concept_of(rejected); });
    root.start_transaction();
    extend(competing, left);
    extend(competing, right);
    refuses<core::ValueError>(core::ValueFault::migration_conflict,
                              [&] { (void)root.create_instance(competing, ""); });
    refuses<core::ValueError>(core::ValueFault::migration_conflict, [&] { root.commit(); });
    root.start_transaction();
    const auto new_concept = root.create_instance(core::builtins::concept_id, "NewCompeting");
    const auto rejected_new = root.create_instance(new_concept, "");
    extend(new_concept, left);
    extend(new_concept, right);
    refuses<core::ValueError>(core::ValueFault::migration_conflict, [&] { root.commit(); });
    require(root.version() == before && !root.transaction_info() &&
                !root.concept_is_a(competing, left) && !root.concept_is_a(competing, right) &&
                !root.try_find_concept("NewCompeting"),
            "ordinary commit published competing heads or pending records");

    root.start_transaction();
    const auto obsolete = root.create_instance(stale, "");
    root.remove(stale, "extends", core::Key::text(left.text()));
    refuses<core::StateError>(core::StateFault::schema_changed, [&] { root.commit(); });
    root.start_transaction();
    extend(competing, left);
    const auto obsolete_after_undo = root.create_instance(competing, "");
    root.remove(competing, "extends", core::Key::text(left.text()));
    refuses<core::StateError>(core::StateFault::schema_changed, [&] { root.commit(); });
    root.start_transaction();
    root.remove(populated, "extends", core::Key::text(left.text()));
    refuses<core::StateError>(core::StateFault::schema_changed, [&] { root.commit(); });
    require(root.version() == before && root.concept_is_a(stale, left) &&
                root.concept_is_a(populated, left) && root.get(existing, "left_note") == note,
            "refused detachment changed an older record or ancestry");

    root.start_transaction();
    root.remove(departing, "extends", core::Key::text(left.text()));
    const auto fresh = root.create_instance(departing, "");
    root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    publish(overlay, local_left, "LocalLeft", "local_left_note",
            "00000000-0000-4000-8000-000000000777");
    publish(overlay, local_right, "LocalRight", "local_right_note",
            "00000000-0000-4000-8000-000000000778");
    const auto parent_before = root.version();
    const auto overlay_before = overlay.version();
    root.start_transaction();
    const auto joining = root.create_instance(core::builtins::concept_id, "JoiningLocalHeads");
    const auto rejected_in_overlay = root.create_instance(joining, "");
    extend(joining, local_left);
    extend(joining, local_right);
    refuses<core::ValueError>(core::ValueFault::migration_conflict, [&] { root.commit(); });
    require(root.version() == parent_before && overlay.version() == overlay_before &&
                !root.try_find_concept("JoiningLocalHeads"),
            "new concept joined conflicting heads visible only in the overlay");
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto reopened = replayed.open(base::CountingUuidSource{});
    const auto after = reopened->get_handle("main");
    require(after.version() == root.version() && after.version() != before &&
                !after.concept_is_a(departing, left) && after.concept_of(fresh) == departing &&
                after.get(existing, "left_note") == note && !after.transaction_info(),
            "valid empty detachment or existing values were lost on replay");
    for (const auto record :
         {rejected, rejected_new, obsolete, obsolete_after_undo, rejected_in_overlay}) {
        refuses<core::KeyError>(core::KeyFault::unknown_instance,
                                [&] { (void)after.concept_of(record); });
        require(!after.try_get_store(engine::migration::applied_store_property,
                                     engine::migration::receipt_key(record, left_target)),
                "refused ordinary edit left an applied receipt after replay");
    }
}

void guarded_publication_uses_one_caller_attempt_and_replays() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(5));
    root.commit();
    const auto child = root.create_handle(core::HandleMode::overlay);
    const auto before = root.fixed();
    const auto added = core::Uuid::parse("00000000-0000-4000-8000-000000000777");
    const auto value = core::Value::string("default");
    const core::ConceptDescriptor target{
        fixture.concept_id,
        "Thing",
        {},
        {{fixture.definition, "payload", core::PropertyType::unknown,
         core::Required::optional, std::nullopt, std::nullopt},
         {added, "added", core::PropertyType::string,
          core::Required::optional, value, std::nullopt}}};
    const auto prepared = root.prepare_schema_change({fixture.concept_id,
                                                      "add_default",
                                                      {target},
                                                      {},
                                                      {},
                                                      {},
                                                      {added},
                                                      core::ValidatorRetention::require_repair});
    const auto checked = root.check_migrations(prepared, {});
    require(checked.complete() && checked.eligible() && !root.transaction_info(),
            "preflight opened a transaction or refused a default-only proposal");
    root.start_transaction();
    const auto rolled_back = root.transaction_info()->attempt;
    root.stage_schema_change(rolled_back, prepared, checked);
    require(root.reading(fixture.instance, "added").default_value == value &&
                root.transaction_info()->attempt == rolled_back &&
                !before.reading(fixture.instance, "added").definition &&
                !child.reading(fixture.instance, "added").definition,
            "staging lost the caller transaction or leaked its schema to a fixed view or child");
    const auto affected = root.instances_of(fixture.concept_id).next();
    const auto unrelated = root.instances_of(core::builtins::property_id).next();
    require(affected && affected->metadata().schema_view().transaction_uuid == rolled_back &&
                unrelated && unrelated->metadata().schema_view().version == before.version() &&
                !unrelated->metadata().schema_view().transaction_uuid,
            "cursor applied the staged class exception outside the affected concept");
    root.rollback();
    require(!root.reading(fixture.instance, "added").definition && !root.transaction_info(),
            "rollback left a staging schema or conversion in the current view");
    root.start_transaction();
    refuses<core::StateError>(core::StateFault::migration_token_stale,
                              [&] { root.stage_schema_change(rolled_back, prepared, checked); });
    root.stage_schema_change(root.transaction_info()->attempt, prepared, checked);
    const auto edited = core::Value::string("committed value");
    root.set(fixture.instance, "added", core::Key::none(), edited);
    root.commit();
    require(root.get(fixture.instance, "added") == edited &&
                child.get(fixture.instance, "added") == edited && !root.transaction_info(),
            "published record and schema did not commit in one attempt");
    auto recovered = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto reopened = recovered.open(base::CountingUuidSource{});
    const auto after = reopened->get_handle("main");
    require(after.get(fixture.instance, "added") == edited &&
                after.concept_of(fixture.instance) == fixture.concept_id &&
                !after.transaction_info() &&
                !after.at(before.version()).reading(fixture.instance, "added").definition,
            "replay changed record identity, the accepted patch or fixed history");
}

class BulkMigrationRunner final : public core::MigrationRunner {
  public:
    std::size_t calls{};
    std::optional<std::size_t> fail_on;

    std::string runtime_manifest() const override {
        return R"({"cache_tag":"test","environment_digest":"0000000000000000000000000000000000000000000000000000000000000000","implementation":"cpython","modules":[],"python_version":"3.13","runner":"gyldan.python_migration.v1"})";
    }

    void invoke(const core::MigrationInvocation &context,
                const core::MigrationRecordReader &old,
                core::MigrationRecordTarget &target) override {
        require(context.mode == core::MigrationMode::live && context.transaction &&
                    old.record_id() == target.record_id(),
                "bulk conversion lost the caller or record identity");
        if (++calls == fail_on) {
            throw core::ValueError(core::ValueFault::migration_failed);
        }
        const auto value = core::NumericCodec::to_external(
            old.try_get("payload", core::Key::none())->as_integer());
        target.set("payload", core::Key::none(),
                   core::Value::integer(core::NumericCodec::integer(value + 100)));
    }
};

void bulk_migration_attaches_one_batch_and_preserves_the_caller() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(5));
    const auto second =
        root.create_instance(fixture.concept_id, "", {{"payload", core::Key::none(), integer(8)}});
    const auto derived_type = root.create_instance(core::builtins::concept_id, "DerivedBulk");
    root.set(derived_type, "extends", core::Key::text(fixture.concept_id.text()),
             core::Value::reference(fixture.concept_id));
    const auto derived =
        root.create_instance(derived_type, "", {{"payload", core::Key::none(), integer(13)}});
    root.commit();
    const auto fixed = root.fixed();

    const auto runner = std::make_shared<BulkMigrationRunner>();
    const std::string source = "class Increment:\n    pass\n";
    const auto [migration_id, target] = engine::detail::MigrationFixtureAccess::store_conversion(
        database, journal, fixture.concept_id,
        {source, "Increment", runner->runtime_manifest(),
         core::migration_encoding::digest(source)});
    (void)migration_id;
    root.set_migration_runner(runner);

    const auto receipt = [&](core::Uuid record) {
        return root.try_get_store(engine::migration::applied_store_property,
                                  engine::migration::receipt_key(record, target));
    };
    refuses<core::StateError>(core::StateFault::no_transaction,
                              [&] { (void)root.run_migrations(fixture.concept_id); });
    root.start_transaction();
    const auto marker = core::Value::string("unrelated caller edit");
    root.set_store("bulk_marker", core::Key::none(), marker);
    require(root.get(fixture.instance, "payload") == integer(105) && runner->calls == 1,
            "preexisting successful read was not attached");
    const auto accepted = receipt(fixture.instance);
    const auto attempt = root.transaction_info();
    runner->fail_on = 3;
    refuses<core::MigrationFailure>(core::ValueFault::migration_failed,
                                    [&] { (void)root.run_migrations(fixture.concept_id); });
    const auto after_failure = root.transaction_info();
    require(after_failure && after_failure->attempt == attempt->attempt &&
                after_failure->base == attempt->base &&
                after_failure->logical_revision == attempt->logical_revision &&
                !after_failure->rollback_only && runner->calls == 3 && accepted &&
                receipt(fixture.instance) == accepted && !receipt(second) && !receipt(derived) &&
                root.try_get_store("bulk_marker", core::Key::none()) == marker,
            "failed bulk call changed the caller or attached part of its own batch");

    runner->fail_on.reset();
    require(root.run_migrations(fixture.concept_id) == 2 &&
                root.run_migrations(fixture.concept_id) == 0 && runner->calls == 5 &&
                root.transaction_info()->attempt == attempt->attempt &&
                root.get(second, "payload") == integer(108) &&
                root.get(derived, "payload") == integer(113),
            "retry missed a derived record or reattached current records");
    root.rollback();
    require(!receipt(fixture.instance) && !receipt(second) && !receipt(derived) &&
                !root.try_get_store("bulk_marker", core::Key::none()) &&
                fixed.get(derived, "payload") == integer(13),
            "rollback left bulk state or modified fixed history");

    root.start_transaction();
    require(root.run_migrations(fixture.concept_id) == 3 && runner->calls == 8,
            "rolled-back records were not converted again");
    root.commit();
    auto recovered = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto reopened = recovered.open(base::CountingUuidSource{});
    auto after = reopened->get_handle("main");
    require(after.get(fixture.instance, "payload") == integer(105) &&
                after.get(second, "payload") == integer(108) &&
                after.get(derived, "payload") == integer(113) &&
                after.concept_of(derived) == derived_type &&
                !after.try_get_store("bulk_marker", core::Key::none()) &&
                after.at(fixed.version()).get(derived, "payload") == integer(13) &&
                !after.transaction_info(),
            "replay did not recover only the committed bulk values");
}

void migration_merge_converts_at_the_receiving_parent_only() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(125));
    root.commit();

    auto receiver = root.create_handle(core::HandleMode::cow);
    auto child = receiver.create_handle(core::HandleMode::cow);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(245));
    child.commit();
    const auto child_view = child.version();
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(401));
    root.commit();
    const auto root_view = root.version();

    class Runner final : public core::MigrationRunner {
      public:
        std::string runtime_manifest() const override {
            return R"({"cache_tag":"test","environment_digest":"0000000000000000000000000000000000000000000000000000000000000000","implementation":"cpython","modules":[],"python_version":"3.13","runner":"gyldan.python_migration.v1"})";
        }

        void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &old,
                    core::MigrationRecordTarget &target) override {
            const auto seconds = core::NumericCodec::to_external(
                old.try_get("payload", core::Key::none())->as_integer());
            target.set("minutes", core::Key::none(),
                       core::Value::integer(core::NumericCodec::integer(seconds / 60)));
            target.set("remainder", core::Key::none(),
                       core::Value::integer(core::NumericCodec::integer(seconds % 60)));
        }
    };

    auto runner = std::make_shared<Runner>();
    receiver.set_migration_runner(runner);
    const auto minutes = core::Uuid::parse("e0821af0-e7d2-4032-97b9-5d40f4018083");
    const auto remainder = core::Uuid::parse("c1972ffe-6a5d-4615-8310-febe3b1fbc81");
    const core::ConceptDescriptor target{
        fixture.concept_id,
        "Thing",
        {},
        {{minutes, "minutes", core::PropertyType::number,
         core::Required::optional, std::nullopt, std::nullopt},
         {remainder, "remainder", core::PropertyType::number,
          core::Required::optional, std::nullopt, std::nullopt}}};
    const std::string source = "class Split:\n    pass\n";
    const auto prepared = receiver.prepare_schema_change(
        {fixture.concept_id,
         "split",
         {target},
         core::PythonMigrationScript{source, "Split", runner->runtime_manifest(),
                                     core::migration_encoding::digest(source)},
         {},
         {fixture.definition},
         {minutes, remainder},
         core::ValidatorRetention::require_repair});
    const auto approved = receiver.check_migrations(prepared, {});
    require(approved.eligible(), "receiving split preflight did not approve the source graph");
    receiver.start_transaction();
    receiver.stage_schema_change(receiver.transaction_info()->attempt, prepared, approved);
    receiver.commit();
    const auto head = *receiver.get(fixture.concept_id, "migration_head").as_reference();
    const auto schema = *receiver.get(head, "target_schema").as_reference();
    const auto receipt = [&](core::Uuid id) {
        return receiver.try_get_store(engine::migration::applied_store_property,
                                      engine::migration::receipt_key(id, schema));
    };
    const std::vector<core::PropertyRef> old_field{
        {fixture.instance, "payload", core::Key::none()}};
    require(!receipt(fixture.instance), "read attached a conversion before the merge");
    const auto before = receiver.version();
    const auto merged = child.merge_to_parent(old_field);
    require(merged == before.layers().front().change.next() &&
                receiver.get(fixture.instance, "minutes") == integer(4) &&
                receiver.get(fixture.instance, "remainder") == integer(5) &&
                receipt(fixture.instance) && child.version() == child_view &&
                child.get(fixture.instance, "payload") == integer(245),
            "receiving merge did not atomically convert the child's captured old value");
    const auto merged_view = receiver.version();
    require(child.merge_to_parent(old_field) == merged && receiver.version() == merged_view,
            "equal interpreted merge made a new receiving change");
    const std::vector<core::PropertyRef> new_field{
        {fixture.instance, "minutes", core::Key::none()}};
    refuses<core::ValueError>(core::ValueFault::migration_dependency_missing,
                              [&] { receiver.merge_to_parent(new_field); });
    require(root.version() == root_view && root.get(fixture.instance, "payload") == integer(401) &&
                receiver.version() == merged_view,
            "refused second hop changed either committed view");

    child.start_transaction();
    const auto created = child.create_instance(fixture.concept_id, "",
                                               {{"payload", core::Key::none(), integer(360)}});
    child.commit();
    child.merge_all_to_parent();
    const auto created_receipt = receipt(created);
    require(receiver.get(created, "minutes") == integer(6) &&
                receiver.concept_of(created) == fixture.concept_id && created_receipt &&
                receiver.get(*created_receipt->as_reference(), "kind") ==
                    core::Value::string("created") &&
                root.version() == root_view,
            "merge-all did not create the same record in the receiving target epoch");

    auto recovered = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto reopened_storage = recovered.open(base::CountingUuidSource{});
    auto reopened = reopened_storage->get_handle("main");
    const auto recovered_receiver = reopened.children().front();
    require(recovered_receiver.get(fixture.instance, "minutes") == integer(4) &&
                recovered_receiver.get(created, "minutes") == integer(6) &&
                recovered_receiver.try_get_store(engine::migration::applied_store_property,
                                                 engine::migration::receipt_key(created, schema)) ==
                    created_receipt &&
                reopened.get(fixture.instance, "payload") == integer(401),
            "merge replay did not recover the exact receiving values and receipt");
}

void live_migration_commits_exact_values_and_replays_without_a_runner() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(5));
    const auto peer = root.create_instance(
        fixture.concept_id, "", {{"payload", core::Key::none(), integer(5)}});
    const auto dependent_concept = root.create_instance(core::builtins::concept_id, "Dependent");
    root.set(dependent_concept, "extends", core::Key::text(fixture.concept_id.text()),
             core::Value::reference(fixture.concept_id));
    const auto dependent = root.create_instance(
        dependent_concept, "", {{"payload", core::Key::none(), integer(5)}});
    const auto offset_concept = root.create_instance(core::builtins::concept_id, "Settings");
    root.create_property_definition(
        offset_concept, "offset",
        {{"property_type", core::Key::none(), core::Value::string("unknown")}});
    const auto settings = root.create_instance(
        offset_concept, "", {{"offset", core::Key::none(), integer(1)}});
    root.commit();
    const auto fixed = root.fixed();
    class Runner final : public core::MigrationRunner {
      public:
        int calls = 0;
        std::optional<std::pair<core::Uuid, core::Uuid>> dependency;
        std::optional<std::pair<core::Uuid, core::Uuid>> settings_reference;

        std::string runtime_manifest() const override {
            return R"({"cache_tag":"test","environment_digest":"0000000000000000000000000000000000000000000000000000000000000000","implementation":"cpython","modules":[],"python_version":"3.13","runner":"gyldan.python_migration.v1"})";
        }

        void invoke(const core::MigrationInvocation &context,
                    const core::MigrationRecordReader &old,
                    core::MigrationRecordTarget &target) override {
            require(context.mode == core::MigrationMode::live && context.transaction.has_value(),
                    "converter lost its live attempt");
            require(old.record_id() == target.record_id() &&
                        old.try_get("payload", core::Key::none()) == integer(5),
                    "converter source changed identity or accepted data");
            ++calls;
            auto value = integer(5 + calls);
            if (dependency && old.record_id() == dependency->first) {
                value = target.reference(dependency->second)
                            ->try_get("payload", core::Key::none())
                            .value();
            }
            if (settings_reference && old.record_id() == settings_reference->first) {
                value = target.reference(settings_reference->second)
                            ->try_get("offset", core::Key::none())
                            .value();
            }
            target.set("payload", core::Key::none(), value);
        }
    };
    const auto runner = std::make_shared<Runner>();
    const std::string source = "class Increment:\n    pass\n";
    const auto [migration_id, target_schema] =
        engine::detail::MigrationFixtureAccess::store_conversion(
            database, journal, fixture.concept_id,
            {source, "Increment", runner->runtime_manifest(),
             core::migration_encoding::digest(source)});
    root.set_migration_runner(runner);
    root.start_transaction();
    const auto attempt = root.transaction_info();
    require(root.get(fixture.instance, "payload") == integer(6) &&
                root.transaction_info()->attempt == attempt->attempt,
            "live read did not reuse the explicit transaction");
    require(root.get(peer, "payload") == integer(7) &&
                root.transaction_info()->attempt == attempt->attempt,
            "second live read did not share its transaction");
    root.rollback();
    require(!root.transaction_info() && fixed.get(fixture.instance, "payload") == integer(5),
            "rollback changed fixed history or left a transaction active");
    auto cursor = root.instances_of(fixture.concept_id);
    const auto visited = cursor.next();
    require(visited && visited->migration_aware() && root.transaction_info(),
            "query did not materialize its first candidate");
    root.rollback();
    refuses<core::StateError>(core::StateFault::migration_context_ended,
                              [&] { (void)cursor.next(); });
    require(root.get(fixture.instance, "payload") == integer(9), "rollback kept the first result");
    const auto implicit = root.transaction_info();
    require(implicit && implicit->origin == core::TransactionOrigin::migration_read,
            "missing implicit read transaction");
    root.start_transaction();
    require(root.transaction_info()->attempt == implicit->attempt &&
                root.transaction_info()->origin == core::TransactionOrigin::explicit_user,
            "explicit context did not adopt the existing attempt");
    root.set(fixture.instance, "payload", core::Key::none(), integer(10));
    root.commit();
    require(root.get(fixture.instance, "payload") == integer(10) && runner->calls == 4 &&
                !root.transaction_info(),
            "committed conversion ran again or lost a subsequent target edit");

    auto edited_overlay = root.create_handle(core::HandleMode::overlay);
    auto removed_overlay = root.create_handle(core::HandleMode::overlay);
    require(edited_overlay.get(fixture.instance, "payload") == integer(10) &&
                !edited_overlay.transaction_info(),
            "current parent receipt triggered an overlay conversion");
    edited_overlay.start_transaction();
    edited_overlay.set(fixture.instance, "payload", core::Key::none(), integer(99));
    edited_overlay.commit();
    removed_overlay.start_transaction();
    removed_overlay.remove(fixture.instance, "payload");
    removed_overlay.commit();
    require(edited_overlay.get(fixture.instance, "payload") == integer(99) &&
                !removed_overlay.try_get(fixture.instance, "payload") && runner->calls == 4 &&
                !edited_overlay.transaction_info() && !removed_overlay.transaction_info(),
            "a current overlay edit was mistaken for old conversion input");

    auto recovered = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto recovered_storage = recovered.open(base::CountingUuidSource{});
    const auto recovered_root = recovered_storage->get_handle("main");
    require(recovered_root.get(fixture.instance, "payload") == integer(10) &&
                recovered_root.concept_of(fixture.instance) == fixture.concept_id &&
                !recovered_root.transaction_info(),
            "replay lost the committed application value, identity or receipt");
    require(recovered_root.at(fixed.version()).get(fixture.instance, "payload") == integer(5),
            "fresh replay changed pre-migration history");
    refuses<core::StateError>(core::StateFault::migration_runner_unavailable,
                              [&] { (void)recovered_root.get(peer, "payload"); });
    require(!recovered_root.transaction_info(),
            "unapplied replay opened a writer while the runner was missing");

    const auto recovered_overlays = recovered_root.children();
    require(recovered_overlays.size() == 2 &&
                recovered_overlays[0].get(fixture.instance, "payload") == integer(99) &&
                !recovered_overlays[1].try_get(fixture.instance, "payload") &&
                !recovered_overlays[0].transaction_info() &&
                !recovered_overlays[1].transaction_info(),
            "overlay replay lost an ordinary current edit or tombstone");

    runner->dependency = std::pair{dependent, peer};
    root.start_transaction();
    auto frozen = root.instances_of(fixture.concept_id);
    const auto accepted_value = root.get(peer, "payload");
    bool saw_dependent = false;
    while (auto next = frozen.next()) {
        if (next->instance_uuid() == dependent) {
            saw_dependent = true;
        }
    }
    require(saw_dependent && root.get(dependent, "payload") == accepted_value && runner->calls == 6,
            "cursor did not reuse the accepted conversion exactly once");
    namespace migration = engine::migration;
    const auto receipt = root.try_get_store(migration::applied_store_property,
                                            migration::receipt_key(dependent, target_schema));
    require(receipt && receipt->as_reference(), "dependent conversion omitted its receipt");
    const auto reads = migration::metadata_detail::evidence(
        root.get(*receipt->as_reference(), "read_set").as_string());
    const auto definition = root.property_definition(fixture.concept_id, "payload");
    require(definition.has_value(), "payload definition was lost");
    const auto producer = migration::array({"\"step\"", migration::encoded_uuid(migration_id)});
    const auto expected = migration::encoding::digest(migration::encoding::read(
        "slot", migration::array({migration::encoding::definition(*definition),
                                   migration::encoding::value(accepted_value), producer})));
    require(std::ranges::any_of(reads, [&](const auto &row) {
                return row.record == peer && row.property == "payload" && row.kind == "slot" &&
                       row.side == "target" && row.digest == expected;
            }),
            "accepted projection lost the actual migration step in its read digest");
    root.rollback();

    runner->settings_reference = std::pair{peer, settings};
    root.start_transaction();
    auto stale = root.instances_of(dependent_concept);
    root.set(settings, "offset", core::Key::none(), integer(50));
    require(root.get(dependent, "payload") == integer(50),
            "accepted result did not read the changed indirect dependency");
    refuses<core::StateError>(core::StateFault::migration_capture_changed,
                              [&] { (void)stale.next(); });
    require(root.get(dependent, "payload") == integer(50),
            "a stale query replaced a newer accepted conversion");
    root.rollback();

    root.start_transaction();
    auto compatible = root.instances_of(dependent_concept);
    root.set_store("unrelated", core::Key::none(), integer(20));
    require(root.get(peer, "payload") == integer(1) &&
                root.get(dependent, "payload") == integer(1),
            "the current read did not preserve an accepted dependency");
    const auto calls_after_conversion = runner->calls;
    const auto converted = compatible.next();
    require(converted && converted->instance_uuid() == dependent &&
                runner->calls == calls_after_conversion,
            "unrelated edits or internal patches invalidated an applicable capture");
    root.rollback();

    auto idle_capture = root.instances_of(dependent_concept);
    root.start_transaction();
    root.set_store("unrelated", core::Key::none(), integer(30));
    const auto owner = root.transaction_info();
    const auto attached = idle_capture.next();
    const auto after = root.transaction_info();
    require(attached && attached->instance_uuid() == dependent && owner && after &&
                owner->attempt == after->attempt && owner->origin == after->origin &&
                owner->base == after->base && owner->logical_revision == after->logical_revision,
            "idle capture did not reuse a same-base caller attempt");
    root.rollback();

    auto obsolete = root.instances_of(dependent_concept);
    root.start_transaction();
    root.set_store("unrelated", core::Key::none(), integer(40));
    root.commit();
    refuses<core::StateError>(core::StateFault::migration_capture_changed,
                              [&] { (void)obsolete.next(); });
    require(!root.transaction_info(), "obsolete capture opened a writer at a different base");
}

// Keeps each unit's storage so a test can read the rows the database wrote.
struct RecordingFactory {
    using Storage = Factory::Storage;
    std::shared_ptr<std::map<core::Uuid, Storage>> made =
        std::make_shared<std::map<core::Uuid, Storage>>();

    Storage make(core::Uuid unit) const {
        auto storage = Factory{}.make(unit);
        made->insert_or_assign(unit, storage);
        return storage;
    }
};

using IndexedRows = std::vector<std::pair<base::Bytes, base::Bytes>>;

IndexedRows indexed_rows(const Factory::Storage::View &view) {
    IndexedRows result;
    view.for_prefix(Factory::Storage::KeyView{}, [&](auto key, auto value) {
        const auto key_bytes = engine::model_detail::model_bytes(key);
        const auto value_bytes = engine::model_detail::model_bytes(value);
        result.emplace_back(base::Bytes(key_bytes.begin(), key_bytes.end()),
                            base::Bytes(value_bytes.begin(), value_bytes.end()));
    });
    return result;
}

void live_and_replayed_publications_are_byte_identical_and_pool_free() {
    using Database = engine::BasicDatabase<RecordingFactory>;
    using Layout = engine::ModelLayout<Factory::Storage>;
    const RecordingFactory live_units;
    Database database(database_id, live_units);
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    root.commit();
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(2));
    child.commit();
    child.merge_all_to_parent();
    root.start_transaction();
    root.set_store("setting", core::Key::none(), core::Value::null());
    root.commit();
    // The root's newest publication is then the parent-writer row of a child creation.
    const auto last = root.create_handle(core::HandleMode::cow);

    const RecordingFactory replay_units;
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, replay_units)), journal.snapshot());
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    const auto after = replay_storage->get_handle("main");
    require(after.version() == root.version() && after.children().size() == 2 &&
                after.children().back().uuid() == last.uuid(),
            "replay did not reproduce the root and its children");
    require(live_units.made->size() == 3 && replay_units.made->size() == 3,
            "live or replayed database made an unexpected unit");

    std::size_t publications = 0;
    for (const auto &[unit, live] : *live_units.made) {
        const auto found = replay_units.made->find(unit);
        require(found != replay_units.made->end(), "replay did not make a live unit");
        const auto newest = live.latest();
        require(unit != root.uuid() || Layout::publication(newest),
                "the root's newest generation has no parent-writer publication");
        std::optional live_view = newest;
        std::optional replay_view = found->second.latest();
        while (live_view && replay_view) {
            require(indexed_rows(*live_view) == indexed_rows(*replay_view),
                    "live and replayed generations hold different indexed rows");
            if (const auto link = Layout::publication(*live_view)) {
                ++publications;
                require(!Layout::find_uuid(*live_view, link->attempt) &&
                            !Layout::find_uuid(*replay_view, link->attempt),
                        "a publication added its attempt UUID to the canonical pool");
            }
            live_view = live_view->previous();
            replay_view = replay_view->previous();
        }
        require(!live_view && !replay_view,
                "live and replayed units hold different numbers of generations");
    }
    require(publications != 0, "no generation held a publication row");
}

void overlay_name_collisions_replay_effects_and_rename() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    const auto child_concept = child.create_instance(core::builtins::concept_id, "Reused");
    child.commit();
    root.start_transaction();
    const auto root_concept = root.create_instance(core::builtins::concept_id, "Reused");
    root.commit();

    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(9));
    child.commit();
    const auto verify_replay = [&](std::optional<core::Uuid> renamed) {
        auto replayed = engine::replay_changes(
            typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
        auto replay_storage = replayed.open(base::CountingUuidSource{});
        const auto replay_root = replay_storage->get_handle("main");
        const auto replay_child = replay_root.children().front();
        require(replay_child.version() == child.version() &&
                    replay_child.get(fixture.instance, "payload") == integer(9),
                "replay lost the ordinary overlay write across a visible name collision");
        require(replay_root.find_concept("Reused") == root_concept &&
                    replay_child.find_concept("Reused") ==
                        (renamed ? root_concept : child_concept) &&
                    replay_child.try_find_concept("Renamed") == renamed,
                "replay changed overlay concept lookup order or failed to apply the rename");
    };
    verify_replay(std::nullopt);

    child.start_transaction();
    child.set(child_concept, "name", core::Key::none(), core::Value::string("Renamed"));
    child.commit();
    verify_replay(child_concept);

    auto records = journal.snapshot();
    records.back().records.back() = core::Records::set({child_concept, "name", core::Key::none()},
                                                       core::Value::string("Thing"));
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        engine::replay_changes(typename Database::ReplayReceiver(Database(database_id, {})),
                               records);
    });
}

void fixed_readers_enumerate_children_during_writes_and_adoption() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto first = database.open(base::CountingUuidSource{});
    auto independent = database.open(base::CountingUuidSource{});
    auto root = first->get_handle("main");
    auto other_root = independent->get_handle("main");
    auto writer = root.create_handle(core::HandleMode::overlay);
    const auto reader = root.fixed();
    constexpr int passes = 16;
    std::barrier starting(3);
    std::exception_ptr read_failure;
    std::exception_ptr adoption_failure;
    std::jthread reading([&] {
        starting.arrive_and_wait();
        try {
            for (int pass = 0; pass != passes; ++pass) {
                require(!reader.children().empty(), "fixed reader lost an admitted child");
            }
        } catch (...) {
            read_failure = std::current_exception();
        }
    });
    std::jthread adopting([&] {
        starting.arrive_and_wait();
        try {
            for (int pass = 0; pass != passes; ++pass) {
                other_root.create_handle(core::HandleMode::overlay);
            }
        } catch (...) {
            adoption_failure = std::current_exception();
        }
    });
    starting.arrive_and_wait();
    for (int pass = 0; pass != passes; ++pass) {
        writer.start_transaction();
        writer.set_store("counter", core::Key::none(), integer(pass));
        writer.commit();
    }
    reading.join();
    adopting.join();
    for (const auto &failure : {read_failure, adoption_failure}) {
        if (failure) {
            std::rethrow_exception(failure);
        }
    }
    require(reader.children().size() == static_cast<std::size_t>(passes + 1) &&
                writer.try_get_store("counter") == integer(passes - 1),
            "concurrent adoption or child writes lost published state");
}

void value_validators_check_pending_writes_and_survive_replay() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(-5));
    root.commit();
    const auto before = root.fixed();
    auto child = root.create_handle(core::HandleMode::cow);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(-9));
    child.commit();
    const std::string rule =
        R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})";
    const auto install = [&] {
        root.set(fixture.definition, "validator", core::Key::none(), core::Value::string(rule));
    };
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(-7));
    install();
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] { root.commit(); });
    require(root.version() == before.version(), "failed validator commit was published");
    root.start_transaction();
    install();
    root.commit();
    require(root.get(fixture.instance, "payload") == integer(-5),
            "installing a validator rewrote an existing value");
    require(!before.property_definition(fixture.concept_id, "payload")->validator,
            "previous schema changed when a rule was installed");
    const auto installed = root.version();
    refuses<core::ValueError>(core::ValueFault::validator_failed,
                              [&] { child.merge_all_to_parent(); });
    require(root.version() == installed && root.get(fixture.instance, "payload") == integer(-5),
            "merge published a value rejected by the destination validator");

    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    auto after = replay_storage->get_handle("main");
    const auto definition = after.property_definition(fixture.concept_id, "payload");
    require(definition && definition->validator == rule, "journal replay lost validator metadata");
    require(after.get(fixture.instance, "payload") == integer(-5),
            "journal replay changed an untouched historical value");
    after.start_transaction();
    refuses<core::ValueError>(core::ValueFault::validator_failed, [&] {
        after.set(fixture.instance, "payload", core::Key::none(), integer(-1));
    });
    after.set(fixture.instance, "payload", core::Key::none(), integer(3));
    after.commit();
    require(after.get(fixture.instance, "payload") == integer(3),
            "replayed validator refused a passing value");
}

void schema_edits_validate_effective_writes_before_commit() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    const auto set_type = [&](std::string type) {
        root.set(fixture.definition, "property_type", core::Key::none(),
                 core::Value::string(std::move(type)));
    };
    const auto set_payload = [&](core::Value value) {
        root.set(fixture.instance, "payload", core::Key::none(), std::move(value));
    };
    const auto set_target = [&](core::Uuid target) {
        root.set(fixture.definition, "target_concept", core::Key::none(),
                 core::Value::reference(target));
    };

    root.start_transaction();
    set_type("number");
    root.commit();
    const auto before_type = root.version();
    const auto type_records = journal.snapshot().size();

    root.start_transaction();
    set_payload(integer(7));
    set_type("string");
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] { root.commit(); });
    require(root.version() == before_type && journal.snapshot().size() == type_records &&
                !root.try_get(fixture.instance, "payload"),
            "an invalid effective write published with a type change");

    const auto text = core::Value::string("seven");
    root.start_transaction();
    set_type("string");
    set_payload(text);
    set_type("number");
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] { root.commit(); });
    require(root.version() == before_type && journal.snapshot().size() == type_records &&
                !root.try_get(fixture.instance, "payload"),
            "an invalid effective write published after the type was restored");

    root.start_transaction();
    set_type("string");
    set_payload(text);
    set_type("number");
    set_payload(integer(7));
    root.commit();
    require(root.get(fixture.instance, "payload") == integer(7),
            "restoring the type blocked a compatible effective write");

    root.start_transaction();
    set_payload(integer(7));
    set_type("string");
    set_payload(text);
    root.commit();
    require(root.get(fixture.instance, "payload") == text,
            "a superseded write blocked a valid effective write");

    root.start_transaction();
    const auto allowed_concept = root.create_instance(core::builtins::concept_id, "Allowed");
    const auto other_concept = root.create_instance(core::builtins::concept_id, "Other");
    const auto allowed = root.create_instance(allowed_concept, "");
    const auto other = root.create_instance(other_concept, "");
    set_type(std::string(core::type_name(core::PropertyType::concept_instance)));
    root.commit();
    const auto before_target = root.version();
    const auto target_records = journal.snapshot().size();

    root.start_transaction();
    set_payload(core::Value::reference(other));
    set_target(allowed_concept);
    refuses<core::ValueError>(core::ValueFault::wrong_reference_target, [&] { root.commit(); });
    require(root.version() == before_target && journal.snapshot().size() == target_records &&
                root.get(fixture.instance, "payload") == text,
            "an invalid effective reference published with a narrowed target");

    root.start_transaction();
    set_payload(core::Value::reference(other));
    set_target(allowed_concept);
    const auto reference = core::Value::reference(allowed);
    set_payload(reference);
    root.commit();

    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    const auto after = replay_storage->get_handle("main");
    require(after.version() == root.version() &&
                after.get(fixture.instance, "payload") == reference &&
                after.property_definition(fixture.concept_id, "payload")->target_concept ==
                    allowed_concept,
            "replay did not reproduce the effective write and the final schema");
}

void replay_close_preserves_frozen_and_mixed_checkpoint_links() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto frozen = root.create_handle(core::HandleMode::cow);
    auto live = root.create_handle(core::HandleMode::overlay);
    auto mixed = live.create_handle({{live, core::HandleMode::overlay},
                                     {frozen, core::HandleMode::cow}});
    frozen.start_transaction();
    frozen.set(fixture.instance, "payload", core::Key::none(), integer(5));
    frozen.commit();
    for (int value = 1; value <= 3; ++value) {
        root.start_transaction();
        root.set(fixture.instance, "payload", core::Key::none(), integer(value));
        root.commit();
    }
    const auto frozen_version = frozen.version();
    const auto mixed_version = mixed.version();
    frozen.close();
    mixed.close();
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    auto replay_root = replay_storage->get_handle("main");
    const auto children = replay_root.children();
    require(children.size() == 2, "replay close changed root adoption");
    const auto replay_frozen = children.front();
    const auto replay_mixed = children.back().children().front();
    require(replay_frozen.closure() == core::ClosureState::closed &&
                replay_mixed.closure() == core::ClosureState::closed &&
                replay_frozen.at(frozen_version).version() == frozen_version &&
                replay_mixed.at(mixed_version).version() == mixed_version &&
                replay_frozen.get(fixture.instance, "payload") == integer(5) &&
                replay_mixed.get(fixture.instance, "payload") == integer(3),
            "replayed close changed captured links, values or closure state");
}

void wide_history_uses_immutable_blocks_live_and_after_replay() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    std::vector<core::Uuid> created;
    std::vector<core::PropertyRef> touched;
    root.start_transaction();
    for (unsigned i = 0; i != 520; ++i) {
        created.push_back(root.create_instance(fixture.concept_id, ""));
    }
    for (const auto &instance : created) {
        root.set(instance, "payload", core::Key::none(), integer(7));
        touched.push_back({instance, "payload", core::Key::none()});
    }
    const core::LayerChange wide{root.uuid(), root.commit()};
    const auto records = journal.snapshot();
    const auto verify = [&](const Database &db, core::Handle &handle) {
        const auto retained = handle.snapshot();
        require(handle.last_change(created.back()) == wide &&
                    handle.created_instances(wide) == created &&
                    handle.changed_properties(wide) == touched,
                "wide history lost ordered selectors");
        require(engine::detail::MigrationFixtureAccess::latest_history_is_lazy(db, wide.change),
                "wide publication retained selector buffers");
        handle.start_transaction();
        handle.set(created.back(), "payload", core::Key::none(), integer(8));
        const core::LayerChange next{handle.uuid(), handle.commit()};
        require(handle.last_change(created.back()) == next &&
                    retained.last_change(created.back()) == wide &&
                    retained.get(created.back(), "payload") == integer(7) &&
                    retained.created_instances(wide) == created &&
                    retained.changed_properties(wide) == touched,
                "later writes retargeted a retained wide history snapshot");
    };
    verify(database, root);
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), records);
    auto reopened = replayed.open(base::CountingUuidSource::continuing_after(created.back()));
    auto after = reopened->get_handle("main");
    verify(replayed, after);
}

void change_metadata_admits_any_captured_occurrence() {
    engine::BasicDatabase<Factory> database(database_id, {});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    const auto old = root.version().layers().front();
    auto frozen = root.create_handle(core::HandleMode::cow);
    root.start_transaction();
    const auto created = root.create_instance(fixture.concept_id, "");
    root.set(fixture.instance, "payload", core::Key::none(), integer(7));
    const core::LayerChange newer{root.uuid(), root.commit()};
    auto mixed = frozen.create_handle({{frozen, core::HandleMode::cow},
                                       {root, core::HandleMode::overlay}});
    require(mixed.changed_properties(newer) == root.changed_properties(newer) &&
                mixed.created_instances(newer) == std::vector{created} &&
                mixed.changed_properties(old) == root.changed_properties(old) &&
                mixed.created_instances(old) == root.created_instances(old),
            "change selectors rejected a later admitting ancestor occurrence");
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        frozen.changed_properties(newer);
    });
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        frozen.created_instances(newer);
    });
}

void multi_parent_birth_refuses_composed_inheritance_cycles_before_recording() {
    for (const auto first_mode : {core::HandleMode::cow, core::HandleMode::overlay}) {
        for (const auto second_mode : {core::HandleMode::cow, core::HandleMode::overlay}) {
            using Database = engine::BasicDatabase<CountedFactory>;
            CountedFactory factory;
            Database database(database_id, factory);
            engine::CaptureJournal journal;
            auto storage = database.open(base::CountingUuidSource{}, journal);
            auto root = storage->get_handle("main");
            root.start_transaction();
            const auto left = root.create_instance(core::builtins::concept_id, "Left");
            const auto right = root.create_instance(core::builtins::concept_id, "Right");
            root.commit();
            auto first = root.create_handle(core::HandleMode::cow);
            auto second = root.create_handle(core::HandleMode::cow);
            first.start_transaction();
            first.set(left, "extends", core::Key::text(right.text()),
                      core::Value::reference(right));
            first.commit();
            second.start_transaction();
            second.set(right, "extends", core::Key::text(left.text()),
                       core::Value::reference(left));
            second.commit();
            const auto first_version = first.version();
            const auto second_version = second.version();
            const auto recorded = journal.snapshot().size();
            const auto allocated = *factory.allocations;
            refuses<core::ValueError>(core::ValueFault::inheritance_cycle, [&] {
                first.create_handle({{first, first_mode}, {second, second_mode}});
            });
            require(first.children().empty() && second.children().empty() &&
                        first.version() == first_version && second.version() == second_version &&
                        journal.snapshot().size() == recorded && *factory.allocations == allocated,
                    "rejected cyclic birth recorded or published child adoption");

            // The same valid single-parent schema still uses ordinary creation.
            auto ordinary = first.create_handle(first_mode);
            require(ordinary.label() == "main.1.1" && first.children().size() == 1,
                    "rejected cyclic birth consumed the ordinal or broke single-parent birth");
            auto replayed = engine::replay_changes(
                typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
            auto replay_storage = replayed.open(base::CountingUuidSource{});
            const auto replay_root = replay_storage->get_handle("main");
            const auto children = replay_root.children();
            require(children.size() == 2 && children.front().children().size() == 1 &&
                        children.back().children().empty(),
                    "replay recovered an adoption from the rejected cyclic birth");
        }
    }
}

void property_definition_creation_and_attachment_are_atomic() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const std::vector<core::InitialProperty> initial{
        {"property_type", core::Key::none(), core::Value::string("number")},
        {"required", core::Key::none(), core::Value::boolean(false)}};
    root.start_transaction();
    const auto parent = root.create_instance(core::builtins::concept_id, "Parent");
    const auto child = root.create_instance(core::builtins::concept_id, "Child");
    root.set(child, "extends", core::Key::text(parent.text()), core::Value::reference(parent));
    root.create_property_definition(parent, "parent_field", initial);
    root.create_property_definition(child, "child_field", initial);
    root.commit();

    root.start_transaction();
    const auto before = root.view_identity();
    refuses<core::ValueError>(core::ValueFault::conflicting_definition, [&] {
        root.create_property_definition(child, "parent_field", initial);
    });
    refuses<core::ValueError>(core::ValueFault::conflicting_definition, [&] {
        root.create_property_definition(parent, "child_field", initial);
    });
    require(root.view_identity() == before, "refusing an attachment admitted pending operations");

    const auto field = root.create_property_definition(parent, "new_field", initial);
    const auto instance = root.create_instance(child, "");
    root.set(instance, "new_field", core::Key::none(), integer(13));
    root.commit();

    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.snapshot());
    auto replay_storage = replayed.open(base::CountingUuidSource{});
    const auto after = replay_storage->get_handle("main");
    const auto definition = after.property_definition(child, "new_field");
    require(after.version() == root.version() && definition && definition->definition == field &&
                after.get(instance, "new_field") == integer(13),
            "replay did not restore the attached definition and its first use");
}

struct BootstrapFailureJournal {
    struct State {
        bool fail = true;
        engine::JournalFailure failure = engine::JournalFailure::ordinary;
    };

    engine::CaptureJournal capture;
    std::shared_ptr<State> state = std::make_shared<State>();

    struct Attempt {
        engine::CaptureJournal::Attempt actual;
        std::shared_ptr<State> state;

        engine::JournalMark before() const {
            return actual.before();
        }

        base::Bytes publication_bytes() const {
            return actual.publication_bytes();
        }

        void add(const core::Record &record) {
            actual.add(record);
        }

        void add_batch(std::span<const core::Record> records) {
            if (state->fail && !records.empty() &&
                records.front().wire().kind == core::RecordKind::Begin) {
                state->fail = false;
                throw engine::JournalError(
                    engine::JournalPhase::staging,
                    {engine::Durability::refused,
                     state->failure,
                     std::make_exception_ptr(std::runtime_error("bootstrap admission")),
                     {}});
            }
            actual.add_batch(records);
        }

        engine::JournalResult make_durable(const core::CommitBody &body) {
            return actual.make_durable(body);
        }

        void rollback() noexcept {
            actual.rollback();
        }
    };

    Attempt begin(core::Uuid unit, core::Uuid transaction) const {
        return {capture.begin(unit, transaction), state};
    }
};

void failed_bootstrap_retries_without_a_second_root_lifecycle() {
    engine::BasicDatabase<Factory> database(database_id, {});
    BootstrapFailureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    try {
        (void)storage->get_handle("main");
        throw std::runtime_error("bootstrap failure was ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().cause != nullptr, "bootstrap cause lost");
    }
    auto root = storage->get_handle("main");
    require(root.version().layers().front().change == core::ChangeNumber::first(),
            "bootstrap did not become change one");
    root.start_transaction();
    require(root.commit() == core::ChangeNumber::first(),
            "initial no-op did not return bootstrap one");
    const auto capture = journal.capture.snapshot();
    require(capture.size() == 2 &&
                capture[0].records.front().wire().kind == core::RecordKind::Root &&
                capture[1].records.front().wire().kind == core::RecordKind::Begin,
            "bootstrap retry duplicated root or omitted ordinary records");
    require(capture[1].commit.wire().change.has_value() &&
                root.find_concept("concept") == core::builtins::concept_id,
            "retried builtin state missing");
    using Database = engine::BasicDatabase<Factory>;
    auto replayed = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), capture);
    require(replayed.open(base::CountingUuidSource{})->get_handle("main").version() ==
                root.version(),
            "bootstrap retry capture did not replay");
}

struct RetainedFactory {
    class Storage {
        Factory::Storage storage_;

        struct Faults {
            bool begin = false;
            bool put = false;
        };

        std::shared_ptr<Faults> faults_ = std::make_shared<Faults>();

      public:
        using Inner = Factory::Storage;
        using InternId = typename Inner::InternId;
        using KeyView = typename Inner::KeyView;
        using Bytes = typename Inner::Bytes;

        class View {
            typename Inner::View view_;

          public:
            inline static std::size_t previous_calls = 0;
            inline static bool fail_next_copy = false;

            View(typename Inner::View view) : view_(std::move(view)) {}

            View(const View &other) : View(copy(other)) {}

            View(View &&) noexcept = default;
            View &operator=(const View &) = default;
            View &operator=(View &&) noexcept = default;

          private:
            static typename Inner::View copy(const View &other) {
                if (std::exchange(fail_next_copy, false)) {
                    throw std::bad_alloc();
                }
                return other.view_;
            }

          public:
            bool empty() const {
                return view_.empty();
            }

            View empty_model() const {
                return View(view_.empty_model());
            }

            auto generation() const {
                return view_.generation();
            }

            inline static base::Bytes duplicate_block{};

            auto get(KeyView key) const {
                auto value = view_.get(key);
                if (value && !duplicate_block.empty() &&
                    std::ranges::equal(key, engine::model_detail::storage_bytes(duplicate_block))) {
                    // Two equal-width selectors, both referring to the first instance.
                    static thread_local std::vector<std::byte> block;
                    block.assign(value->begin(), value->end());
                    std::copy_n(block.begin(), 8, block.begin() + block.size() / 2);
                    value = Bytes(block);
                }
                return value;
            }

            auto find_intern(KeyView key) const {
                return view_.find_intern(key);
            }

            auto interned(InternId id) const {
                return view_.interned(id);
            }

            template <class Visitor> void for_prefix(KeyView prefix, Visitor &&visitor) const {
                view_.for_prefix(prefix, std::forward<Visitor>(visitor));
            }

            std::optional<View> previous() const {
                ++previous_calls;
                const auto previous = view_.previous();
                return previous ? std::optional(View(*previous)) : std::nullopt;
            }
        };

        class Writer {
            std::unique_ptr<typename Inner::Writer> writer_;
            std::shared_ptr<Faults> faults_;

          public:
            Writer(std::unique_ptr<typename Inner::Writer> writer, std::shared_ptr<Faults> faults)
                : writer_(std::move(writer)), faults_(std::move(faults)) {}

            auto get(KeyView key) {
                return writer_->get(key);
            }

            auto first_at_or_after(KeyView key) {
                return writer_->first_at_or_after(key);
            }

            auto find_intern(KeyView key) {
                return writer_->find_intern(key);
            }

            auto interned(InternId id) {
                return writer_->interned(id);
            }

            auto intern(KeyView key) {
                return writer_->intern(key);
            }

            template <class Visitor> void for_prefix(KeyView prefix, Visitor &&visitor) {
                writer_->for_prefix(prefix, std::forward<Visitor>(visitor));
            }

            void put(KeyView key, Bytes value) {
                if (std::exchange(faults_->put, false)) {
                    throw std::bad_alloc();
                }
                writer_->put(key, value);
            }

            bool erase(KeyView key) {
                return writer_->erase(key);
            }

            void record(engine::RecordNumber number, Bytes value) {
                writer_->record(number, value);
            }

            auto commit() {
                return writer_->commit();
            }

            template <class Hook> auto commit(Hook &&hook) {
                return writer_->commit(std::forward<Hook>(hook));
            }

            void abort() {
                writer_->abort();
            }
        };

        Storage(Inner storage) : storage_(std::move(storage)) {}

        View latest() const {
            return View(storage_.latest());
        }

        auto begin() {
            if (std::exchange(faults_->begin, false)) {
                throw std::bad_alloc();
            }
            return std::make_unique<Writer>(storage_.begin(), faults_);
        }

        void fail_next_begin() {
            faults_->begin = true;
        }

        void fail_next_put() {
            faults_->put = true;
        }
    };

    struct State {
        std::map<core::Uuid, Storage> units;
        std::optional<core::Uuid> root;
        unsigned makes = 0;
        unsigned opens = 0;
        unsigned stales = 0;
        unsigned retired = 0;
        std::optional<core::Uuid> blocked;
        bool fail_make = false;
        bool fail_begin = false;
    };

    std::shared_ptr<State> state = std::make_shared<State>();

    Storage make(const engine::UnitDefinition &definition) const {
        ++state->makes;
        if (std::exchange(state->fail_make, false)) {
            throw std::bad_alloc();
        }
        Storage storage = Factory{}.make(definition.id);
        if (std::exchange(state->fail_begin, false)) {
            storage.fail_next_begin();
        }
        const auto found = state->units.find(definition.id);
        if (found != state->units.end() && found->second.latest().empty()) {
            found->second = storage;
        } else {
            state->units.emplace(definition.id, storage);
        }
        if (!definition.owner()) {
            state->root = definition.id;
        }
        return storage;
    }

    Storage open(core::Uuid id) const {
        ++state->opens;
        if (state->blocked == id) {
            throw std::runtime_error("unavailable selected child");
        }
        return state->units.at(id);
    }

    void mark_stale() const {
        ++state->stales;
    }

    void retire_writing() const noexcept {
        ++state->retired;
    }

    std::optional<Storage> lookup_root(std::string_view name) const {
        if (!state->root) {
            return std::nullopt;
        }
        auto storage = open(*state->root);
        if (storage.latest().empty()) {
            return std::nullopt;
        }
        const auto descriptor = engine::UnitMetadata<Storage>::require(storage.latest());
        return descriptor.definition.label == name ? std::optional(storage) : std::nullopt;
    }
};

void committed_overlay_snapshot_catches_up_missing_ancestor_publications() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    Database writer(database_id, factory);
    auto storage = writer.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto child = root.create_handle(core::HandleMode::overlay);
    auto leaf = child.create_handle(core::HandleMode::overlay);

    Database reader(database_id, factory);
    reader.adopt(factory.open(root.uuid()));
    auto session = reader.open(base::CountingUuidSource{});
    auto observed = session->get_handle("main").children().at(0).children().at(0);
    const auto pinned = observed.snapshot(core::SnapshotState::committed);

    // Skip two publications between reads. Each child checkpoint needs the
    // previous parent change, while the live view must see the latest one.
    for (int value = 1; value <= 2; ++value) {
        leaf.start_transaction();
        leaf.set_store("leaf", core::Key::none(), integer(value));
        leaf.commit();
        child.start_transaction();
        child.set_store("child", core::Key::none(), integer(value));
        child.commit();
        root.start_transaction();
        root.set(fixture.instance, "payload", core::Key::none(), integer(value));
        root.commit();
    }

    const auto current = observed.snapshot(core::SnapshotState::committed);
    require(current.version() == leaf.version() &&
                current.get(fixture.instance, "payload") == integer(2) &&
                current.try_get_store("leaf") == integer(2),
            "child-first refresh lost a committed ancestor or local publication");
    const auto historical = observed.at(current.version().layers().front().change);
    require(historical.get(fixture.instance, "payload") == integer(1) &&
                historical.ancestor(child.uuid()).try_get_store("child") == integer(1),
            "overlay checkpoint used the newest ancestor instead of the captured one");
    require(!pinned.try_get(fixture.instance, "payload") && !pinned.try_get_store("leaf"),
            "refresh changed an existing committed snapshot");
}

void adopted_lists_reject_duplicate_selectors() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    Database original(database_id, factory);
    auto storage = original.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    for (int i = 0; i < 2; ++i) {
        const auto id = root.create_instance(fixture.concept_id, "");
        root.set(id, "payload", core::Key::none(), integer(i));
    }
    const core::LayerChange change{root.uuid(), root.commit()};
    Database adopted(database_id, factory);
    adopted.adopt(factory.open(root.uuid()));
    auto reopened = adopted.open(base::CountingUuidSource{});
    const auto view = reopened->get_handle("main");
    auto &fault = RetainedFactory::Storage::View::duplicate_block;
    for (const auto kind : {8U, 9U}) {
        key_encoding::KeyWriter key;
        engine::model_detail::number(key, 8);
        engine::model_detail::number(key, kind);
        engine::model_detail::number(key, 0);
        fault = key.take();
        refuses<base::Damaged>(base::Damage::not_canonical, [&] {
            if (kind == 8) {
                static_cast<void>(view.created_instances(change));
            } else {
                static_cast<void>(view.changed_properties(change));
            }
        });
        fault.clear();
    }
}

void trusted_root_adoption_rebuilds_only_metadata_and_refreshes_published_roots() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    Database original(database_id, factory);
    auto first_storage = original.open(base::CountingUuidSource{});
    auto first = first_storage->get_handle("main");
    const auto fixture = populate(first);
    first.start_transaction();
    first.set(fixture.instance, "payload", core::Key::none(), integer(1));
    const auto initial_change = first.commit();
    auto child = first.create_handle(core::HandleMode::cow);
    const auto initial = first.fixed();
    // An unregistered private candidate exists physically but is not a child.
    (void)factory.make(
        {core::Uuid{}, {{first.uuid(), core::HandleMode::overlay, first.version()}}, "orphan"});
    Database adopted(database_id, factory);
    adopted.adopt(factory.open(first.uuid()));
    auto second_storage = adopted.open(base::CountingUuidSource{});
    auto second = second_storage->get_handle("main");
    require(second.version() == first.version() && second.children().size() == 1 &&
                second.children().front().uuid() == child.uuid(),
            "adoption lost metadata or exposed an orphan");
    require(second.at(initial_change).get(fixture.instance, "payload") == integer(1),
            "adoption reconstructed history by current values");
    require(second != first, "independent runtime database identities collapsed");
    second.start_transaction();
    second.set(fixture.instance, "payload", core::Key::none(), integer(2));
    second.commit();
    require(first.get(fixture.instance, "payload") == integer(2) &&
                initial.get(fixture.instance, "payload") == integer(1),
            "foreign publication was not refreshed or changed a held view");
    Database lazy(database_id, factory);
    auto lazy_storage = lazy.open(base::CountingUuidSource{});
    auto after = lazy_storage->get_handle("main");
    require(after.get(fixture.instance, "payload") == integer(2) && after.children().size() == 1,
            "Factory lookup_root/open did not adopt trusted descriptors");
    require(after.last_change(fixture.instance).change ==
                second.last_change(fixture.instance).change,
            "adopted metadata-only history lost source coordinates");
}

struct CountedSource {
    std::shared_ptr<unsigned> calls = std::make_shared<unsigned>();
    std::shared_ptr<std::optional<core::Uuid>> last = std::make_shared<std::optional<core::Uuid>>();
    base::CountingUuidSource source;

    core::Uuid next() {
        ++*calls;
        const auto value = source.next();
        *last = value;
        return value;
    }
};

void repeated_close_keeps_the_original_publication() {
    RetainedFactory factory;
    CountedSource source;
    engine::CaptureJournal journal;
    engine::BasicDatabase<RetainedFactory> database(database_id, factory);
    auto storage = database.open(source, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto alias = root;
    auto fixed = root.fixed();
    engine::BasicDatabase<RetainedFactory> peer_database(database_id, factory);
    auto peer = peer_database.open(source, journal);
    auto cached = peer->get_handle("main");
    const auto version = root.version();
    const auto initial_records = journal.snapshot().size();
    root.start_transaction();
    refuses<core::StateError>(core::StateFault::transaction_open, [&] { alias.close(); });
    root.rollback();
    const auto initial_draws = *source.calls;
    root.close();
    require(root.closure() == core::ClosureState::closed && root.version() == version &&
                journal.snapshot().size() == initial_records + 1 &&
                *source.calls == initial_draws + 1,
            "first close did not publish exactly one unnumbered close");
    const auto generation = factory.state->units.at(root.uuid()).latest().generation();

    alias.close();
    cached.close();
    engine::BasicDatabase<RetainedFactory> reopened_database(database_id, factory);
    auto reopened = reopened_database.open(source, journal);
    auto again = reopened->get_handle("main");
    again.close();
    refuses<core::StateError>(core::StateFault::fixed_handle, [&] { fixed.close(); });
    require(again.closure() == core::ClosureState::closed && again.version() == version &&
                again.concept_of(fixture.instance) == fixture.concept_id &&
                journal.snapshot().size() == initial_records + 1 &&
                *source.calls == initial_draws + 1 &&
                factory.state->units.at(again.uuid()).latest().generation() == generation,
            "repeated close changed the publication, journal, UUID source or reads");
}

void child_refusal_precedes_source_journal_factory_and_storage_work() {
    RetainedFactory factory;
    CountedSource source;
    engine::CaptureJournal journal;
    engine::BasicDatabase<RetainedFactory> database(database_id, factory);
    auto storage = database.open(source, journal);
    auto root = storage->get_handle("main");
    root.start_transaction();
    const auto calls = *source.calls;
    const auto makes = factory.state->makes;
    const auto records = journal.snapshot().size();
    const auto version = root.version();
    refuses<core::StateError>(core::StateFault::transaction_open,
                              [&] { root.create_handle(core::HandleMode::overlay); });
    require(*source.calls == calls && factory.state->makes == makes &&
                journal.snapshot().size() == records && root.version() == version,
            "refused child creation consumed source/journal/factory/publication work");
    root.rollback();
    auto child = root.create_handle(core::HandleMode::overlay);
    const auto captured = journal.snapshot();
    require(root.version() == version && captured.back().handle == root.uuid() &&
                core::RecordFields::uuid(captured.back().records.front().wire().child->handle) ==
                    child.uuid(),
            "child event did not use parent journal/unchanged parent change");
}

struct ControlledJournal {
    struct State {
        bool staging_io = false, staging_ordinary = false, confirmed_exception = false,
             returned_failure = false;
        bool recovery_io = false, commit_io = false;
        std::map<core::Uuid, core::Uuid> stopped;
        unsigned repairs = 0;
        unsigned durable_calls = 0;
        unsigned rollbacks = 0;
        std::function<void(core::Uuid)> recovery_probe{};
        core::Uuid last_attempt;
        std::exception_ptr cause =
            std::make_exception_ptr(std::runtime_error("original journal cause"));
    };

    engine::CaptureJournal capture;
    std::shared_ptr<State> state = std::make_shared<State>();

    struct Attempt {
        engine::CaptureJournal::Attempt actual;
        std::shared_ptr<State> state;
        core::Uuid unit, attempt;

        engine::JournalMark before() const {
            return actual.before();
        }

        base::Bytes publication_bytes() const {
            return actual.publication_bytes();
        }

        void add(const core::Record &record) {
            add_batch(std::span<const core::Record>(&record, 1));
        }

        void add_batch(std::span<const core::Record> records) {
            if (std::exchange(state->staging_ordinary, false)) {
                throw engine::JournalError(engine::JournalPhase::staging,
                                           {engine::Durability::refused,
                                            engine::JournalFailure::ordinary,
                                            state->cause,
                                            {}});
            }
            if (std::exchange(state->staging_io, false)) {
                state->stopped.insert_or_assign(unit, attempt);
                throw engine::JournalError(
                    engine::JournalPhase::staging,
                    {engine::Durability::refused, engine::JournalFailure::io, state->cause, {}});
            }
            actual.add_batch(records);
        }

        engine::JournalResult make_durable(const core::CommitBody &body) {
            ++state->durable_calls;
            if (std::exchange(state->commit_io, false)) {
                throw engine::JournalError(
                    engine::JournalPhase::commit,
                    {engine::Durability::refused, engine::JournalFailure::io, state->cause, {}});
            }
            auto result = actual.make_durable(body);
            if (std::exchange(state->confirmed_exception, false)) {
                throw engine::JournalError(engine::JournalPhase::commit,
                                           {engine::Durability::confirmed,
                                            engine::JournalFailure::ordinary,
                                            state->cause,
                                            {}});
            }
            if (std::exchange(state->returned_failure, false)) {
                return {engine::Durability::confirmed,
                        engine::JournalFailure::ordinary,
                        state->cause,
                        {}};
            }
            return result;
        }

        void rollback() noexcept {
            ++state->rollbacks;
            actual.rollback();
        }
    };

    void recover_after_staging_failure(core::Uuid unit, core::Uuid attempt) const {
        if (state->recovery_probe) {
            state->recovery_probe(unit);
        }
        require(state->stopped.at(unit) == attempt, "repair did not identify stopped attempt");
        if (std::exchange(state->recovery_io, false)) {
            throw engine::JournalError(
                engine::JournalPhase::staging,
                {engine::Durability::refused, engine::JournalFailure::io, state->cause, {}});
        }
        ++state->repairs;
        state->stopped.erase(unit);
    }

    Attempt begin(core::Uuid unit, core::Uuid attempt) const {
        require(!state->stopped.contains(unit), "stopped journal reused before internal repair");
        state->last_attempt = attempt;
        return {capture.begin(unit, attempt), state, unit, attempt};
    }
};

void receipt_staging_failure_keeps_the_session_retryable() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    ControlledJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.install_migrations();
    root.set(fixture.instance, "payload", core::Key::none(), integer(5));
    root.commit();
    const auto fixed = root.fixed();

    auto runner = std::make_shared<BulkMigrationRunner>();
    const std::string source = "class Increment:\n    pass\n";
    const auto stored = engine::detail::MigrationFixtureAccess::store_conversion(
        database, journal, fixture.concept_id,
        {source, "Increment", runner->runtime_manifest(),
         core::migration_encoding::digest(source)});
    root.set_migration_runner(runner);
    const auto before = root.version();
    const auto receipt = [&] {
        return root.try_get_store(engine::migration::applied_store_property,
                                  engine::migration::receipt_key(fixture.instance, stored.second));
    };

    root.start_transaction();
    const auto failed = root.transaction_info()->attempt;
    require(root.run_migrations(fixture.concept_id) == 1 && receipt(),
            "bulk conversion did not stage the expected receipt");
    root.set(fixture.instance, "payload", core::Key::none(), integer(777));
    const auto durable_calls = journal.state->durable_calls;
    journal.state->staging_io = true;
    const auto verify_failure = [&](const engine::JournalError &error) {
        require(error.phase() == engine::JournalPhase::staging && error.known_noncommit() &&
                    error.result().failure == engine::JournalFailure::io &&
                    error.result().cause == journal.state->cause &&
                    error.handle_uuid() == root.uuid() && error.attempt_uuid() == failed,
                "receipt staging failure lost its original diagnostic or caller attempt");
    };
    bool failed_commit = false;
    try {
        root.commit();
    } catch (const engine::JournalError &error) {
        verify_failure(error);
        failed_commit = true;
    }
    const auto ended = root.transaction_info();
    require(failed_commit && ended && ended->rollback_only && ended->attempt == failed &&
                journal.state->durable_calls == durable_calls && root.version() == before &&
                !receipt() && fixed.get(fixture.instance, "payload") == integer(5) &&
                storage->transaction_outcome(root.uuid(), failed).status() ==
                    core::TransactionStatus::not_committed,
            "failed final receipt append published state or lost the rollback-only attempt");

    bool acknowledged = false;
    try {
        root.rollback();
    } catch (const engine::JournalError &error) {
        verify_failure(error);
        acknowledged = true;
    }
    require(acknowledged && !root.transaction_info() && journal.state->repairs == 0,
            "ending the failed receipt attempt lost its sticky error");
    root.start_transaction();
    require(journal.state->repairs == 1 && root.transaction_info()->attempt != failed &&
                root.run_migrations(fixture.concept_id) == 1,
            "same-session bulk retry did not repair the stopped journal");
    root.set(fixture.instance, "payload", core::Key::none(), integer(888));
    root.commit();
    require(root.get(fixture.instance, "payload") == integer(888) && receipt(),
            "retry lost the converted record or receipt");
}

void retiring_a_session_preserves_a_rollback_only_siblings_view() {
    engine::BasicDatabase<Factory> database(database_id, {});
    ControlledJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    root.commit();
    auto first = root.create_handle(core::HandleMode::overlay);
    auto second = root.create_handle(core::HandleMode::overlay);
    first.start_transaction();
    journal.state->staging_io = true;
    try {
        first.set(fixture.instance, "payload", core::Key::none(), integer(2));
        throw std::runtime_error("first sibling ignored staging I/O failure");
    } catch (const engine::JournalError &error) {
        require(error.phase() == engine::JournalPhase::staging, "wrong first sibling failure");
    }
    second.start_transaction();
    second.set(fixture.instance, "payload", core::Key::none(), integer(3));
    journal.state->commit_io = true;
    try {
        second.commit();
        throw std::runtime_error("second sibling ignored publication failure");
    } catch (const engine::JournalError &error) {
        require(error.phase() == engine::JournalPhase::commit, "wrong second sibling failure");
    }

    auto fresh = database.open(base::CountingUuidSource{});
    auto live_root = fresh->get_handle("main");
    live_root.start_transaction();
    live_root.set(fixture.instance, "payload", core::Key::none(), integer(4));
    live_root.commit();
    auto live_first = live_root.children().front();
    live_first.start_transaction();
    live_first.rollback();

    refuses<core::StateError>(core::StateFault::stale_after_io_failure, [&] { first.commit(); });
    refuses<core::StateError>(core::StateFault::stale_after_io_failure, [&] { first.rollback(); });
    require(first.get(fixture.instance, "payload") == integer(1) &&
                live_first.get(fixture.instance, "payload") == integer(4),
            "ending a stale rollback-only sibling replaced its retained read view");
}

void failed_commit_preparation_ends_the_attempt() {
    engine::BasicDatabase<RetainedFactory> database(database_id, {});
    ControlledJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    const auto before = root.version();
    const auto durable_calls = journal.state->durable_calls;
    const auto rollbacks = journal.state->rollbacks;
    root.start_transaction();
    const auto failed = journal.state->last_attempt;
    const auto unpublished = root.create_instance(fixture.concept_id, "");
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));

    bool allocation_failed = false;
    // Building the publication copies the captured storage view.
    RetainedFactory::Storage::View::fail_next_copy = true;
    try {
        static_cast<void>(root.commit());
    } catch (const std::bad_alloc &) {
        allocation_failed = true;
    }
    RetainedFactory::Storage::View::fail_next_copy = false;

    require(allocation_failed, "commit preparation did not hit the injected allocation failure");
    require(root.in_transaction() == core::InTransaction::none,
            "failed commit preparation left the transaction open");
    require(journal.state->durable_calls == durable_calls &&
                journal.state->rollbacks == rollbacks + 1,
            "failed commit preparation did not roll back without a durability call");
    require(storage->transaction_outcome(root.uuid(), failed).status() ==
                core::TransactionStatus::not_committed,
            "failed commit preparation did not record a known noncommit");
    require(root.version() == before && !root.try_get(fixture.instance, "payload"),
            "failed commit preparation changed the published state");
    refuses<core::KeyError>(core::KeyFault::unknown_instance,
                            [&] { root.concept_of(unpublished); });

    root.start_transaction();
    require(journal.state->last_attempt != failed, "retry reused the failed attempt UUID");
    root.set(fixture.instance, "payload", core::Key::none(), integer(2));
    require(root.commit() == before.layers().front().change.next() &&
                root.get(fixture.instance, "payload") == integer(2),
            "retry did not publish at the next available change");
}

void journal_failures_retain_accepted_pending_and_preserve_committed_outcomes() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    ControlledJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    root.start_transaction();
    root.set(fixture.instance, "payload", core::Key::none(), integer(1));
    const auto pending_only = root.create_instance(fixture.concept_id, "");
    auto captured_query =
        root.find(fixture.concept_id,
                  core::Conditions::leaf("payload", core::Conditions::equals(integer(1))));
    const auto fixed_before_stage = root.fixed();
    const auto failed_attempt = journal.state->last_attempt;
    journal.state->staging_io = true;
    try {
        root.set(fixture.instance, "payload", core::Key::none(), integer(2));
        throw std::runtime_error("staging I/O failure ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().cause == journal.state->cause, "staging original cause replaced");
    }
    require(!root.try_get(fixture.instance, "payload") &&
                !fixed_before_stage.try_get(fixture.instance, "payload"),
            "known staging I/O did not expose transaction-start base");
    refuses<core::KeyError>(core::KeyFault::unknown_instance,
                            [&] { root.concept_of(pending_only); });
    const auto captured_result = captured_query.next();
    require(captured_result && captured_result->instance_uuid() == fixture.instance,
            "staging rollback changed an already captured query");
    require(root.in_transaction() == core::InTransaction::open,
            "failed transaction marker was not open");
    refuses<core::StateError>(core::StateFault::transaction_open,
                              [&] { root.start_transaction(); });
    try {
        root.rollback();
        throw std::runtime_error("staging end error was forgotten");
    } catch (const engine::JournalError &error) {
        require(error.phase() == engine::JournalPhase::staging &&
                    error.result().cause == journal.state->cause,
                "transaction end replaced original staging failure");
    }
    require(root.in_transaction() == core::InTransaction::none,
            "failed marker acknowledgement did not end transaction");
    refuses<core::StateError>(core::StateFault::no_transaction, [&] { root.commit(); });
    require(storage->transaction_outcome(root.uuid(), failed_attempt).status() ==
                core::TransactionStatus::not_committed,
            "known staging noncommit lost");
    root.start_transaction();
    root.rollback();
    require(journal.state->repairs == 1, "same-session begin did not replace stopped journal");
    auto fresh = database.open(base::CountingUuidSource{}, journal);
    auto live = fresh->get_handle("main");
    require(!live.try_get(fixture.instance, "payload"),
            "staged values were published during failure");
    live.start_transaction();
    live.set(fixture.instance, "payload", core::Key::none(), integer(3));
    const auto known_committed_attempt = journal.state->last_attempt;
    const auto expected = live.version().layers().front().change.next();
    journal.state->confirmed_exception = true;
    try {
        live.commit();
        throw std::runtime_error("confirmed postcommit observer failure ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().durability == engine::Durability::confirmed &&
                    error.result().cause == journal.state->cause,
                "confirmed failure was reclassified");
    }
    require(live.get(fixture.instance, "payload") == integer(3),
            "confirmed failure discarded retained pending view");
    require(core::detail::ReadCapture::from(live).get(fixture.instance, "payload") == integer(3) &&
                !core::detail::ReadCapture::from(live, core::SnapshotState::committed)
                     .try_get(fixture.instance, "payload"),
            "internal capture lost the difference between retained pending and committed reads");
    refuses<core::StateError>(core::StateFault::stale_after_io_failure, [&] { live.snapshot(); });
    refuses<core::StateError>(core::StateFault::stale_after_io_failure, [&] { live.fixed(); });
    refuses<core::StateError>(core::StateFault::stale_after_io_failure, [&] { live.at(expected); });
    refuses<core::StateError>(core::StateFault::stale_after_io_failure,
                              [&] { live.at(live.version()); });
    require(fresh->transaction_outcome(live.uuid(), known_committed_attempt) ==
                core::TransactionOutcome::committed(expected),
            "known commit was labelled noncommit");
    auto blocked = database.open(base::CountingUuidSource{});
    refuses<core::StateError>(core::StateFault::rebuilding, [&] { blocked->get_handle("main"); });
    auto recovered = engine::replay_changes(
        typename Database::ReplayReceiver(Database(database_id, {})), journal.capture.snapshot());
    auto recovered_storage = recovered.open(base::CountingUuidSource{});
    const auto recovered_root = recovered_storage->get_handle("main");
    require(recovered_root.version().layers().front().change == expected &&
                recovered_root.get(fixture.instance, "payload") == integer(3),
            "confirmed source did not recover without reusing its change");
    Database returned_database(database_id, {});
    ControlledJournal returned_journal;
    auto returned_storage = returned_database.open(base::CountingUuidSource{}, returned_journal);
    auto returned = returned_storage->get_handle("main");
    returned.start_transaction();
    returned.set_store("pending", core::Key::none(), integer(5));
    const auto returned_attempt = returned_journal.state->last_attempt;
    returned_journal.state->returned_failure = true;
    try {
        returned.commit();
        throw std::runtime_error("returned confirmed failure ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().durability == engine::Durability::confirmed &&
                    error.result().cause == returned_journal.state->cause,
                "returned diagnostic was lost/reclassified");
    }
    require(returned.try_get_store("pending") == integer(5) &&
                returned_storage->transaction_outcome(returned.uuid(), returned_attempt) ==
                    core::TransactionOutcome::committed(core::ChangeNumber::first().next()),
            "returned confirmed failure discarded pending store or labelled commit absent");
}

void parent_adoption_and_required_unit_loading_do_not_touch_siblings() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    Database original(database_id, factory);
    auto storage = original.open(base::CountingUuidSource{});
    auto parent = storage->get_handle("main");
    const auto fixture = populate(parent);
    auto first = parent.create_handle(core::HandleMode::overlay);
    auto second = parent.create_handle(core::HandleMode::cow);
    const auto root_storage = factory.open(parent.uuid());
    factory.state->blocked = second.uuid();
    const auto opened = factory.state->opens;
    using Metadata = engine::UnitMetadata<RetainedFactory::Storage>;
    const auto first_definition =
        Metadata::require(factory.state->units.at(first.uuid()).latest()).definition;
    const auto second_definition =
        Metadata::require(factory.state->units.at(second.uuid()).latest()).definition;
    require(Metadata::child_definition(root_storage.latest(), first.uuid()) == first_definition &&
                Metadata::child_definition(root_storage.latest(), second.uuid()) ==
                    second_definition &&
                factory.state->opens == opened,
            "lazy parent definition lookup opened a child or lost actual creation metadata");
    Database adopted(database_id, factory);
    adopted.adopt(root_storage);
    auto session = adopted.open(base::CountingUuidSource{});
    auto root = session->get_handle("main");
    require(factory.state->opens == opened &&
                root.concept_of(fixture.instance) == fixture.concept_id,
            "adopting/reading parent opened a child");
    root.start_transaction();
    root.set_store("preserve-child-definitions", core::Key::none(), integer(9));
    root.commit();
    root.start_transaction();
    root.set_store("preserve-child-definitions", core::Key::none(), integer(10));
    root.rollback();
    require(Metadata::child_definition(root_storage.latest(), first.uuid()) == first_definition &&
                Metadata::child_definition(root_storage.latest(), second.uuid()) ==
                    second_definition &&
                factory.state->opens == opened,
            "ordinary parent commit/rollback changed definitions or opened a sibling");
    const auto selected = root.child_by_id(first.uuid());
    require(selected.uuid() == first.uuid() && factory.state->opens == opened + 1,
            "direct lookup admitted more than the requested child");
    require(root.child_by_id(first.uuid()).uuid() == selected.uuid() &&
                factory.state->opens == opened + 1,
            "repeated lookup reopened a retained child");
    adopted.ensure_required_unit(first.uuid());
    require(factory.state->opens == opened + 1, "selected child loading opened its sibling");
    bool failed = false;
    try {
        adopted.ensure_required_unit(second.uuid());
    } catch (const std::runtime_error &) {
        failed = true;
    }
    require(failed && root.concept_of(fixture.instance) == fixture.concept_id,
            "child fault broke parent reads");
    auto next = root.create_handle(core::HandleMode::overlay);
    require(next.label() == "main.3",
            "lazy child cache replaced committed ordinal/registry authority");
}

void merge_requires_child_and_parent_authorities_across_engine_owners() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    engine::CaptureJournal journal;
    Database one(database_id, factory);
    auto storage = one.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(2));
    child.commit();
    Database two(database_id, factory);
    two.adopt(factory.open(root.uuid()));
    auto peer_storage = two.open(base::CountingUuidSource{});
    auto peer_root = peer_storage->get_handle("main");
    auto peer_child = peer_root.children().front();
    peer_child.start_transaction();
    const auto before = root.version();
    const auto captured = journal.snapshot().size();
    refuses<core::WriterBusy>(core::StateFault::writer_busy, [&] { child.merge_all_to_parent(); });
    require(root.version() == before && journal.snapshot().size() == captured &&
                !root.try_get(fixture.instance, "payload"),
            "refused cross-owner merge changed parent or journal");
    peer_child.rollback();
    child.merge_all_to_parent();
    require(root.get(fixture.instance, "payload") == integer(2),
            "released source authority did not allow merge retry");
}

void replay_refuses_a_conflicting_or_missing_effective_map_placement(bool duplicate) {
    using Database = engine::BasicDatabase<Factory>;
    engine::CaptureJournal journal;
    Database live(database_id, {});
    auto storage = live.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    const auto first = core::Key::text("a");
    const auto second = core::Key::text("b");
    root.start_transaction();
    root.set(fixture.definition, "shape", core::Key::none(), core::Value::string("map"));
    if (duplicate) {
        root.set(fixture.instance, "payload", first, integer(1));
    }
    root.commit();
    const auto baseline = root.version();
    const auto prior = journal.snapshot();
    std::optional<core::MapPlacement> conflicting_position;
    if (duplicate) {
        const auto &first_set = *prior.back().records.back().wire().set;
        const auto first_position = core::RecordFields::keyed_placement(first_set);
        require(first_position && first_position->authored, "missing valid baseline placement");
        conflicting_position = first_position->authored;
    }
    root.start_transaction();
    root.set(fixture.instance, "payload", second, integer(2));
    root.commit();
    auto conflicting = journal.snapshot().back();
    const auto second_position = core::RecordFields::keyed_placement(*conflicting.records.back().wire().set);
    conflicting.records.back() = core::Records::set({fixture.instance, "payload", second}, integer(2),
        core::KeyedPlacement{second_position->incarnation, conflicting_position});

    typename Database::ReplayReceiver receiver(Database(database_id, {}));
    for (const auto &change : prior) {
        engine::apply_change(receiver, engine::validate_change(change));
    }
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        engine::apply_change(receiver, engine::validate_change(conflicting));
    });
    auto replayed = receiver.finish();
    auto recovered = replayed.open(base::CountingUuidSource{});
    const auto current = recovered->get_handle("main");
    const auto keys = duplicate ? std::vector{first} : std::vector<core::Key>{};
    require(current.version() == baseline && current.keys(fixture.instance, "payload") == keys &&
                (!duplicate || current.get(fixture.instance, "payload", first) == integer(1)),
            "failed replay changed the published key, value, or version");
}

enum class ActivationInput { prior_list, dormant_placements, prospective_list };

void replay_refuses_an_omitted_owner_activation(ActivationInput input) {
    using Database = engine::BasicDatabase<Factory>;
    engine::CaptureJournal journal;
    Database live(database_id, {});
    auto storage = live.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    const auto early = core::Key::index(core::NumericCodec::position(0));
    const auto late = core::Key::index(core::NumericCodec::position(8));
    const auto shape = [&](std::string_view shape) {
        root.set(fixture.definition, "shape", core::Key::none(), core::Value::string(std::string(shape)));
    };
    const auto seed = [&] {
        root.set(fixture.instance, "payload", late, integer(8));
        root.set(fixture.instance, "payload", early, integer(0));
    };
    root.start_transaction();
    shape(input == ActivationInput::dormant_placements ? "map" : "list");
    if (input != ActivationInput::prospective_list) {
        seed();
    }
    root.commit();
    if (input == ActivationInput::dormant_placements) {
        root.start_transaction();
        shape("list");
        root.commit();
    }
    const auto prior = journal.snapshot();
    const auto baseline = root.version();
    root.start_transaction();
    if (input == ActivationInput::prospective_list) {
        seed();
    }
    shape("map");
    root.commit();
    auto omitted = journal.snapshot().back();
    auto wire = omitted.commit.wire();
    require(wire.map_activations.size() == 1, "valid conversion did not record its owner activation");
    wire.map_activations.clear();
    omitted.commit = core::CommitBody::from_wire(wire);
    typename Database::ReplayReceiver receiver(Database(database_id, {}));
    for (const auto &change : prior) {
        engine::apply_change(receiver, engine::validate_change(change));
    }
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        engine::apply_change(receiver, engine::validate_change(omitted));
    });
    auto replayed = receiver.finish();
    auto recovered = replayed.open(base::CountingUuidSource{});
    const auto current = recovered->get_handle("main");
    const auto prior_keys = input == ActivationInput::prospective_list
        ? std::vector<core::Key>{} : std::vector{early, late};
    require(current.version() == baseline && current.get(fixture.definition, "shape") == core::Value::string("list") &&
                current.keys(fixture.instance, "payload") == prior_keys,
            "omitted activation changed the previous list publication");
}

void parent_replay_adopts_without_child_io_then_repairs_only_required_child() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory original_factory;
    engine::CaptureJournal journal;
    Database original(database_id, original_factory);
    auto storage = original.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(8));
    child.commit();
    child.merge_all_to_parent();
    std::vector<engine::ChangeRecords> parent_changes, child_changes;
    std::optional<engine::UnitDefinition> birth;
    for (const auto &unit : journal.snapshot()) {
        if (unit.handle == root.uuid()) {
            parent_changes.push_back(unit);
        } else {
            child_changes.push_back(unit);
        }
        if (unit.records.front().wire().kind == core::RecordKind::Child) {
            const auto &record = *unit.records.front().wire().child;
            birth = engine::UnitDefinition{
                child.uuid(),
                {{root.uuid(), core::HandleMode::overlay,
                  core::RecordFields::version(record.links.front().capture)}},
                child.label()};
        }
    }
    RetainedFactory replacement;
    using Receiver = typename Database::ReplayReceiver;
    Receiver receiver(Database(database_id, replacement), typename Database::OrdinalMarkEncoding{},
                      Database::ReplayMode::fresh, Database::ChildReplayPolicy::adoption_only);
    for (const auto &unit : parent_changes) {
        if (unit.records.front().wire().kind == core::RecordKind::Merge) {
            continue;
        }
        auto validated = engine::validate_change(unit);
        engine::apply_change(receiver, validated);
    }
    require(replacement.state->makes == 1 && replacement.state->opens == 0,
            "parent reconstruction made/opened a child or merge source");
    const auto saved_definition = engine::UnitMetadata<RetainedFactory::Storage>::child_definition(
        replacement.state->units.at(root.uuid()).latest(), child.uuid());
    require(saved_definition == birth && replacement.state->makes == 1 &&
                replacement.state->opens == 0,
            "adoption-only replay did not persist an independent parent definition proof");
    Database checkpoint_owner(database_id, replacement);
    checkpoint_owner.adopt(replacement.state->units.at(root.uuid()));
    require(
        engine::UnitMetadata<RetainedFactory::Storage>::child_definition(
            replacement.state->units.at(root.uuid()).latest(), child.uuid()) == birth &&
            replacement.state->opens == 0,
        "reopened checkpoint owner needed an unrelated child file to establish definition authority");
    const auto parent_generation = replacement.state->units.at(root.uuid()).latest().generation();
    receiver.initialize_required_unit(*saved_definition);
    require(replacement.state->units.at(root.uuid()).latest().generation() == parent_generation,
            "child initialization republished parent adoption");
    for (const auto &unit : child_changes) {
        auto validated = engine::validate_change(unit);
        engine::apply_change(receiver, validated);
    }
    for (const auto &unit : parent_changes) {
        if (unit.records.front().wire().kind == core::RecordKind::Merge) {
            engine::apply_change(receiver, engine::validate_change(unit));
        }
    }
    auto repaired = receiver.finish();
    auto session = repaired.open(base::CountingUuidSource{});
    auto after = session->get_handle("main");
    require(after.get(fixture.instance, "payload") == integer(8) &&
                after.children().front().get(fixture.instance, "payload") == integer(8),
            "scoped parent/child replay did not share Engine model semantics");
}

void foreign_newest_reads_walk_only_new_roots_and_abandoned_attempts_are_known() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    RetainedFactory factory;
    Database original(database_id, factory);
    auto first_storage = original.open(base::CountingUuidSource{});
    auto first = first_storage->get_handle("main");
    const auto fixture = populate(first);
    for (int value = 0; value != 12; ++value) {
        first.start_transaction();
        first.set(fixture.instance, "payload", core::Key::none(), integer(value));
        first.commit();
    }
    Database reader(database_id, factory);
    reader.adopt(factory.open(first.uuid()));
    auto reader_storage = reader.open(base::CountingUuidSource{});
    auto current = reader_storage->get_handle("main");
    RetainedFactory::Storage::View::previous_calls = 0;
    for (int value = 12; value != 18; ++value) {
        first.start_transaction();
        first.set(fixture.instance, "payload", core::Key::none(), integer(value));
        first.commit();
        const auto before = RetainedFactory::Storage::View::previous_calls;
        require(current.get(fixture.instance, "payload") == integer(value),
                "foreign scalar read did not refresh");
        require(RetainedFactory::Storage::View::previous_calls - before == 1,
                "foreign newest read traversed represented history");
    }
    engine::BasicDatabase<Factory> outcomes(database_id, {});
    ControlledJournal journal;
    auto session = outcomes.open(base::CountingUuidSource{}, journal);
    auto root = session->get_handle("main");
    root.start_transaction();
    const auto rollback_attempt = journal.state->last_attempt;
    root.rollback();
    root.start_transaction();
    const auto no_op_attempt = journal.state->last_attempt;
    root.commit();
    root.start_transaction();
    const auto closed_attempt = journal.state->last_attempt;
    const auto unit = root.uuid();
    session.reset();
    auto reopened = outcomes.open(base::CountingUuidSource{}, journal);
    for (const auto attempt : {rollback_attempt, no_op_attempt, closed_attempt}) {
        require(reopened->transaction_outcome(unit, attempt).status() ==
                    core::TransactionStatus::not_committed,
                "known abandoned attempt remained unknown");
    }
}

void merge_staging_failures_are_classified_without_an_open_endpoint() {
    using Database = engine::BasicDatabase<Factory>;
    Database database(database_id, {});
    ControlledJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    const auto fixture = populate(root);
    auto child = root.create_handle(core::HandleMode::overlay);
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(2));
    child.commit();
    const auto before = root.version();
    const auto captured = journal.capture.snapshot().size();
    journal.state->staging_ordinary = true;
    try {
        child.merge_all_to_parent();
        throw std::runtime_error("ordinary merge staging refusal ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().cause == journal.state->cause, "merge staging cause replaced");
    }
    const auto refused = journal.state->last_attempt;
    require(storage->transaction_outcome(root.uuid(), refused).status() ==
                    core::TransactionStatus::not_committed &&
                root.version() == before && journal.capture.snapshot().size() == captured,
            "ordinary merge refusal left unknown outcome or effects");
    child.merge_all_to_parent();
    require(root.get(fixture.instance, "payload") == integer(2),
            "healthy retry after ordinary merge refusal failed");
    child.start_transaction();
    child.set(fixture.instance, "payload", core::Key::none(), integer(4));
    child.commit();
    const auto io_before = root.version();
    journal.state->staging_io = true;
    try {
        child.merge_all_to_parent();
        throw std::runtime_error("merge staging I/O failure ignored");
    } catch (const engine::JournalError &error) {
        require(error.result().failure == engine::JournalFailure::io, "merge I/O phase lost");
    }
    const auto failed = journal.state->last_attempt;
    require(storage->transaction_outcome(root.uuid(), failed).status() ==
                    core::TransactionStatus::not_committed &&
                root.version() == io_before &&
                root.get(fixture.instance, "payload") == integer(2) &&
                child.get(fixture.instance, "payload") == integer(4),
            "merge staging I/O lost retained state/outcome");
    require(root.in_transaction() == core::InTransaction::none &&
                child.in_transaction() == core::InTransaction::none,
            "merge failure left phantom marker");
    child.merge_all_to_parent();
    require(root.get(fixture.instance, "payload") == integer(4) && journal.state->repairs == 1,
            "merge same-session retry did not repair/release both authorities");
}

void lifecycle_staging_failures_always_have_outcomes_and_retry_cleanly() {
    for (const bool io : {false, true}) {
        engine::BasicDatabase<Factory> database(database_id, {});
        ControlledJournal journal;
        auto storage = database.open(base::CountingUuidSource{}, journal);
        const auto inject = [&] {
            if (io) {
                journal.state->staging_io = true;
            } else {
                journal.state->staging_ordinary = true;
            }
        };
        inject();
        try {
            storage->get_handle("main");
            throw std::runtime_error("root staging refusal ignored");
        } catch (const engine::JournalError &error) {
            require(error.result().cause == journal.state->cause, "root staging cause lost");
        }
        const auto root_attempt = journal.state->last_attempt;
        require(storage->transaction_outcome(database_id, root_attempt).status() ==
                    core::TransactionStatus::not_committed,
                "root staging outcome absent");
        auto root = storage->get_handle("main");
        const auto baseline = root.version();
        inject();
        try {
            root.create_handle(core::HandleMode::overlay);
            throw std::runtime_error("child staging refusal ignored");
        } catch (const engine::JournalError &error) {
            require(error.result().cause == journal.state->cause, "child staging cause lost");
        }
        const auto child_attempt = journal.state->last_attempt;
        require(storage->transaction_outcome(root.uuid(), child_attempt).status() ==
                        core::TransactionStatus::not_committed &&
                    root.version() == baseline,
                "child staging changed state or lost outcome");
        auto child = root.create_handle(core::HandleMode::overlay);
        require(child.label() == "main.1", "failed child consumed committed ordinal");
        inject();
        try {
            root.close();
            throw std::runtime_error("close staging refusal ignored");
        } catch (const engine::JournalError &error) {
            require(error.result().cause == journal.state->cause, "close staging cause lost");
        }
        const auto close_attempt = journal.state->last_attempt;
        require(storage->transaction_outcome(root.uuid(), close_attempt).status() ==
                        core::TransactionStatus::not_committed &&
                    root.version() == baseline,
                "close staging changed state or lost outcome");
        root.start_transaction();
        require(root.commit() == core::ChangeNumber::first(),
                "failed lifecycle consumed model change");
        require(journal.state->repairs == (io ? 3u : 0u),
                "lifecycle retry did not repair each stopped writer in same session");
    }
}

void lifecycle_factory_storage_and_metadata_failures_are_known_noncommits() {
    for (const bool storage_failure : {false, true}) {
        RetainedFactory factory;
        CountedSource source;
        engine::CaptureJournal journal;
        engine::BasicDatabase<RetainedFactory> database(database_id, factory);
        auto session = database.open(source, journal);
        if (storage_failure) {
            factory.state->fail_begin = true;
        } else {
            factory.state->fail_make = true;
        }
        try {
            session->get_handle("main");
            throw std::runtime_error("root allocation refusal ignored");
        } catch (const std::bad_alloc &) {
        }
        require(source.last->has_value() &&
                    session->transaction_outcome(database_id, **source.last).status() ==
                        core::TransactionStatus::not_committed,
                "root factory/storage failure outcome missing");
        auto root = session->get_handle("main");
        const auto baseline = root.version();
        if (storage_failure) {
            factory.state->fail_begin = true;
        } else {
            factory.state->fail_make = true;
        }
        try {
            root.create_handle(core::HandleMode::overlay);
            throw std::runtime_error("child allocation refusal ignored");
        } catch (const std::bad_alloc &) {
        }
        require(session->transaction_outcome(root.uuid(), **source.last).status() ==
                        core::TransactionStatus::not_committed &&
                    root.version() == baseline,
                "child factory/storage failure outcome/state wrong");
        auto child = root.create_handle(core::HandleMode::overlay);
        require(child.label() == "main.1", "allocation refusal consumed child ordinal");
        factory.state->units.at(root.uuid()).fail_next_put();
        const auto committed = journal.snapshot().size();
        try {
            root.close();
            throw std::runtime_error("close metadata allocation refusal ignored");
        } catch (const std::bad_alloc &) {
        }
        require(session->transaction_outcome(root.uuid(), **source.last).status() ==
                        core::TransactionStatus::not_committed &&
                    root.version() == baseline && journal.snapshot().size() == committed,
                "close metadata failure left unknown/partial effects");
        root.start_transaction();
        require(root.commit() == core::ChangeNumber::first(),
                "close metadata failure changed model number/closed state");
        root.close();
    }
}

void known_staging_io_is_unit_local_consumed_once_and_repairs_under_authority() {
    for (const bool end_with_commit : {false, true}) {
        RetainedFactory factory;
        CountedSource source;
        ControlledJournal journal;
        engine::BasicDatabase<RetainedFactory> database(database_id, factory);
        auto storage = database.open(source, journal);
        auto root = storage->get_handle("main");
        const auto fixture = populate(root);
        auto child = root.create_handle(core::HandleMode::overlay);
        journal.state->recovery_probe = [factory](core::Uuid unit) {
            try {
                auto writer = factory.state->units.at(unit).begin();
                writer->abort();
            } catch (const generations::HeapLockRefused &) {
                return;
            } catch (const generations::InvalidUse &error) {
                if (error.fault() == generations::UsageFault::commit_already_open ||
                    error.fault() == generations::UsageFault::commit_still_open) {
                    return;
                }
                throw;
            }
            throw std::runtime_error(
                "journal repair occurred without the selected storage authority");
        };
        child.start_transaction();
        child.set_store("independent", core::Key::none(), integer(9));
        root.start_transaction();
        root.set(fixture.instance, "payload", core::Key::none(), integer(1));
        const auto pending_only = root.create_instance(fixture.concept_id, "");
        const auto failed = journal.state->last_attempt;
        journal.state->staging_io = true;
        try {
            root.set(fixture.instance, "payload", core::Key::none(), integer(2));
            throw std::runtime_error("staging failure not raised");
        } catch (const engine::JournalError &error) {
            require(error.handle_uuid() == root.uuid() && error.attempt_uuid() == failed &&
                        error.known_noncommit(),
                    "staging diagnostic lost unit/attempt/proven rollback");
        }
        require(root.in_transaction() == core::InTransaction::open &&
                    !root.try_get(fixture.instance, "payload"),
                "failed unit did not restore base/open rollback marker");
        refuses<core::KeyError>(core::KeyFault::unknown_instance,
                                [&] { root.concept_of(pending_only); });
        const auto calls = *source.calls;
        refuses<core::StateError>(core::StateFault::transaction_open,
                                  [&] { root.start_transaction(); });
        try {
            root.set_store("blocked", core::Key::none(), integer(1));
            throw std::runtime_error("rollback-only mutation accepted");
        } catch (const engine::JournalError &) {
        }
        require(*source.calls == calls && child.in_transaction() == core::InTransaction::open &&
                    child.try_get_store("independent") == integer(9),
                "failed unit damaged another transaction/source");
        child.commit();
        require(child.try_get_store("independent") == integer(9),
                "independent transaction could not commit");
        try {
            if (end_with_commit) {
                root.commit();
            } else {
                root.rollback();
            }
            throw std::runtime_error("failure acknowledgement was forgotten");
        } catch (const engine::JournalError &error) {
            require(error.result().cause == journal.state->cause && error.attempt_uuid() == failed,
                    "end replaced original staging cause/context");
        }
        require(root.in_transaction() == core::InTransaction::none,
                "acknowledged marker remained open");
        refuses<core::StateError>(core::StateFault::no_transaction, [&] { root.rollback(); });
        const auto before_recovery = *source.calls;
        journal.state->recovery_io = true;
        try {
            root.start_transaction();
            throw std::runtime_error("writer recovery refusal ignored");
        } catch (const engine::JournalError &error) {
            require(error.attempt_uuid() == failed, "recovery error invented an attempt");
        }
        require(*source.calls == before_recovery &&
                    root.in_transaction() == core::InTransaction::none,
                "failed repair drew UUID or opened transaction");
        root.start_transaction();
        require(journal.state->last_attempt != failed && journal.state->repairs == 1,
                "same-session retry did not get repaired/fresh attempt");
        root.set(fixture.instance, "payload", core::Key::none(), integer(3));
        root.commit();
        require(root.get(fixture.instance, "payload") == integer(3) && factory.state->stales == 0 &&
                    factory.state->retired == 0,
                "known staging failure globally quarantined healthy session");
        const auto before_begin = root.version();
        journal.state->staging_io = true;
        try {
            root.start_transaction();
            throw std::runtime_error("BEGIN staging failure ignored");
        } catch (const engine::JournalError &error) {
            require(error.handle_uuid() == root.uuid(), "failed BEGIN lacks owner context");
        }
        const auto begin_attempt = journal.state->last_attempt;
        require(root.in_transaction() == core::InTransaction::none &&
                    root.version() == before_begin &&
                    storage->transaction_outcome(root.uuid(), begin_attempt).status() ==
                        core::TransactionStatus::not_committed,
                "failed BEGIN left phantom marker/effects/unknown outcome");
        root.start_transaction();
        require(journal.state->last_attempt != begin_attempt && journal.state->repairs == 2,
                "failed BEGIN did not repair before fresh attempt");
        root.rollback();
    }
}

void failed_child_staging_publishes_no_definition_and_retry_keeps_the_ordinal() {
    using Database = engine::BasicDatabase<RetainedFactory>;
    using Metadata = engine::UnitMetadata<RetainedFactory::Storage>;
    RetainedFactory factory;
    CountedSource source;
    ControlledJournal journal;
    Database database(database_id, factory);
    auto session = database.open(source, journal);
    auto root = session->get_handle("main");
    const auto baseline = root.version();
    const auto root_storage = factory.state->units.at(root.uuid());
    const auto initial = root_storage.latest();
    const auto descriptor = Metadata::require(initial);
    journal.state->staging_io = true;
    bool failed = false;
    try {
        static_cast<void>(root.create_handle(core::HandleMode::overlay));
    } catch (const engine::JournalError &error) {
        failed = error.phase() == engine::JournalPhase::staging && error.known_noncommit();
    }
    require(failed && root.children().empty() && root.version() == baseline,
            "staging failure published child adoption state");
    std::optional<core::Uuid> orphan;
    for (const auto &[id, storage] : factory.state->units) {
        if (id != root.uuid()) {
            orphan = id;
            require(storage.latest().empty(),
                    "failed child unexpectedly acquired committed metadata");
        }
    }
    require(orphan && !Metadata::child_definition(root_storage.latest(), *orphan) &&
                Metadata::require(root_storage.latest()) == descriptor,
            "failed lifecycle staged a definition or consumed the parent ordinal");
    auto child = root.create_handle(core::HandleMode::cow);
    const engine::UnitDefinition expected{
        child.uuid(), {{root.uuid(), core::HandleMode::cow, baseline}}, child.label()};
    require(
        child.label() == "main.1" &&
            Metadata::child_definition(root_storage.latest(), child.uuid()) == expected &&
            !Metadata::child_definition(root_storage.latest(), *orphan) &&
            journal.state->repairs == 1 && factory.state->stales == 0,
        "healthy same-session lifecycle retry lost exact definition/ordinal or revived an orphan");
    require(!Metadata::child_definition(initial, child.uuid()),
            "later adoption rewrote the old checkpoint");
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "migration-merge") {
            migration_merge_converts_at_the_receiving_parent_only();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "bulk-receipt-staging-fault") {
            receipt_staging_failure_keeps_the_session_retryable();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "commit-preparation") {
            failed_commit_preparation_ends_the_attempt();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "repeated-close") {
            repeated_close_keeps_the_original_publication();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "commit-schema") {
            schema_edits_validate_effective_writes_before_commit();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "property-definition") {
            property_definition_creation_and_attachment_are_atomic();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "multi-parent-birth-cycle") {
            multi_parent_birth_refuses_composed_inheritance_cycles_before_recording();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "replay-close-links") {
            replay_close_preserves_frozen_and_mixed_checkpoint_links();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "metadata-occurrences") {
            adopted_lists_reject_duplicate_selectors();
            wide_history_uses_immutable_blocks_live_and_after_replay();
            change_metadata_admits_any_captured_occurrence();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "registry-concurrency") {
            fixed_readers_enumerate_children_during_writes_and_adoption();
            return 0;
        }
        lifecycle_versions_transactions_and_reopen();
        layered_modes_merge_store_and_history();
        distinct_sessions_and_shared_handle_copies();
        complete_capture_replays_without_historical_source_draws();
        ordinary_overlay_schema_commit_keeps_its_ancestor_capture();
        guarded_publication_refuses_a_shadowing_overlay_head();
        ordinary_schema_commit_refuses_to_move_existing_records_into_a_migration();
        ordinary_schema_commit_keeps_empty_concepts_on_one_valid_path();
        guarded_publication_uses_one_caller_attempt_and_replays();
        bulk_migration_attaches_one_batch_and_preserves_the_caller();
        migration_merge_converts_at_the_receiving_parent_only();
        receipt_staging_failure_keeps_the_session_retryable();
        live_migration_commits_exact_values_and_replays_without_a_runner();
        live_and_replayed_publications_are_byte_identical_and_pool_free();
        overlay_name_collisions_replay_effects_and_rename();
        fixed_readers_enumerate_children_during_writes_and_adoption();
        value_validators_check_pending_writes_and_survive_replay();
        schema_edits_validate_effective_writes_before_commit();
        property_definition_creation_and_attachment_are_atomic();
        multi_parent_birth_refuses_composed_inheritance_cycles_before_recording();
        replay_close_preserves_frozen_and_mixed_checkpoint_links();
        adopted_lists_reject_duplicate_selectors();
        wide_history_uses_immutable_blocks_live_and_after_replay();
        change_metadata_admits_any_captured_occurrence();
        failed_bootstrap_retries_without_a_second_root_lifecycle();
        committed_overlay_snapshot_catches_up_missing_ancestor_publications();
        trusted_root_adoption_rebuilds_only_metadata_and_refreshes_published_roots();
        child_refusal_precedes_source_journal_factory_and_storage_work();
        journal_failures_retain_accepted_pending_and_preserve_committed_outcomes();
        retiring_a_session_preserves_a_rollback_only_siblings_view();
        parent_adoption_and_required_unit_loading_do_not_touch_siblings();
        merge_requires_child_and_parent_authorities_across_engine_owners();
        replay_refuses_a_conflicting_or_missing_effective_map_placement(true);
        replay_refuses_a_conflicting_or_missing_effective_map_placement(false);
        replay_refuses_an_omitted_owner_activation(ActivationInput::prior_list);
        replay_refuses_an_omitted_owner_activation(ActivationInput::dormant_placements);
        replay_refuses_an_omitted_owner_activation(ActivationInput::prospective_list);
        parent_replay_adopts_without_child_io_then_repairs_only_required_child();
        foreign_newest_reads_walk_only_new_roots_and_abandoned_attempts_are_known();
        merge_staging_failures_are_classified_without_an_open_endpoint();
        lifecycle_staging_failures_always_have_outcomes_and_retry_cleanly();
        lifecycle_factory_storage_and_metadata_failures_are_known_noncommits();
        known_staging_io_is_unit_local_consumed_once_and_repairs_under_authority();
        failed_child_staging_publishes_no_definition_and_retry_keeps_the_ordinal();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
