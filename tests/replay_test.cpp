#include <array>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/core/builtins.h>
#include <gyldan/engine/replay.h>

namespace {
using namespace gyldan;
using core::Uuid;
using core::Value;
using core::Key;
using core::Record;
using core::Records;
using core::RecordKind;
using core::Version;
using core::ChangeNumber;
using core::OperationNumber;
using engine::ChangeRecords;
using engine::JournalMark;
using engine::ReplayHeader;
using engine::ReplayKind;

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
        require(error.reason() == reason, "wrong named replay refusal");
        return;
    }
    throw std::runtime_error("expected named replay refusal");
}

Uuid id(std::uint16_t number) {
    Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(number >> 8);
    bytes[15] = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

const Uuid root = id(1), child = id(2), grandchild = id(3);

ChangeNumber number(unsigned value) {
    return core::NumericCodec::from_external<ChangeNumber>(value);
}

OperationNumber operation(unsigned value) {
    return core::NumericCodec::from_external<OperationNumber>(value);
}

JournalMark mark(unsigned value) {
    auto result = JournalMark::beginning();
    for (unsigned i = 0; i != value; ++i) {
        result = result.next();
    }
    return result;
}

Value integer(std::int64_t value) {
    return Value::integer(core::NumericCodec::integer(value));
}

ChangeRecords lifecycle(Uuid handle, Uuid attempt, unsigned before, Record record,
                        ChangeNumber after) {
    return {handle,
            attempt,
            mark(before),
            {std::move(record)},
            core::Commits::make(std::nullopt, after, {}, {})};
}

ChangeRecords root_made() {
    return lifecycle(root, id(1000), 0, Records::root(root, "main"), number(0));
}

ChangeRecords transaction(Uuid handle, Uuid attempt, unsigned before, Version base,
                          std::vector<Record> operations, std::vector<bool> effective,
                          std::vector<Uuid> creations = {},
                          std::optional<Record> merge = std::nullopt) {
    require(operations.size() == effective.size(), "bad fixture decision count");
    std::vector<Record> records;
    records.push_back(merge ? std::move(*merge) : Records::begin(handle, base));
    records.insert(records.end(), operations.begin(), operations.end());
    std::vector<core::ReplayDecision> decisions;
    for (std::size_t i = 0; i != effective.size(); ++i) {
        decisions.push_back(
            {operation(static_cast<unsigned>(i + 1)),
             effective[i] ? core::ReplayEffect::effective : core::ReplayEffect::dropped});
    }
    const auto previous = base.layers().front().change;
    return {handle, attempt, mark(before), std::move(records),
            core::Commits::make(previous.next(), previous, decisions, creations)};
}

ChangeRecords bootstrap() {
    std::vector<Record> records;
    std::vector<Uuid> creations;
    for (const auto &instance : core::builtins::instances()) {
        std::map<std::string, std::uint64_t> ranks;
        records.push_back(Records::create(instance.identity, instance.concept_identity));
        creations.push_back(instance.identity);
        for (const auto &property : instance.properties) {
            std::optional<core::KeyedPlacement> position;
            if (!property.key.is_none()) {
                const core::PlacementToken token{++ranks[property.property], root};
                position = core::KeyedPlacement{token, core::MapPlacement{token, {}}};
            }
            records.push_back(Records::set({instance.identity, property.property, property.key},
                                           property.value, position));
        }
    }
    const std::vector<bool> effective(records.size(), true);
    return transaction(root, id(999), 1, Version::compose({root, number(0)}), std::move(records),
                       effective, std::move(creations));
}

struct Applied {
    Uuid attempt;
    RecordKind kind;
    std::optional<OperationNumber> operation;
    std::optional<Uuid> instance;
    bool operator==(const Applied &) const = default;
};

struct Observer {
    enum class Failure { none, prepare, apply, publish };
    Failure failure = Failure::none;
    std::optional<Uuid> failed_attempt;
    unsigned preparations = 0, publications = 0, aborts = 0, finishes = 0;
    unsigned baseline_initializations = 0, live_candidates = 0, discarded_owners = 0;
    bool exposed = false;
    std::vector<Applied> applied;
};

struct ReceiverFailure : std::runtime_error {
    ReceiverFailure() : std::runtime_error("injected private replay candidate failure") {}
};

using Slot = std::tuple<Uuid, std::string, Key>;

struct Unit {
    std::optional<Uuid> parent;
    std::optional<Version> made_at;
    ChangeNumber change = ChangeNumber::before_first();
    std::set<ChangeNumber> known{ChangeNumber::before_first()};
    JournalMark next = JournalMark::beginning();
    bool closed = false;
    std::set<Uuid> instances;
    std::vector<Uuid> creation_order;
    std::map<Slot, std::optional<Value>> slots;
    std::map<std::pair<std::string, Key>, Value> store;
};

struct Database {
    std::optional<Uuid> root_handle;
    std::map<Uuid, Unit> units;
    std::vector<ReplayHeader> publications;
};

// The fake receiver is an independent publication oracle. It intentionally
// copies its tiny semantic fixture for private staging, unlike the production
// storage/COW binding. No public database exists until finish succeeds.
class Receiver {
  public:
    struct Candidate {
        ReplayHeader header;
        std::unique_ptr<Database> state;
        std::shared_ptr<Observer> observer;
        std::vector<Uuid> created;

        Candidate(ReplayHeader header, std::unique_ptr<Database> state,
                  std::shared_ptr<Observer> observer)
            : header(std::move(header)), state(std::move(state)), observer(std::move(observer)) {
            ++this->observer->live_candidates;
        }

        Candidate(Candidate &&) noexcept = default;
        Candidate(const Candidate &) = delete;

        ~Candidate() {
            if (state) {
                --observer->live_candidates;
            }
        }
    };

    explicit Receiver(std::shared_ptr<Observer> observer)
        : state_(std::make_unique<Database>()), observer_(std::move(observer)) {}

    Receiver(Receiver &&) noexcept = default;
    Receiver(const Receiver &) = delete;

    ~Receiver() {
        if (state_) {
            ++observer_->discarded_owners;
        }
    }

    Candidate prepare(const ReplayHeader &header) {
        ++observer_->preparations;
        fail(header, Observer::Failure::prepare);
        const auto found = state_->units.find(header.handle);
        const auto journal = state_->units.find(header.journal_handle);
        const auto before =
            journal == state_->units.end() ? JournalMark::beginning() : journal->second.next;
        if (before != header.before) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        if (header.kind == ReplayKind::root || header.kind == ReplayKind::child) {
            if (found != state_->units.end()) {
                throw base::Damaged(base::Damage::inconsistent);
            }
        } else {
            if (found == state_->units.end()) {
                throw core::KeyError(core::KeyFault::unknown_instance);
            }
            if (found->second.closed) {
                throw core::StateError(core::StateFault::closed_handle);
            }
            if (found->second.change != header.after_change) {
                throw base::Damaged(base::Damage::inconsistent);
            }
        }
        if (header.base) {
            check_view(*header.base);
        }
        if (header.kind == ReplayKind::child &&
            state_->units.at(header.journal_handle).change != header.after_change) {
            throw base::Damaged(base::Damage::inconsistent);
        }
        if (header.source) {
            check_view(*header.source);
        }
        if (header.kind == ReplayKind::merge) {
            if (state_->units.at(header.source->layers().front().handle).parent != header.handle) {
                throw base::Damaged(base::Damage::inconsistent);
            }
        }
        return Candidate(header, std::make_unique<Database>(*state_), observer_);
    }

    void apply(Candidate &candidate, const Record &record,
               std::optional<OperationNumber> operation) {
        const auto &wire = record.wire();
        std::optional<Uuid> instance;
        if (wire.kind == RecordKind::Create) {
            instance = core::RecordFields::uuid(wire.create->instance);
        }
        observer_->applied.push_back(
            {candidate.header.transaction, wire.kind, operation, instance});
        if (wire.kind == RecordKind::Set) {
            fail(candidate.header, Observer::Failure::apply);
        }
        auto &database = *candidate.state;
        const auto owner = candidate.header.handle;
        switch (wire.kind) {
        case RecordKind::Root: {
            require(!operation, "root acquired an invented operation number");
            require(!database.root_handle, "root was initialized twice");
            database.root_handle = owner;
            database.units.emplace(owner, Unit{});
            break;
        }
        case RecordKind::Child: {
            require(!operation, "child acquired an invented Begin or operation");
            Unit unit;
            unit.parent = core::RecordFields::uuid(wire.child->links.front().parent);
            unit.made_at = core::RecordFields::version(wire.child->links.front().capture);
            database.units.emplace(owner, std::move(unit));
            break;
        }
        case RecordKind::Close:
            require(!operation, "close acquired an invented operation");
            database.units.at(owner).closed = true;
            break;
        case RecordKind::Create: {
            require(operation.has_value(), "ordinary creation lost its original operation number");
            const auto concept_id = core::RecordFields::uuid(wire.create->concept_id);
            if (!contains(database, concept_id) &&
                std::ranges::find(candidate.header.creations, concept_id) ==
                    candidate.header.creations.end()) {
                throw core::KeyError(core::KeyFault::unknown_concept);
            }
            auto &unit = database.units.at(owner);
            if (!unit.instances.insert(*instance).second) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            unit.creation_order.push_back(*instance);
            candidate.created.push_back(*instance);
            break;
        }
        case RecordKind::Set: {
            const auto target = core::RecordFields::uuid(wire.set->instance);
            if (!contains(database, target)) {
                throw core::KeyError(core::KeyFault::unknown_instance);
            }
            database.units.at(owner).slots.insert_or_assign(
                Slot{target, std::string(wire.set->property),
                     core::RecordFields::key(wire.set->key)},
                core::RecordFields::value(wire.set->value));
            break;
        }
        case RecordKind::Remove: {
            const auto target = core::RecordFields::uuid(wire.remove->instance);
            if (!contains(database, target)) {
                throw core::KeyError(core::KeyFault::unknown_instance);
            }
            database.units.at(owner).slots.insert_or_assign(
                Slot{target, std::string(wire.remove->property),
                     core::RecordFields::key(wire.remove->key)},
                std::nullopt);
            break;
        }
        case RecordKind::SetStore:
            database.units.at(owner).store.insert_or_assign(
                std::pair{std::string(wire.set_store->property),
                          core::RecordFields::key(wire.set_store->key)},
                core::RecordFields::value(wire.set_store->value));
            break;
        default:
            throw std::runtime_error(
                "replay reran Begin/Merge planning instead of applying final effects");
        }
    }

    void publish(Candidate &candidate) {
        fail(candidate.header, Observer::Failure::publish);
        require(candidate.created == candidate.header.creations,
                "apply ignored authoritative committed creation order");
        auto &unit = candidate.state->units.at(candidate.header.handle);
        if (candidate.header.change) {
            unit.change = *candidate.header.change;
            unit.known.insert(unit.change);
        }
        candidate.state->units.at(candidate.header.journal_handle).next =
            candidate.header.before.next();
        candidate.state->publications.push_back(candidate.header);
        state_ = std::move(candidate.state);
        --observer_->live_candidates;
        ++observer_->publications;
        if (candidate.header.transaction == id(999)) {
            ++observer_->baseline_initializations;
        }
    }

    void abort(Candidate &candidate) noexcept {
        ++observer_->aborts;
        if (candidate.state) {
            candidate.state.reset();
            --observer_->live_candidates;
        }
    }

    std::unique_ptr<Database> finish() {
        if (!state_->root_handle) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        if (!contains(*state_, core::builtins::concept_id) ||
            !contains(*state_, core::builtins::property_id)) {
            throw core::KeyError(core::KeyFault::unknown_concept);
        }
        ++observer_->finishes;
        observer_->exposed = true;
        return std::move(state_);
    }

  private:
    static bool contains(const Database &database, Uuid instance) {
        for (const auto &[handle, unit] : database.units) {
            static_cast<void>(handle);
            if (unit.instances.contains(instance)) {
                return true;
            }
        }
        return false;
    }

    void check_view(const Version &version) const {
        const auto &layers = version.layers();
        for (std::size_t i = 0; i != layers.size(); ++i) {
            const auto found = state_->units.find(layers[i].handle);
            if (found == state_->units.end() || !found->second.known.contains(layers[i].change)) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
            const auto next =
                i + 1 == layers.size() ? std::nullopt : std::optional(layers[i + 1].handle);
            if (found->second.parent != next) {
                throw base::Damaged(base::Damage::inconsistent);
            }
        }
    }

    void fail(const ReplayHeader &header, Observer::Failure phase) const {
        if (observer_->failure == phase && observer_->failed_attempt == header.transaction) {
            throw ReceiverFailure();
        }
    }

    std::unique_ptr<Database> state_;
    std::shared_ptr<Observer> observer_;
};

auto stream(const ChangeRecords &change) {
    return engine::ReplayEffects<engine::CoreJournalTraits>::read(
        change.handle, change.transaction, change.before, change.commit, [&](auto next) {
            for (const auto &record : change.records) {
                next(core::decode_record(record.encoded()));
            }
        });
}

void streamed_effects_validate_dropped_rows() {
    const auto write = Records::set_store("slot", Key::none(), integer(1));
    auto change = transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                              {write, write}, {true, false});
    refuses<base::Damaged>(base::Damage::inconsistent, [&] { (void)stream(change); });
    change.records.back() = Records::close(root);
    refuses<base::Damaged>(base::Damage::invalid_value, [&] { (void)stream(change); });
    change.records.pop_back();
    refuses<base::Damaged>(base::Damage::missing, [&] { (void)stream(change); });
}

