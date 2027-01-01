#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include "byte_less.h"
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/base/uuid_source.h>
#include <gyldan/engine/replay.h>
#include <gyldan/engine/transaction.h>
#include <gyldan/engine/database.h>

namespace {
using namespace gyldan;
using Provider = generations::GenerationStore<generations::HeapSegments>;
using Storage = engine::UnitStorage<Provider>;
using Layout = engine::ModelLayout<Storage>;
using View = engine::ModelView<Storage>;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct World {
    base::CountingUuidSource uuids;
    core::Uuid handle = uuids.next();
    core::DatabaseIdentity identity = core::DatabaseIdentity::create();
    Storage storage{std::make_shared<Provider>()};

    World() {
        auto writer = storage.begin();
        for (const auto &instance : core::builtins::instances()) {
            Layout::create(*writer, instance.identity, instance.concept_identity);
        }
        for (const auto &instance : core::builtins::instances()) {
            for (const auto &property : instance.properties) {
                Layout::write(*writer, {instance.identity, property.property, property.key},
                              property.value);
            }
        }
        static_cast<void>(writer->commit());
    }

    View view(core::ChangeNumber change = core::ChangeNumber::before_first()) {
        return View({{handle, change, storage.latest()}}, identity);
    }
};

core::Value number(std::int64_t value) {
    return core::Value::integer(core::NumericCodec::integer(value));
}

void accepted_calls_and_resolved_effects() {
    World world;
    engine::CaptureJournal capture;
    const auto old = world.view();
    auto attempt = capture.begin(world.handle, world.uuids.next());
    engine::Transaction<Storage, decltype(attempt)> tx(old, world.uuids.next(), std::move(attempt));
    const auto definition = world.uuids.next(), concept_id = world.uuids.next(),
               instance = world.uuids.next();
    const std::vector<core::InitialProperty> properties{
        {"property_type", core::Key::none(), core::Value::string("unknown")},
        {"required", core::Key::none(), core::Value::boolean(false)}};
    tx.create(definition, core::builtins::property_id, "payload", properties);
    tx.create(concept_id, core::builtins::concept_id, "Fixture", {});
    tx.set({concept_id, "properties", core::Key::text("payload")},
           core::Value::reference(definition));
    tx.create(instance, concept_id, "", {});
    tx.set({instance, "payload", core::Key::none()}, number(1));
    const auto pinned_pending = tx.view();
    tx.set({instance, "payload", core::Key::none()}, number(2));
    require(pinned_pending.try_get(instance, "payload") == number(1),
            "later write retargeted pending snapshot");
    bool rejected = false;
    try {
        tx.set({instance, "undefined", core::Key::none()}, number(3));
    } catch (const core::ValueError &) {
        rejected = true;
    }
    require(rejected && tx.view().try_get(instance, "payload") == number(2),
            "rejected call changed pending state");
    const auto setting = core::Key::none();
    tx.set_store("setting", setting, core::Value::string("retained"));
    require(tx.view().try_get_store("setting", setting) == core::Value::string("retained"),
            "retained view lost pending store data");
    auto prepared = tx.prepare(core::ChangeNumber::before_first());
    require(prepared.change == core::ChangeNumber::first() && prepared.creations.size() == 3,
            "commit creations or numbering wrong");
    auto writer = world.storage.begin();
    decltype(tx)::apply(*writer, prepared);
    static_cast<void>(writer->commit([&] {
        require(tx.make_durable(prepared).durability == engine::Durability::confirmed,
                "capture failed");
    }));
    const auto committed = world.view(core::ChangeNumber::first());
    require(committed.try_get(instance, "payload") == number(2), "resolved last write missing");
    require(committed.try_get_store("setting", setting) == core::Value::string("retained"),
            "stored property missing");
    require(!Layout::instance(old.layers().front().storage, instance), "old snapshot changed");
    const auto records = capture.snapshot();
    require(records.size() == 1 &&
                records.front().records.front().wire().kind == core::RecordKind::Begin,
            "logical records incomplete");
    bool dropped = false;
    for (const auto &decision : records.front().commit.wire().decisions) {
        dropped = dropped || !decision.effective;
    }
    require(dropped, "overwritten intermediate record not marked dropped");

    engine::NoJournal journal;
    auto second_attempt = journal.begin(world.handle, world.uuids.next());
    engine::Transaction<Storage, decltype(second_attempt)> no_op(committed, world.uuids.next(),
                                                                 std::move(second_attempt));
    no_op.set({instance, "payload", core::Key::none()}, number(3));
    no_op.set({instance, "payload", core::Key::none()}, number(2));
    const auto unchanged = no_op.prepare(core::ChangeNumber::first());
    require(!unchanged.change && !unchanged.body, "net no-op consumed a model change");
    no_op.rollback();
}

struct MixedFixture {
    core::PropertyRef a;
    core::PropertyRef b;
};

MixedFixture seed_mixed_fixture(World &world) {
    const auto definition = world.uuids.next(), concept_id = world.uuids.next(),
               instance = world.uuids.next();
    auto writer = world.storage.begin();
    Layout::create(*writer, definition, core::builtins::property_id);
    Layout::write(*writer, {definition, "property_type", core::Key::none()},
                  core::Value::string("unknown"));
    Layout::write(*writer, {definition, "required", core::Key::none()},
                  core::Value::boolean(false));
    Layout::create(*writer, concept_id, core::builtins::concept_id);
    Layout::write(*writer, {concept_id, "name", core::Key::none()},
                  core::Value::string("MixedFixture"));
    Layout::write(*writer, {concept_id, "properties", core::Key::text("payload")},
                  core::Value::reference(definition));
    Layout::create(*writer, instance, concept_id);
    MixedFixture fixture{{instance, "payload", core::Key::text("a")},
                         {instance, "payload", core::Key::text("b")}};
    Layout::write(*writer, fixture.a, number(1), core::KeyedPlacement{{1, world.handle}, {}});
    Layout::write(*writer, fixture.b, number(1), core::KeyedPlacement{{2, world.handle}, {}});
    Layout::write_store(*writer, "steady", core::Key::none(), number(1));
    Layout::write_store(*writer, "changed", core::Key::flag(false), number(10));
    static_cast<void>(writer->commit());
    return fixture;
}

void batched_creations_preserve_numbers_and_both_creation_indexes() {
    World world;
    const auto fixture = seed_mixed_fixture(world);
    auto before = world.storage.latest();
    const auto existing = Layout::instance(before, fixture.a.instance);
    require(existing.has_value(), "creation fixture missing");
    const auto concept_id = existing->concept_id;
    const auto derived_concept = world.uuids.next();
    {
        auto writer = world.storage.begin();
        Layout::create(*writer, derived_concept, core::builtins::concept_id);
        Layout::write(*writer, {derived_concept, "name", core::Key::none()},
                      core::Value::string("DerivedCreationFixture"));
        Layout::write(*writer,
                      {derived_concept, "extends", core::Key::text(concept_id.text())},
                      core::Value::reference(concept_id));
        static_cast<void>(writer->commit());
    }
    before = world.storage.latest();
    const auto base_local = Layout::find_uuid(before, concept_id);
    const auto derived_local = Layout::find_uuid(before, derived_concept);
    require(base_local && derived_local && *base_local < *derived_local,
            "creation fixture requires descending as well as ascending local concept keys");
    const auto first = Layout::next_creation(before);
    const auto global_prefix = Layout::own_creations(before);
    const auto base_prefix = Layout::instances_of(before, concept_id);
    const auto derived_prefix = Layout::instances_of(before, derived_concept);
    const std::vector<core::InitialProperty> initial{
        {"payload", core::Key::none(), number(17)}};
    engine::NoJournal journal;
    using Transaction = engine::Transaction<Storage, engine::NoJournal::Attempt>;
    const auto apply = [&](std::span<const engine::InstanceDelta> rows, core::ChangeNumber after,
                           bool publish) {
        const auto attempt = world.uuids.next();
        Transaction tx(world.view(after), attempt, journal.begin(world.handle, attempt));
        for (const auto &row : rows) {
            tx.create(row.instance, row.concept_id, "", initial);
        }
        const auto prepared = tx.prepare(after, true);
        require(prepared.creations.size() == rows.size() &&
                    prepared.fresh_scalar_writes.size() == rows.size(),
                "ordinary scalar create batch did not reach apply");
        auto writer = world.storage.begin();
        Transaction::apply(*writer, prepared);
        if (publish) {
            static_cast<void>(writer->commit([&] {
                require(tx.make_durable(prepared).durability == engine::Durability::confirmed,
                        "creation commit did not confirm");
            }));
        } else {
            writer->abort();
            tx.rollback();
        }
    };

    std::vector<engine::InstanceDelta> batch;
    for (int index = 0; index < 32; ++index) {
        const auto actual_concept = index % 4 < 2 ? concept_id : derived_concept;
        batch.push_back({world.uuids.next(), actual_concept});
    }
    // Authored order differs from UUID order and repeatedly switches between
    // descending and ascending grouped index prefixes.
    std::ranges::reverse(batch);
    apply(batch, core::ChangeNumber::before_first(), true);

    const std::vector<engine::InstanceDelta> cancelled{
        {world.uuids.next(), derived_concept}, {world.uuids.next(), concept_id},
        {world.uuids.next(), derived_concept}};
    apply(cancelled, core::ChangeNumber::first(), false);
    const std::vector<engine::InstanceDelta> singleton{{world.uuids.next(), derived_concept}};
    apply(singleton, core::ChangeNumber::first(), true);

    auto published = world.storage.latest();
    auto expected_global = global_prefix;
    auto expected_base = base_prefix;
    auto expected_derived = derived_prefix;
    const auto verify = [&](const engine::InstanceDelta &row, engine::CreationNumber order) {
        const auto found = Layout::instance(published, row.instance);
        require(found && found->concept_id == row.concept_id && found->order == order,
                "persisted instance has wrong concept or creation number");
        expected_global.push_back(row.instance);
        auto &concept_order = row.concept_id == concept_id ? expected_base : expected_derived;
        concept_order.push_back(row.instance);
    };
    auto next = first;
    for (const auto &row : batch) {
        verify(row, next);
        next = next.next();
    }
    verify(singleton.front(), next);
    require(Layout::next_creation(published) == next.next(),
            "batched creation or rollback left the wrong next counter");
    for (const auto &row : cancelled) {
        require(!Layout::find_uuid(published, row.instance),
                "aborted creation leaked a UUID into the published storage");
    }

    require(Layout::own_creations(published) == expected_global,
            "global creation index differs from authored order");
    require(Layout::instances_of(published, concept_id) == expected_base &&
                Layout::instances_of(published, derived_concept) == expected_derived,
            "concept creation indexes differ from filtered authored order");
    require(Layout::next_creation(before) == first &&
                Layout::own_creations(before) == global_prefix &&
                Layout::instances_of(before, concept_id) == base_prefix &&
                Layout::instances_of(before, derived_concept) == derived_prefix,
            "creation batch changed the pinned view");
}

void creation_batches_refuse_duplicates_and_leave_exhaustion_to_single_creates() {
    World world;
    auto before = world.storage.latest();
    const auto first = Layout::next_creation(before);
    const auto original = Layout::own_creations(before);
    const auto id = world.uuids.next();
    const std::vector<engine::InstanceDelta> duplicates{
        {id, core::builtins::concept_id}, {id, core::builtins::concept_id}};
    auto writer = world.storage.begin();
    bool duplicate = false;
    try {
        static_cast<void>(Layout::try_create_batch(*writer, duplicates));
    } catch (const core::ValueError &error) {
        duplicate = error.reason() == core::ValueFault::conflicting_definition;
    }
    writer->abort();
    auto published = world.storage.latest();
    require(duplicate && Layout::own_creations(published) == original &&
                Layout::next_creation(published) == first && !Layout::find_uuid(published, id),
            "duplicate creation batch was accepted or escaped abort");

    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto last_order = engine::CreationNumberCodec::from_external(maximum - 1);
    const auto counter = Layout::prefix(Layout::Index::next_creation);
    base::Bytes encoded;
    engine::model_detail::append_word(encoded, maximum - 1);
    writer = world.storage.begin();
    writer->put(engine::model_detail::storage_bytes(counter),
                engine::model_detail::storage_bytes(encoded));
    static_cast<void>(writer->commit());

    const auto overflow = world.uuids.next();
    const std::vector<engine::InstanceDelta> oversized{
        {id, core::builtins::concept_id}, {overflow, core::builtins::concept_id}};
    writer = world.storage.begin();
    require(!Layout::try_create_batch(*writer, oversized) &&
                Layout::next_creation(*writer) == last_order &&
                !Layout::find_uuid(*writer, id) && !Layout::find_uuid(*writer, overflow),
            "out-of-range batch mutated the writer before declining");
    Layout::create(*writer, id, core::builtins::concept_id);
    published = writer->commit();
    const auto last = Layout::instance(published, id);
    require(last && last->order == last_order &&
                Layout::next_creation(published) == last_order.next(),
            "singleton could not claim the last valid creation number");

    writer = world.storage.begin();
    bool exhausted = false;
    try {
        Layout::create(*writer, overflow, core::builtins::concept_id);
    } catch (const core::StateError &error) {
        exhausted = error.reason() == core::StateFault::number_exhausted;
    }
    writer->abort();
    published = world.storage.latest();
    require(exhausted && !Layout::instance(published, overflow) &&
                Layout::next_creation(published) == last_order.next(),
            "creation exhaustion did not preserve the last committed counter");
}

void migration_materialization_preserves_overlay_ownership_and_logical_revision() {
    World parent;
    const auto fields = seed_mixed_fixture(parent);
    const auto child_id = parent.uuids.next();
    Storage child{std::make_shared<Provider>()};
    const auto captured = parent.view(core::ChangeNumber::first());
    const auto child_view = [&] {
        return View({{child_id, core::ChangeNumber::before_first(), child.latest()},
                     captured.layers().front()}, parent.identity);
    };
    engine::CaptureJournal capture;
    const auto attempt = parent.uuids.next();
    auto recording = capture.begin(child_id, attempt);
    engine::Transaction<Storage, decltype(recording)> tx(child_view(), attempt,
                                                         std::move(recording));
    using Kind = decltype(tx)::MigrationBatchKind;
    const auto before = tx.view();
    const std::vector<engine::StoreDelta> receipt{
        {"migration_test_receipt", core::Key::none(), core::Value::string("accepted")}};
    const std::vector<engine::SlotDelta> invalid{
        {fields.a, number(2)},
        {{fields.a.instance, "undefined", core::Key::none()}, number(3)}};
    bool refused = false;
    try {
        tx.attach_migration_batch({}, invalid, receipt, Kind::materialization);
    } catch (const core::ValueError &) {
        refused = true;
    }
    require(refused && tx.view().pending()->empty() && tx.materializations() == 0,
            "failed migration batch attached a slot or receipt");
    const std::vector<engine::SlotDelta> outputs{{fields.a, number(1)}, {fields.b, std::nullopt}};
    tx.attach_migration_batch({}, outputs, receipt, Kind::materialization);
    const auto revised = tx.view();
    require(revised.view_identity() == before.view_identity() && tx.materializations() == 1,
            "materialization moved the logical cursor revision");
    require(revised.resolve_slot(fields.a.instance, fields.a.property, fields.a.key).layer ==
                child_id &&
                revised.resolve_slot(fields.b.instance, fields.b.property, fields.b.key).layer ==
                    child_id,
            "staged output did not establish local slot ownership");
    require(before.try_get(fields.b.instance, fields.b.property, fields.b.key) == number(1),
            "materialization rewrote a pinned view");
    tx.set_store("application", core::Key::none(), number(7));
    require(core::NumericCodec::to_external(tx.logical_revision()) == 1,
            "ordinary edit did not advance the independent logical revision");

    const auto prepared = tx.prepare(core::ChangeNumber::before_first());
    require(prepared.writes.size() == 2 && prepared.store_writes.size() == 2,
            "materialization lost an equal inherited output or an explicit tombstone");
    auto writer = child.begin();
    decltype(tx)::apply(*writer, prepared);
    static_cast<void>(writer->commit([&] {
        require(tx.make_durable(prepared).durability == engine::Durability::confirmed,
                "materialization journal did not confirm");
    }));
    writer = parent.storage.begin();
    Layout::write(*writer, fields.a, number(8));
    Layout::write(*writer, fields.b, number(9));
    const auto latest_parent = writer->commit();
    const View live({{child_id, core::ChangeNumber::first(), child.latest()},
                     {parent.handle, core::ChangeNumber::first().next(), latest_parent}},
                    parent.identity);
    require(live.try_get(fields.a.instance, fields.a.property, fields.a.key) == number(1) &&
                !live.try_get(fields.b.instance, fields.b.property, fields.b.key) &&
                live.try_get_store("migration_test_receipt") == receipt.front().value,
            "parent assignment replaced materialized output, tombstone or receipt");
}

// The replay receiver installs only the dispatcher's authoritative effects;
// it never calls the live setters or decides equality for itself.
struct MixedReplay {
    using ReplayTransaction = engine::Transaction<Storage, engine::NoJournal::Attempt>;

