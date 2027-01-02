// Logical replay only. The receiver supplies the same private candidate and
// publication path as live application; no journal writer or UUID source runs.
#pragma once

#include <algorithm>
#include <map>
#include <memory>
#include <cstddef>
#include <concepts>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/recorded_unit.h>
#include <gyldan/engine/journal.h>
#include <gyldan/engine/migration_store.h>

namespace gyldan::engine {
enum class ReplayKind { root, child, close, transaction, merge };

template <class Mark> struct BasicReplayHeader {
    using mark_type = Mark;
    ReplayKind kind;
    core::Uuid journal_handle;
    core::Uuid handle;
    core::Uuid transaction;
    Mark before;
    // Transaction/merge: complete recorded destination view. Child: complete
    // parent view at creation. Root/close: no invented ancestry or Begin.
    std::optional<core::Version> base;
    std::optional<core::Version> source; // merge's exact recorded source view
    std::optional<core::ChangeNumber> change;
    core::ChangeNumber after_change;
    std::vector<core::Uuid> creations;
    core::CommitBody commit; // original owning commit, including decisions
    std::optional<std::string> root_name = std::nullopt;
    std::vector<core::ParentLink> links{};
    bool legacy_no_source_evidence = false;
};

using ReplayHeader = BasicReplayHeader<JournalMark>;

template <class Traits = CoreJournalTraits> class ValidatedChange;
template <class Traits>
ValidatedChange<Traits> validate_change(const BasicChangeRecords<Traits> &change);
template <class Receiver, class Traits>
void apply_change(Receiver &receiver, const BasicChangeRecords<Traits> &change,
                  const ValidatedChange<Traits> &validated);
template <class Receiver, class Traits>
void apply_change(Receiver &receiver, const ValidatedChange<Traits> &validated);

// Every publication that a recorded change names, without duplicates.
template <class Mark>
std::vector<core::LayerChange> replay_dependencies(const BasicReplayHeader<Mark> &header) {
    std::vector<core::LayerChange> result;
    const auto add = [&](const core::Version &version) {
        for (const auto coordinate : version.layers()) {
            if (std::ranges::find(result, coordinate) == result.end()) {
                result.push_back(coordinate);
            }
        }
    };
    if (header.base) {
        add(*header.base);
    }
    // Parent-only reconstruction consumes resolved merge facts. Its
    // source coordinates are provenance, not physical data inputs.
    for (const auto &link : header.links) {
        add(link.capture);
    }
    if (header.source) {
        add(*header.source);
    }
    if (header.kind == ReplayKind::close) {
        const core::LayerChange last{header.handle, header.after_change};
        if (std::ranges::find(result, last) == result.end()) {
            result.push_back(last);
        }
    }
    return result;
}

namespace replay_detail {
[[noreturn]] inline void inconsistent() {
    throw base::Damaged(base::Damage::inconsistent, "logical replay envelope");
}

inline core::OperationNumber operation(const taut::BigIntValue &wire) {
    // Core currently exposes one unsigned generated-field counter decoder.
    // Convert immediately at the explicit wire boundary to its actual domain.
    return core::NumericCodec::from_external<core::OperationNumber>(
        core::ChangeNumberCodec::to_external(core::RecordFields::change(wire)));
}

using Slot = std::tuple<std::optional<core::Uuid>, std::string, core::Key>;

inline std::optional<Slot> slot(const core::Record &record) {
    const auto &wire = record.wire();
    switch (wire.kind) {
    case core::RecordKind::Set:
        return Slot{core::RecordFields::uuid(wire.set->instance), std::string(wire.set->property),
                    core::RecordFields::key(wire.set->key)};
    case core::RecordKind::Remove:
        return Slot{core::RecordFields::uuid(wire.remove->instance),
                    std::string(wire.remove->property), core::RecordFields::key(wire.remove->key)};
    case core::RecordKind::SetStore:
        return Slot{std::nullopt, std::string(wire.set_store->property),
                    core::RecordFields::key(wire.set_store->key)};
    default:
        return std::nullopt;
    }
}

struct Effect {
    std::size_t record;
    core::OperationNumber operation;
};

template <class Mark> struct Validated {
    BasicReplayHeader<Mark> header;
    std::vector<Effect> effects;
};

template <class Traits> auto checked_header(const BasicChangeRecords<Traits> &change) {
    using Mark = std::remove_cvref_t<decltype(change.before)>;
    const auto &first = change.records.front().wire();
    const auto &commit = change.commit.wire();
    BasicReplayHeader<Mark> header{ReplayKind::root,
                                   change.handle,
                                   change.handle,
                                   change.transaction,
                                   change.before,
                                   std::nullopt,
                                   std::nullopt,
                                   std::nullopt,
                                   core::RecordFields::change(commit.after_change),
                                   {},
                                   change.commit};
    if (commit.change) {
        header.change = core::RecordFields::change(*commit.change);
    }
    for (const auto creation : commit.creations) {
        header.creations.push_back(core::RecordFields::uuid(creation));
    }
    core::Uuid recorded_handle;
    switch (first.kind) {
    case core::RecordKind::Root:
        recorded_handle = core::RecordFields::uuid(first.root->handle);
        header.root_name = std::string(first.root->name);
        if (header.after_change != core::ChangeNumber::before_first()) {
            inconsistent();
        }
        break;
    case core::RecordKind::Child:
        header.kind = ReplayKind::child;
        recorded_handle = core::RecordFields::uuid(first.child->handle);
        for (const auto &link : first.child->links) {
            header.links.push_back(
                {core::RecordFields::uuid(link.parent),
                 link.mode == 0 ? core::HandleMode::overlay : core::HandleMode::cow,
                 core::RecordFields::version(link.capture)});
        }
        if (header.links.empty() || change.handle != header.links.front().parent) {
            inconsistent();
        }
        header.base = header.links.front().capture;
        if (recorded_handle == change.handle) {
            inconsistent();
        }
        if (header.after_change != header.base->layers().front().change) {
            inconsistent();
        }
        break;
    case core::RecordKind::Close:
        header.kind = ReplayKind::close;
        recorded_handle = core::RecordFields::uuid(first.close->handle);
        break;
    case core::RecordKind::Begin:
        header.kind = ReplayKind::transaction;
        recorded_handle = core::RecordFields::uuid(first.begin->handle);
        header.base = core::RecordFields::version(first.begin->version);
        break;
    case core::RecordKind::Merge:
        header.kind = ReplayKind::merge;
        recorded_handle = core::RecordFields::uuid(first.merge->destination);
        header.base = core::RecordFields::version(first.merge->destination_version);
        header.source = core::RecordFields::version(first.merge->source_version);
        header.legacy_no_source_evidence = first.merge->legacy_no_source_evidence.value_or(false);
        break;
    default:
        inconsistent();
    }
    if (header.kind != ReplayKind::child && recorded_handle != change.handle) {
        inconsistent();
    }
    header.handle = recorded_handle;
    if (header.kind == ReplayKind::root || header.kind == ReplayKind::child ||
        header.kind == ReplayKind::close) {
        return header;
    }
    if (!header.base || header.base->layers().front().handle != change.handle ||
        header.base->layers().front().change != header.after_change) {
        inconsistent();
    }

    return header;
}

template <class Traits> auto validate(const BasicChangeRecords<Traits> &change) {
    using Mark = std::remove_cvref_t<decltype(change.before)>;
    const core::RecordedUnit unit(change.transaction, change.records, change.commit);
    const auto &commit = unit.commit().wire();
    auto header = checked_header(change);
    if (header.kind == ReplayKind::root || header.kind == ReplayKind::child ||
        header.kind == ReplayKind::close) {
        return Validated<Mark>{std::move(header), {}};
    }
    std::map<Slot, std::size_t> last_write;
    std::map<core::Uuid, Effect> creates;
    std::vector<Effect> writes;
    auto expected = core::OperationNumber::first();
    for (std::size_t i = 1; i != change.records.size(); ++i) {
        const auto actual = operation(commit.decisions[i - 1].operation);
        if (actual != expected) {
            inconsistent();
        }
        if (i != change.records.size() - 1) {
            expected = expected.next();
        }
        const auto &record = change.records[i];
        if (auto location = slot(record)) {
            last_write.insert_or_assign(std::move(*location), i);
        }
        if (!commit.decisions[i - 1].effective) {
            continue;
        }
        if (record.wire().kind == core::RecordKind::Create) {
            creates.emplace(core::RecordFields::uuid(record.wire().create->instance),
                            Effect{i, actual});
        } else {
            writes.push_back({i, actual});
        }
    }
    for (const auto &write : writes) {
        const auto location = slot(change.records[write.record]);
        if (!location || last_write.at(*location) != write.record) {
            inconsistent();
        }
    }
    std::vector<Effect> effects;
    effects.reserve(creates.size() + writes.size());
    // The commit's ordering is authoritative; dependency traversal or physical
    // record position must not reorder merged creations.
    for (const auto creation : header.creations) {
        effects.push_back(creates.at(creation));
    }
    effects.insert(effects.end(), writes.begin(), writes.end());
    return Validated<Mark>{std::move(header), std::move(effects)};
}

using RecordLoader = std::function<core::Record(std::size_t)>;

// A private directory for one captured unit. The assembly owns the pinned
// record source and scratch. The Engine still decides which rows to keep.
struct EffectDirectory {
    using Visit = std::function<void(const core::Record &, core::OperationNumber)>;
    virtual ~EffectDirectory() = default;