void recorded_decisions_and_creation_order_drive_exactly_one_apply_path() {
    const auto x = id(700), y = id(600);
    std::vector<ChangeRecords> source{
        root_made(), bootstrap(),
        transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                    {Records::create(x, core::builtins::concept_id),
                     Records::set({x, "name", Key::none()}, Value::string("temporary")),
                     Records::create(y, core::builtins::concept_id),
                     Records::set({id(65500), "absent", Key::none()}, integer(1)),
                     Records::set({x, "name", Key::none()}, Value::string("final")),
                     Records::set_store("setting", Key::text("k"), Value::null())},
                    {true, false, true, false, true, true}, {y, x})};
    auto observer = std::make_shared<Observer>();
    const auto database = engine::replay_changes(Receiver(observer), source);
    auto observed = std::make_shared<Observer>();
    Receiver streamed(observed);
    for (const auto &change : source) {
        stream(change).apply(streamed);
    }
    require(streamed.finish()->units.at(root).creation_order == database->units.at(root).creation_order &&
                observed->applied == observer->applied,
            "streamed replay diverged from complete-record replay");
    auto indexed_observer = std::make_shared<Observer>();
    Receiver indexed(indexed_observer);
    stream(source[0]).apply(indexed);
    stream(source[1]).apply(indexed);
    const auto &change = source.back();
    using Effects = engine::ReplayEffects<engine::CoreJournalTraits>;
    auto rows = std::make_shared<std::vector<core::Record>>();
    auto reads = std::make_shared<std::vector<std::size_t>>();
    bool interrupt = true;
    const auto indexed_plan = Effects::read(
        change.handle, change.transaction, change.before, change.commit,
        [&](auto next) {
            for (const auto &record : change.records) {
                next(record);
            }
        },
        Effects::Backing{
            [&](const auto &row) { rows->push_back(row); },
            [rows, reads, &interrupt](std::size_t pos) {
                reads->push_back(pos);
                if (interrupt && pos == 0) {
                    throw std::runtime_error("injected record read failure");
                }
                return rows->at(pos);
            }});
    require(rows->size() == 4 && reads->empty(), "indexed validation retained dropped records");
    try {
        indexed_plan.apply(indexed);
    } catch (const std::runtime_error &error) {
        interrupt = false;
        require(std::string(error.what()) == "injected record read failure", "wrong load failure");
    }
    require(!interrupt && indexed_observer->aborts == 1 && indexed_observer->publications == 2 &&
                indexed_observer->live_candidates == 0, "failed indexed read leaked a candidate");
    reads->clear();
    indexed_plan.apply(indexed);
    require(*reads == std::vector<std::size_t>{1, 0, 2, 3} &&
                indexed.finish()->units.at(root).creation_order == database->units.at(root).creation_order,
            "indexed replay order or retry diverged");
    auto model_calls = observer->applied;
    std::erase_if(model_calls, [](const auto &call) { return call.attempt == id(999); });
    require(model_calls ==
                std::vector<Applied>{{id(1000), RecordKind::Root, std::nullopt, std::nullopt},
                                     {id(1001), RecordKind::Create, operation(3), y},
                                     {id(1001), RecordKind::Create, operation(1), x},
                                     {id(1001), RecordKind::Set, operation(5), std::nullopt},
                                     {id(1001), RecordKind::SetStore, operation(6), std::nullopt}},
            "replay did not dispatch the independent expected trace");
    const auto &unit = database->units.at(root);
    std::vector<Uuid> expected;
    for (const auto &builtin : core::builtins::instances()) {
        expected.push_back(builtin.identity);
    }
    expected.insert(expected.end(), {y, x});
    require(unit.creation_order == expected,
            "recorded bootstrap or authoritative user creation order changed");
    require(unit.slots.at({x, "name", Key::none()}) == Value::string("final"),
            "replay did not install only the final effective value");
    require(unit.store.at({"setting", Key::text("k")}).is_null(),
            "SetStore null was invented as removal");
    require(observer->baseline_initializations == 1 && observer->publications == 3 &&
                database->publications.size() == 3 && database->publications[1].change == number(1),
            "replay invented or omitted the recorded ordinary bootstrap transaction");
    const auto &header = database->publications.back();
    require(header.transaction == id(1001) && header.handle == root && header.before == mark(2) &&
                header.after_change == number(1) && header.change == number(2) &&
                header.commit.encoded() == source.back().commit.encoded(),
            "attempt identity, prior mark or commit body was regenerated");
}