    struct Candidate {
        std::unique_ptr<Storage::Writer> writer;
        ReplayTransaction::Prepared effects;
    };

    World &world;
    std::vector<core::OperationNumber> applied;

    Candidate prepare(const engine::ReplayHeader &header) {
        require(header.kind == engine::ReplayKind::transaction && header.handle == world.handle &&
                    header.after_change == core::ChangeNumber::first(),
                "mixed replay changed its recorded baseline");
        ReplayTransaction::Prepared effects;
        effects.change = header.change;
        return {world.storage.begin(), std::move(effects)};
    }

    void apply(Candidate &candidate, const core::Record &record,
               std::optional<core::OperationNumber> operation) {
        require(operation.has_value(), "mixed replay lost an accepted operation number");
        applied.push_back(*operation);
        const auto &wire = record.wire();
        if (wire.kind == core::RecordKind::Set) {
            candidate.effects.writes.push_back(
                {{core::RecordFields::uuid(wire.set->instance), std::string(wire.set->property),
                  core::RecordFields::key(wire.set->key)},
                 core::RecordFields::value(wire.set->value), core::RecordFields::keyed_placement(*wire.set)});
        } else if (wire.kind == core::RecordKind::SetStore) {
            candidate.effects.store_writes.push_back(
                {std::string(wire.set_store->property),
                 core::RecordFields::key(wire.set_store->key),
                 core::RecordFields::value(wire.set_store->value)});
        } else {
            throw std::runtime_error("mixed replay received a dropped or unexpected record");
        }
    }