    // Classify while validating the original stream, before preparing a
    // model writer. A receipt, creation or property requires the full plan.
    void retain(const core::Record &record, core::OperationNumber operation) {
        const auto &wire = record.wire();
        plain_stores_ = plain_stores_ && wire.kind == core::RecordKind::SetStore &&
                        wire.set_store->property != migration::applied_store_property;
        keep(record, operation);
    }

    bool plain_stores() const noexcept {
        return plain_stores_;
    }

    virtual bool claim(const Slot &slot, bool effective) = 0;
    virtual void keep(const core::Record &record, core::OperationNumber operation) = 0;
    virtual void visit(std::span<const core::Uuid> creations, const Visit &emit) const = 0;

  private:
    bool plain_stores_ = true;
};

template <class Receiver, class Traits, class Mark>
void apply(Receiver &receiver, const BasicChangeRecords<Traits> &change,
           const Validated<Mark> &validated, RecordLoader load = {},
           std::shared_ptr<const EffectDirectory> directory = {}) {
    // prepare must clean up its own partial work if it throws before returning.
    auto candidate = receiver.prepare(validated.header);
    static_assert(noexcept(receiver.abort(candidate)), "replay candidate abort must not throw");
    try {
        if (validated.header.kind == ReplayKind::root ||
            validated.header.kind == ReplayKind::child ||
            validated.header.kind == ReplayKind::close) {
            receiver.apply(candidate, change.records.front(), std::nullopt);
        } else if (directory) {
            bool deferred = false;
            if constexpr (requires { receiver.defer_stores(candidate, directory); }) {
                if (directory->plain_stores() && validated.header.kind == ReplayKind::transaction &&
                    validated.header.commit.wire().map_activations.empty()) {
                    receiver.defer_stores(candidate, directory);
                    deferred = true;
                }
            }
            if (!deferred) {
                directory->visit(validated.header.creations, [&](const auto &record, auto number) {
                    receiver.apply(candidate, record, std::optional(number));
                });
            }
        } else {
            for (const auto &effect : validated.effects) {
                if (load) {
                    const auto record = load(effect.record);
                    receiver.apply(candidate, record, std::optional(effect.operation));
                } else {
                    receiver.apply(candidate, change.records[effect.record],
                                   std::optional(effect.operation));
                }
            }
        }
        receiver.publish(candidate);
    } catch (...) {
        receiver.abort(candidate);
        throw;
    }
}

template <class Receiver, class Traits>
auto run(Receiver &receiver, std::span<const BasicChangeRecords<Traits>> changes) {
    std::set<std::pair<core::Uuid, core::Uuid>> attempts;
    for (const auto &change : changes) {
        if (!attempts.emplace(change.handle, change.transaction).second) {
            inconsistent();
        }
        // One bounded owning plan at a time. All envelopes are checked before
        // receiver effects, without retaining/copying a whole journal's plans.
        static_cast<void>(gyldan::engine::validate_change(change));
    }
    for (const auto &change : changes) {
        auto validated = gyldan::engine::validate_change(change);
        gyldan::engine::apply_change(receiver, validated);
    }
    return receiver.finish();
}

template <class Traits> void ordinal_source(std::span<const BasicChangeRecords<Traits>> changes) {
    std::map<core::Uuid, JournalMark> heads;
    for (const auto &change : changes) {
        const auto found = heads.find(change.handle);
        const auto before = found == heads.end() ? JournalMark::beginning() : found->second;
        if (change.before != before) {
            inconsistent();
        }
        heads.insert_or_assign(change.handle, before.next());
    }
}
} // namespace replay_detail

// Effect-only replay owns its opening and either effective documents or
// a pinned loader. Each apply gets its own copy of the loader cursor.
// It never exposes this subset as the complete recorded transaction.
// Observers and apply require a live plan. After moving a plan, use
// the destination and only destroy or assign to the source.
template <class Traits> class ReplayEffects {
    using Mark = typename Traits::mark_type;
    using Change = BasicChangeRecords<Traits>;
    Change retained_;
    replay_detail::Validated<Mark> plan_;

    replay_detail::RecordLoader load_;
    std::shared_ptr<const replay_detail::EffectDirectory> directory_;

    ReplayEffects(Change retained, replay_detail::Validated<Mark> plan,
                  replay_detail::RecordLoader load,
                  std::shared_ptr<const replay_detail::EffectDirectory> directory)
        : retained_(std::move(retained)), plan_(std::move(plan)), load_(std::move(load)),
          directory_(std::move(directory)) {}

  public:
    const BasicReplayHeader<Mark> &header() const { return plan_.header; }
    const core::Record &opening() const { return retained_.records.front(); }

    template <class Receiver> void apply(Receiver &receiver) const {
        replay_detail::apply(receiver, retained_, plan_, load_, directory_);
    }

    // A backing provider must return exactly the accepted documents in
    // keep order, or throw before yielding a changed document.
    struct Backing {
        std::function<void(const core::Record &)> keep;
        replay_detail::RecordLoader load;
    };

    template <class Source>
    static ReplayEffects read(core::Uuid owner, core::Uuid transaction, Mark before,
                              core::CommitBody body, Source &&source,
                              std::optional<Backing> backing = {},
                              std::shared_ptr<replay_detail::EffectDirectory> directory = {}) {
        using namespace replay_detail;
        Change retained{owner, transaction, std::move(before), {}, std::move(body)};
        std::map<core::Uuid, Effect> creations;
        std::set<Slot> effective_slots;
        std::vector<Effect> writes;
        core::RecordedUnit::validate(retained.commit, std::forward<Source>(source),
            [&](const core::Record &record, std::size_t index) {
                if (!index) {
                    retained.records.push_back(record);
                    return;
                }
                const auto &decision = retained.commit.wire().decisions[index - 1];
                const auto number = operation(decision.operation);
                if (core::NumericCodec::to_external(number) != index) {
                    inconsistent();
                }
                if (directory) {
                    if (auto key = slot(record)) {
                        if (!directory->claim(*key, decision.effective)) {
                            inconsistent();
                        }
                        if (!decision.effective) {
                            return;
                        }
                    }
                    directory->retain(record, number);
                    return;
                }
                const Effect effect{backing ? creations.size() + writes.size() : retained.records.size(),
                                    number};
                if (auto key = slot(record)) {
                    // Any later write, even a dropped one, invalidates an
                    // earlier effective decision for the same slot.
                    if (effective_slots.contains(*key)) {
                        inconsistent();
                    }
                    if (!decision.effective) {
                        return;
                    }
                    effective_slots.insert(std::move(*key));
                    writes.push_back(effect);
                } else {
                    creations.emplace(core::RecordFields::uuid(record.wire().create->instance),
                                      effect);
                }
                if (backing) {
                    backing->keep(record);
                } else {
                    retained.records.push_back(record);
                }
            });
        auto header = checked_header(retained);
        if (directory) {
            return ReplayEffects(std::move(retained), {std::move(header), {}}, {},
                                 std::move(directory));
        }
        std::vector<Effect> ordered;
        ordered.reserve(creations.size() + writes.size());
        for (const auto id : header.creations) {
            ordered.push_back(creations.at(id));
        }
        ordered.insert(ordered.end(), writes.begin(), writes.end());
        return ReplayEffects(std::move(retained), {std::move(header), std::move(ordered)},
                             backing ? std::move(backing->load) : RecordLoader{}, {});
    }
};



// One immutable, owning logical unit. Core documents share their pinned byte
// ownership rather than copying their encoded payloads. This plan remains
// valid when a streaming reader advances/reuses its source buffers or the
// original BasicChangeRecords value is destroyed/reassigned.
template <class Traits> class ValidatedChange {
  public:
    using change_type = BasicChangeRecords<Traits>;
    using mark_type = typename Traits::mark_type;
    using header_type = BasicReplayHeader<mark_type>;

    const header_type &header() const {
        return checked().plan.header;
    }

    const change_type &recorded_change() const {
        return checked().source;
    }

    // Visits the actual immutable effective records in application order:
    // lifecycle record with no operation, or ordered creations then writes.
    // It exposes no untyped internal record index and performs no mutation.
    template <class Visit> void for_each_effect(Visit &&visit) const {
        const auto &data = checked();
        const auto &source = data.source;
        if (header().kind == ReplayKind::root || header().kind == ReplayKind::child ||
            header().kind == ReplayKind::close) {
            std::invoke(visit, source.records.front(), std::optional<core::OperationNumber>{});
        } else {
            for (const auto &effect : data.plan.effects) {
                std::invoke(visit, source.records[effect.record], std::optional(effect.operation));
            }
        }
    }

  private:
    struct Data {
        change_type source;
        replay_detail::Validated<mark_type> plan;

        explicit Data(const change_type &change)
            : source(change), plan(replay_detail::validate(source)) {}
    };

    explicit ValidatedChange(const change_type &change)
        : data_(std::make_shared<const Data>(change)) {}

    const Data &checked() const {
        if (!data_) {
            throw core::StateError(core::StateFault::no_provider);
        }
        return *data_;
    }

    bool matches(const change_type &change) const {
        const auto &original = checked().source;
        if (original.handle != change.handle || original.transaction != change.transaction ||
            original.before != change.before || original.records.size() != change.records.size() ||
            original.commit.encoded() != change.commit.encoded()) {
            return false;
        }
        for (std::size_t i = 0; i != original.records.size(); ++i) {
            if (original.records[i].encoded() != change.records[i].encoded()) {
                return false;
            }
        }
        return true;
    }
    template <class T> friend ValidatedChange<T> validate_change(const BasicChangeRecords<T> &);
    template <class Receiver, class T>
    friend void apply_change(Receiver &, const BasicChangeRecords<T> &, const ValidatedChange<T> &);
    template <class Receiver, class T>
    friend void apply_change(Receiver &, const ValidatedChange<T> &);
    std::shared_ptr<const Data> data_;
};

// Structural logical validation only: authoritative envelope identity,
// decisions, creation order and final effect plan. It checks no model state,
// performs no I/O and obtains no writer/UUID. It does not establish source
// framing, durable-end boundaries, causal availability or mark-chain policy.
template <class Traits>
ValidatedChange<Traits> validate_change(const BasicChangeRecords<Traits> &change) {
    return ValidatedChange<Traits>(change);
}

// Apply exactly one validated unit through prepare/apply/publish. Neither
// overload calls finish or exposes the fresh owner. Pairing a plan with a
// different handle/attempt/opaque prior position/canonical document is refused
// before prepare; replaying an already published unit is the receiver/source
// policy's sequential-state refusal. The owned overload needs no source buffer.
template <class Receiver, class Traits>
void apply_change(Receiver &receiver, const BasicChangeRecords<Traits> &change,
                  const ValidatedChange<Traits> &validated) {
    if (!validated.matches(change)) {
        replay_detail::inconsistent();
    }
    const auto &data = validated.checked();
    replay_detail::apply(receiver, data.source, data.plan);
}

template <class Receiver, class Traits>
void apply_change(Receiver &receiver, const ValidatedChange<Traits> &validated) {
    const auto &data = validated.checked();
    replay_detail::apply(receiver, data.source, data.plan);
}

// Streaming assemblies may first scan a fixed durable endpoint, validating
// each unit and its source/dependency policy, then establish their input barrier
// and apply bounded owning plans in a second pass. Receiver preflight may
// expose required_dependencies(header) and validate_dependencies(header,
// witness), where a source witness recognizes authorized earlier-in-source
// changes not applied yet. That preflight must not begin writers, mutate model
// state or obtain UUIDs, and must not require future after_change to equal the
// current unit until prepare. The assembly supplies native I/O/barrier/framing;
// this logical dispatcher implements none of those protocols.

// Receiver owns a fresh, unexposed database. Its protocol is:
//   prepare(const BasicReplayHeader<SourceMark>&) -> movable opaque Candidate;
//   apply(Candidate&, const core::Record&, optional<core::OperationNumber>);
//   publish(Candidate&); abort(Candidate&) noexcept;
//   finish() -> owning completed database (the only exposure operation).
// prepare validates unit/current-state dependencies, starts from the recorded
// full ancestry, and retains transaction identity/prior mark. It must clean up
// on an exception before Candidate exists. apply stages effects privately;
// publish is the same atomic application path used by live commits and must
// leave the prior unit state intact on failure. abort drops an unpublished
// candidate. Receiver destruction discards an unfinished fresh database.
//
// Lifecycle apply receives exactly its one original record and no operation.
// journal_handle names the envelope/publication owner. For Child that is the
// parent, while handle is the new child target: only the parent's publication
// owns the attempt/prior position; the child's initial checkpoint owns neither.
// Root uses the normal EMPTY root-lifecycle path. The source's ordinary
// bootstrap transaction creates Core's actual builtins as root change one;
// replay never manufactures it or installs a second implicit baseline. There
// is no extra baseline-version marker.
// Missing required UUIDs fail at the receiver's ordinary validation boundary.
// A merge receives its exact source/destination views and final effects, never
// invokes a planner, and creates identities in the commit's recorded order.
// SetStore currently has only a write arm; this API does not invent removal
// semantics or conflate a null value with removal.
//
// Input is a readable committed source, separate from the writer. Framing,
// record encoding version, logical database identity and continuation services
// belong to the assembly/source envelope, not inferred from a root handle UUID.
// Whole-replay rollback of internal publications is unnecessary: finish is not
// called on failure and the partial owner is destroyed. All source envelopes
// and source positions are validated before the first receiver effect.
//
// Only the default in-memory JournalMark has ordinal semantics. Any other mark
// is opaque: the receiver supplies validate_source(span), or the caller passes
// an explicit source policy as the third argument. That policy validates native
// positions/causal ordering/framing as appropriate; this dispatcher never
// converts, truncates or increments such positions. This seam is not a native
// durability or recovery proof and introduces no gyldan-journal dependency.
template <class Receiver, class Traits>
auto replay_changes(Receiver receiver, std::span<const BasicChangeRecords<Traits>> changes) {
    using Mark = std::remove_cvref_t<decltype(std::declval<BasicChangeRecords<Traits>>().before)>;
    if constexpr (std::same_as<Mark, JournalMark>) {
        replay_detail::ordinal_source(changes);
    } else {
        static_assert(
            requires { receiver.validate_source(changes); },
            "opaque replay marks require receiver.validate_source or an explicit source policy");
        receiver.validate_source(changes);
    }
    return replay_detail::run(receiver, changes);
}

template <class Receiver, class Traits, class SourcePolicy>
auto replay_changes(Receiver receiver, std::span<const BasicChangeRecords<Traits>> changes,
                    SourcePolicy policy) {
    using Mark = std::remove_cvref_t<decltype(std::declval<BasicChangeRecords<Traits>>().before)>;
    if constexpr (std::same_as<Mark, JournalMark>) {
        replay_detail::ordinal_source(changes);
    }
    std::invoke(policy, changes);
    return replay_detail::run(receiver, changes);
}

template <class Receiver, class Traits, class Allocator>
auto replay_changes(Receiver receiver,
                    const std::vector<BasicChangeRecords<Traits>, Allocator> &changes) {
    return replay_changes(std::move(receiver),
                          std::span<const BasicChangeRecords<Traits>>(changes));
}

template <class Receiver, class Traits, class Allocator, class SourcePolicy>
auto replay_changes(Receiver receiver,
                    const std::vector<BasicChangeRecords<Traits>, Allocator> &changes,
                    SourcePolicy policy) {
    return replay_changes(std::move(receiver), std::span<const BasicChangeRecords<Traits>>(changes),
                          std::move(policy));
}
} // namespace gyldan::engine