void children_and_merge_retain_full_recorded_ancestry_without_replanning() {
    const auto root_one = Version::compose({root, number(2)});
    const auto root_two = Version::compose({root, number(3)});
    const auto child_old =
        Version::compose({child, number(0)}, {{core::HandleMode::overlay, root_one}});
    const auto child_current =
        Version::compose({child, number(0)}, {{core::HandleMode::overlay, root_two}});
    const auto grandchild_base =
        Version::compose({grandchild, number(0)}, {{core::HandleMode::cow, child_old}});
    const auto grandchild_one =
        Version::compose({grandchild, number(1)}, {{core::HandleMode::cow, child_old}});
    const auto copied = id(800);
    std::vector<ChangeRecords> source{
        root_made(),
        bootstrap(),
        transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                    {Records::set_store("step", Key::none(), integer(1))}, {true}),
        lifecycle(root, id(1002), 3,
                  Records::child(child, {{root, core::HandleMode::overlay, root_one}}), number(2)),
        transaction(root, id(1003), 4, root_one,
                    {Records::set_store("step", Key::none(), integer(2))}, {true}),
        lifecycle(child, id(1004), 0,
                  Records::child(grandchild, {{child, core::HandleMode::cow, child_old}}),
                  number(0)),
        transaction(grandchild, id(1005), 0, grandchild_base,
                    {Records::create(copied, core::builtins::concept_id),
                     Records::set({copied, "name", Key::none()}, Value::string("copied"))},
                    {true, true}, {copied}),
        transaction(child, id(1006), 1, child_current,
                    {Records::create(copied, core::builtins::concept_id),
                     Records::set({copied, "name", Key::none()}, Value::string("copied"))},
                    {true, true}, {copied},
                    Records::merge(grandchild, child, grandchild_one, child_current)),
        lifecycle(child, id(1007), 2, Records::close(child), number(1))};
    auto observer = std::make_shared<Observer>();
    const auto database = engine::replay_changes(Receiver(observer), source);
    require(database->units.at(grandchild).made_at == child_old,
            "child's recorded ancestry was replaced with current parent state");
    const auto &committed_child = database->publications[6];
    require(committed_child.base == grandchild_base, "Begin full ancestry was not preserved");
    const auto &merged = database->publications[7];
    require(merged.kind == ReplayKind::merge && merged.base == child_current &&
                merged.source == grandchild_one,
            "merge views were retargeted or discarded");
    require(database->publications[3].journal_handle == root &&
                database->publications[3].handle == child &&
                database->publications[5].journal_handle == child &&
                database->publications[5].handle == grandchild,
            "child lifecycle target was confused with its parent journal owner");
    require(database->units.at(child).instances.contains(copied) &&
                database->units.at(grandchild).instances.contains(copied),
            "replay rejected the same instance UUID being created in two layers");
    require(database->units.at(child).closed && database->units.at(child).change == number(1),
            "close invented a numbered change");
    require(observer->baseline_initializations == 1 && observer->publications == source.size(),
            "lifecycle replay invented extra units");
    for (const auto &effect : observer->applied) {
        require(effect.kind != RecordKind::Begin && effect.kind != RecordKind::Merge,
                "replay performed live transaction/merge planning");
    }
}