    void publish(Candidate &candidate) {
        ReplayTransaction::apply(*candidate.writer, candidate.effects);
        static_cast<void>(candidate.writer->commit());
    }

    void abort(Candidate &candidate) noexcept {
        candidate.writer.reset();
    }
};

auto indexed_rows(const Storage::View &view) {
    std::vector<std::pair<base::Bytes, base::Bytes>> result;
    view.for_prefix(Storage::KeyView{}, [&](auto key, auto value) {
        const auto key_bytes = engine::model_detail::model_bytes(key);
        const auto value_bytes = engine::model_detail::model_bytes(value);
        result.emplace_back(base::Bytes(key_bytes.begin(), key_bytes.end()),
                            base::Bytes(value_bytes.begin(), value_bytes.end()));
    });
    return result;
}

void equal_calls_remain_ordered_and_replay_only_final_effects() {
    World live;
    const auto fixture = seed_mixed_fixture(live);
    engine::CaptureJournal capture;
    const auto attempt_id = live.uuids.next();
    auto attempt = capture.begin(live.handle, attempt_id);
    engine::Transaction<Storage, decltype(attempt)> tx(live.view(core::ChangeNumber::first()),
                                                       attempt_id, std::move(attempt));
    const auto none = core::Key::none(), flag = core::Key::flag(false);
    tx.set(fixture.a, number(1));
    tx.set_store("steady", none, number(1));
    tx.set_store("steady", none, number(1));
    tx.set(fixture.b, number(2));
    const auto before_equal = tx.view();
    tx.set(fixture.b, number(2));
    tx.set_store("changed", flag, number(11));
    tx.set_store("changed", flag, number(11));
    tx.set_store("steady", none, number(2));
    const auto before_restore = tx.view();
    tx.set_store("steady", none, number(1));
    tx.set(fixture.a, number(1));
    tx.set_store("steady", none, number(1));
    require(before_equal.try_get(fixture.b.instance, "payload", fixture.b.key) == number(2) &&
                before_equal.try_get_store("changed", flag) == number(10) &&
                before_equal.try_get_store("steady", none) == number(1),
            "accepted equal calls retargeted an earlier pending snapshot");
    require(before_restore.try_get_store("steady", none) == number(2) &&
                tx.view().try_get_store("steady", none) == number(1),
            "restored no-op changed an earlier pending snapshot");
    const auto prepared = tx.prepare(core::ChangeNumber::first());
    require(prepared.change == core::ChangeNumber::first().next() && prepared.body &&
                prepared.creations.empty() && prepared.writes.size() == 2 &&
                prepared.store_writes.size() == 1,
            "mixed transaction retained no-op effects or lost a real change");
    auto writer = live.storage.begin();
    decltype(tx)::apply(*writer, prepared);
    static_cast<void>(writer->commit([&] {
        require(tx.make_durable(prepared).durability == engine::Durability::confirmed,
                "mixed transaction was not captured");
    }));
    const auto captured = capture.snapshot();
    require(captured.size() == 1 && captured.front().transaction == attempt_id,
            "mixed transaction capture identity changed");
    const auto &recorded = captured.front();
    const core::KeyedPlacement a{{1, live.handle}, {}}, b{{2, live.handle}, {}};
    const std::vector<core::Record> expected{core::Records::set(fixture.a, number(1), a),
                                             core::Records::set_store("steady", none, number(1)),
                                             core::Records::set_store("steady", none, number(1)),
                                             core::Records::set(fixture.b, number(2), b),
                                             core::Records::set(fixture.b, number(2), b),
                                             core::Records::set_store("changed", flag, number(11)),
                                             core::Records::set_store("changed", flag, number(11)),
                                             core::Records::set_store("steady", none, number(2)),
                                             core::Records::set_store("steady", none, number(1)),
                                             core::Records::set(fixture.a, number(1), a),
                                             core::Records::set_store("steady", none, number(1))};
    require(recorded.records.size() == expected.size() + 1 &&
                recorded.records.front().wire().kind == core::RecordKind::Begin,
            "accepted equal-value calls were omitted from capture");
    const auto &decisions = recorded.commit.wire().decisions;
    require(decisions.size() == expected.size(), "accepted calls lost replay decisions");
    for (std::size_t i = 0; i < expected.size(); ++i) {
        require(recorded.records[i + 1].encoded() == expected[i].encoded(),
                "accepted call order changed in the journal");
        require(core::ChangeNumberCodec::to_external(core::RecordFields::change(
                    decisions[i].operation)) == static_cast<std::uint64_t>(i) + 1,
                "accepted operations were not numbered contiguously");
        require(decisions[i].effective == (i == 4 || i == 6 || i == 9),
                "equal/restored calls have incorrect replay effects");
    }
    World replayed;
    const auto replay_fixture = seed_mixed_fixture(replayed);
    require(replay_fixture.a.instance == fixture.a.instance &&
                replay_fixture.a.key == fixture.a.key &&
                replay_fixture.b.instance == fixture.b.instance &&
                replay_fixture.b.key == fixture.b.key,
            "independent replay fixture has different identities");
    MixedReplay receiver{replayed, {}};
    const auto validated = engine::validate_change(recorded);
    engine::apply_change(receiver, validated);
    require(receiver.applied ==
                std::vector<core::OperationNumber>{
                    core::NumericCodec::from_external<core::OperationNumber>(5),
                    core::NumericCodec::from_external<core::OperationNumber>(7),
                    core::NumericCodec::from_external<core::OperationNumber>(10)},
            "replay dispatched an earlier write or no-op");
    require(indexed_rows(live.storage.latest()) == indexed_rows(replayed.storage.latest()),
            "live commit and authoritative replay differ");
    const auto current = live.view(core::ChangeNumber::first().next());
    require(current.try_get(fixture.a.instance, "payload", fixture.a.key) == number(1) &&
                current.try_get(fixture.b.instance, "payload", fixture.b.key) == number(2) &&
                current.try_get_store("steady", none) == number(1) &&
                current.try_get_store("changed", flag) == number(11),
            "mixed final state is incorrect");
    const auto noop_id = live.uuids.next();
    auto noop_attempt = capture.begin(live.handle, noop_id);
    engine::Transaction<Storage, decltype(noop_attempt)> noop(current, noop_id,
                                                              std::move(noop_attempt));
    noop.set(fixture.a, number(1));
    noop.set(fixture.a, number(1));
    noop.set(fixture.b, number(2));
    noop.set_store("steady", none, number(1));
    noop.set_store("steady", none, number(1));
    noop.set_store("changed", flag, number(11));
    const auto no_effects = noop.prepare(core::ChangeNumber::first().next());
    require(!no_effects.change && !no_effects.body && no_effects.writes.empty() &&
                no_effects.store_writes.empty(),
            "accepted no-op-only calls consumed a model change");
    require(noop.make_durable(no_effects).durability == engine::Durability::confirmed &&
                capture.snapshot().size() == 1,
            "no-op-only calls emitted a committed journal unit");
}

void final_equal_local_rewrites_keep_their_publication_stamp() {
    const std::vector<std::vector<core::Value>> calls{{number(1)},
                                                      {number(1), number(1)},
                                                      {number(2), number(1)},
                                                      {number(1), number(1), number(1)}};
    for (const auto &values : calls) {
        World world;
        const auto fixture = seed_mixed_fixture(world);
        const core::PropertyRef scalar{fixture.a.instance, "payload", core::Key::none()};
        const auto after = core::ChangeNumber::first();
        {
            auto writer = world.storage.begin();
            Layout::write(*writer, scalar, number(1), std::nullopt, after);
            static_cast<void>(writer->commit());
        }
        engine::NoJournal journal;
        using Transaction = engine::Transaction<Storage, engine::NoJournal::Attempt>;
        const auto attempt = world.uuids.next();
        Transaction tx(world.view(after), attempt, journal.begin(world.handle, attempt));
        for (const auto &value : values) {
            tx.set(scalar, value);
        }
        require(!tx.publishes_slot({scalar, number(1)}),
                "equal local rewrite changed the implicit content-effect classification");
        tx.set(fixture.b, number(5));
        const auto prepared = tx.prepare(after);
        require(prepared.change == after.next() && prepared.body && prepared.writes.size() == 2,
                "a repeated or restored final equal local rewrite lost its publication stamp");
        const auto &decisions = prepared.body->wire().decisions;
        require(decisions.size() == values.size() + 1,
                "equal local rewrites lost accepted replay decisions");
        for (std::size_t index = 0; index < decisions.size(); ++index) {
            require(
                decisions[index].effective == (index + 2 >= decisions.size()),
                "replay retained an intermediate equal rewrite or dropped its final assignment");
        }
        auto writer = world.storage.begin();
        Transaction::apply(*writer, prepared);
        static_cast<void>(writer->commit([&] {
            require(tx.make_durable(prepared).durability == engine::Durability::confirmed,
                    "equal local rewrite did not confirm");
        }));
        const auto current = world.view(after.next());
        require(Layout::slot(current.layers().front().storage, scalar).last_write == after.next(),
                "final equal local rewrite kept its older write coordinate");

        const auto noop_attempt = world.uuids.next();
        Transaction noop(current, noop_attempt, journal.begin(world.handle, noop_attempt));
        for (const auto &value : values) {
            noop.set(scalar, value);
        }
        const auto unchanged = noop.prepare(after.next());
        require(!unchanged.change && !unchanged.body && unchanged.writes.empty(),
                "equal local rewrites numbered a wholly net-no-op transaction");
        noop.rollback();

        Storage child{std::make_shared<Provider>()};
        const auto child_id = world.uuids.next(), child_attempt = world.uuids.next();
        if (values.size() == 1) {
            // The child knows both names but owns neither the instance nor the value.
            // Reusing these IDs in the parent would miss its equal original.
            auto local = child.begin();
            const auto instance_id = Layout::intern_uuid(*local, scalar.instance);
            const auto name_id = Layout::intern_name(*local, scalar.property);
            static_cast<void>(local->commit());
            const auto &parent = current.layers().front().storage;
            require(Layout::find_uuid(parent, scalar.instance) != instance_id &&
                        Layout::find_name(parent, scalar.property) != name_id,
                    "the overlay fixture needs distinct local and inherited intern IDs");
        }
        const View inherited({{child_id, core::ChangeNumber::before_first(), child.latest()},
                              current.layers().front()},
                             world.identity);
        Transaction borrowed(inherited, child_attempt, journal.begin(child_id, child_attempt));
        borrowed.set(scalar, number(1));
        borrowed.set(scalar, number(1));
        borrowed.set_store("unrelated", core::Key::none(), number(5));
        const auto without_ownership = borrowed.prepare(core::ChangeNumber::before_first());
        require(without_ownership.body && without_ownership.writes.empty() &&
                    without_ownership.store_writes.size() == 1,
                "equal inherited rewrites implicitly established local ownership");
        borrowed.rollback();
    }
}

void captured_originals_use_the_causal_winner_instead_of_first_layer() {
    struct Factory {
        using Storage = engine::UnitStorage<Provider>;

        Storage make(core::Uuid) const {
            return Storage(std::make_shared<Provider>());
        }
    };

    engine::BasicDatabase<Factory> database(
        core::Uuid::parse("12345678-0000-4000-8000-000000000001"), Factory{});
    auto storage = database.open(base::CountingUuidSource{});
    auto root = storage->get_handle("main");
    root.start_transaction();
    const auto definition =
        root.create_instance(core::builtins::property_id, "x",
                             {{"property_type", core::Key::none(), core::Value::string("number")}});
    const auto concept_id = root.create_instance(core::builtins::concept_id, "CausalOriginal");
    root.set(concept_id, "properties", core::Key::text("x"), core::Value::reference(definition));
    const auto instance =
        root.create_instance(concept_id, "", {{"x", core::Key::none(), number(1)}});
    static_cast<void>(root.commit());
    auto frozen = root.create_handle(core::HandleMode::cow);
    frozen.start_transaction();
    frozen.set(instance, "x", core::Key::none(), number(2));
    static_cast<void>(frozen.commit());
    const std::vector<std::pair<core::Handle, core::HandleMode>> links{
        {root, core::HandleMode::overlay}, {frozen, core::HandleMode::cow}};
    auto changed = root.create_handle(links);
    auto unchanged = root.create_handle(links);
    require(changed.get(instance, "x") == number(2) && unchanged.get(instance, "x") == number(2),
            "causal original fixture did not select the later frozen write");

    changed.start_transaction();
    changed.set(instance, "x", core::Key::none(), number(1));
    require(changed.commit() == core::ChangeNumber::first() &&
                changed.get(instance, "x") == number(1),
            "assignment equal to an earlier losing layer was dropped");

    unchanged.start_transaction();
    unchanged.set(instance, "x", core::Key::none(), number(2));
    unchanged.set(instance, "x", core::Key::none(), number(2));
    require(unchanged.commit() == core::ChangeNumber::before_first(),
            "equal causal winner numbered a no-op transaction");
    unchanged.start_transaction();
    unchanged.set(instance, "x", core::Key::none(), number(2));
    unchanged.set(instance, "x", core::Key::none(), number(2));
    unchanged.set_store("unrelated", core::Key::none(), number(5));
    require(unchanged.commit() == core::ChangeNumber::first(),
            "unrelated effect did not publish with the equal inherited winner");
    root.start_transaction();
    root.set(instance, "x", core::Key::none(), number(3));
    static_cast<void>(root.commit());
    require(unchanged.get(instance, "x") == number(3) && changed.get(instance, "x") == number(1),
            "equal inherited winner established ownership or explicit local assignment was lost");
}

void captured_schema_keys_follow_causal_removal_and_reintroduction() {
    struct Factory {
        using Storage = engine::UnitStorage<Provider>;

        Storage make(core::Uuid) const {
            return Storage(std::make_shared<Provider>());
        }
    };

    for (const bool reintroduced : {false, true}) {
        engine::BasicDatabase<Factory> database(
            core::Uuid::parse("12345678-0000-4000-8000-000000000001"), Factory{});
        auto storage = database.open(base::CountingUuidSource{});
        auto root = storage->get_handle("main");
        root.start_transaction();
        const auto definition = root.create_instance(
            core::builtins::property_id, "x",
            {{"property_type", core::Key::none(), core::Value::string("number")}});
        const auto concept_id = root.create_instance(core::builtins::concept_id, "CausalKeys");
        root.set(concept_id, "properties", core::Key::text("x"),
                 core::Value::reference(definition));
        static_cast<void>(root.commit());
        if (reintroduced) {
            root.start_transaction();
            root.remove(concept_id, "properties", core::Key::text("x"));
            static_cast<void>(root.commit());
        }
        auto branch = root.create_handle(core::HandleMode::cow);
        branch.start_transaction();
        if (reintroduced) {
            branch.set(concept_id, "properties", core::Key::text("x"),
                       core::Value::reference(definition));
        } else {
            branch.remove(concept_id, "properties", core::Key::text("x"));
        }
        static_cast<void>(branch.commit());
        auto receiver =
            root.create_handle({{root, core::HandleMode::cow}, {branch, core::HandleMode::cow}});
        const auto expected =
            reintroduced ? std::vector<core::Key>{core::Key::text("x")} : std::vector<core::Key>{};
        require(receiver.keys(concept_id, "properties") == expected,
                "schema key fixture did not select the causal binding winner");

        receiver.start_transaction();
        receiver.set(concept_id, "name", core::Key::none(), core::Value::string("RenamedKeys"));
        std::optional<core::Uuid> instance;
        if (reintroduced) {
            instance =
                receiver.create_instance(concept_id, "", {{"x", core::Key::none(), number(7)}});
        }
        require(receiver.commit() == core::ChangeNumber::first() &&
                    receiver.keys(concept_id, "properties") == expected,
                "transaction schema keys lost a causal tombstone or reintroduced binding");
        require(receiver.own_property_definitions(concept_id).size() == expected.size(),
                "renaming changed the effective schema binding inventory");
        if (instance) {
            require(receiver.get(*instance, "x") == number(7),
                    "reintroduced binding was unavailable to a transaction's initial values");
        }
        receiver.start_transaction();
        receiver.set(concept_id, "name", core::Key::none(), core::Value::string("RenamedKeys"));
        receiver.set(concept_id, "name", core::Key::none(), core::Value::string("RenamedKeys"));
        require(receiver.commit() == core::ChangeNumber::first(),
                "schema key enumeration numbered a wholly net-no-op rename");
    }
}

struct Admission {
    std::shared_ptr<bool> fail;

    void add(const core::Record &) {}

    void add_batch(std::span<const core::Record>) {
        if (*fail) {
            throw std::bad_alloc();
        }
    }

    engine::JournalResult make_durable(const core::CommitBody &) {
        return engine::JournalResult::confirmed();
    }

    void rollback() noexcept {}
};

struct ReadCounts {
    std::size_t accesses = 0;
    std::map<base::Bytes, std::size_t, engine_test::ByteLess> intern_lookups;
    std::map<base::Bytes, std::size_t, engine_test::ByteLess> rows;
    std::map<base::Bytes, std::size_t, engine_test::ByteLess> scans;
};

// The model uses its real indexed storage, with observations at the provider
// boundary. Schema reads remain visible separately from the addressed rows.
struct CountingStorage {
    using InternId = Storage::InternId;
    using KeyView = Storage::KeyView;
    using Bytes = Storage::Bytes;
    using Writer = Storage::Writer;

    struct View : Storage::View {
        std::shared_ptr<ReadCounts> counts;

        View(Storage::View view, std::shared_ptr<ReadCounts> observed)
            : Storage::View(std::move(view)), counts(std::move(observed)) {}

        std::optional<View> previous() const {
            const auto prior = Storage::View::previous();
            return prior ? std::optional(View(*prior, counts)) : std::nullopt;
        }