void malformed_sources_are_rejected_before_any_candidate_is_prepared() {
    const auto valid = transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                                   {Records::set_store("value", Key::none(), integer(1))}, {true});
    const auto invalid_source = [&](std::vector<ChangeRecords> changes, base::Damage reason) {
        auto observer = std::make_shared<Observer>();
        refuses<base::Damaged>(reason, [&] {
            static_cast<void>(engine::replay_changes(Receiver(observer), changes));
        });
        require(observer->preparations == 0 && observer->baseline_initializations == 0 &&
                    !observer->exposed,
                "malformed later source exposed or applied a partial database");
    };
    auto count = valid;
    count.records.push_back(Records::set_store("extra", Key::none(), integer(2)));
    invalid_source({root_made(), bootstrap(), count}, base::Damage::missing);
    auto mismatched = valid;
    mismatched.handle = child;
    mismatched.before = mark(0);
    invalid_source({root_made(), bootstrap(), mismatched}, base::Damage::inconsistent);
    auto wrong_base = valid;
    wrong_base.records.front() = Records::begin(root, Version::compose({root, number(2)}));
    invalid_source({root_made(), bootstrap(), wrong_base}, base::Damage::invalid_value);
    auto lifecycle_extra = root_made();
    lifecycle_extra.records.push_back(Records::close(root));
    invalid_source({lifecycle_extra}, base::Damage::invalid_value);
    auto wrong_root_after = lifecycle(root, id(1000), 0, Records::root(root, "main"), number(1));
    invalid_source({wrong_root_after}, base::Damage::inconsistent);
    auto wrong_child_after = lifecycle(
        root, id(1002), 3,
        Records::child(child,
                       {{root, core::HandleMode::overlay, Version::compose({root, number(2)})}}),
        number(0));
    invalid_source({root_made(), bootstrap(), valid, wrong_child_after},
                   base::Damage::inconsistent);
    auto mark_gap = valid;
    mark_gap.before = mark(3);
    invalid_source({root_made(), bootstrap(), mark_gap}, base::Damage::inconsistent);
    auto repeated_attempt =
        transaction(root, id(1001), 3, Version::compose({root, number(2)}),
                    {Records::set_store("other", Key::none(), integer(2))}, {true});
    invalid_source({root_made(), bootstrap(), valid, repeated_attempt}, base::Damage::inconsistent);
    auto missing_creation =
        transaction(root, id(1002), 2, Version::compose({root, number(1)}),
                    {Records::create(id(500), core::builtins::concept_id)}, {true}, {id(501)});
    invalid_source({root_made(), bootstrap(), missing_creation}, base::Damage::missing);
    auto not_final = transaction(
        root, id(1002), 2, Version::compose({root, number(1)}),
        {Records::set({core::builtins::concept_id, "name", Key::none()}, Value::string("earlier")),
         Records::set({core::builtins::concept_id, "name", Key::none()}, Value::string("last"))},
        {true, true});
    invalid_source({root_made(), bootstrap(), not_final}, base::Damage::inconsistent);
    // The immutable Core commit boundary already refuses non-contiguous
    // decisions, before malformed bytes can reach the replay dispatcher.
    refuses<base::Damaged>(base::Damage::invalid_value, [&] {
        static_cast<void>(core::Commits::make(number(1), number(0),
                                              {{operation(1), core::ReplayEffect::effective},
                                               {operation(3), core::ReplayEffect::effective}},
                                              {}));
    });
    refuses<base::Damaged>(base::Damage::invalid_value, [&] {
        static_cast<void>(core::Commits::make(number(1), number(0),
                                              {{operation(1), core::ReplayEffect::dropped}}, {}));
    });
}

void private_prepare_apply_and_publish_failures_never_expose_partial_replay() {
    for (const auto failure :
         {Observer::Failure::prepare, Observer::Failure::apply, Observer::Failure::publish}) {
        const auto object = id(500);
        std::vector<ChangeRecords> source{
            root_made(), bootstrap(),
            transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                        {Records::set_store("prior", Key::none(), integer(1))}, {true}),
            transaction(root, id(1002), 3, Version::compose({root, number(2)}),
                        {Records::create(object, core::builtins::concept_id),
                         Records::set({object, "name", Key::none()}, Value::string("candidate"))},
                        {true, true}, {object})};
        auto observer = std::make_shared<Observer>();
        observer->failure = failure;
        observer->failed_attempt = id(1002);
        bool failed = false;
        try {
            static_cast<void>(engine::replay_changes(Receiver(observer), source));
        } catch (const ReceiverFailure &) {
            failed = true;
        }
        require(failed && !observer->exposed && observer->finishes == 0 &&
                    observer->publications == 3 && observer->live_candidates == 0 &&
                    observer->discarded_owners == 1,
                "failed replay exposed, published or leaked its private partial database");
        require(observer->aborts == (failure == Observer::Failure::prepare ? 0U : 1U),
                "candidate was not aborted exactly once");
    }
}