        std::optional<Bytes> get(KeyView key) const {
            ++counts->accesses;
            const auto bytes = engine::model_detail::model_bytes(key);
            ++counts->rows[base::Bytes(bytes.begin(), bytes.end())];
            return Storage::View::get(key);
        }

        std::optional<InternId> find_intern(KeyView key) const {
            ++counts->accesses;
            const auto bytes = engine::model_detail::model_bytes(key);
            ++counts->intern_lookups[base::Bytes(bytes.begin(), bytes.end())];
            return Storage::View::find_intern(key);
        }

        KeyView interned(InternId id) const {
            ++counts->accesses;
            return Storage::View::interned(id);
        }

        std::optional<Storage::Row> first_at_or_after(KeyView key) const {
            ++counts->accesses;
            return Storage::View::first_at_or_after(key);
        }

        template <class Visit> void for_prefix(KeyView prefix, Visit &&visit) const {
            ++counts->accesses;
            const auto bytes = engine::model_detail::model_bytes(prefix);
            ++counts->scans[base::Bytes(bytes.begin(), bytes.end())];
            Storage::View::for_prefix(prefix, std::forward<Visit>(visit));
        }
    };
};

void writes_retain_first_original_and_prepare_never_reads_storage() {
    World world;
    const auto definition = world.uuids.next(), concept_id = world.uuids.next(),
               instance = world.uuids.next();
    auto writer = world.storage.begin();
    Layout::create(*writer, definition, core::builtins::property_id);
    Layout::write(*writer, {definition, "property_type", core::Key::none()},
                  core::Value::string("unknown"));
    Layout::write(*writer, {definition, "required", core::Key::none()},
                  core::Value::boolean(false));
    Layout::create(*writer, concept_id, core::builtins::concept_id);
    Layout::write(*writer, {concept_id, "name", core::Key::none()},
                  core::Value::string("CountingFixture"));
    Layout::write(*writer, {concept_id, "properties", core::Key::text("payload")},
                  core::Value::reference(definition));
    Layout::create(*writer, instance, concept_id);
    const auto sibling = world.uuids.next();
    Layout::create(*writer, sibling, concept_id);
    Layout::write(*writer, {sibling, "payload", core::Key::none()}, number(8));
    std::vector<core::PropertyRef> slots;
    for (unsigned entry = 0; entry < 24; ++entry) {
        slots.push_back({instance, "payload", core::Key::text(std::to_string(entry))});
        Layout::write(*writer, slots.back(), number(1), core::KeyedPlacement{{entry + 1, world.handle}, {}});
        Layout::write_store(*writer, "setting", slots.back().key, number(1));
    }
    static_cast<void>(writer->commit());
    const auto persisted = world.storage.latest();
    const auto local_instance = *Layout::find_uuid(persisted, instance);
    const auto local_property = *Layout::find_name(persisted, "payload");
    const auto local_store = *Layout::find_name(persisted, "setting");
    const auto counts = std::make_shared<ReadCounts>();
    using CountedView = engine::ModelView<CountingStorage>;
    CountedView base(
        {{world.handle, core::ChangeNumber::first(), CountingStorage::View(persisted, counts)}},
        world.identity);
    engine::NoJournal journal;
    {
        auto batch = journal.begin(world.handle, world.uuids.next());
        engine::Transaction<CountingStorage, decltype(batch)> scalars(base, world.uuids.next(),
                                                                      std::move(batch));
        scalars.set({instance, "payload", core::Key::none()}, number(2));
        scalars.set({sibling, "payload", core::Key::none()}, number(9));
        scalars.set({sibling, "payload", core::Key::none()}, number(8));
        require(counts->intern_lookups[engine::model_detail::pool_uuid(instance)] == 1 &&
                    counts->intern_lookups[engine::model_detail::pool_uuid(sibling)] == 1 &&
                    counts->intern_lookups[engine::model_detail::pool_name("payload")] == 1,
                "scalar originals looked up the same local instance or property twice");
        require(scalars.prepare(core::ChangeNumber::first()).writes.size() == 2,
                "restoring a value lost the original local ownership");
        scalars.rollback();
    }
    {
        engine::read_index::ReadIndex index;
        const auto change = core::ChangeNumber::first();
        const CountedView indexed({{world.handle, change, CountingStorage::View(persisted, counts),
                                    index.attest(world.handle, change)}},
                                  world.identity);
        require(indexed.concept_of(sibling) == concept_id, "stamped view lost the sibling");
        {
            auto attempt = journal.begin(world.handle, world.uuids.next());
            engine::Transaction<CountingStorage, decltype(attempt)> cold_slot(
                indexed, world.uuids.next(), std::move(attempt));
            cold_slot.set({sibling, "payload", core::Key::none()}, number(8));
            require(!cold_slot.prepare(change).change,
                    "cached concept hid the original value on a slot cache miss");
            cold_slot.rollback();
        }
        auto batch = journal.begin(world.handle, world.uuids.next());
        engine::Transaction<CountingStorage, decltype(batch)> warmed(indexed, world.uuids.next(),
                                                                     std::move(batch));
        warmed.set({instance, "payload", core::Key::none()}, number(3));
        const auto before = counts->accesses;
        warmed.set({sibling, "payload", core::Key::none()}, number(9));
        if constexpr (engine::read_index::read_index_build ==
                      engine::read_index::Build::with_index) {
            require(counts->accesses == before,
                    "validation or original lookup reread the indexed sibling");
        }
        warmed.rollback();
    }
    auto attempt = journal.begin(world.handle, world.uuids.next());
    engine::Transaction<CountingStorage, decltype(attempt)> tx(base, world.uuids.next(),
                                                               std::move(attempt));
    tx.set(slots.front(), number(2));
    const auto warmed_rows = counts->rows;
    const auto warmed_scans = counts->scans;
    for (const auto &slot : slots) {
        tx.set(slot, number(2));
        tx.set(slot, number(3));
        tx.set(slot, number(3)); // Recorded, but reads the retained pending slot.
        tx.set_store("setting", slot.key, number(2));
        tx.set_store("setting", slot.key, number(3));
        tx.set_store("setting", slot.key, number(3));
    }
    tx.set(slots.front(), number(1));
    tx.set_store("setting", slots.front().key, number(1));
    tx.remove(slots.back());
    tx.set(slots.back(), number(4));
    for (const auto &slot : slots) {
        require(counts->rows[Layout::slot_key(local_instance, local_property, slot.key)] == 1,
                "a repeated write reread its original slot");
        require(counts->rows[Layout::store_key(local_store, slot.key)] == 1,
                "a repeated store write reread its original slot");
    }
    const auto first_row = Layout::slot_key(local_instance, local_property, slots.front().key);
    for (const auto &[row, reads] : warmed_rows) {
        if (row != first_row) {
            require(counts->rows[row] == reads,
                    "ordinary writes reread committed schema or concept metadata");
        }
    }
    require(counts->scans == warmed_scans, "ordinary writes rescanned committed schema key sets");
    const auto accesses = counts->accesses;
    const auto prepared = tx.prepare(core::ChangeNumber::first());
    require(counts->accesses == accesses, "commit preparation accessed base storage again");
    require(prepared.writes.size() == slots.size() &&
                prepared.store_writes.size() == slots.size() - 1,
            "final local rewrite lost provenance or a restored store slot was retained");
    static_cast<void>(tx.prepare(core::ChangeNumber::first()));
    require(counts->accesses == accesses, "repeated preparation reread base storage");
    tx.rollback();

    auto unchanged_attempt = journal.begin(world.handle, world.uuids.next());
    engine::Transaction<CountingStorage, decltype(unchanged_attempt)> unchanged(
        base, world.uuids.next(), std::move(unchanged_attempt));
    const auto untouched_reads = counts->rows[first_row];
    unchanged.set(slots.front(), number(1));
    unchanged.set(slots.front(), number(1));
    require(counts->rows[first_row] == untouched_reads + 1 &&
                !unchanged.view().pending()->slots.empty(),
            "accepted equal writes did not retain their first original/pending slot or reread it");
    const auto store_row = Layout::store_key(local_store, slots.front().key);
    const auto store_reads = counts->rows[store_row];
    unchanged.set_store("setting", slots.front().key, number(1));
    unchanged.set_store("setting", slots.front().key, number(1));
    require(counts->rows[store_row] == store_reads + 1,
            "accepted equal store writes reread their captured original");
    const auto after_unchanged = counts->accesses;
    require(!unchanged.prepare(core::ChangeNumber::first()).change &&
                counts->accesses == after_unchanged,
            "recorded unchanged calls consumed a change or preparation reread storage");
    unchanged.rollback();

    auto fail = std::make_shared<bool>(true);
    engine::Transaction<CountingStorage, Admission> refused(base, world.uuids.next(),
                                                            Admission{fail});
    bool rejected = false;
    try {
        refused.set_store("setting", slots.front().key, number(1));
    } catch (const std::bad_alloc &) {
        rejected = true;
    }
    const auto after_failure = counts->accesses;
    require(rejected && refused.view().pending()->empty(),
            "admission failure installed pending state");
    require(!refused.prepare(core::ChangeNumber::first()).change &&
                counts->accesses == after_failure,
            "a refused call left work for preparation");
    *fail = false;
    refused.set_store("setting", slots.front().key, number(2));
    const auto after_retry = counts->accesses;
    require(refused.prepare(core::ChangeNumber::first()).store_writes.size() == 1 &&
                counts->accesses == after_retry,
            "accepted retry lost its retained original");

    refused.set(slots.front(), number(2)); // Warm this transaction's own schema cache.
    *fail = true;
    bool refused_overwrite = false;
    try {
        refused.set(slots.front(), number(3));
    } catch (const std::bad_alloc &) {
        refused_overwrite = true;
    }
    *fail = false;
    const auto retained = refused.prepare(core::ChangeNumber::first());
    require(refused_overwrite && retained.writes.size() == 1 &&
                retained.writes.front().value == number(2) && retained.store_writes.size() == 1,
            "a rejected overwrite displaced a previously accepted assignment");
    const core::PropertyRef type{definition, "property_type", core::Key::none()};
    refused.set(type, core::Value::string("string"));
    refused.set(slots.front(), core::Value::string("staged type"));
    bool wrong_type = false;
    try {
        refused.set(slots.front(), number(5));
    } catch (const core::ValueError &) {
        wrong_type = true;
    }
    require(wrong_type, "cached committed schema hid an accepted type change");
    *fail = true;
    bool refused_schema = false;
    try {
        refused.set(type, core::Value::string("number"));
    } catch (const std::bad_alloc &) {
        refused_schema = true;
    }
    *fail = false;
    require(refused_schema, "schema admission injection was not reached");
    refused.set(slots.front(), core::Value::string("still string"));
    wrong_type = false;
    try {
        refused.set(slots.front(), number(6));
    } catch (const core::ValueError &) {
        wrong_type = true;
    }
    require(wrong_type, "refused candidate schema polluted the transaction cache");
    const core::PropertyRef declaration{concept_id, "properties", core::Key::text("payload")};
    refused.remove(declaration);
    bool undeclared = false;
    try {
        refused.set(slots.front(), core::Value::string("removed"));
    } catch (const core::ValueError &) {
        undeclared = true;
    }
    require(undeclared, "cached schema key set hid a pending declaration removal");
    refused.set(declaration, core::Value::reference(definition));
    refused.set(slots.front(), core::Value::string("reinstated"));
    const auto after_schema = counts->accesses;
    static_cast<void>(refused.prepare(core::ChangeNumber::first()));
    require(counts->accesses == after_schema, "schema preparation reread committed storage");
}

void repeated_store_rewrites_keep_final_ordinals(std::size_t repeats) {
    World world;
    auto fail = std::make_shared<bool>(false);
    engine::Transaction<Storage, Admission> tx(world.view(), world.uuids.next(), Admission{fail});
    const auto key = core::Key::none();
    tx.set_store("a", key, number(0));
    const auto snapshot = tx.view();
    for (std::size_t i = 0; i < repeats; ++i) {
        tx.set_store("a", key, core::Value::string(std::string(65536, 'x') + std::to_string(i)));
    }
    tx.set_store("z", key, number(2));
    *fail = true;
    try {
        tx.set_store("z", key, number(3));
        throw std::logic_error("refused store published");
    } catch (const std::bad_alloc &) {
    }
    *fail = false;
    tx.set_store("a", key, number(4));
    require(snapshot.try_get_store("a", key) == number(0) &&
                tx.operation_count() == repeats + 3 && tx.try_get_store("z", key) == number(2),
            "refusal or overwrite damaged a captured root");
    const auto prepared = tx.prepare(core::ChangeNumber::before_first());
    require(prepared.store_writes.size() == 2 && prepared.store_writes[0].property == "z" &&
                prepared.store_writes[1].property == "a" && prepared.body.has_value(),
            "store effects followed key order instead of final ordinal");
    const auto &decisions = prepared.body->wire().decisions;
    require(decisions.size() == repeats + 3, "lost overwritten journal ordinals");
    for (std::size_t i = 0; i < decisions.size(); ++i) {
        require(decisions[i].effective == (i >= repeats + 1), "incorrect final store effect");
    }
}

void journal_admission_failure_preserves_call_state() {
    World world;
    auto fail = std::make_shared<bool>(false);
    engine::Transaction<Storage, Admission> tx(world.view(), world.uuids.next(), Admission{fail});
    const auto concept_id = world.uuids.next();
    *fail = true;
    bool rejected = false;
    try {
        tx.create(concept_id, core::builtins::concept_id, "NoEscape", {});
    } catch (const std::bad_alloc &) {
        rejected = true;
    }
    require(rejected && tx.view().pending()->empty(),
            "failed journal admission exposed pending object");
    rejected = false;
    try {
        tx.set({core::builtins::concept_id, "name", core::Key::none()},
               core::Value::string("concept"));
    } catch (const std::bad_alloc &) {
        rejected = true;
    }
    require(rejected && tx.view().pending()->empty(),
            "refused equal-value admission installed a pending slot or skipped journalling");
}

void ordinary_create_self_ref_keyed_cross_validation_and_duplicate_scalar() {
    World world;
    engine::CaptureJournal capture;
    auto attempt = capture.begin(world.handle, world.uuids.next());
    engine::Transaction<Storage, decltype(attempt)> tx(world.view(), world.uuids.next(),
                                                       std::move(attempt));

    const auto node_concept = world.uuids.next();
    tx.create(node_concept, core::builtins::concept_id, "Node", {});

    const auto label_def = world.uuids.next();
    tx.create_property_definition(
        label_def, node_concept, "label",
        std::vector<core::InitialProperty>{
            {"property_type", core::Key::none(), core::Value::string("string")},
            {"required", core::Key::none(), core::Value::boolean(false)}});

    const auto self_def = world.uuids.next();
    tx.create_property_definition(
        self_def, node_concept, "self_ref",
        std::vector<core::InitialProperty>{
            {"property_type", core::Key::none(), core::Value::string("concept_instance")},
            {"target_concept", core::Key::none(), core::Value::reference(node_concept)},
            {"required", core::Key::none(), core::Value::boolean(false)}});

    const auto meta_def = world.uuids.next();
    tx.create_property_definition(
        meta_def, node_concept, "meta",
        std::vector<core::InitialProperty>{
            {"property_type", core::Key::none(), core::Value::string("string")},
            {"shape", core::Key::none(), core::Value::string("map")},
            {"value_type", core::Key::none(), core::Value::string("string")},
            {"required", core::Key::none(), core::Value::boolean(false)}});

    const auto items_def = world.uuids.next();
    tx.create_property_definition(
        items_def, node_concept, "items",
        std::vector<core::InitialProperty>{
            {"property_type", core::Key::none(), core::Value::string("number")},
            {"shape", core::Key::none(), core::Value::string("list")},
            {"element_type", core::Key::none(), core::Value::string("number")},
            {"required", core::Key::none(), core::Value::boolean(false)}});

    // 3. Schema cross-validation preservation on property creation (ordinary_record == false).
    bool bad_default_rejected = false;
    try {
        tx.create_property_definition(
            world.uuids.next(), node_concept, "bad_default",
            std::vector<core::InitialProperty>{
                {"property_type", core::Key::none(), core::Value::string("number")},
                {"default", core::Key::none(), core::Value::string("not-a-number")},
                {"required", core::Key::none(), core::Value::boolean(false)}});
    } catch (const core::ValueError &) {
        bad_default_rejected = true;
    }
    require(bad_default_rejected, "incompatible property_type + default was not rejected");

    // Commit schema first so the data transaction exercises the fresh_scalar_writes path.
    auto schema_prepared = tx.prepare(core::ChangeNumber::before_first());
    {
        auto writer = world.storage.begin();
        decltype(tx)::apply(*writer, schema_prepared);
        static_cast<void>(writer->commit([&] {
            require(tx.make_durable(schema_prepared).durability == engine::Durability::confirmed,
                    "schema capture failed");
        }));
    }

    auto data_attempt = capture.begin(world.handle, world.uuids.next());
    engine::Transaction<Storage, decltype(data_attempt)> data_tx(
        world.view(core::ChangeNumber::first()), world.uuids.next(), std::move(data_attempt));

    // 1 + 2. Ordinary record with self-reference + mixed scalar, map, and list initial properties.
    const auto node = world.uuids.next();
    const std::vector<core::InitialProperty> node_initial{
        {"label", core::Key::none(), core::Value::string("root")},
        {"self_ref", core::Key::none(), core::Value::reference(node)},
        {"meta", core::Key::text("k1"), core::Value::string("v1")},
        {"items", core::Key::index(core::NumericCodec::position(0)), number(42)},
    };
    data_tx.create(node, node_concept, "", node_initial);

    // 4. Duplicate initial scalar property in one create() clears initial_scalar and keeps final value.
    const auto dup_node = world.uuids.next();
    const std::vector<core::InitialProperty> dup_initial{
        {"label", core::Key::none(), core::Value::string("first")},
        {"label", core::Key::none(), core::Value::string("second")},
    };
    data_tx.create(dup_node, node_concept, "", dup_initial);

    auto prepared = data_tx.prepare(core::ChangeNumber::first(), true);
    auto is_fresh = [&](std::size_t idx) {
        return std::ranges::find(prepared.fresh_scalar_writes, idx) !=
               prepared.fresh_scalar_writes.end();
    };
    bool found_dup_slot = false;
    bool found_node_label = false;
    bool found_meta = false;
    bool found_items = false;
    for (std::size_t i = 0; i != prepared.writes.size(); ++i) {
        const auto &write = prepared.writes[i];
        if (write.slot.instance == dup_node && write.slot.property == "label" &&
            write.slot.key.is_none()) {
            found_dup_slot = true;
            require(!is_fresh(i), "duplicate initial scalar kept fresh_scalar_writes eligibility");
            require(write.value == core::Value::string("second"), "duplicate scalar lost final value");
        }
        if (write.slot.instance == node && write.slot.property == "label") {
            found_node_label = true;
            require(is_fresh(i), "ordinary initial scalar lost fresh_scalar_writes eligibility");
            require(!write.placement.has_value(), "scalar slot received unexpected keyed placement");
        }
        if (write.slot.instance == node && write.slot.property == "meta") {
            found_meta = true;
            require(write.placement.has_value() && write.placement->authored.has_value(),
                    "map initial property missing map placement");
        }
        if (write.slot.instance == node && write.slot.property == "items") {
            found_items = true;
            require(write.placement.has_value() && !write.placement->authored.has_value(),
                    "list initial property missing list placement");
        }
    }
    require(found_dup_slot && found_node_label && found_meta && found_items,
            "expected writes missing from prepared batch");

    auto writer = world.storage.begin();
    decltype(data_tx)::apply(*writer, prepared);
    static_cast<void>(writer->commit([&] {
        require(data_tx.make_durable(prepared).durability == engine::Durability::confirmed,
                "data capture failed");
    }));
    const auto committed = world.view(core::ChangeNumber::first().next());
    require(committed.try_get(node, "self_ref") == core::Value::reference(node),
            "self-referencing create did not persist");
    require(committed.try_get(node, "label") == core::Value::string("root"),
            "scalar create did not persist");
    require(committed.try_get(node, "meta", core::Key::text("k1")) == core::Value::string("v1"),
            "map initial property did not persist");
    require(committed.try_get(node, "items", core::Key::index(core::NumericCodec::position(0))) ==
                number(42),
            "list initial property did not persist");
    require(committed.try_get(dup_node, "label") == core::Value::string("second"),
            "duplicate scalar create did not commit final value");
}

void intern_batch_matches_sequential_order_and_refuses_preexisting_duplicate() {
    World seq_world;
    World batch_world;
    std::vector<std::string> raw_keys;
    raw_keys.reserve(120);
    for (int i = 0; i < 80; ++i) {
        raw_keys.push_back("k-" + std::to_string(1000 + ((i * 37) % 80)));
    }
    // Include repeated keys and a pre-interned seed key.
    raw_keys.push_back("seed-existing");
    raw_keys.push_back("k-1000");
    raw_keys.push_back("brand-new-tail");
    raw_keys.push_back("brand-new-tail");

    const auto as_view = [](const std::string &s) {
        return Storage::KeyView(reinterpret_cast<const std::byte *>(s.data()), s.size());
    };
    {
        auto sw = seq_world.storage.begin();
        auto bw = batch_world.storage.begin();
        const auto s_seed = sw->intern(as_view("seed-existing"));
        const auto b_seed = bw->intern(as_view("seed-existing"));
        require(s_seed == b_seed, "seed intern id diverged");

        std::vector<engine::InternId> seq_ids;
        seq_ids.reserve(raw_keys.size());
        for (const auto &k : raw_keys) {
            seq_ids.push_back(sw->intern(as_view(k)));
        }

        std::vector<Storage::KeyView> views;
        views.reserve(raw_keys.size());
        for (const auto &k : raw_keys) {
            views.push_back(as_view(k));
        }
        const auto batch_res = bw->intern_batch(views);
        require(batch_res.size() == seq_ids.size(), "intern_batch result length mismatch");
        for (std::size_t i = 0; i < seq_ids.size(); ++i) {
            require(batch_res[i].id == seq_ids[i], "intern_batch assigned different InternId");
        }
        // "seed-existing" was already present, second "brand-new-tail" is a within-batch dup.
        require(!batch_res[80].created, "pre-existing key reported created=true");
        require(batch_res[82].created && !batch_res[83].created,
                "within-batch duplicate reported wrong created flag");
        static_cast<void>(sw->commit());
        static_cast<void>(bw->commit());
    }

    // Verify try_create_batch refuses a pre-existing instance UUID mixed with brand-new UUIDs.
    const auto existing_id = batch_world.uuids.next();
    {
        auto w = batch_world.storage.begin();
        Layout::create(*w, existing_id, core::builtins::concept_id);
        static_cast<void>(w->commit());
    }
    const std::vector<engine::InstanceDelta> mixed{
        {batch_world.uuids.next(), core::builtins::concept_id},
        {existing_id, core::builtins::concept_id},
    };
    auto w = batch_world.storage.begin();
    bool refused_existing = false;
    try {
        static_cast<void>(Layout::try_create_batch(*w, mixed));
    } catch (const core::ValueError &error) {
        refused_existing = error.reason() == core::ValueFault::conflicting_definition;
    }
    require(refused_existing, "try_create_batch accepted a pre-existing instance UUID");
    w->abort();
}

void derived_schema_validation_reuses_read_index_and_invalidates_on_schema_edit() {
    World world;
    engine::NoJournal journal;

    // 1. Commit a concept with scalar + reference + validator properties and one unfinished sibling.
    const auto item_concept = world.uuids.next();
    const auto title_prop = world.uuids.next();
    const auto count_prop = world.uuids.next();
    const auto link_prop = world.uuids.next();
    const auto unfinished_prop = world.uuids.next();
    const auto schema_change = core::ChangeNumber::first();
    {
        auto attempt = journal.begin(world.handle, world.uuids.next());
        engine::Transaction<Storage, decltype(attempt)> setup(world.view(), world.uuids.next(),
                                                              std::move(attempt));
        setup.create(item_concept, core::builtins::concept_id, "Item", {});
        setup.create_property_definition(
            title_prop, item_concept, "title",
            std::vector<core::InitialProperty>{
                {"property_type", core::Key::none(), core::Value::string("string")},
            });
        setup.create_property_definition(
            count_prop, item_concept, "count",
            std::vector<core::InitialProperty>{
                {"property_type", core::Key::none(), core::Value::string("number")},
                {"validator", core::Key::none(),
                 core::Value::string(
                     R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})")},
            });
        setup.create_property_definition(
            link_prop, item_concept, "link",
            std::vector<core::InitialProperty>{
                {"property_type", core::Key::none(), core::Value::string("concept_instance")},
                {"target_concept", core::Key::none(), core::Value::reference(item_concept)},
            });
        const auto prepared = setup.prepare(core::ChangeNumber::before_first());
        auto writer = world.storage.begin();
        decltype(setup)::apply(*writer, prepared);
        static_cast<void>(writer->commit([&] {
            require(setup.make_durable(prepared).durability == engine::Durability::confirmed,
                    "schema setup capture failed");
        }));
    }

    // 2. Open a transaction on a ReadIndex-stamped base view and verify DerivedSet reuse.
    engine::read_index::ReadIndex index;
    const auto stamped_view = View(
        {{world.handle, schema_change, world.storage.latest(),
          index.attest(world.handle, schema_change)}},
        world.identity);
    {
        auto attempt = journal.begin(world.handle, world.uuids.next());
        engine::Transaction<Storage, decltype(attempt)> tx(stamped_view, world.uuids.next(),
                                                           std::move(attempt));
        const auto first_item = world.uuids.next();
        const auto second_item = world.uuids.next();
        const std::vector<core::InitialProperty> first_props{
            {"title", core::Key::none(), core::Value::string("alpha")},
            {"count", core::Key::none(), number(7)},
        };
        tx.create(first_item, item_concept, "", first_props);
        // Same-transaction reference target must validate while using DerivedSet.
        const std::vector<core::InitialProperty> second_props{
            {"title", core::Key::none(), core::Value::string("beta")},
            {"count", core::Key::none(), number(3)},
            {"link", core::Key::none(), core::Value::reference(first_item)},
        };
        tx.create(second_item, item_concept, "", second_props);
        if constexpr (engine::read_index::read_index_build ==
                      engine::read_index::Build::with_index) {
            require(!index.statistics().derived_hits.is_none(),
                    "Transaction::create did not reuse ReadIndex DerivedSet");
        }

        // Validator failure and wrong value kind are still rejected.
        bool refused_validator = false;
        try {
            tx.set({second_item, "count", core::Key::none()}, number(-1));
        } catch (const core::ValueError &error) {
            refused_validator = error.reason() == core::ValueFault::validator_failed;
        }
        require(refused_validator, "validator rule not enforced on DerivedSet path");

        bool wrong_target = false;
        try {
            tx.set({second_item, "link", core::Key::none()}, core::Value::reference(title_prop));
        } catch (const core::ValueError &error) {
            wrong_target = error.reason() == core::ValueFault::wrong_reference_target;
        }
        require(wrong_target, "a cached link definition bypassed reference target validation");

        // Refused schema edit must not break subsequent writes.
        bool refused_schema = false;
        try {
            tx.set({title_prop, "property_type", core::Key::none()},
                   core::Value::string("not-a-type"));
        } catch (const core::ValueError &) {
            refused_schema = true;
        }
        require(refused_schema, "invalid property_type was accepted");
        tx.set({first_item, "title", core::Key::none()}, core::Value::string("alpha-2"));

        tx.set({first_item, "count", core::Key::none()}, number(0));
        tx.set(
            {count_prop, "validator", core::Key::none()},
            core::Value::string(
                R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"1"}})"));
        refused_validator = false;
        try {
            tx.set({second_item, "count", core::Key::none()}, number(0));
        } catch (const core::ValueError &error) {
            refused_validator = error.reason() == core::ValueFault::validator_failed;
        }
        require(refused_validator, "a prepared validator survived an accepted schema edit");
        tx.set({first_item, "count", core::Key::none()}, number(1));

        // Accepted same-transaction schema edit must invalidate DerivedSet reuse immediately.
        const auto note_prop = world.uuids.next();
        tx.create_property_definition(
            note_prop, item_concept, "note",
            std::vector<core::InitialProperty>{
                {"property_type", core::Key::none(), core::Value::string("string")},
            });
        const auto third_item = world.uuids.next();
        const std::vector<core::InitialProperty> third_props{
            {"title", core::Key::none(), core::Value::string("gamma")},
            {"note", core::Key::none(), core::Value::string("fresh-schema")},
        };
        tx.create(third_item, item_concept, "", third_props);
        require(tx.view().try_get(third_item, "note") == core::Value::string("fresh-schema"),
                "same-tx added property not visible after schema edit");
        tx.rollback();
    }