void required_uuid_and_causal_failures_are_normal_receiver_refusals() {
    auto observer = std::make_shared<Observer>();
    std::vector<ChangeRecords> missing_uuid{
        root_made(), bootstrap(),
        transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                    {Records::create(id(500), id(65500))}, {true}, {id(500)})};
    refuses<core::KeyError>(core::KeyFault::unknown_concept, [&] {
        static_cast<void>(engine::replay_changes(Receiver(observer), missing_uuid));
    });
    require(!observer->exposed && observer->aborts == 1 && observer->baseline_initializations == 1,
            "replay manufactured a missing UUID or added another baseline");
    auto missing_ancestor = lifecycle(
        root, id(1002), 2,
        Records::child(child, {{root, core::HandleMode::cow, Version::compose({root, number(5)})}}),
        number(5));
    observer = std::make_shared<Observer>();
    refuses<core::KeyError>(core::KeyFault::unknown_change, [&] {
        const std::vector<ChangeRecords> source{root_made(), bootstrap(), missing_ancestor};
        static_cast<void>(engine::replay_changes(Receiver(observer), source));
    });
    require(!observer->exposed && observer->finishes == 0 && observer->live_candidates == 0,
            "impossible ancestry escaped as a partial replay database");
    observer = std::make_shared<Observer>();
    refuses<core::KeyError>(core::KeyFault::unknown_instance, [&] {
        static_cast<void>(
            engine::replay_changes(Receiver(observer), std::span<const ChangeRecords>{}));
    });
    require(!observer->exposed && observer->baseline_initializations == 0,
            "empty source silently fabricated a root/baseline");
    observer = std::make_shared<Observer>();
    refuses<core::KeyError>(core::KeyFault::unknown_concept, [&] {
        const std::vector<ChangeRecords> incomplete{root_made()};
        static_cast<void>(engine::replay_changes(Receiver(observer), incomplete));
    });
    require(!observer->exposed && observer->publications == 1 &&
                observer->baseline_initializations == 0,
            "root lifecycle silently manufactured an unrecorded builtin bootstrap");
}

// Deliberately has no integer conversion, beginning(), or next(). An opaque
// native position must reach the receiver intact, including its last byte.
struct OpaquePosition {
    std::array<std::byte, 64> bytes;
    bool operator==(const OpaquePosition &) const = default;
};

struct OpaqueTraits : engine::CoreJournalTraits {
    using mark_type = OpaquePosition;
};

using OpaqueChange = engine::BasicChangeRecords<OpaqueTraits>;

struct OpaqueChecks {
    std::vector<OpaquePosition> expected;
    unsigned validations = 0, preparations = 0, effects = 0, aborts = 0;
};

void validate_opaque(std::span<const OpaqueChange> source,
                     const std::shared_ptr<OpaqueChecks> &checks) {
    ++checks->validations;
    if (source.size() != checks->expected.size()) {
        throw base::Damaged(base::Damage::inconsistent);
    }
    for (std::size_t i = 0; i != source.size(); ++i) {
        if (source[i].before != checks->expected[i]) {
            throw base::Damaged(base::Damage::inconsistent);
        }
    }
}

struct OpaqueReceiver {
    std::shared_ptr<OpaqueChecks> checks;
    std::vector<OpaquePosition> published;

    void validate_source(std::span<const OpaqueChange> source) {
        validate_opaque(source, checks);
    }

    auto prepare(const engine::BasicReplayHeader<OpaquePosition> &header) {
        ++checks->preparations;
        return header;
    }

    void apply(engine::BasicReplayHeader<OpaquePosition> &, const Record &,
               std::optional<OperationNumber>) {
        ++checks->effects;
    }

    void publish(engine::BasicReplayHeader<OpaquePosition> &candidate) {
        published.push_back(candidate.before);
    }

    void abort(engine::BasicReplayHeader<OpaquePosition> &) noexcept {
        ++checks->aborts;
    }

    auto finish() {
        return std::make_unique<std::vector<OpaquePosition>>(std::move(published));
    }
};

void opaque_source_positions_use_policy_and_reach_receivers_without_arithmetic() {
    OpaquePosition first{}, second{};
    for (std::size_t i = 0; i != first.bytes.size(); ++i) {
        first.bytes[i] = static_cast<std::byte>(i + 17);
        second.bytes[i] = static_cast<std::byte>(255 - i);
    }
    const auto root_unit = root_made();
    const auto next = transaction(root, id(1001), 1, Version::compose({root, number(0)}),
                                  {Records::set_store("opaque", Key::none(), integer(1))}, {true});
    std::vector<OpaqueChange> source{
        {root_unit.handle, root_unit.transaction, first, root_unit.records, root_unit.commit},
        {next.handle, next.transaction, second, next.records, next.commit}};
    auto checks = std::make_shared<OpaqueChecks>();
    checks->expected = {first, second};
    const auto replayed = engine::replay_changes(OpaqueReceiver{checks, {}}, source);
    require(*replayed == checks->expected && checks->validations == 1 &&
                checks->preparations == 2 && checks->effects == 2,
            "opaque mark was coerced, incremented or omitted from the receiver header");
    checks = std::make_shared<OpaqueChecks>();
    checks->expected = {first, second};
    const auto explicit_policy = [checks](std::span<const OpaqueChange> input) {
        validate_opaque(input, checks);
    };
    const auto via_policy =
        engine::replay_changes(OpaqueReceiver{checks, {}}, source, explicit_policy);
    require(*via_policy == checks->expected && checks->validations == 1,
            "explicit source policy was bypassed or called twice");
    checks = std::make_shared<OpaqueChecks>();
    checks->expected = {first, second};
    source.back().before.bytes.back() ^= std::byte{1};
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        static_cast<void>(engine::replay_changes(OpaqueReceiver{checks, {}}, source));
    });
    require(checks->preparations == 0,
            "opaque source policy failure was discovered after receiver effects");
}

void streaming_plans_pin_one_change_and_never_finish_the_owner() {
    auto original = root_made();
    const auto encoded_root = original.records.front().encoded();
    const auto *shared_payload = original.records.front().encoded().data();
    const auto root_plan = engine::validate_change(original);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(root_plan.header())>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(root_plan.recorded_change())>>);
    require(root_plan.recorded_change().records.front().encoded().data() == shared_payload,
            "one-change validation copied encoded document payloads");
    original = bootstrap(); // Reuse/release the source frame's owning container.
    require(root_plan.header().root_name == "main" && root_plan.header().handle == root &&
                root_plan.recorded_change().records.front().encoded() == encoded_root,
            "source frame reuse changed an immutable validated lifecycle unit");
    auto observer = std::make_shared<Observer>();
    Receiver receiver(observer);
    unsigned lifecycle_effects = 0;
    root_plan.for_each_effect([&](const Record &record, std::optional<OperationNumber> operation) {
        require(record.wire().kind == RecordKind::Root && !operation,
                "public lifecycle plan invented ordinary operations");
        ++lifecycle_effects;
    });
    require(lifecycle_effects == 1, "public lifecycle plan exposed more than its original record");
    // A distinct owning document with the same authoritative canonical bytes
    // is the same unit; pointer identity must not be a replay requirement.
    const auto equivalent_root = root_made();
    engine::apply_change(receiver, equivalent_root, root_plan);
    require(observer->publications == 1 && observer->finishes == 0 && !observer->exposed,
            "streamed application prematurely exposed/finished its owner");
    const auto builtin_plan = engine::validate_change(bootstrap());
    engine::apply_change(receiver, builtin_plan);
    const auto object = id(700);
    auto user =
        transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                    {Records::create(object, core::builtins::concept_id),
                     Records::set({object, "name", Key::none()}, Value::string("dropped")),
                     Records::set({object, "name", Key::none()}, Value::string("recorded"))},
                    {true, false, true}, {object});
    const auto plan = engine::validate_change(user);
    std::vector<std::pair<RecordKind, OperationNumber>> effects;
    plan.for_each_effect([&](const Record &record, std::optional<OperationNumber> number) {
        require(number.has_value(), "ordinary effect lost its recorded operation identity");
        effects.emplace_back(record.wire().kind, *number);
    });
    require(effects ==
                std::vector<std::pair<RecordKind, OperationNumber>>{
                    {RecordKind::Create, operation(1)}, {RecordKind::Set, operation(3)}},
            "public effect plan included dropped calls or translated the recorded operations");
    user.records.back() =
        Records::set({object, "name", Key::none()}, Value::string("reused source"));
    const auto preparations = observer->preparations;
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, user, plan); });
    require(observer->preparations == preparations, "mismatched document reached receiver.prepare");
    const auto copied_plan = plan;
    engine::apply_change(receiver, copied_plan);
    require(observer->finishes == 0 && !observer->exposed,
            "owned streaming overload called finish");
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, plan); });
    const auto database = receiver.finish();
    require(database->units.at(root).slots.at({object, "name", Key::none()}) ==
                    Value::string("recorded") &&
                observer->publications == 3 && observer->finishes == 1,
            "owned unit lost source pins or sequential state accepted a duplicate application");
}