    // 3. Unfinished sibling property (missing property_type) falls back cleanly on stamped view.
    {
        auto writer = world.storage.begin();
        Layout::create(*writer, unfinished_prop, core::builtins::property_id);
        Layout::write(*writer, {unfinished_prop, "name", core::Key::none()},
                      core::Value::string("unfinished"));
        Layout::write(*writer, {item_concept, "properties", core::Key::text("unfinished")},
                      core::Value::reference(unfinished_prop));
        static_cast<void>(writer->commit());
    }
    engine::read_index::ReadIndex damaged_index;
    const auto damaged_change = schema_change.next();
    const auto damaged_view = View(
        {{world.handle, damaged_change, world.storage.latest(),
          damaged_index.attest(world.handle, damaged_change)}},
        world.identity);
    {
        auto attempt = journal.begin(world.handle, world.uuids.next());
        engine::Transaction<Storage, decltype(attempt)> tx(damaged_view, world.uuids.next(),
                                                           std::move(attempt));
        const auto item = world.uuids.next();
        tx.create(item, item_concept, "",
                  std::vector<core::InitialProperty>{
                      {"title", core::Key::none(), core::Value::string("ok")}});
        bool threw_unknown_type = false;
        try {
            tx.set({item, "unfinished", core::Key::none()}, core::Value::null());
        } catch (const core::ValueError &error) {
            threw_unknown_type = error.reason() == core::ValueFault::unknown_property_type;
        }
        require(threw_unknown_type, "unfinished sibling property did not throw unknown_property_type");
        tx.rollback();
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "large-rewrites") {
            repeated_store_rewrites_keep_final_ordinals(4096);
            std::cout << "verified 4096 large rewrites\n";
            return 0;
        }
        repeated_store_rewrites_keep_final_ordinals(24);
        accepted_calls_and_resolved_effects();
        batched_creations_preserve_numbers_and_both_creation_indexes();
        creation_batches_refuse_duplicates_and_leave_exhaustion_to_single_creates();
        migration_materialization_preserves_overlay_ownership_and_logical_revision();
        equal_calls_remain_ordered_and_replay_only_final_effects();
        final_equal_local_rewrites_keep_their_publication_stamp();
        captured_originals_use_the_causal_winner_instead_of_first_layer();
        captured_schema_keys_follow_causal_removal_and_reintroduction();
        journal_admission_failure_preserves_call_state();
        writes_retain_first_original_and_prepare_never_reads_storage();
        ordinary_create_self_ref_keyed_cross_validation_and_duplicate_scalar();
        intern_batch_matches_sequential_order_and_refuses_preexisting_duplicate();
        derived_schema_validation_reuses_read_index_and_invalidates_on_schema_edit();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