void streaming_plan_mismatches_are_refused_before_receiver_preparation() {
    const auto input = transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                                   {Records::set_store("stream", Key::none(), integer(1))}, {true});
    const auto plan = engine::validate_change(input);
    auto observer = std::make_shared<Observer>();
    Receiver receiver(observer);
    auto changed = input;
    changed.handle = child;
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, changed, plan); });
    changed = input;
    changed.transaction = id(2000);
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, changed, plan); });
    changed = input;
    changed.before = mark(3);
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, changed, plan); });
    changed = input;
    changed.records.push_back(Records::set_store("extra", Key::none(), integer(2)));
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, changed, plan); });
    changed = input;
    changed.commit = core::Commits::make(number(3), number(2),
                                         {{operation(1), core::ReplayEffect::effective}}, {});
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { engine::apply_change(receiver, changed, plan); });
    require(observer->preparations == 0 && observer->applied.empty() && !observer->exposed,
            "stale envelope/commit plan caused model or writer work");
    auto moved_from = engine::validate_change(input);
    const auto retained = std::move(moved_from);
    refuses<core::StateError>(core::StateFault::no_provider,
                              [&] { engine::apply_change(receiver, moved_from); });
    require(retained.header().transaction == input.transaction && observer->preparations == 0,
            "moved plan lost ownership or an empty plan reached prepare");

    OpaquePosition position{};
    position.bytes.back() = std::byte{211};
    const auto root_unit = root_made();
    auto source = stream(root_unit);
    const auto destination = std::move(source);
    destination.apply(receiver);
    require(observer->publications == 1 && destination.header().transaction == root_unit.transaction,
            "retained effects failed to publish");
    const OpaqueChange opaque{root_unit.handle, root_unit.transaction, position, root_unit.records,
                              root_unit.commit};
    const auto opaque_plan = engine::validate_change(opaque);
    auto checks = std::make_shared<OpaqueChecks>();
    OpaqueReceiver opaque_receiver{checks, {}};
    auto wrong_position = opaque;
    wrong_position.before.bytes.back() ^= std::byte{1};
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        engine::apply_change(opaque_receiver, wrong_position, opaque_plan);
    });
    require(checks->preparations == 0,
            "opaque mismatch compared only a prefix or coerced the position");
    engine::apply_change(opaque_receiver, opaque_plan);
    require(opaque_receiver.published == std::vector{position} && checks->validations == 0,
            "per-change dispatch invented source policy/position arithmetic");
}

void streamed_candidate_failure_aborts_without_consuming_the_recorded_change() {
    auto observer = std::make_shared<Observer>();
    Receiver receiver(observer);
    engine::apply_change(receiver, engine::validate_change(root_made()));
    engine::apply_change(receiver, engine::validate_change(bootstrap()));
    const auto object = id(700);
    const auto change =
        transaction(root, id(1001), 2, Version::compose({root, number(1)}),
                    {Records::create(object, core::builtins::concept_id),
                     Records::set({object, "name", Key::none()}, Value::string("replay retry"))},
                    {true, true}, {object});
    const auto plan = engine::validate_change(change);
    observer->failure = Observer::Failure::apply;
    observer->failed_attempt = id(1001);
    bool failed = false;
    try {
        engine::apply_change(receiver, change, plan);
    } catch (const ReceiverFailure &) {
        failed = true;
    }
    require(failed && observer->publications == 2 && observer->aborts == 1 &&
                observer->live_candidates == 0 && observer->finishes == 0,
            "streamed failure leaked a candidate, consumed its state, or exposed a partial owner");
    observer->failure = Observer::Failure::none;
    engine::apply_change(receiver, plan);
    require(receiver.finish()->units.at(root).instances.contains(object),
            "historical source unit could not be retried after private apply failure");
}
} // namespace

int main() {
    try {
        recorded_decisions_and_creation_order_drive_exactly_one_apply_path();
        streamed_effects_validate_dropped_rows();
        children_and_merge_retain_full_recorded_ancestry_without_replanning();
        malformed_sources_are_rejected_before_any_candidate_is_prepared();
        private_prepare_apply_and_publish_failures_never_expose_partial_replay();
        required_uuid_and_causal_failures_are_normal_receiver_refusals();
        opaque_source_positions_use_policy_and_reach_receivers_without_arithmetic();
        streaming_plans_pin_one_change_and_never_finish_the_owner();
        streaming_plan_mismatches_are_refused_before_receiver_preparation();
        streamed_candidate_failure_aborts_without_consuming_the_recorded_change();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
