// Core provider assembly over the shared indexed Engine model. Factories own
// storage capabilities; journals/sources/process guards are explicit inputs.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <array>
#include <span>
#include <utility>
#include <vector>
#include <gyldan/base/uuid_source.h>
#include <gyldan/core/storage.h>
#include <gyldan/engine/merge.h>
#include <gyldan/engine/migration_merge.h>
#include <gyldan/engine/migration_publication.h>
#include <gyldan/engine/migration_resolution.h>
#include <gyldan/engine/query.h>
#include <gyldan/engine/transaction.h>
#include <gyldan/engine/database_history.h>
#include <gyldan/engine/replay.h>
#include <gyldan/engine/unit_metadata.h>
#include <gyldan/engine/core_history.h>
#include <gyldan/engine/structural_audit.h>

namespace gyldan::engine {
namespace detail {
struct MigrationFixtureAccess;
}

class JournalCommitOutcomeUnknown : public core::CommitOutcomeUnknown {
    JournalResult result_;

  public:
    JournalCommitOutcomeUnknown(core::Uuid unit, core::Uuid attempt, JournalResult result)
        : core::CommitOutcomeUnknown(unit, attempt), result_(std::move(result)) {}

    const JournalResult &result() const noexcept {
        return result_;
    }
};

// Providers can preserve their public refusal while asking Engine to retire
// the session after a current storage admission loses a known physical file.
struct StorageAdmissionLost {
    std::exception_ptr cause{};
};

// Factory contract (all optional hooks are detected by their exact expressions):
//   Storage; make(const UnitDefinition&) -> Storage, or make(Uuid) for simple
//   heap bindings; lookup_root(name) -> optional<Storage>; open(Uuid) -> Storage.
// lookup/open return trusted eligible ModelRoots, not speculative child files.
// Storage.latest_checked(), if present, captures a checked view for admission.
// root_uuid() may override the fresh root identity independently of database UUID.
// ready(definition, publishedView) runs after complete bootstrap/adopted child
// visibility. A thrown ready error is known committed and quarantines this session.
// check_write() precedes mutations/authority/UUID draws; check_new_handle()
// precedes new public handles; mark_stale() withdraws actor write admission.
// retire_writing() noexcept follows release of every private writer, preserving
// only read pins and allowing the assembly to release its database-open lease.
// read_only() is a simple additional guard. Session lifetime/process guards keep
// retained fixed snapshots readable and do not perform current-readiness checks.
// Journal.resolve(unit,attempt), when present, is the outcome authority; otherwise
// the heap implementation uses evidence retained by this database owner.
// Journal.recover_after_staging_failure(unit,oldAttempt), when supplied, replaces
// a stopped known-noncommitted writer under the newly acquired storage proof,
// before a new attempt UUID is drawn. A refused repair can be retried in-session.
template <class Factory> class BasicDatabase {
    friend struct detail::MigrationFixtureAccess;

  public:
    using Storage = typename Factory::Storage;
    using View = ModelView<Storage>;
    using Layout = ModelLayout<Storage>;
    using Layer = typename View::Layer;

    struct Publication {
        typename Storage::View storage;
        core::ChangeNumber change;
        std::vector<Layer> base;
        std::vector<core::Uuid> creations;
        std::vector<core::PropertyRef> touched;
        std::optional<core::Uuid> attempt;
        base::Bytes prior{};
        bool lazy_history = false;
        // Whether `creations` and `touched` name everything this publication
        // changed. The read index absorbs only complete lists.
        read_index::ChangeLists lists = read_index::ChangeLists::complete;
        std::optional<core::Version> capture{};
        capture::Frontier observations{};

        // Keep a small fast path for narrow publications. Full selector
        // lists are already present in the immutable storage root.
        void retain_selectors(std::span<const InstanceDelta> created,
                              std::span<const SlotDelta> writes) {
            constexpr std::size_t allowance = 4096;
            lazy_history = true;
            if (created.size() > allowance / sizeof(core::Uuid)) {
                return;
            }
            auto room = allowance - created.size() * sizeof(core::Uuid);
            if (writes.size() > room / sizeof(core::PropertyRef)) {
                return;
            }
            room -= writes.size() * sizeof(core::PropertyRef);
            for (const auto &write : writes) {
                const auto &slot = write.slot;
                if (slot.property.size() > room) {
                    return;
                }
                room -= slot.property.size();
                const auto &key = slot.key;
                if (key.is_large_integer()) {
                    return; // Measuring stored_magnitude would allocate a copy.
                }
                const auto payload = key.kind() == core::KeyKind::text ? key.as_text().size() : 0;
                if (payload > room) {
                    return;
                }
                room -= payload;
            }
            creations.reserve(created.size());
            touched.reserve(writes.size());
            for (const auto &row : created) {
                creations.push_back(row.instance);
            }
            for (const auto &row : writes) {
                touched.push_back(row.slot);
            }
            lazy_history = false;
        }

        template <class Creation, class Touch>
        void visit_selectors(Creation creation, Touch touch) const {
            if (lazy_history) {
                UnitMetadata<Storage>::visit_history(storage, creation, touch);
            } else {
                for (const auto &id : creations) {
                    creation(id);
                }
                for (const auto &slot : touched) {
                    touch(slot);
                }
            }
        }

        UnitHistoryMetadata history_metadata() const {
            return lazy_history ? UnitMetadata<Storage>::history_metadata(storage)
                                : UnitHistoryMetadata{creations, touched};
        }
    };

  private:
    struct Unit {
        core::Uuid id;
        Storage storage;
        std::string label;
        std::vector<core::ParentLink> links;
        std::weak_ptr<Unit> parent;
        std::vector<std::shared_ptr<Unit>> children;
        std::vector<core::Uuid> child_ids;
        std::vector<std::function<void()>> drop_failure_views;
        std::shared_ptr<const Publication> latest;
        std::vector<std::shared_ptr<const Publication>> history;
        bool closed = false;
        bool writer_open = false;
        std::optional<core::ChangeNumber> recovery_change;
        std::optional<core::Uuid> recovery_attempt;

        Unit(core::Uuid identity, Storage supplied, std::string name)
            : id(identity), storage(std::move(supplied)), label(std::move(name)) {}
    };

    struct State {
        core::Uuid logical;
        core::DatabaseIdentity identity = core::DatabaseIdentity::create();
        Factory factory;
        mutable std::mutex metadata;
        mutable std::mutex sources;
        std::set<core::Uuid> drawn;
        std::map<core::Uuid, std::shared_ptr<Unit>> units;
        std::set<core::Uuid> draining;
        std::map<std::pair<core::Uuid, core::Uuid>, core::TransactionOutcome> outcomes;
        std::shared_ptr<Unit> root;
        std::string root_name;
        // Set under `metadata` by the replay receiver, which then replaces unit
        // histories without it. Atomic so that a reader of the read index can
        // test it.
        std::atomic<bool> rebuilding{false};
        std::thread::id rebuilder;
        std::shared_ptr<read_index::ReadIndex> read_index =
            std::make_shared<read_index::ReadIndex>();

        State(core::Uuid id, Factory supplied) : logical(id), factory(std::move(supplied)) {
            drawn.insert(id);
        }

        // A layer taken from one publication of a hydrated unit, with the
        // stamp that lets it use the read index. The caller is in the
        // critical section that looked the publication up. While a catch-up
        // replay is rebuilding, only the receiver's own thread stamps: it
        // replaces histories without the metadata mutex.
        Layer stamped(core::Uuid handle, core::ChangeNumber change,
                      typename Storage::View storage) const {
            if (rebuilding && std::this_thread::get_id() != rebuilder) {
                return Layer{handle, change, std::move(storage), {}};
            }
            // Only the root's first change omits its lists (ENG-122). A handle
            // is taken for the root until the root is known.
            const auto first_change = root && root->id != handle
                                          ? read_index::FirstChange::complete
                                          : read_index::FirstChange::omitted;
            auto stamp = read_index->attest(handle, change, first_change);
            return Layer{handle, change, std::move(storage), std::move(stamp)};
        }

        // The read index's history source: the changes of `handle` after
        // `after` through `through`, with the lineage and the rebuilding state
        // read in the same critical section.
        read_index::HistoryFetch index_history(const core::Uuid &handle, core::ChangeNumber after,
                                               core::ChangeNumber through,
                                               read_index::HistoryBudget budget) const {
            read_index::HistoryFetch result;
            std::vector<std::shared_ptr<const Publication>> points;
            try {
                {
                    std::lock_guard lock(metadata);
                    if (rebuilding) {
                        result.outcome = read_index::HistoryOutcome::rebuilding;
                        return result;
                    }
                    result.lineage = read_index->lineage(handle);
                    const auto found = units.find(handle);
                    if (found == units.end()) {
                        return result;
                    }
                    const auto &unit = found->second;
                    const bool root_unit = unit->parent.expired();
                    for (const auto &point : unit->history) {
                        if (after < point->change && point->change <= through) {
                            if (point->lists == read_index::ChangeLists::incomplete ||
                                (root_unit && point->change == core::ChangeNumber::first())) {
                                return result;
                            }
                            budget.change();
                            points.push_back(point);
                        }
                    }
                }
                // Check the entire pinned range before copying lists or fetching
                // created rows. Lazy descriptors lack a byte bound, so walk
                // their blocks without accumulating selectors.
                for (const auto &point : points) {
                    if (point->lazy_history) {
                        UnitMetadata<Storage>::visit_history(
                            point->storage, [&](core::Uuid) { budget.creation(); },
                            [&](const core::PropertyRef &slot) { budget.touch(slot); });
                    } else {
                        for (std::size_t i = 0; i < point->creations.size(); ++i) {
                            budget.creation();
                        }
                        for (const auto &slot : point->touched) {
                            budget.touch(slot);
                        }
                    }
                }
            } catch (const read_index::HistoryBudget::Exceeded &) {
                return result;
            }
            // Lists and created rows are read from pinned publications, outside
            // the metadata mutex.
            for (const auto &point : points) {
                auto lists = point->history_metadata();
                read_index::AbsorbedChange change{point->change, std::move(lists.touched), {},
                                                  point->lists};
                for (const auto &created : lists.creations) {
                    const auto row = Layout::instance(point->storage, created);
                    if (!row) {
                        change.lists = read_index::ChangeLists::incomplete;
                        break;
                    }
                    change.created.push_back({created, row->concept_id});
                }
                result.changes.push_back(std::move(change));
            }
            result.outcome = read_index::HistoryOutcome::fetched;
            return result;
        }

        static void connect_read_index(const std::shared_ptr<State> &state) {
            state->read_index->history_source(
                [weak = std::weak_ptr<State>(state)](const core::Uuid &handle,
                                                     core::ChangeNumber after,
                                                     core::ChangeNumber through,
                                                     read_index::HistoryBudget budget) {
                    const auto owner = weak.lock();
                    return owner ? owner->index_history(handle, after, through, budget)
                                 : read_index::HistoryFetch{};
                });
        }

        enum class Refresh { current, last_admitted };

        std::vector<Layer> resolve_unlocked(const core::Version &version,
                                            bool verify = true) const {
            std::vector<Layer> result;
            for (const auto index : capture::precedence(version)) {
                const auto coordinate = version.layer(index);
                const auto found = units.find(coordinate.handle);
                if (found == units.end()) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                const auto point = checkpoint_unlocked(found->second, coordinate.change);
                capture::Subview subview(version, index);
                if (verify) {
                    UnitDescriptor descriptor{logical, definition(found->second), coordinate.change,
                                              *subview};
                    UnitMetadata<Storage>::validate_checkpoint(descriptor);
                    if (point->capture && !capture::at_least(*subview, *point->capture)) {
                        throw core::KeyError(core::KeyFault::unknown_change);
                    }
                }
                auto layer = stamped(coordinate.handle, coordinate.change, point->storage);
                layer.capture = std::move(subview);
                result.push_back(std::move(layer));
            }
            return result;
        }

        std::vector<Layer> birth_layers_unlocked(const UnitDefinition &definition) const {
            std::vector<Layer> result;
            const auto graph = definition.birth();
            for (const auto index : capture::precedence(graph)) {
                if (index == graph.graph().nodes.size() - 1) {
                    continue;
                }
                const capture::Subview subview(graph, index);
                const auto point = graph.layer(index);
                const auto local = checkpoint_unlocked(units.at(point.handle), point.change);
                auto layer = stamped(point.handle, point.change, local->storage);
                layer.capture = subview;
                result.push_back(std::move(layer));
            }
            return result;
        }

        std::vector<Layer> capture_unlocked(const std::shared_ptr<Unit> &unit,
                                            Refresh refresh = Refresh::current) const {
            std::set<core::Uuid> seen;
            auto graph = capture::live_graph(
                unit->id,
                [&](core::Uuid id) -> capture::LivePublication {
                    if (draining.contains(id)) {
                        throw core::StateError(core::StateFault::closed_handle);
                    }
                    const auto &current = units.at(id);
                    if (refresh == Refresh::current) {
                        const_cast<State *>(this)->refresh_local_unlocked(current);
                    }
                    return {current->latest->change, current->links};
                },
                seen);
            auto result = resolve_unlocked(graph, false);
            // Current captures include unnumbered adoptions at the same change.
            for (auto &layer : result) {
                const auto &point = units.at(layer.handle)->latest;
                if (point->change == layer.change && seen.contains(layer.handle)) {
                    layer.storage = point->storage;
                }
            }
            return result;
        }

        View capture(const std::shared_ptr<Unit> &unit) const {
            std::lock_guard lock(metadata);
            if (rebuilding) {
                throw core::StateError(core::StateFault::rebuilding);
            }
            return View(capture_unlocked(unit), identity);
        }

        std::shared_ptr<const Publication> checkpoint_unlocked(const std::shared_ptr<Unit> &unit,
                                                               core::ChangeNumber change) const {
            const auto found = std::lower_bound(unit->history.begin(), unit->history.end(), change,
                                                [](const auto &item, core::ChangeNumber requested) {
                                                    return item->change < requested;
                                                });
            if (found == unit->history.end() || (*found)->change != change) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
            return *found;
        }

        View historical(const std::shared_ptr<Unit> &unit, core::ChangeNumber change,
                        Refresh refresh = Refresh::last_admitted) {
            std::lock_guard lock(metadata);
            if (refresh == Refresh::current) {
                refresh_unlocked(unit);
            }
            const auto point = checkpoint_unlocked(unit, change);
            return View(resolve_unlocked(*point->capture), identity);
        }

        View historical(const std::shared_ptr<Unit> &unit, const core::Version &version,
                        Refresh refresh = Refresh::last_admitted) {
            std::lock_guard lock(metadata);
            if (refresh == Refresh::current) {
                refresh_unlocked(unit);
            }
            if (version.layers().front().handle != unit->id) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
            try {
                return View(resolve_unlocked(version), identity);
            } catch (const base::Damaged &) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
        }

        template <bool Admitting>
        std::vector<Layer> layers_unlocked(const std::vector<core::LayerChange> &coordinates) {
            std::vector<Layer> layers;
            for (const auto &coordinate : coordinates) {
                const auto found = units.find(coordinate.handle);
                if (found == units.end()) {
                    throw base::Damaged(base::Damage::missing, "unit metadata ancestor");
                }
                // A live capture visits the child first. Its committed checkpoint
                // can depend on a parent publication newer than our local cache,
                // even if we refreshed the parent just before reading the child.
                const auto &ancestor = found->second;
                if (ancestor->latest && ancestor->latest->change < coordinate.change) {
                    refresh_local_unlocked<Admitting>(ancestor);
                }
                const auto point = checkpoint_unlocked(ancestor, coordinate.change);
                layers.push_back(stamped(coordinate.handle, coordinate.change, point->storage));
            }
            return layers;
        }

        template <bool Admitting>
        void hydrate_unlocked(const std::shared_ptr<Unit> &unit, typename Storage::View latest) {
            struct Saved {
                typename Storage::View storage;
                UnitDescriptor descriptor;
                std::optional<typename Layout::PublicationLink> link;
            };

            std::vector<Saved> saved;
            auto current = latest;
            bool incremental = false;
            while (!current.empty()) {
                if (unit->latest && current.generation() == unit->latest->storage.generation()) {
                    incremental = true;
                    break;
                }
                const auto descriptor = UnitMetadata<Storage>::require(current);
                if (descriptor.database_uuid != logical || descriptor.definition.id != unit->id) {
                    throw base::Damaged(base::Damage::inconsistent, "unit metadata identity");
                }
                saved.push_back({current, descriptor, Layout::publication(current)});
                const auto previous = current.previous();
                if (!previous) {
                    break;
                }
                current = *previous;
            }
            if (saved.empty()) {
                throw base::Damaged(base::Damage::missing, "unit metadata history");
            }
            std::ranges::reverse(saved);
            const auto &last = saved.back().descriptor;
            const auto parent = unit->parent.lock();
            if (last.definition.owner() != (parent ? std::optional(parent->id) : std::nullopt)) {
                throw base::Damaged(base::Damage::inconsistent, "unit metadata parent");
            }
            if (unit->latest && definition(unit) != last.definition) {
                throw base::Damaged(base::Damage::inconsistent, "unit definition changed");
            }
            std::vector<std::shared_ptr<const Publication>> history;
            std::optional<core::ChangeNumber> previous_change;
            if (incremental) {
                if (definition(unit) != last.definition || unit->history.empty()) {
                    throw base::Damaged(base::Damage::inconsistent, "unit definition changed");
                }
                previous_change = unit->history.back()->change;
            }
            std::shared_ptr<const Publication> newest;
            for (auto &item : saved) {
                if (item.descriptor.definition != last.definition ||
                    (previous_change && item.descriptor.change < *previous_change)) {
                    throw base::Damaged(base::Damage::inconsistent, "unit metadata progression");
                }
                auto publication = std::make_shared<Publication>(
                    Publication{item.storage,
                                item.descriptor.change,
                                layers_unlocked<Admitting>(item.descriptor.ancestors()),
                                {},
                                {},
                                item.link ? std::optional(item.link->attempt) : std::nullopt,
                                item.link ? std::move(item.link->prior) : base::Bytes{},
                                true});
                publication->capture = item.descriptor.version();
                // The oldest retained generation of a reloaded history may stand
                // in for a pruned one, with lists that are not that change's.
                if (!incremental && &item == &saved.front()) {
                    publication->lists = read_index::ChangeLists::incomplete;
                }
                const auto first_at_change =
                    !previous_change || *previous_change != publication->change;
                if (first_at_change) {
                    history.push_back(publication);
                }
                previous_change = publication->change;
                {
                    std::lock_guard lock(sources);
                    if (publication->attempt) {
                        drawn.insert(*publication->attempt);
                    }
                }
                if (publication->attempt) {
                    const auto numbered =
                        publication->change != core::ChangeNumber::before_first() &&
                        first_at_change;
                    outcomes.insert_or_assign(
                        {unit->id, *publication->attempt},
                        core::TransactionOutcome::committed(
                            numbered ? std::optional(publication->change) : std::nullopt));
                }
                newest = std::move(publication);
            }
            std::optional<UnitChildrenMetadata> registry;
            if (!incremental || ChildOrdinalCodec::to_external(last.next_child) !=
                                    static_cast<std::uint64_t>(unit->child_ids.size()) + 1) {
                registry = UnitMetadata<Storage>::children_metadata(latest);
            }
            if (incremental) {
                reserve_history(unit, history.size());
            }
            // Every parse/allocation precedes cache installation. Warm refresh
            // appends only new numbered roots and retains all old pins.
            if (incremental) {
                unit->history.insert(unit->history.end(), history.begin(), history.end());
            } else {
                // A new lineage: the counter first, then the history, then the
                // latest publication, in one uninterrupted region.
                read_index->history_replaced(unit->id);
                unit->history = std::move(history);
            }
            unit->links = last.definition.links;
            unit->closed = last.closed;
            unit->latest = std::move(newest);
            if (registry) {
                unit->child_ids = std::move(registry->children);
                // Child files/journals are independent fault domains. The
                // unchanged registry costs nothing during scalar refresh.
                std::erase_if(unit->children, [&](const auto &child) {
                    return std::ranges::find(unit->child_ids, child->id) == unit->child_ids.end();
                });
            }
        }

        static typename Storage::View admission_view(Storage &storage) {
            if constexpr (requires { storage.latest_checked(); }) {
                return storage.latest_checked();
            } else {
                return storage.latest();
            }
        }

        std::shared_ptr<Unit> load_unlocked(Storage storage, const typename Storage::View &latest,
                                            std::shared_ptr<Unit> parent = {}) {
            const auto descriptor = UnitMetadata<Storage>::require(latest);
            if (descriptor.database_uuid != logical ||
                descriptor.definition.owner() !=
                    (parent ? std::optional(parent->id) : std::nullopt) ||
                units.contains(descriptor.definition.id)) {
                throw base::Damaged(base::Damage::inconsistent, "adopted unit identity");
            }
            auto unit = std::make_shared<Unit>(descriptor.definition.id, std::move(storage),
                                               descriptor.definition.label);
            unit->parent = parent;
            units.emplace(unit->id, unit);
            drawn.insert(unit->id);
            try {
                hydrate_unlocked<true>(unit, latest);
            } catch (...) {
                units.erase(unit->id);
                throw;
            }
            return unit;
        }

        std::shared_ptr<Unit> ensure_unlocked(core::Uuid id, std::vector<core::Uuid> active = {}) {
            const auto known = units.find(id);
            if (known != units.end()) {
                return known->second;
            }
            if (std::ranges::find(active, id) != active.end()) {
                throw base::Damaged(base::Damage::inconsistent, "required unit ancestry cycle");
            }
            active.push_back(id);
            if constexpr (requires { factory.open(id); }) {
                if constexpr (!requires { factory.open_for_migration_assessment(id); }) {
                    core::require_outside_migration_callback();
                }
                auto storage = factory.open(id);
                const auto latest = admission_view(storage);
                const auto descriptor = UnitMetadata<Storage>::require(latest);
                if (!descriptor.definition.owner() || descriptor.definition.id != id ||
                    descriptor.database_uuid != logical) {
                    throw core::KeyError(core::KeyFault::unknown_instance);
                }
                const auto parent = ensure_unlocked(*descriptor.definition.owner(), active);
                for (const auto &link : descriptor.definition.links) {
                    ensure_unlocked(link.parent, active);
                }
                refresh_unlocked<true>(parent);
                if (std::ranges::find(parent->child_ids, id) == parent->child_ids.end()) {
                    throw core::KeyError(core::KeyFault::unknown_instance);
                }
                auto unit = load_unlocked(std::move(storage), latest, parent);
                parent->children.push_back(unit);
                return unit;
            } else {
                throw core::KeyError(core::KeyFault::unknown_instance);
            }
        }

        struct Evidence {
            UnitDescriptor descriptor;
            typename Storage::View storage;
        };

        using CatalogEvidence = std::map<core::Uuid, Evidence>;

        typename Storage::View evidence_unlocked(core::Uuid id) const {
            if constexpr (requires { factory.open_for_migration_assessment(id); }) {
                return factory.open_for_migration_assessment(id).latest();
            } else {
                const auto it = units.find(id);
                if (it == units.end() || it->second->recovery_attempt ||
                    it->second->recovery_change) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                return it->second->latest->storage;
            }
        }

        CatalogEvidence catalog_unlocked(std::vector<core::Uuid> *missing = nullptr) const {
            CatalogEvidence result;
            std::vector<std::pair<core::Uuid, std::optional<UnitDefinition>>> queue{
                {root ? root->id : logical, std::nullopt}};
            std::set<core::Uuid> seen;
            for (std::size_t i = 0; i < queue.size(); ++i) {
                const auto [id, birth] = queue[i];
                try {
                    if (!seen.insert(id).second) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    auto storage = evidence_unlocked(id);
                    auto descriptor = UnitMetadata<Storage>::require(storage);
                    if (descriptor.database_uuid != logical || descriptor.definition.id != id ||
                        (birth ? descriptor.definition != *birth
                               : !descriptor.definition.links.empty())) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    for (const auto child :
                         UnitMetadata<Storage>::children_metadata(storage).children) {
                        if constexpr (requires { factory.retired(child); }) {
                            // A deleted child has no descendants and no data.
                            if (factory.retired(child)) {
                                continue;
                            }
                        }
                        auto registered = UnitMetadata<Storage>::child_definition(storage, child);
                        if (!registered || registered->owner() != id) {
                            throw core::StateError(core::StateFault::migration_scan_incomplete);
                        }
                        queue.emplace_back(child, std::move(registered));
                    }
                    result.emplace(id, Evidence{std::move(descriptor), std::move(storage)});
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const std::exception &) {
                    if (!missing) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    missing->push_back(id);
                }
            }
            return result;
        }

        View evidence_view(const CatalogEvidence &catalog, core::Uuid id) const {
            std::set<core::Uuid> seen;
            const auto graph = capture::live_graph(
                id,
                [&](core::Uuid current) -> capture::LivePublication {
                    auto item = catalog.find(current);
                    if (item == catalog.end()) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    return {item->second.descriptor.change,
                            item->second.descriptor.definition.links};
                },
                seen);
            std::vector<Layer> layers;
            for (const auto index : capture::precedence(graph)) {
                const auto point = graph.layer(index);
                const auto item = catalog.find(point.handle);
                if (item == catalog.end()) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                auto storage = item->second.storage;
                for (;;) {
                    const auto saved = UnitMetadata<Storage>::require(storage);
                    if (saved.definition != item->second.descriptor.definition ||
                        saved.change < point.change) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    if (saved.change == point.change) {
                        break;
                    }
                    const auto before = storage.previous();
                    if (!before || before->empty()) {
                        throw core::StateError(core::StateFault::migration_scan_incomplete);
                    }
                    storage = *before;
                }
                layers.push_back({point.handle,
                                  point.change,
                                  std::move(storage),
                                  {},
                                  capture::Subview(graph, index)});
            }
            return View(std::move(layers), identity);
        }

        template <bool Admitting = false>
        void refresh_unlocked(const std::shared_ptr<Unit> &unit) {
            std::set<core::Uuid> done;
            const auto visit = [&](const auto &self, const std::shared_ptr<Unit> &current) -> void {
                if (!done.insert(current->id).second) {
                    return;
                }
                for (const auto &link : current->links) {
                    if (link.mode == core::HandleMode::overlay) {
                        self(self, units.at(link.parent));
                    }
                }
                refresh_local_unlocked<Admitting>(current);
            };
            visit(visit, unit);
        }

        template <bool Admitting = false>
        void refresh_local_unlocked(const std::shared_ptr<Unit> &unit) {
            if (unit->writer_open) {
                return;
            }
            const auto latest = [&] {
                if constexpr (Admitting) {
                    return admission_view(unit->storage);
                } else {
                    return unit->storage.latest();
                }
            }();
            if (!unit->latest || latest.generation() != unit->latest->storage.generation()) {
                hydrate_unlocked<Admitting>(unit, latest);
            }
            if (unit->recovery_attempt) {
                const auto link = Layout::publication(unit->latest->storage);
                if (!link || link->attempt != *unit->recovery_attempt) {
                    throw core::StateError(core::StateFault::rebuilding);
                }
                unit->recovery_attempt.reset();
            }
            if (unit->recovery_change) {
                if (unit->latest->change < *unit->recovery_change) {
                    throw core::StateError(core::StateFault::rebuilding);
                }
                unit->recovery_change.reset();
            }
        }
    };

    std::shared_ptr<State> state_;

    explicit BasicDatabase(std::shared_ptr<State> state) : state_(std::move(state)) {}

    static std::vector<core::LayerChange> coordinates(const std::vector<Layer> &layers) {
        std::vector<core::LayerChange> result;
        for (const auto &layer : layers) {
            result.push_back({layer.handle, layer.change});
        }
        return result;
    }

    static UnitDefinition definition(const std::shared_ptr<Unit> &unit) {
        return {unit->id, unit->links, unit->label};
    }

    static std::vector<StructuralConflict> structural_conflicts(const View &view) {
        std::vector<StructuralConflict> result;
        const auto graph = view.version();
        const auto receiver = graph.layers().front().handle;
        const auto live = capture::live_nodes(graph);
        if (live.size() == 1) {
            return result;
        }
        const auto schema = migration::capture_graph(view, view.visible_concepts());
        for (const auto index : live) {
            if (index == graph.graph().nodes.size() - 1) {
                continue;
            }
            const auto subview = graph.subview(index);
            std::vector<Layer> layers;
            for (const auto i : capture::precedence(subview)) {
                const auto target = subview.subview(i);
                const auto found = std::ranges::find_if(view.layers(), [&](const auto &layer) {
                    return layer.capture && *layer.capture == target;
                });
                if (found == view.layers().end()) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                layers.push_back(*found);
            }
            const View ancestor(std::move(layers), view.database_identity());
            const auto other = migration::capture_graph(ancestor, ancestor.visible_concepts());
            for (const auto &item : schema) {
                const auto parent = migration::descriptor(other, item.concept_id);
                for (const auto &property : item.properties) {
                    const auto against = migration::binding(parent, property.name);
                    if (against && !migration::copy_compatible(&property, against)) {
                        result.push_back({receiver, subview.layers().front().handle,
                                          item.concept_id, property.name, property.definition,
                                          against->definition, capture::live_path(graph, index),
                                          migration::describe_fallback_binding(property),
                                          migration::describe_fallback_binding(*against)});
                    }
                }
            }
        }
        return result;
    }

    static Storage make_storage(State &state, const UnitDefinition &unit,
                                std::optional<base::TreeLayout> layout = {}) {
        if (layout) {
            if constexpr (requires { state.factory.make(unit, *layout); }) {
                return state.factory.make(unit, *layout);
            } else if (*layout != base::TreeLayout{}) {
                throw core::ValueError(core::ValueFault::invalid_tree_layout);
            }
        }
        if constexpr (requires { state.factory.make(unit); }) {
            return state.factory.make(unit);
        } else {
            return state.factory.make(unit.id);
        }
    }

    static void reserve_history(const std::shared_ptr<Unit> &unit, std::size_t additional = 1) {
        if (additional > unit->history.max_size() - unit->history.size()) {
            throw std::bad_alloc();
        }
        const auto needed = unit->history.size() + additional;
        if (needed <= unit->history.capacity()) {
            return;
        }
        const auto capacity = unit->history.capacity();
        const auto grown = capacity > unit->history.max_size() / 2
                               ? unit->history.max_size()
                               : std::max<std::size_t>(1, capacity * 2);
        unit->history.reserve(std::max(needed, grown));
    }

    static void record_metadata(State &state, typename Storage::Writer &writer,
                                const std::shared_ptr<Unit> &unit, Publication &publication,
                                bool closed = false,
                                std::optional<UnitDefinition> registered = {},
                                std::span<const InstanceDelta> created = {},
                                std::span<const SlotDelta> writes = {}) {
        const auto child_count = unit->child_ids.size() + (registered ? 1U : 0U);
        if (!publication.capture) {
            publication.capture = core::Version::compose({unit->id, publication.change});
        }
        UnitDescriptor descriptor{
            state.logical,
            definition(unit),
            publication.change,
            *publication.capture,
            closed,
            ChildOrdinalCodec::from_external(static_cast<std::uint64_t>(child_count) + 1)};
        if (!unit->latest || publication.change > unit->latest->change) {
            auto observed = publication.observations;
            if (unit->latest) {
                capture::observe(observed, {unit->id, unit->latest->change});
            }
            for (const auto &layer : publication.base) {
                capture::observe(observed, {layer.handle, layer.change});
                capture::observe(observed, UnitMetadata<Storage>::frontier(layer.storage));
            }
            UnitMetadata<Storage>::write_frontier(writer, observed);
        }
        if (!created.empty() || !writes.empty()) {
            UnitMetadata<Storage>::write_resolved(writer, descriptor, created, writes);
            publication.retain_selectors(created, writes);
        } else if (registered) {
            UnitMetadata<Storage>::write_adopting_child(
                writer, descriptor, *registered, {publication.creations, publication.touched});
        } else {
            UnitMetadata<Storage>::write_preserving_children(
                writer, descriptor, {publication.creations, publication.touched});
        }
    }

    class NullGuard final : public core::ViewGuard {
      public:
        void check() const override {}
    };

    template <class Uuids, class Journal>
    struct Session : std::enable_shared_from_this<Session<Uuids, Journal>> {
        using Attempt = decltype(std::declval<Journal &>().begin(core::Uuid{}, core::Uuid{}));
        using Txn = Transaction<Storage, Attempt>;

        struct AcceptedPrefix {
            View causal_source;
            core::MigrationRecordPatch patch;
            migration::StepSlots slots;
            std::set<core::Uuid> dependencies;
            std::vector<core::Uuid> path;
        };

        struct MaterializedRecord {
            View source;
            core::MigrationRecordPatch patch;
            migration::StepSlots slots;
            std::set<core::Uuid> dependencies;
            core::Uuid receipt;
            std::map<core::Uuid, AcceptedPrefix> prefixes;
            std::map<migration::SlotAddress, std::optional<core::KeyedPlacement>> positions = {};
        };

        struct PublicationSeal {
            std::shared_ptr<const migration::Assessment<View>> assessed;
            std::shared_ptr<const void> authorities;
            std::shared_ptr<const PendingDelta> old_inputs;
            std::size_t operation_boundary;
        };

        struct Open {
            std::unique_ptr<typename Storage::Writer> writer;
            std::unique_ptr<Txn> logical;
            base::Bytes prior;
            core::TransactionOrigin origin;
            std::map<core::Uuid, MaterializedRecord> materialized;
            std::optional<PublicationSeal> publication;

            Open(std::unique_ptr<typename Storage::Writer> storage,
                 std::unique_ptr<Txn> transaction, base::Bytes mark,
                 core::TransactionOrigin source)
                : writer(std::move(storage)), logical(std::move(transaction)),
                  prior(std::move(mark)), origin(source) {}

            ~Open() {
                if (writer) {
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                }
            }
        };

        struct RollbackAttempt {
            core::Uuid attempt;
            core::TransactionOrigin origin;
            core::RevisionNumber revision;
        };

        struct Endpoint {
            std::unique_ptr<Open> transaction;
            std::optional<View> retained, failure_backup, base_failure_backup;
            std::exception_ptr rollback_error{};
            std::optional<RollbackAttempt> rollback_attempt;
            std::shared_ptr<core::MigrationRunner> migration_runner;
            std::shared_ptr<const migration::EndpointIdentity> migration_identity =
                std::make_shared<const migration::EndpointIdentity>();
        };

        struct Repair {
            std::optional<core::Uuid> attempt{};
            std::shared_ptr<Unit> unit{};
        };

        struct PrivateWriter {
            std::unique_ptr<typename Storage::Writer> writer{};

            ~PrivateWriter() {
                if (writer) {
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                }
            }
        };

        // Reserve outcome evidence before drawing the attempt. Every fallible
        // lifecycle step after that identity exists runs through this guard.
        struct LifecycleAttempt {
            using Outcomes = decltype(State::outcomes);
            Session &session;
            typename Outcomes::node_type reserved;
            core::Uuid owner;
            core::Uuid attempt;
            std::shared_ptr<Unit> affected;
            std::optional<core::ChangeNumber> change;
            bool metadata_held;
            JournalResult result{Durability::refused, JournalFailure::ordinary};

            static typename Outcomes::node_type reservation() {
                Outcomes temporary;
                temporary.emplace(std::pair{core::Uuid{}, core::Uuid{}},
                                  core::TransactionOutcome::unknown());
                return temporary.extract(temporary.begin());
            }

            LifecycleAttempt(Session &value, core::Uuid unit, std::shared_ptr<Unit> target,
                             std::optional<core::ChangeNumber> number, bool held)
                : session(value), reserved(reservation()), owner(unit),
                  attempt(session.reserve_repair_and_next(unit)), affected(std::move(target)),
                  change(number), metadata_held(held) {
                reserved.key() = {owner, attempt};
                std::unique_lock lock(session.database->metadata, std::defer_lock);
                if (!metadata_held) {
                    lock.lock();
                }
                session.database->outcomes.insert(std::move(reserved));
            }

            void failure() {
                std::unique_lock lock(session.database->metadata, std::defer_lock);
                if (!metadata_held) {
                    lock.lock();
                }
                session.database->outcomes.at({owner, attempt}) =
                    result.durability == Durability::confirmed
                        ? core::TransactionOutcome::committed(change)
                    : result.durability == Durability::unknown
                        ? core::TransactionOutcome::unknown()
                        : core::TransactionOutcome::not_committed();
                if (affected && result.durability != Durability::refused) {
                    affected->recovery_attempt = attempt;
                    affected->recovery_change = change;
                }
            }

            template <class Function> decltype(auto) run(Function &&function) {
                try {
                    return std::forward<Function>(function)();
                } catch (JournalError &error) {
                    error.set_context(owner, attempt);
                    result = error.result();
                    failure();
                    if (known_staging_io(error)) {
                        session.schedule_repair(owner, attempt, affected);
                    }
                    throw;
                } catch (const JournalCommitOutcomeUnknown &error) {
                    result = error.result();
                    failure();
                    throw;
                } catch (...) {
                    failure();
                    throw;
                }
            }
        };

        std::shared_ptr<State> database;
        Uuids uuids;
        Journal journal;
        std::shared_ptr<const core::ViewGuard> process;
        std::map<core::Uuid, std::shared_ptr<Endpoint>> endpoints;
        std::map<core::Uuid, Repair> repairs;
        std::atomic<bool> closed = false;
        std::atomic<bool> stale = false;

        Session(std::shared_ptr<State> owner, Uuids source, Journal recording,
                std::shared_ptr<const core::ViewGuard> guard)
            : database(std::move(owner)), uuids(std::move(source)), journal(std::move(recording)),
              process(std::move(guard)) {}

        void check(bool writing = false) const {
            if (writing) {
                core::require_outside_migration_callback();
            }
            process->check();
            if (closed) {
                throw core::StateError(core::StateFault::closed_handle);
            }
            if (writing && stale) {
                throw core::StateError(core::StateFault::stale_after_io_failure);
            }
            if (writing) {
                if (database->rebuilding) {
                    throw core::StateError(core::StateFault::rebuilding);
                }
                if constexpr (requires { database->factory.check_write(); }) {
                    database->factory.check_write();
                }
                if constexpr (requires { database->factory.read_only(); }) {
                    if (database->factory.read_only()) {
                        throw core::StateError(core::StateFault::read_only);
                    }
                }
            }
        }

        core::Uuid next() {
            std::lock_guard lock(database->sources);
            for (;;) {
                const auto id = uuids.next();
                if (database->drawn.insert(id).second) {
                    return id;
                }
            }
        }

        core::Uuid reserve_repair_and_next(core::Uuid unit) {
            repairs.try_emplace(unit);
            return next();
        }

        static bool known_staging_io(const JournalError &error) {
            return error.phase() == JournalPhase::staging &&
                   error.result().failure == JournalFailure::io &&
                   error.result().durability == Durability::refused;
        }

        void schedule_repair(core::Uuid owner, core::Uuid attempt,
                             std::shared_ptr<Unit> unit) noexcept {
            auto &repair = repairs.at(owner);
            repair.attempt = attempt;
            repair.unit = std::move(unit);
        }

        // The caller holds the supplied storage writer/proof. The stopped
        // journal binding owns repair of its opaque prior mark, before any new
        // attempt identity is drawn. A failed repair remains retryable.
        void recover_if_needed(core::Uuid unit) {
            const auto found = repairs.find(unit);
            if (found == repairs.end() || !found->second.attempt) {
                return;
            }
            if constexpr (requires {
                              journal.recover_after_staging_failure(unit, *found->second.attempt);
                          }) {
                try {
                    journal.recover_after_staging_failure(unit, *found->second.attempt);
                } catch (JournalError &error) {
                    error.set_context(unit, *found->second.attempt);
                    throw;
                }
            }
            found->second.attempt.reset();
            found->second.unit.reset();
        }

        std::shared_ptr<Endpoint>
        endpoint(const std::shared_ptr<Unit> &unit,
                 const std::shared_ptr<core::MigrationRunner> &inherited_runner) {
            std::lock_guard lock(database->metadata);
            if (closed) {
                throw core::StateError(core::StateFault::closed_handle);
            }
            if (stale) {
                throw core::StateError(core::StateFault::stale_after_io_failure);
            }
            const auto found = endpoints.find(unit->id);
            if (found != endpoints.end()) {
                return found->second;
            }
            auto result = std::make_shared<Endpoint>();
            result->migration_runner = inherited_runner;
            if constexpr (requires { database->factory.drain(unit->id); }) {
                unit->drop_failure_views.emplace_back([weak = std::weak_ptr<Endpoint>(result)] {
                    if (const auto endpoint = weak.lock()) {
                        endpoint->failure_backup.reset();
                        endpoint->base_failure_backup.reset();
                    }
                });
            }
            endpoints.emplace(unit->id, result);
            return result;
        }

        View read_unlocked(const std::shared_ptr<Unit> &unit, const Endpoint &endpoint,
                           typename State::Refresh refresh = State::Refresh::current) const {
            if (endpoint.retained) {
                return *endpoint.retained;
            }
            if (endpoint.transaction) {
                return endpoint.transaction->logical->view();
            }
            if (refresh == State::Refresh::current && database->rebuilding) {
                throw core::StateError(core::StateFault::rebuilding);
            }
            return View(database->capture_unlocked(unit, refresh), database->identity);
        }

        View read(const std::shared_ptr<Unit> &unit, const Endpoint &endpoint) const {
            std::lock_guard lock(database->metadata);
            return read_unlocked(unit, endpoint);
        }

        std::shared_ptr<Unit> registered_unit(core::Uuid id) const {
            std::lock_guard lock(database->metadata);
            return database->units.at(id);
        }

        void release(const std::shared_ptr<Unit> &unit, const std::shared_ptr<Endpoint> &endpoint,
                     bool abandoned = false) noexcept {
            if (abandoned && endpoint->transaction) {
                std::lock_guard lock(database->metadata);
                const auto found = database->outcomes.find(
                    {unit->id, endpoint->transaction->logical->attempt_id()});
                if (found != database->outcomes.end()) {
                    found->second = core::TransactionOutcome::not_committed();
                }
            }
            endpoint->transaction.reset();
            std::lock_guard lock(database->metadata);
            unit->writer_open = false;
        }

        void prepare_failure_views() {
            std::lock_guard lock(database->metadata);
            for (const auto &[id, endpoint] : endpoints) {
                if (database->draining.contains(id)) {
                    endpoint->failure_backup.reset();
                    endpoint->base_failure_backup.reset();
                    continue;
                }
                endpoint->failure_backup = read_unlocked(database->units.at(id), *endpoint);
                endpoint->base_failure_backup = endpoint->transaction
                                                    ? endpoint->transaction->logical->base_view()
                                                    : endpoint->failure_backup->committed();
            }
        }

        void fail_session(std::optional<core::Uuid> failed_attempt = {},
                          bool rollback_visible = false,
                          typename State::Refresh refresh = State::Refresh::current) {
            {
                std::lock_guard lock(database->metadata);
                if (stale) {
                    return;
                }
                // Prepare complete logical retained views before candidate storage
                // is abandoned; their pending tries do not point at new allocations.
                for (const auto &[id, endpoint] : endpoints) {
                    if (database->draining.contains(id)) {
                        continue;
                    }
                    if (refresh == State::Refresh::last_admitted || !endpoint->failure_backup ||
                        !endpoint->base_failure_backup) {
                        endpoint->failure_backup =
                            read_unlocked(database->units.at(id), *endpoint, refresh);
                        endpoint->base_failure_backup =
                            endpoint->transaction ? endpoint->transaction->logical->base_view()
                                                  : endpoint->failure_backup->committed();
                    }
                }
                for (const auto &[id, endpoint] : endpoints) {
                    (void)id;
                    endpoint->retained = rollback_visible ? std::move(endpoint->base_failure_backup)
                                                          : std::move(endpoint->failure_backup);
                    endpoint->failure_backup.reset();
                    endpoint->base_failure_backup.reset();
                }
                stale = true;
            }
            if constexpr (requires { database->factory.mark_stale(); }) {
                try {
                    database->factory.mark_stale();
                } catch (...) {
                }
            }
            for (const auto &[id, endpoint] : endpoints) {
                if (endpoint->transaction) {
                    const auto attempt = endpoint->transaction->logical->attempt_id();
                    if (!failed_attempt || attempt != *failed_attempt) {
                        outcome(id, attempt, core::TransactionOutcome::not_committed());
                    }
                    release(registered_unit(id), endpoint);
                } else if (endpoint->rollback_error) {
                    release(registered_unit(id), endpoint);
                    endpoint->rollback_error = {};
                    endpoint->rollback_attempt.reset();
                }
            }
            if constexpr (requires { database->factory.retire_writing(); }) {
                static_assert(noexcept(database->factory.retire_writing()),
                              "retire_writing is a no-throw capability withdrawal");
                database->factory.retire_writing();
            }
        }

        template <class Call> decltype(auto) with_storage_admission(Call &&call) {
            try {
                return std::forward<Call>(call)();
            } catch (const StorageAdmissionLost &loss) {
                // Capture only trusted publications or in-memory pending views.
                // Refreshing here could read a replacement or fail again.
                fail_session({}, false, State::Refresh::last_admitted);
                if (loss.cause) {
                    std::rethrow_exception(loss.cause);
                }
                throw;
            }
        }

        void journal_failure(const JournalError &error,
                             std::optional<core::Uuid> failed_attempt = {}) {
            if (known_staging_io(error)) {
                return;
            }
            if (error.result().failure == JournalFailure::io ||
                error.result().durability != Durability::refused) {
                fail_session(failed_attempt);
            }
        }

        void rollback_only(const std::shared_ptr<Unit> &unit,
                           const std::shared_ptr<Endpoint> &endpoint, core::Uuid attempt) {
            schedule_repair(unit->id, attempt, unit);
            endpoint->retained = std::move(endpoint->base_failure_backup);
            endpoint->failure_backup.reset();
            endpoint->base_failure_backup.reset();
            const auto &open = *endpoint->transaction;
            endpoint->rollback_attempt =
                RollbackAttempt{attempt, open.origin, open.logical->logical_revision()};
            endpoint->rollback_error = std::current_exception();
            release(unit, endpoint);
            std::lock_guard lock(database->metadata);
            unit->writer_open = true;
        }

        void handle_staging_error(const std::shared_ptr<Unit> &unit,
                                  const std::shared_ptr<Endpoint> &endpoint, core::Uuid attempt,
                                  JournalError &error) {
            error.set_context(unit->id, attempt);
            if (error.result().failure != JournalFailure::io &&
                error.result().durability != Durability::unknown) {
                return;
            }
            outcome(unit->id, attempt,
                    error.result().durability == Durability::unknown
                        ? core::TransactionOutcome::unknown()
                        : core::TransactionOutcome::not_committed());
            if (known_staging_io(error)) {
                rollback_only(unit, endpoint, attempt);
            } else {
                journal_failure(error, attempt);
            }
        }

        void acknowledge(const std::shared_ptr<Unit> &unit,
                         const std::shared_ptr<Endpoint> &endpoint) {
            if (stale || !endpoint->rollback_error) {
                return;
            }
            auto error = std::exchange(endpoint->rollback_error, {});
            endpoint->rollback_attempt.reset();
            endpoint->retained.reset();
            {
                std::lock_guard lock(database->metadata);
                unit->writer_open = false;
            }
            std::rethrow_exception(error);
        }

        void close_session() noexcept {
            if (closed.exchange(true)) {
                return;
            }
            try {
                process->check();
            } catch (...) {
                // An inherited fork session may not release the parent's write
                // capabilities or invoke its journal cleanup. The child exits
                // with these unreachable inherited resources instead.
                for (auto &[id, endpoint] : endpoints) {
                    (void)id;
                    (void)endpoint->transaction.release();
                }
                return;
            }
            {
                // Finish any registration already in progress. Later calls
                // observe the closed session while holding the same lock.
                std::lock_guard lock(database->metadata);
            }
            for (auto &[id, endpoint] : endpoints) {
                if (endpoint->transaction || endpoint->rollback_error) {
                    release(registered_unit(id), endpoint, true);
                    endpoint->rollback_error = {};
                    endpoint->rollback_attempt.reset();
                    endpoint->retained.reset();
                }
            }
        }

        void outcome(core::Uuid unit, core::Uuid attempt, core::TransactionOutcome result) {
            std::lock_guard lock(database->metadata);
            database->outcomes.insert_or_assign({unit, attempt}, result);
        }

        std::unique_ptr<typename Storage::Writer> begin_writer(const std::shared_ptr<Unit> &unit) {
            core::require_outside_migration_callback();
            try {
                if constexpr (requires {
                                  database->factory.begin(unit->storage, definition(unit));
                              }) {
                    return database->factory.begin(unit->storage, definition(unit));
                } else {
                    return unit->storage.begin();
                }
            } catch (const generations::HeapLockRefused &) {
                throw core::WriterBusy(unit->id);
            } catch (const generations::InvalidUse &error) {
                if (error.fault() == generations::UsageFault::commit_already_open ||
                    error.fault() == generations::UsageFault::commit_still_open) {
                    throw core::WriterBusy(unit->id);
                }
                throw;
            }
        }

        template <class Provider> struct HoldsOf {
            using type = std::vector<std::unique_ptr<PrivateWriter>>;
        };

        template <class Provider>
            requires requires(Provider &provider, std::span<const core::Uuid> units) {
                provider.reserve_migration_units(units);
            }
        struct HoldsOf<Provider> {
            using type = decltype(std::declval<Provider &>().reserve_migration_units(
                std::declval<std::span<const core::Uuid>>()));
        };

        using PublicationHolds = typename HoldsOf<Factory>::type;

        std::shared_ptr<PublicationHolds>
        reserve_publication_units(std::span<const core::Uuid> units) {
            if (units.empty()) {
                return {};
            }
            if constexpr (requires { database->factory.reserve_migration_units(units); }) {
                return std::make_shared<PublicationHolds>(
                    database->factory.reserve_migration_units(units));
            } else {
                auto holds = std::make_shared<PublicationHolds>();
                holds->reserve(units.size());
                for (const auto id : units) {
                    auto hold = std::make_unique<PrivateWriter>();
                    hold->writer = begin_writer(registered_unit(id));
                    holds->push_back(std::move(hold));
                }
                return holds;
            }
        }

        void prepare_publication(const std::shared_ptr<Unit> &unit,
                                 const std::shared_ptr<Publication> &publication) {
            std::lock_guard lock(database->metadata);
            reserve_history(unit);
            if (publication->attempt) {
                database->outcomes.try_emplace(std::pair{unit->id, *publication->attempt},
                                               core::TransactionOutcome::unknown());
            }
        }

        enum class PublicationKind { numbered, close };

        void install(const std::shared_ptr<Unit> &unit,
                     const std::shared_ptr<Publication> &publication,
                     PublicationKind kind) noexcept {
            std::lock_guard lock(database->metadata);
            unit->latest = publication;
            const bool numbered = kind == PublicationKind::numbered;
            if (numbered) {
                if (!unit->history.empty() && unit->history.back()->change == publication->change) {
                    unit->history.back() = publication;
                } else {
                    unit->history.push_back(publication);
                }
            } else {
                unit->closed = true;
            }
            if (publication->attempt) {
                database->outcomes.at({unit->id, *publication->attempt}) =
                    core::TransactionOutcome::committed(
                        numbered ? std::optional(publication->change) : std::nullopt);
            }
        }

        static void require_durable(JournalResult result, core::Uuid unit, core::Uuid attempt) {
            if (result.durability == Durability::unknown) {
                throw JournalCommitOutcomeUnknown(unit, attempt, std::move(result));
            }
            if (result.durability == Durability::refused) {
                throw JournalError(JournalPhase::commit, std::move(result));
            }
            if (result.failure != JournalFailure::none || result.cause || result.cleanup) {
                throw JournalError(JournalPhase::commit, std::move(result));
            }
        }

        static void observe(Attempt &recording, const core::CommitBody &body, core::Uuid unit,
                            core::Uuid attempt, JournalResult &result) {
            try {
                result = recording.make_durable(body);
            } catch (JournalError &error) {
                error.set_context(unit, attempt);
                result = error.result();
                throw;
            }
            require_durable(result, unit, attempt);
        }

        void publication_failed(const std::shared_ptr<Unit> &unit, core::Uuid attempt,
                                std::optional<core::ChangeNumber> change,
                                const JournalResult &result, bool metadata_held = false) {
            std::unique_lock lock(database->metadata, std::defer_lock);
            if (!metadata_held) {
                lock.lock();
            }
            database->outcomes.insert_or_assign({unit->id, attempt},
                                                result.durability == Durability::confirmed
                                                    ? core::TransactionOutcome::committed(change)
                                                : result.durability == Durability::unknown
                                                    ? core::TransactionOutcome::unknown()
                                                    : core::TransactionOutcome::not_committed());
            if (result.durability != Durability::refused) {
                unit->recovery_attempt = attempt;
                unit->recovery_change = change;
            }
        }

        void start(const std::shared_ptr<Unit> &unit, const std::shared_ptr<Endpoint> &endpoint,
                   core::TransactionOrigin origin = core::TransactionOrigin::explicit_user,
                   const core::Version *expected = nullptr) {
            check(true);
            if (endpoint->transaction &&
                endpoint->transaction->origin == core::TransactionOrigin::migration_read &&
                origin == core::TransactionOrigin::explicit_user) {
                endpoint->transaction->origin = origin;
                return;
            }
            if (endpoint->transaction || endpoint->rollback_error) {
                throw core::StateError(core::StateFault::transaction_open);
            }
            {
                std::lock_guard lock(database->metadata);
                database->refresh_unlocked(unit);
                if (unit->closed) {
                    throw core::StateError(core::StateFault::closed_handle);
                }
                if (unit->writer_open) {
                    throw core::WriterBusy(unit->id);
                }
            }
            auto writer = begin_writer(unit);
            std::optional<core::Uuid> attempted;
            try {
                recover_if_needed(unit->id);
                prepare_failure_views();
                const auto base = database->capture(unit);
                if (expected && base.version() != *expected) {
                    throw core::StateError(core::StateFault::migration_capture_changed);
                }
                const auto attempt = reserve_repair_and_next(unit->id);
                attempted = attempt;
                outcome(unit->id, attempt, core::TransactionOutcome::unknown());
                auto recording = journal.begin(unit->id, attempt);
                const auto prior = recording.publication_bytes();
                auto logical = std::make_unique<Txn>(base, attempt, std::move(recording));
                auto open =
                    std::make_unique<Open>(std::move(writer), std::move(logical), prior, origin);
                {
                    std::lock_guard lock(database->metadata);
                    unit->writer_open = true;
                }
                endpoint->transaction = std::move(open);
            } catch (JournalError &error) {
                if (attempted) {
                    error.set_context(unit->id, *attempted);
                }
                if (writer) {
                    writer->abort();
                }
                if (attempted) {
                    outcome(unit->id, *attempted,
                            error.result().durability == Durability::unknown
                                ? core::TransactionOutcome::unknown()
                                : core::TransactionOutcome::not_committed());
                }
                if (attempted && known_staging_io(error)) {
                    schedule_repair(unit->id, *attempted, unit);
                } else {
                    journal_failure(error, attempted);
                }
                throw;
            } catch (...) {
                if (attempted) {
                    outcome(unit->id, *attempted, core::TransactionOutcome::not_committed());
                }
                if (writer) {
                    writer->abort();
                }
                throw;
            }
        }

        struct PlannedActivations {
            std::vector<core::MapActivation> headers;
            bool preserves_positions{};
        };

        static std::optional<core::MapActivation> preserve_map_positions(
            const View &prior, const View &after, core::Uuid owner, core::ChangeNumber change,
            core::Uuid instance, const std::string &property, core::MapBinding binding,
            std::span<const core::MapActivation> planned) {
            std::vector<core::MapActivationEntry> entries;
            bool preserve = false;
            for (const auto &key : after.keys(instance, property)) {
                const core::PropertyRef slot{instance, property, key};
                const auto present = after.resolve_slot(instance, property, key);
                if (!present.placement) {
                    throw base::Damaged(base::Damage::inconsistent, "missing keyed placement");
                }
                const auto &raw = *present.placement;
                const auto previous = prior.resolve_slot(instance, property, key).placement;
                const auto prospective = after.resolved_map_placement(slot, planned);
                if (previous && previous->incarnation == raw.incarnation) {
                    const auto position = prior.map_placement(slot);
                    preserve = preserve || prospective != position;
                    entries.push_back({key, raw.incarnation, position});
                } else if (prospective) {
                    entries.push_back({key, raw.incarnation, *prospective});
                } else if (present.layer == owner && raw.incarnation.origin == owner && !raw.authored) {
                    // A fresh incarnation written as a non-map slot has its
                    // ordinary raw position in the unchanged receiving map.
                    preserve = true;
                    entries.push_back({key, raw.incarnation, {raw.incarnation, {}}});
                } else {
                    throw base::Damaged(base::Damage::inconsistent, "missing new map placement");
                }
            }
            if (!preserve) {
                return std::nullopt;
            }
            std::ranges::sort(entries, {}, [](const auto &entry) { return entry.placement.token; });
            return core::MapActivation{{owner, change}, prior.layers().front().handle, prior.version(),
                                       instance, std::move(binding), property, std::move(entries)};
        }

        static PlannedActivations
        plan_activations(const View &before, const std::vector<migration::PinnedView<View>> &frontier,
                         core::ChangeNumber change, std::span<const InstanceDelta> instances,
                         std::span<const SlotDelta> slots, std::span<const StoreDelta> stores) {
            PlannedActivations result;
            if (frontier.empty()) {
                return result;
            }
            const auto owner = before.layers().front().handle;
            const auto pending = before.prospective_publication(change, instances, slots, stores);
            std::map<typename View::Collection, std::uint64_t> ranks;
            std::set<typename View::Collection> changed;
            for (const auto &write : slots) {
                if (write.value && write.placement) {
                    auto &rank = ranks[{write.slot.instance, write.slot.property}];
                    rank = std::max(rank, write.placement->incarnation.rank);
                    if (write.placement->authored) {
                        rank = std::max(rank, write.placement->authored->token.rank);
                    }
                }
            }
            std::vector<const migration::PinnedView<View> *> scopes;
            for (const auto &pin : frontier) {
                if (pin.affected) {
                    scopes.push_back(&pin);
                }
            }
            std::ranges::stable_sort(scopes, [&](const auto *left, const auto *right) {
                return left->topology.handle == owner && right->topology.handle != owner;
            });
            for (const auto *scope : scopes) {
                const auto &pin = *scope;
                const auto after = pin.view.with_publisher_delta(before, change, pending.pending());
                for (const auto &[instance, property] : after.keyed_collections()) {
                    auto binding = after.activation_binding(pin.view, instance, property);
                    if (!binding) {
                        if (!after.map_binding(instance, property) &&
                            pin.view.map_binding(instance, property)) {
                            changed.emplace(instance, property);
                        }
                        continue;
                    }
                    changed.emplace(instance, property);
                    if (!after.needs_map_activation_rows(pin.view, instance, property)) {
                        continue;
                    }
                    auto &rank = ranks[{instance, property}];
                    auto entries = after.initialize_map(pin.view, instance, property, owner, rank);
                    result.headers.push_back({{owner, change}, pin.topology.handle, pin.view.version(),
                                              instance, std::move(*binding), property, std::move(entries)});
                }
            }
            // Lower scopes provide effective positions to their descendants.
            // Plan their preservation before comparing a higher scope.
            std::ranges::stable_sort(scopes, {}, [](const auto *pin) { return pin->view.layers().size(); });
            for (const auto *scope : scopes) {
                if (scope->topology.handle == owner) {
                    continue;
                }
                const auto &prior = scope->view;
                const auto after = prior.with_publisher_delta(before, change, pending.pending());
                for (const auto &[instance, property] : changed) {
                    if (!after.instance_origin(instance)) {
                        continue;
                    }
                    auto binding = after.map_binding(instance, property);
                    if (binding && !after.activation_binding(prior, instance, property)) {
                        if (auto carry = preserve_map_positions(prior, after, owner, change, instance,
                                                                 property, std::move(*binding), result.headers)) {
                            result.headers.push_back(std::move(*carry));
                            result.preserves_positions = true;
                        }
                    }
                }
            }
            std::ranges::sort(result.headers, [](const auto &a, const auto &b) {
                return std::tie(a.scope, a.instance, a.binding.definition, a.property) <
                       std::tie(b.scope, b.instance, b.binding.definition, b.property);
            });
            return result;
        }

        static void require_replayable_carry(const core::CommitBody &body) {
            // Native recovery decodes the complete commit with Core's
            // default limits. The trusted encoder sizes its own budget.
            try {
                (void)core::CommitBody::decode(body.encoded());
            } catch (const base::Damaged &error) {
                if (error.reason() == base::Damage::invalid_value) {
                    throw core::ValueError(core::ValueFault::value_too_large);
                }
                throw;
            }
        }

        template <class DirectGuard>
        core::ChangeNumber commit(const std::shared_ptr<Unit> &unit,
                                  const std::shared_ptr<Endpoint> &endpoint,
                                  DirectGuard &&guard_direct_schema) {
            check(true);
            if (!endpoint->transaction) {
                throw core::StateError(core::StateFault::no_transaction);
            }
            auto &open = *endpoint->transaction;
            auto &logical = *open.logical;
            const auto before = logical.base_view().layers().front().change;
            std::optional<core::ChangeNumber> change;
            JournalResult durable{Durability::refused, JournalFailure::ordinary};
            std::shared_ptr<const void> direct_authorities;
            std::vector<migration::PinnedView<View>> direct_frontier;
            try {
                if (open.publication) {
                    try {
                        const auto &seal = *open.publication;
                        const auto old_effects = logical.old_epoch_effects(seal.operation_boundary,
                                                                          seal.old_inputs);
                        const auto old = logical.base_view().with_publisher_delta(
                            logical.base_view(), before.next(), old_effects);
                        migration::require_publication_source(*seal.assessed->prepared, *seal.assessed, old);
                        migration::require_publication_target(*open.publication->assessed->prepared,
                                                              logical.view());
                    } catch (const core::StateError &error) {
                        if (error.reason() == core::StateFault::migration_token_stale) {
                            throw core::StateError(core::StateFault::schema_changed);
                        }
                        throw;
                    }
                } else {
                    direct_authorities = guard_direct_schema(logical, direct_frontier);
                }
                const bool allow_fresh_scalar_writes = !open.publication && open.materialized.empty();
                auto prepared = logical.prepare(before, allow_fresh_scalar_writes);
                if (!prepared.change) {
                    logical.rollback();
                    release(unit, endpoint, true);
                    return before;
                }
                const auto &frontier = open.publication ? open.publication->assessed->prepared->views
                                                       : direct_frontier;
                auto activations = plan_activations(logical.base_view(), frontier, *prepared.change,
                                                    prepared.creations, prepared.writes,
                                                    prepared.store_writes);
                if (!open.materialized.empty()) {
                    const auto final = logical.base_view().prospective_publication(
                        *prepared.change, prepared.creations, prepared.writes, prepared.store_writes)
                        .with_activations(activations.headers);
                    if (finalize_receipts(open, final)) {
                        prepared = logical.prepare(before);
                    }
                }
                prepared.activations = std::move(activations.headers);
                if (!prepared.activations.empty()) {
                    prepared.body = core::Commits::with_activations(*prepared.body, prepared.activations);
                }
                if (activations.preserves_positions) {
                    require_replayable_carry(*prepared.body);
                }
                auto publication = std::make_shared<Publication>(
                    Publication{logical.base_view().layers().front().storage,
                                *prepared.change,
                                {},
                                {},
                                {},
                                logical.attempt_id()});
                publication->capture =
                    capture::at_change(logical.base_view().version(), *prepared.change);
                publication->prior = open.prior;
                publication->base.assign(logical.base_view().layers().begin() + 1,
                                         logical.base_view().layers().end());
                prepare_publication(unit, publication);
                prepare_failure_views();
                change = prepared.change;
                Txn::apply(*open.writer, prepared, &logical.base_view());
                Layout::publication(*open.writer, logical.attempt_id(), publication->prior);
                record_metadata(*database, *open.writer, unit, *publication, false, {},
                                prepared.creations, prepared.writes);
                auto published = open.writer->commit([&] {
                    try {
                        durable = logical.make_durable(prepared);
                    } catch (JournalError &error) {
                        error.set_context(unit->id, logical.attempt_id());
                        durable = error.result();
                        throw;
                    }
                    require_durable(durable, unit->id, logical.attempt_id());
                });
                publication->storage = std::move(published);
                install(unit, publication, PublicationKind::numbered);
                release(unit, endpoint);
                return *prepared.change;
            } catch (...) {
                const auto error = std::current_exception();
                bool rollback_visible = false;
                try {
                    std::rethrow_exception(error);
                } catch (JournalError &failed) {
                    if (!change && failed.phase() == JournalPhase::staging &&
                        (failed.result().failure == JournalFailure::io ||
                         failed.result().durability == Durability::unknown)) {
                        // Receipt finalization can append records before the write has a change.
                        handle_staging_error(unit, endpoint, logical.attempt_id(), failed);
                        throw;
                    }
                    failed.set_context(unit->id, logical.attempt_id());
                    rollback_visible = known_staging_io(failed);
                } catch (...) {
                }
                if (!change) {
                    // Preparation failed before the writer applied any changes.
                    // start() already reserved the outcome entry.
                    logical.rollback();
                    release(unit, endpoint, true);
                    std::rethrow_exception(error);
                }
                outcome(unit->id, logical.attempt_id(),
                        durable.durability == Durability::unknown
                            ? core::TransactionOutcome::unknown()
                        : durable.durability == Durability::confirmed
                            ? core::TransactionOutcome::committed(*change)
                            : core::TransactionOutcome::not_committed());
                if (durable.durability != Durability::refused) {
                    std::lock_guard lock(database->metadata);
                    unit->recovery_change = change;
                    unit->recovery_attempt = logical.attempt_id();
                }
                if (rollback_visible) {
                    rollback_only(unit, endpoint, logical.attempt_id());
                } else if (durable.failure == JournalFailure::io ||
                           durable.durability == Durability::unknown ||
                           durable.durability == Durability::confirmed) {
                    fail_session(logical.attempt_id());
                } else {
                    release(unit, endpoint);
                }
                std::rethrow_exception(error);
            }
        }

        struct Guard final : core::ViewGuard {
            std::shared_ptr<Session> session;

            explicit Guard(std::shared_ptr<Session> value) : session(std::move(value)) {}

            void check() const override {
                session->check();
            }
        };

        std::shared_ptr<const core::ViewGuard> guard() {
            return std::make_shared<const Guard>(this->shared_from_this());
        }

        void check_new_handle() const {
            check();
            if (stale) {
                throw core::StateError(core::StateFault::stale_after_io_failure);
            }
            if constexpr (requires { database->factory.check_new_handle(); }) {
                database->factory.check_new_handle();
            }
        }

        void ready(const std::shared_ptr<Unit> &unit) {
            if constexpr (requires {
                              database->factory.ready(definition(unit), unit->latest->storage);
                          }) {
                try {
                    database->factory.ready(definition(unit), unit->latest->storage);
                } catch (...) {
                    const auto cause = std::current_exception();
                    fail_session();
                    throw JournalError(
                        JournalPhase::commit,
                        {Durability::confirmed, JournalFailure::ordinary, cause, {}});
                }
            }
        }

        bool finalize_receipts(Open &open, const View &final) {
            const auto current = open.logical->view();
            std::vector<SlotDelta> revised;
            for (const auto &[record, application] : open.materialized) {
                const auto digest = migration::ordered_patch_digest(final, application.patch);
                const auto value = core::Value::string(migration::encoding::hex(digest));
                if (current.try_get(application.receipt, "writes_digest") != value) {
                    revised.push_back({{application.receipt, "writes_digest", core::Key::none()},
                                       value});
                }
            }
            if (!revised.empty()) {
                prepare_failure_views();
                open.logical->attach_migration_batch({}, revised, {},
                                                     Txn::MigrationBatchKind::materialization);
            }
            return !revised.empty();
        }

        class Handle final : public core::HandleProvider<>,
                             public std::enable_shared_from_this<Handle> {
            friend struct Session;
            friend struct detail::MigrationFixtureAccess;

            struct MigrationRead {
                std::recursive_mutex mutex;
                View capture;
                View projected;
                std::shared_ptr<Endpoint> owner;
                std::shared_ptr<core::MigrationRunner> runner;
                std::optional<core::Uuid> attempt;
                std::set<core::Uuid> complete;
                std::map<core::Uuid, migration::DetachedPath<View>> planned;
                std::unique_ptr<migration::ConversionCapture<View>> converter;

                MigrationRead(View view, std::shared_ptr<Endpoint> endpoint,
                              std::shared_ptr<core::MigrationRunner> selected_runner)
                    : capture(std::move(view)), projected(capture), owner(std::move(endpoint)),
                      runner(std::move(selected_runner)),
                      attempt(capture.view_identity().transaction_uuid) {}
            };

            std::shared_ptr<Session> session_;
            std::shared_ptr<Unit> unit_;
            std::shared_ptr<Endpoint> endpoint_;
            std::optional<View> fixed_;
            std::shared_ptr<MigrationRead> captured_migration_read_;
            std::shared_ptr<core::MigrationRunner> fixed_runner_;
            std::shared_ptr<const migration::EndpointIdentity> fixed_migration_identity_;

            // Derived concepts for the last schema state this handle listed.
            // Committed layers are fixed for a version and a pending delta is
            // immutable, so the pair identifies the state; holding the delta
            // keeps its address from being reused.
            struct Descendants {
                std::mutex mutex;
                std::optional<core::Version> version;
                std::shared_ptr<const PendingDelta> pending;
                std::shared_ptr<ConceptDescendants> concepts;
            };
            std::shared_ptr<Descendants> descendants_ = std::make_shared<Descendants>();

            void admit_handle() const {
                session_->check();
                if constexpr (requires { session_->database->factory.check_handle_access(unit_->id); }) {
                    session_->database->factory.check_handle_access(unit_->id);
                }
            }

            // Losing lifecycle storage while admitting a write retires the
            // session's other writers. A read only reports the refusal.
            void admit_writer() const {
                session_->check(true);
                session_->with_storage_admission([&] { admit_handle(); });
            }

            View current() const {
                if (fixed_ || !endpoint_->transaction) {
                    admit_handle();
                } else {
                    session_->check();
                }
                return fixed_ ? *fixed_ : session_->read(unit_, *endpoint_);
            }

            // current(), carrying this handle's derived-concept cache, for
            // listing instances.
            View listing() const {
                auto view = current();
                auto version = view.version();
                const std::lock_guard lock(descendants_->mutex);
                auto &cache = *descendants_;
                if (!cache.concepts || cache.version != version ||
                    cache.pending != view.pending()) {
                    cache.version = std::move(version);
                    cache.pending = view.pending();
                    cache.concepts = std::make_shared<ConceptDescendants>();
                }
                return view.with_descendants(cache.concepts);
            }

            View snapshot_view(core::SnapshotState state) const {
                if (state == core::SnapshotState::visible) {
                    return current();
                }
                session_->check();
                if (!fixed_ && endpoint_->transaction) {
                    return endpoint_->transaction->logical->base_view();
                }
                return current().committed();
            }

            std::shared_ptr<core::MigrationRunner> migration_runner() const {
                if (fixed_) {
                    return fixed_runner_;
                }
                std::lock_guard lock(session_->database->metadata);
                return endpoint_->migration_runner;
            }

            std::shared_ptr<MigrationRead> migration_read(View view,
                                                          bool attachable) const {
                if (fixed_) {
                    return std::make_shared<MigrationRead>(std::move(view), nullptr, fixed_runner_);
                }
                std::shared_ptr<Endpoint> owner;
                std::shared_ptr<core::MigrationRunner> runner;
                {
                    const std::lock_guard lock(session_->database->metadata);
                    if (attachable && !session_->stale && !unit_->closed &&
                        !endpoint_->rollback_error) {
                        owner = endpoint_;
                    }
                    runner = endpoint_->migration_runner;
                }
                return std::make_shared<MigrationRead>(std::move(view), std::move(owner),
                                                       std::move(runner));
            }

            void check_migration_admission(const MigrationRead &read) const {
                if (read.attempt &&
                    (!read.owner->transaction ||
                     read.owner->transaction->logical->attempt_id() != *read.attempt)) {
                    throw core::StateError(core::StateFault::migration_context_ended);
                }
                try {
                    session_->check(true);
                } catch (const core::StateError &error) {
                    if (error.reason() == core::StateFault::read_only) {
                        throw core::StateError(core::StateFault::migration_requires_write);
                    }
                    throw;
                }
                if (const auto &open = read.owner->transaction;
                    open && open->logical->base_view().version() != read.capture.version()) {
                    throw core::StateError(core::StateFault::migration_capture_changed);
                }
            }

            bool bind_migration_attempt(MigrationRead &read) const {
                if (!read.owner) {
                    return false;
                }
                check_migration_admission(read);
                const auto base = read.capture.version();
                if (const auto &open = read.owner->transaction) {
                    read.attempt = open->logical->attempt_id();
                    return false;
                }
                session_->with_storage_admission([&] {
                    session_->start(unit_, read.owner, core::TransactionOrigin::migration_read,
                                    &base);
                });
                read.attempt = read.owner->transaction->logical->attempt_id();
                return true;
            }

            static const MaterializedRecord *captured_application(const View &view,
                                                                   core::Uuid record,
                                                                   const Open &open) {
                if (!view.pending()) {
                    return nullptr;
                }
                const auto found = open.materialized.find(record);
                if (found == open.materialized.end()) {
                    return nullptr;
                }
                const auto &result = found->second;
                const auto key = migration::receipt_key(record, result.patch.target_schema);
                const auto receipt = view.try_get_store(migration::applied_store_property, key);
                return receipt == core::Value::reference(result.receipt) ? &result : nullptr;
            }

            static typename View::ResolvedSlot observation_slot(const View &view,
                                                                 core::Uuid record,
                                                                 std::string_view name,
                                                                 const core::Key &key,
                                                                 const Open &open) {
                auto slot = view.resolve_slot(record, name, key);
                if (const auto *application = captured_application(view, record, open)) {
                    const auto output = application->slots.find({record, std::string(name), key});
                    // Compare logical inputs without the synthetic patch. A
                    // different value from a later ordinary edit still counts.
                    const auto position = application->positions.find({record, std::string(name), key});
                    if (output != application->slots.end() && slot.value == output->second.value &&
                        position != application->positions.end() && position->second == slot.placement) {
                        return application->source.resolve_slot(record, name, key);
                    }
                }
                return slot;
            }

            static std::set<core::Key> observation_keys(const View &view, core::Uuid record,
                                                       std::string_view name, const Open &open) {
                const auto keys = view.keys(record, name);
                std::set<core::Key> result(keys.begin(), keys.end());
                if (const auto *application = captured_application(view, record, open)) {
                    auto from = application->slots.lower_bound(
                        {record, std::string(name), core::Key::none()});
                    for (; from != application->slots.end(); ++from) {
                        const auto &[owner, property, key] = from->first;
                        if (owner != record || property != name) {
                            break;
                        }
                        if (!key.is_none()) {
                            if (observation_slot(view, record, name, key, open).value) {
                                result.insert(key);
                            } else {
                                result.erase(key);
                            }
                        }
                    }
                }
                return result;
            }

            static bool same_observations(const View &before, const View &after,
                                          const core::MigrationRecordPatch &patch,
                                          const Open &open) {
                const auto equal_slot = [&](core::Uuid record, std::string_view property,
                                            const core::Key &key, bool ordered = false) {
                    const auto previous = observation_slot(before, record, property, key, open);
                    const auto selected = observation_slot(after, record, property, key, open);
                    if (previous.value != selected.value || previous.layer != selected.layer) {
                        return false;
                    }
                    if (!ordered || !previous.value) {
                        return true;
                    }
                    const auto effective = [&](const View &view, const auto &raw) -> std::optional<core::MapPlacement> {
                        const auto physical = view.resolve_slot(record, property, key);
                        const auto from = physical.placement == raw.placement && physical.value == raw.value
                                            && physical.layer == raw.layer ? &view :
                                            &captured_application(view, record, open)->source;
                        const auto binding = from->collection_definition(record, property);
                        return binding && binding->shape == "map" ?
                            std::optional(from->map_placement({record, std::string(property), key})) : std::nullopt;
                    };
                    return previous.placement == selected.placement && effective(before, previous) == effective(after, selected);
                };
                for (const auto &row : patch.reads) {
                    const auto old = before.instance_origin(row.record);
                    if (old != after.instance_origin(row.record)) {
                        return false;
                    }
                    if (!old) {
                        continue;
                    }
                    if (row.kind == "schema") {
                        if (migration::encoding::graph(migration::capture_graph(before, {old->first})) !=
                            migration::encoding::graph(migration::capture_graph(after, {old->first}))) {
                            return false;
                        }
                    } else if (row.kind == "keys" || row.kind == "ordered_keys") {
                        const auto keys = observation_keys(before, row.record, row.property, open);
                        if (keys != observation_keys(after, row.record, row.property, open) ||
                            !std::ranges::all_of(keys, [&](const auto &key) {
                                return equal_slot(row.record, row.property, key, row.kind == "ordered_keys");
                            })) {
                            return false;
                        }
                    } else if (row.kind == "slot" &&
                               !equal_slot(row.record, row.property, row.key)) {
                        return false;
                    }
                }
                return std::ranges::all_of(patch.slots, [&](const auto &change) {
                    return equal_slot(change.slot.instance, change.slot.property, change.slot.key,
                                      patch.map_outputs.contains({change.definition, change.slot.property}));
                });
            }

            static bool baseline_matches(const Open &open, const View &capture, const View &source,
                                         const core::MigrationRecordPatch &patch,
                                         const std::set<core::Uuid> &dependencies) {
                if (!same_observations(source, capture, patch, open)) {
                    return false;
                }
                std::set<core::Uuid> seen{patch.record};
                std::vector<core::Uuid> pending(dependencies.begin(), dependencies.end());
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    const auto found = open.materialized.find(id);
                    if (!seen.insert(id).second || found == open.materialized.end() ||
                        captured_application(capture, id, open)) {
                        continue;
                    }
                    const auto &record = found->second;
                    if (!same_observations(record.source, capture, record.patch, open)) {
                        return false;
                    }
                    pending.insert(pending.end(), record.dependencies.begin(),
                                   record.dependencies.end());
                }
                return true;
            }

            static bool baseline_matches(const Open &open, const View &capture,
                                         const MaterializedRecord &baseline) {
                return baseline_matches(open, capture, baseline.source, baseline.patch,
                                        baseline.dependencies);
            }

            static std::vector<SlotDelta> owned_slots(const View &receiver,
                                                       const core::MigrationRecordPatch &patch) {
                return migration::promote_patch_slots(receiver, patch);
            }

            static std::set<core::Uuid> observed_dependencies(
                const migration::DetachedConversion &conversion, const View &capture,
                const Open &open) {
                const auto &patch = *conversion.patch;
                std::set<core::Uuid> result(conversion.dependencies.begin(),
                                             conversion.dependencies.end());
                for (const auto &row : patch.reads) {
                    if (row.side == "target" && row.record != patch.record &&
                        captured_application(capture, row.record, open)) {
                        result.insert(row.record);
                    }
                }
                return result;
            }

            static std::optional<typename migration::ConversionCapture<View>::AcceptedProjection>
            accepted_projection(const MigrationRead &read, core::Uuid record,
                                std::optional<core::Uuid> ending) {
                if (!read.owner || !read.owner->transaction ||
                    read.owner->transaction->logical->attempt_id() != read.attempt) {
                    return {};
                }
                const auto &open = *read.owner->transaction;
                const auto &accepted = open.materialized;
                const auto found = accepted.find(record);
                if (found == accepted.end()) {
                    return {};
                }
                const auto &baseline = found->second;
                auto path = migration::resolve_stored_path(read.capture, record, ending);
                if (path.steps.empty()) {
                    return {};
                }
                const auto epoch = path.steps.back().target.id;
                const auto *slots = &baseline.slots;
                if (epoch == baseline.patch.target_schema) {
                    if (!baseline_matches(open, read.capture, baseline)) {
                        throw core::StateError(core::StateFault::migration_capture_changed);
                    }
                } else {
                    const auto found_prefix = baseline.prefixes.find(epoch);
                    if (found_prefix == baseline.prefixes.end()) {
                        return {};
                    }
                    const auto &prefix = found_prefix->second;
                    if (prefix.causal_source.view_identity() != path.source.view_identity() ||
                        !std::ranges::equal(path.steps, prefix.path, std::ranges::equal_to{},
                                            &migration::DetachedStep::migration) ||
                        !baseline_matches(open, read.capture, baseline.source, prefix.patch,
                                          prefix.dependencies)) {
                        throw core::StateError(core::StateFault::migration_capture_changed);
                    }
                    slots = &prefix.slots;
                }
                return typename migration::ConversionCapture<View>::AcceptedProjection{
                    std::move(path.source),
                    path.target_capture ? std::move(*path.target_capture) : read.capture,
                    *slots};
            }

            std::size_t attach_migration_results(
                MigrationRead &read,
                const std::vector<const migration::DetachedConversion *> &results) const {
                session_->check();
                std::map<core::Uuid, MaterializedRecord> baselines;
                migration::MetadataBatch batch;
                std::vector<SlotDelta> projection;
                auto completed = read.complete;
                if (read.owner && (!read.owner->transaction || !read.attempt ||
                                   read.owner->transaction->logical->attempt_id() != *read.attempt)) {
                    throw core::StateError(core::StateFault::migration_context_ended);
                }
                auto *open = read.owner ? read.owner->transaction.get() : nullptr;
                auto latest = open ? open->logical->view() : read.capture;
                for (const auto *result : results) {
                    const auto &patch = *result->patch;
                    if (!completed.insert(patch.record).second) {
                        continue;
                    }
                    const auto slots = owned_slots(open ? latest : read.projected, patch);
                    if (!open) {
                        projection.insert(projection.end(), slots.begin(), slots.end());
                        continue;
                    }
                    if (const auto accepted = open->materialized.find(patch.record);
                        accepted != open->materialized.end()) {
                        const auto &baseline = accepted->second;
                        if (baseline.patch.target_schema != patch.target_schema ||
                            migration::patch_digest(patch.record, baseline.patch.slots) !=
                                migration::patch_digest(patch.record, patch.slots) ||
                            !baseline_matches(*open, read.capture, baseline)) {
                            throw core::StateError(core::StateFault::migration_capture_changed);
                        }
                        projection.insert(projection.end(), slots.begin(), slots.end());
                        continue;
                    }
                    if (read.capture.view_identity().revision != latest.view_identity().revision &&
                        !same_observations(read.capture, latest, patch, *open)) {
                        throw core::StateError(core::StateFault::migration_capture_changed);
                    }
                    const migration::AppliedReceipt receipt{
                        session_->next(), unit_->id, patch.record, patch.actual_concept,
                        migration::ReceiptKind::converted, patch.target_schema, result->source_schema,
                        result->path, result->source_version, result->runtime_digest, patch.reads,
                        patch.retained, migration::ordered_patch_digest(latest.project_slots(slots), patch)};
                    auto metadata = migration::receipt_batch(latest, receipt);
                    batch.instances.insert(batch.instances.end(),
                                           std::make_move_iterator(metadata.instances.begin()),
                                           std::make_move_iterator(metadata.instances.end()));
                    batch.slots.insert(batch.slots.end(), slots.begin(), slots.end());
                    batch.slots.insert(batch.slots.end(),
                                       std::make_move_iterator(metadata.slots.begin()),
                                       std::make_move_iterator(metadata.slots.end()));
                    batch.stores.insert(batch.stores.end(),
                                        std::make_move_iterator(metadata.stores.begin()),
                                        std::make_move_iterator(metadata.stores.end()));
                    projection.insert(projection.end(), slots.begin(), slots.end());
                    const auto projected = read.converter->projected(patch.record).projected;
                    std::map<core::Uuid, AcceptedPrefix> prefixes;
                    for (const auto &earlier : read.converter->completed_prefixes(patch.record)) {
                        const auto &converted = *earlier.conversion;
                        const auto &earlier_patch = *converted.patch;
                        prefixes.emplace(earlier_patch.target_schema,
                                         AcceptedPrefix{*earlier.source, earlier_patch,
                                                        *earlier.slots,
                                                        observed_dependencies(converted, read.capture,
                                                                              *open),
                                                        converted.path});
                    }
                    baselines.emplace(patch.record,
                                      MaterializedRecord{read.capture, patch, *projected.slots,
                                                         observed_dependencies(*result, read.capture,
                                                                               *open),
                                                         receipt.id, std::move(prefixes)});
                }
                auto projected = read.projected.project_slots(projection);
                const auto attached = baselines.size();
                if (open && attached != 0) {
                    mutate_in(*open->logical, read.owner, [&](Txn &txn) {
                        txn.attach_migration_batch(batch.instances, batch.slots, batch.stores,
                                                   Txn::MigrationBatchKind::materialization);
                    });
                    const auto applied = open->logical->view();
                    for (auto &[record, baseline] : baselines) {
                        for (const auto &effect : baseline.patch.slots) {
                            baseline.positions.emplace(migration::SlotAddress{record, effect.slot.property, effect.slot.key},
                                applied.resolve_slot(record, effect.slot.property, effect.slot.key).placement);
                        }
                    }
                    open->materialized.merge(baselines);
                }
                read.projected = std::move(projected);
                read.complete = std::move(completed);
                return attached;
            }

            migration::ConversionCapture<View> &migration_converter(MigrationRead &read) const {
                if (!read.converter) {
                    const auto mode =
                        read.owner ? core::MigrationMode::live : core::MigrationMode::historical;
                    read.converter = std::make_unique<migration::ConversionCapture<View>>(
                        read.capture, session_->database->logical, unit_->label, read.runner, mode,
                        read.owner ? read.attempt : std::nullopt,
                        [&read](core::Uuid selected, std::optional<core::Uuid> ending) {
                            if (!ending) {
                                if (const auto found = read.planned.find(selected);
                                    found != read.planned.end()) {
                                    return found->second;
                                }
                            }
                            return migration::resolve_stored_path(read.capture, selected, ending);
                        },
                        [&read](core::Uuid selected, std::optional<core::Uuid> ending) {
                            return accepted_projection(read, selected, ending);
                        });
                }
                return *read.converter;
            }

            bool materialize(MigrationRead &read, core::Uuid record) const {
                session_->check();
                if (!read.capture.instance_origin(migration::migration_concept) ||
                    read.complete.contains(record)) {
                    return false;
                }
                auto path = migration::resolve_stored_path(read.capture, record);
                if (path.steps.empty()) {
                    read.complete.insert(record);
                    return false;
                }
                if (read.owner && !read.owner->transaction) {
                    check_migration_admission(read);
                    (void)migration::attest_path_runtime(read.runner, path.steps);
                } else if (!read.runner) {
                    (void)migration::attest_path_runtime(read.runner, path.steps);
                }
                const bool started = bind_migration_attempt(read);
                try {
                    if (read.owner) {
                        const auto &open = *read.owner->transaction;
                        const auto &records = open.materialized;
                        if (const auto found = records.find(record); found != records.end()) {
                            const auto &baseline = found->second;
                            if (captured_application(read.capture, record, open)) {
                                read.complete.insert(record);
                                return false;
                            }
                            if (baseline.patch.target_schema != path.steps.back().target.id ||
                                !baseline_matches(open, read.capture, baseline)) {
                                throw core::StateError(core::StateFault::migration_capture_changed);
                            }
                            auto slots = owned_slots(read.projected, baseline.patch);
                            for (auto &slot : slots) {
                                const auto applied = baseline.positions.find({record, slot.slot.property, slot.slot.key});
                                if (applied != baseline.positions.end()) {
                                    slot.placement = applied->second;
                                }
                            }
                            auto projected = read.projected.project_slots(slots);
                            read.complete.insert(record);
                            read.projected = std::move(projected);
                            return false;
                        }
                    }
                    read.planned.emplace(record, std::move(path));
                    const auto results = migration_converter(read).batch(record);
                    attach_migration_results(read, results);
                    return read.owner && !results.empty();
                } catch (...) {
                    if (started && read.owner->transaction &&
                        read.owner->transaction->logical->attempt_id() == read.attempt &&
                        read.owner->transaction->logical->materializations() == 0 &&
                        read.owner->transaction->logical->logical_revision() ==
                            core::RevisionNumber::initial()) {
                        read.owner->transaction->logical->rollback();
                        session_->release(unit_, read.owner, true);
                    }
                    throw;
                }
            }

            std::shared_ptr<MigrationRead> effective_capture() const {
                if (captured_migration_read_) {
                    admit_handle();
                    return captured_migration_read_;
                }
                return migration_read(current(), true);
            }

            template <class Function>
            decltype(auto) read_record(core::Uuid record, Function &&function) const {
                if (captured_migration_read_) {
                    admit_handle();
                    const std::lock_guard held(captured_migration_read_->mutex);
                    (void)materialize(*captured_migration_read_, record);
                    return std::forward<Function>(function)(captured_migration_read_->projected);
                }
                auto view = current();
                if (!view.instance_origin(migration::migration_concept)) {
                    return std::forward<Function>(function)(view);
                }
                auto read = migration_read(std::move(view), true);
                (void)materialize(*read, record);
                return std::forward<Function>(function)(read->projected);
            }

            class QueryRead {
                std::shared_ptr<const Handle> handle_;
                std::shared_ptr<MigrationRead> read_;

              public:
                QueryRead(std::shared_ptr<const Handle> handle,
                          std::shared_ptr<MigrationRead> read)
                    : handle_(std::move(handle)), read_(std::move(read)) {}

                core::ViewIdentity view_identity() const {
                    return read_->capture.view_identity();
                }

                core::Uuid concept_of(core::Uuid instance) const {
                    return read_->capture.concept_of(instance);
                }

                std::vector<core::Uuid> instances_of(core::Uuid concept_id) const {
                    return read_->capture.instances_of(concept_id);
                }

                bool migration_aware(core::Uuid concept_id) const {
                    return read_->capture.instance_origin(migration::migration_concept) &&
                           migration::migration_subject(read_->capture, concept_id).has_value();
                }

                void materialize(core::Uuid instance) const {
                    const std::lock_guard held(read_->mutex);
                    (void)handle_->materialize(*read_, instance);
                }

                std::optional<core::Value> try_get(core::Uuid instance, std::string_view property,
                                                   const core::Key &key = core::Key::none()) const {
                    const std::lock_guard held(read_->mutex);
                    materialize(instance);
                    return read_->projected.try_get(instance, property, key);
                }

                std::vector<core::Key> keys(core::Uuid instance,
                                            std::string_view property) const {
                    const std::lock_guard held(read_->mutex);
                    materialize(instance);
                    return read_->projected.keys(instance, property);
                }
            };

            QueryRead query_read(View view) const {
                return QueryRead(this->shared_from_this(), captured_migration_read_
                                                               ? captured_migration_read_
                                                               : migration_read(std::move(view), true));
            }

            void check_application_slot(core::Uuid instance, std::string_view property,
                                        const core::Key &key) const {
                const auto kind = current().concept_of(instance);
                const auto reserved_declaration =
                    instance == core::builtins::concept_id && property == "properties" &&
                    key == core::Key::text(std::string(migration::migration_head_property));
                if (migration::is_vocabulary_record(instance) ||
                    migration::is_metadata_concept(kind) || reserved_declaration ||
                    (kind == core::builtins::concept_id &&
                     property == migration::migration_head_property)) {
                    throw core::StateError(core::StateFault::immutable_migration_metadata);
                }
            }

            void create_current_record(Txn &txn, core::Uuid id, core::Uuid concept_id,
                                       std::string_view name,
                                       const std::vector<core::InitialProperty> &initial) const {
                const auto view = txn.view();
                const auto subject = view.instance_origin(migration::migration_concept)
                                         ? migration::migration_subject(view, concept_id)
                                         : std::nullopt;
                if (!subject) {
                    txn.create(id, concept_id, name, initial);
                    return;
                }
                const auto path =
                    migration::visible_path(migration::migration_authority(view), *subject,
                                            [&](const core::Version &coordinate) {
                                                return migration::pinned_version(view, coordinate);
                                            });
                const auto target = migration::receiving_step(path.back(), view).target.id;
                const InstanceDelta instance{id, concept_id};
                const migration::AppliedReceipt receipt{
                    session_->next(), unit_->id, id, concept_id, migration::ReceiptKind::created,
                    target, std::nullopt, {}, std::nullopt, std::nullopt, {}, {},
                    migration::empty_ordered_patch_digest()};
                auto batch = migration::receipt_batch(view.project_instance(instance), receipt);
                batch.instances.insert(batch.instances.begin(), instance);
                if (!name.empty()) {
                    batch.put(id, "name", core::Value::string(std::string(name)));
                }
                for (const auto &value : initial) {
                    batch.put(id, value.property, value.value, value.key);
                }
                txn.attach_migration_batch(batch.instances, batch.slots, batch.stores,
                                           Txn::MigrationBatchKind::logical);
            }

            const std::shared_ptr<const migration::EndpointIdentity> &migration_endpoint() const {
                return fixed_ ? fixed_migration_identity_ : endpoint_->migration_identity;
            }

            void require_idle_migration_endpoint_unlocked() const {
                admit_handle();
                if (!fixed_ && (endpoint_->transaction || endpoint_->rollback_error)) {
                    throw core::StateError(core::StateFault::transaction_open);
                }
            }

            typename Storage::View migration_participant_storage_unlocked(core::Uuid id) const {
                auto &database = *session_->database;
                if constexpr (requires { database.factory.open_for_migration_assessment(id); }) {
                    return database.factory.open_for_migration_assessment(id).latest();
                } else {
                    if (const auto known = database.units.find(id); known != database.units.end()) {
                        const auto &unit = known->second;
                        if (unit->recovery_attempt || unit->recovery_change) {
                            throw core::StateError(core::StateFault::migration_scan_incomplete);
                        }
                        return unit->writer_open ? unit->latest->storage : unit->storage.latest();
                    }
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
            }

            enum class MigrationCapture { assessment, direct_probe, direct_recheck };

            // Build pins under the metadata mutex, then release it before
            // compiling the candidate graph or running any report/converter.
            void capture_migration_views(migration::Prepared<View> &result,
                                         const View *active_base = nullptr,
                                         MigrationCapture capture = MigrationCapture::assessment,
                                         bool live_check = false) const {
                auto &database = *session_->database;
                const std::lock_guard lock(database.metadata);
                if (!active_base) {
                    require_idle_migration_endpoint_unlocked();
                }
                result.runner = fixed_ ? fixed_runner_ : endpoint_->migration_runner;
                const auto selected =
                    live_check    ? View(database.capture_unlocked(unit_), database.identity)
                    : active_base ? *active_base
                    : fixed_      ? fixed_->committed()
                                  : session_->read_unlocked(unit_, *endpoint_).committed();
                const auto add = [&](const UnitDefinition &unit, bool closed, const View &view,
                                     bool affected, bool scan) {
                    result.views.push_back({{unit.id, closed, view.version()},
                                            unit.label,
                                            view,
                                            affected,
                                            scan,
                                            {},
                                            {},
                                            {}});
                };
                add(definition(unit_), unit_->closed, selected, true, true);
                const auto graph = selected.version();
                const auto live = capture::live_nodes(graph);
                const auto &layers = selected.layers();
                std::set<core::Uuid> included{unit_->id};
                for (const auto index : live) {
                    const auto point = graph.layer(index);
                    if (!included.insert(point.handle).second) {
                        continue;
                    }
                    const auto from = std::ranges::find_if(layers, [&](const auto &l) {
                        return l.handle == point.handle && l.change == point.change;
                    });
                    const auto ancestor = UnitMetadata<Storage>::require(from->storage);
                    add(ancestor.definition, ancestor.closed,
                        View(database.resolve_unlocked(graph.subview(index)), database.identity),
                        false, false);
                }
                if (!fixed_ && !session_->stale && !unit_->closed) {
                    const auto items = database.catalog_unlocked();
                    for (const auto &[id, item] : items) {
                        if (included.contains(id)) {
                            continue;
                        }
                        const auto view = database.evidence_view(items, id);
                        const auto version = view.version();
                        const auto paths = capture::live_nodes(version);
                        const bool affected = std::ranges::any_of(paths, [&](auto index) {
                            return version.layer(index).handle == unit_->id;
                        });
                        const bool inherits =
                            std::ranges::any_of(version.layers(), [&](const auto &layer) {
                                return layer.handle == unit_->id;
                            });
                        if (affected || (capture == MigrationCapture::assessment && inherits)) {
                            add(item.descriptor.definition, item.descriptor.closed, view, affected,
                                true);
                        }
                    }
                    std::set<core::Uuid> needed;
                    for (const auto &item : result.views) {
                        if (!item.affected) {
                            continue;
                        }
                        for (const auto index : capture::live_nodes(item.topology.version)) {
                            needed.insert(item.topology.version.layer(index).handle);
                        }
                    }
                    for (const auto id : needed) {
                        if (std::ranges::any_of(result.views, [&](const auto &pin) {
                                return pin.topology.handle == id;
                            })) {
                            continue;
                        }
                        const auto &item = items.at(id);
                        add(item.descriptor.definition, item.descriptor.closed,
                            database.evidence_view(items, id), false, false);
                    }
                }
                if (capture != MigrationCapture::direct_probe && !fixed_ && !session_->stale &&
                    !unit_->closed) {
                    for (const auto index : live) {
                        const auto point = graph.layer(index);
                        const auto layer = std::ranges::find_if(layers, [&](const auto &at) {
                            return at.handle == point.handle && at.change == point.change;
                        });
                        const auto latest = migration_participant_storage_unlocked(point.handle);
                        if (layer->storage.generation() != latest.generation()) {
                            throw core::StateError(core::StateFault::migration_capture_changed);
                        }
                    }
                    for (const auto &pin : result.views) {
                        if (pin.scan && pin.topology.handle != unit_->id) {
                            const auto &observed = pin.view.layers().front().storage;
                            const auto current =
                                migration_participant_storage_unlocked(pin.topology.handle);
                            if (observed.generation() != current.generation()) {
                                throw core::StateError(core::StateFault::migration_capture_changed);
                            }
                        }
                    }
                }
                std::ranges::sort(result.views, [](const auto &left, const auto &right) {
                    return left.topology.handle < right.topology.handle;
                });
            }

            std::vector<core::Uuid>
            publication_units(const std::vector<migration::PinnedView<View>> &pins,
                              const View &base) const {
                std::set<core::Uuid> units;
                const auto version = base.version();
                for (const auto index : capture::live_nodes(version)) {
                    const auto point = version.layer(index);
                    if (point.handle != unit_->id) {
                        units.insert(point.handle);
                    }
                }
                for (const auto &pin : pins) {
                    if (!pin.affected) {
                        continue;
                    }
                    for (const auto index : capture::live_nodes(pin.topology.version)) {
                        const auto id = pin.topology.version.layer(index).handle;
                        if (id != unit_->id) {
                            units.insert(id);
                        }
                    }
                }
                return {units.begin(), units.end()};
            }

            void require_publication_pins(const migration::Prepared<View> &prepared,
                                          const View &committed,
                                          MigrationCapture capture = MigrationCapture::assessment,
                                          bool live_check = false) const {
                migration::Prepared<View> observed(session_->database->identity);
                try {
                    session_->with_storage_admission([&] {
                        capture_migration_views(observed, &committed, capture, live_check);
                    });
                } catch (const core::StateError &error) {
                    if (error.reason() == core::StateFault::migration_capture_changed) {
                        throw core::StateError(core::StateFault::migration_token_stale);
                    }
                    throw;
                } catch (const base::Damaged &) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                const auto same = [](const auto &before, const auto &after) {
                    const auto &a = before.topology;
                    const auto &b = after.topology;
                    return a.handle == b.handle && a.closed == b.closed && a.version == b.version &&
                           before.view.layers().front().storage.generation() ==
                               after.view.layers().front().storage.generation();
                };
                if (!std::ranges::equal(prepared.views, observed.views, same)) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
            }

            std::shared_ptr<PublicationHolds> guard_direct_migration_tail(
                const View &committed, const View &pending, std::span<const core::Uuid> held = {},
                std::vector<migration::PinnedView<View>> *frontier = nullptr,
                bool check_bindings = true, const Txn *transaction = nullptr) const {
                bool staged_schema = false;
                const auto effects = migration::pending_schema_effects(pending, [&](const SlotDelta &slot) {
                    staged_schema = true;
                    return !transaction || transaction->publishes_slot(slot);
                });
                if (!staged_schema) {
                    return {};
                }
                if (pending.instance_origin(migration::migration_concept)) {
                    for (const auto definition : effects.concepts) {
                        (void)migration::migration_subject(pending, definition);
                    }
                    // A created receipt may have been staged before the
                    // transaction returned a class to its original ancestry.
                    for (const auto &created : pending.pending()->creation_order()) {
                        if (created.concept_id != migration::migration_applied_concept) {
                            continue;
                        }
                        try {
                            (void)migration::read_receipt(pending, created.instance);
                        } catch (const core::ValueError &error) {
                            if (error.reason() == core::ValueFault::invalid_migration) {
                                throw core::StateError(core::StateFault::schema_changed);
                            }
                            throw;
                        }
                    }
                }
                // A new class can join independently migrated parents in a
                // receiving overlay even when the publisher sees no heads.
                const bool joins_parents =
                    std::ranges::any_of(effects.concepts, [&](const auto id) {
                        return schema::detail::parents(pending, id).size() > 1;
                    });
                const bool possible_map_schema = frontier && std::ranges::any_of(effects.slots, [&](const auto &edit) {
                    const auto &[record, property, key] = edit.first;
                    return (property == "properties" || property == "extends" || property == "shape" ||
                            property == "value_type" || property == "target_concept" ||
                            property == "property_type") &&
                           committed.resolve_slot(record, property, key).value != edit.second;
                });
                const bool new_schema_only = !joins_parents && std::ranges::all_of(effects.slots, [&](const auto &edit) {
                        const auto id = std::get<0>(edit.first);
                        return effects.concepts.contains(id) || effects.definitions.contains(id);
                    });
                const bool binding_edit =
                    check_bindings && std::ranges::any_of(effects.slots, [&](const auto &edit) {
                        const auto &[record, property, key] = edit.first;
                        return (property == "properties" || property == "extends" ||
                                property == "property_type" || property == "shape" ||
                                property == "element_type" || property == "value_type" ||
                                property == "target_concept" ||
                                (property == "name" &&
                                 pending.concept_of(record) == core::builtins::property_id)) &&
                               committed.resolve_slot(record, property, key).value != edit.second;
                    });
                if (!possible_map_schema && !binding_edit && new_schema_only) {
                    return {};
                }
                migration::Prepared<View> initial(session_->database->identity);
                capture_migration_views(initial, &committed, MigrationCapture::direct_probe);
                const bool has_heads =
                    !new_schema_only && std::ranges::any_of(initial.views, [](const auto &pin) {
                        return pin.affected &&
                               std::ranges::any_of(pin.view.visible_concepts(), [&](const auto id) {
                                   return migration::migration_head(pin.view, id).has_value();
                               });
                    });
                migration::Prepared<View> structural(session_->database->identity);
                bool structural_guard = false;
                if (binding_edit) {
                    // Certification sees today's live fallback, while Begin
                    // and the transaction's own validations keep the start view.
                    capture_migration_views(structural, &committed, MigrationCapture::direct_probe,
                                            true);
                    structural_guard =
                        std::ranges::any_of(
                            structural.views,
                            [](const auto &pin) {
                                return pin.affected &&
                                       capture::live_nodes(pin.topology.version).size() > 1;
                            }) &&
                        migration::require_direct_tail(unit_->id, pending, structural.views,
                                                       effects,
                                                       migration::DirectSchemaCheck::live_fallback);
                }
                // A live writer may be attaching a currently detached definition.
                const bool existing_map_shape = possible_map_schema && std::ranges::any_of(effects.slots, [&](const auto &edit) {
                    const auto &[record, property, key] = edit.first;
                    return property == "shape" && key.is_none() && edit.second == core::Value::string("map") &&
                           committed.instance_origin(record) &&
                           committed.resolve_slot(record, property, key).value != edit.second;
                });
                const bool migration_guard =
                    has_heads &&
                    migration::require_direct_tail(unit_->id, pending, initial.views, effects,
                                                   migration::DirectSchemaCheck::protected_tail);
                const bool map_schema = existing_map_shape || (possible_map_schema && std::ranges::any_of(initial.views, [&](const auto &pin) {
                    if (!pin.affected) {
                        return false;
                    }
                    const auto after = pin.view.with_publisher_delta(committed, committed.layers().front().change.next(),
                                                                     pending.pending());
                    return after.can_change_map_binding(pin.view);
                }));
                if (!map_schema && !migration_guard && !structural_guard) {
                    return {};
                }
                auto units = map_schema || migration_guard
                                 ? publication_units(initial.views, committed)
                                 : std::vector<core::Uuid>{};
                if (structural_guard) {
                    const auto owner = std::ranges::find_if(structural.views, [&](const auto &pin) {
                        return pin.topology.handle == unit_->id;
                    });
                    auto live_units = publication_units(structural.views, owner->view);
                    units.insert(units.end(), live_units.begin(), live_units.end());
                    std::ranges::sort(units);
                    units.erase(std::ranges::unique(units).begin(), units.end());
                }
                std::erase_if(units, [&](const auto id) {
                    return std::ranges::find(held, id) != held.end();
                });
                auto holds = session_->reserve_publication_units(units);
                try {
                    if (map_schema || migration_guard) {
                        require_publication_pins(initial, committed,
                                                 MigrationCapture::direct_recheck);
                    }
                    if (structural_guard) {
                        require_publication_pins(structural, committed,
                                                 MigrationCapture::direct_recheck, true);
                    }
                } catch (const core::StateError &error) {
                    if (error.reason() == core::StateFault::migration_token_stale) {
                        throw core::StateError(core::StateFault::schema_changed);
                    }
                    throw;
                }
                if (map_schema) {
                    *frontier = std::move(initial.views);
                }
                return holds;
            }

            static void attest_publication_runtime(const migration::Prepared<View> &prepared,
                                                   const migration::Assessment<View> &assessment) {
                const auto &script = prepared.normalized.script;
                if (!script && !assessment.runtime) {
                    return;
                }
                if (!prepared.runner) {
                    throw core::StateError(core::StateFault::migration_runner_unavailable);
                }
                const core::MigrationCallbackScope callback;
                const auto &manifest =
                    script ? script->runtime_manifest : assessment.runtime_manifest;
                const auto expected =
                    script ? *prepared.script_manifest : migration::validate_manifest(manifest);
                const auto attestation = migration::attest_runtime(
                    expected, manifest, prepared.runner->runtime_manifest());
                if (assessment.runtime && attestation != *assessment.runtime) {
                    throw core::StateError(core::StateFault::migration_runtime_mismatch);
                }
            }

            void attest_sealed_publication() {
                const auto &open = endpoint_->transaction;
                if (!open || !open->publication) {
                    return;
                }
                const auto attempt = open->logical->attempt_id();
                const auto assessed = open->publication->assessed;
                try {
                    attest_publication_runtime(*assessed->prepared, *assessed);
                } catch (...) {
                    if (open && open->logical->attempt_id() == attempt) {
                        open->logical->rollback();
                        session_->release(unit_, endpoint_, true);
                    }
                    throw;
                }
                if (transaction().attempt_id() != attempt) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
            }

            core::Handle capture_for_read(core::SnapshotState state) const override {
                const auto selected = snapshot_view(state);
                auto captured = std::make_shared<Handle>(session_, unit_, selected,
                                                         descendants_, migration_runner());
                if (state == core::SnapshotState::visible) {
                    captured->captured_migration_read_ = captured_migration_read_
                                                            ? captured_migration_read_
                                                            : migration_read(selected, true);
                }
                return core::Handle(std::move(captured));
            }

            core::Handle capture_schema_for_read(const core::Uuid &actual) const override {
                const auto view = current();
                auto schema = view.committed();
                if (receives_staged_schema(view, schema, actual)) {
                    schema = view.class_schema();
                }
                return core::Handle(std::make_shared<Handle>(session_, unit_, std::move(schema),
                                                             descendants_, migration_runner()));
            }

            static bool receives_staged_schema(const View &view, const View &committed,
                                               core::Uuid actual) {
                if (!view.staged_schema() || !committed.instance_origin(actual)) {
                    return false;
                }
                const auto &target = *view.staged_schema();
                const auto subject = migration::migration_subject(target, actual);
                return subject && migration::migration_head(target, *subject) !=
                                      migration::migration_head(committed, *subject);
            }

            static View class_schema_for_query(const View &view, core::Uuid selected) {
                auto committed = view.committed();
                if (!view.staged_schema() || !committed.instance_origin(selected)) {
                    return committed;
                }
                const auto &target = *view.staged_schema();
                if (std::ranges::any_of(target.visible_concepts(), [&](const auto actual) {
                        return schema::concept_is_a(target, actual, selected) &&
                               receives_staged_schema(view, committed, actual);
                    })) {
                    return view.class_schema();
                }
                return committed;
            }

            void materialize_for_read(const core::Uuid &instance) const override {
                auto read = effective_capture();
                const std::lock_guard held(read->mutex);
                (void)read->capture.concept_of(instance);
                (void)materialize(*read, instance);
            }

            void check_write_access() const {
                session_->check(true);
                if (fixed_) {
                    throw core::StateError(core::StateFault::fixed_handle);
                }
            }

            void writable() const {
                check_write_access();
                std::lock_guard lock(session_->database->metadata);
                if (unit_->closed) {
                    throw core::StateError(core::StateFault::closed_handle);
                }
            }

            Txn &transaction() {
                writable();
                if (endpoint_->rollback_error) {
                    std::rethrow_exception(endpoint_->rollback_error);
                }
                if (!endpoint_->transaction) {
                    throw core::StateError(core::StateFault::no_transaction);
                }
                return *endpoint_->transaction->logical;
            }

            template <class Function>
            decltype(auto) mutate_in(Txn &txn, const std::shared_ptr<Endpoint> &owner,
                                     Function &&function) const {
                session_->prepare_failure_views();
                try {
                    return std::forward<Function>(function)(txn);
                } catch (JournalError &error) {
                    session_->handle_staging_error(unit_, owner, txn.attempt_id(), error);
                    throw;
                }
            }

            template <class Function> decltype(auto) mutate(Function &&function) {
                return mutate_in(transaction(), endpoint_, std::forward<Function>(function));
            }

            template <class Function> decltype(auto) lifecycle(Function &&function) {
                admit_writer();
                writable();
                session_->prepare_failure_views();
                return handle_lifecycle_failure(std::forward<Function>(function));
            }

            template <class Function> decltype(auto) handle_lifecycle_failure(Function &&function) {
                try {
                    return session_->with_storage_admission(std::forward<Function>(function));
                } catch (const JournalError &error) {
                    session_->journal_failure(error);
                    throw;
                } catch (const core::CommitOutcomeUnknown &) {
                    session_->fail_session();
                    throw;
                }
            }

            bool touches(const Publication &publication, core::Uuid instance,
                         const std::vector<core::PropertyRef> *slots = nullptr) const {
                bool found = false;
                publication.visit_selectors(
                    [&](core::Uuid created) { found |= !slots && created == instance; },
                    [&](const auto &written) {
                        if (!found) {
                            found = slots ? std::ranges::any_of(*slots, [&](const auto &selected) {
                                return model_detail::same_slot(written, selected);
                            }) : written.instance == instance;
                        }
                    });
                return found;
            }

            std::vector<core::LayerChange>
            history(core::Uuid instance,
                    const std::vector<core::PropertyRef> *slots = nullptr) const {
                const auto view = current();
                (void)view.concept_of(instance);
                std::vector<core::LayerChange> result;
                std::lock_guard lock(session_->database->metadata);
                // Nearest layer first; each layer's local coordinates retain
                // their own ordering rather than becoming a global counter.
                for (const auto &layer : view.layers()) {
                    const auto unit = session_->database->units.at(layer.handle);
                    for (auto point = unit->history.rbegin(); point != unit->history.rend();
                         ++point) {
                        if ((*point)->change <= layer.change &&
                            (*point)->change != core::ChangeNumber::before_first() &&
                            touches(**point, instance, slots)) {
                            result.push_back({layer.handle, (*point)->change});
                        }
                    }
                }
                return result;
            }

          public:
            Handle(std::shared_ptr<Session> session, std::shared_ptr<Unit> unit,
                   std::optional<View> fixed = {},
                   std::shared_ptr<core::MigrationRunner> inherited_runner = {})
                : session_(std::move(session)), unit_(std::move(unit)),
                  endpoint_(fixed ? nullptr : session_->endpoint(unit_, inherited_runner)),
                  fixed_(std::move(fixed)),
                  fixed_runner_(fixed_ ? std::move(inherited_runner) : nullptr),
                  fixed_migration_identity_(
                      fixed_ ? std::make_shared<const migration::EndpointIdentity>() : nullptr) {
                if (fixed_) {
                    captured_migration_read_ =
                        std::make_shared<MigrationRead>(*fixed_, nullptr, fixed_runner_);
                }
            }

            // A captured read shares its source's derived-concept cache, so
            // repeated captures of an unchanged view list without rebuilding
            // it. The cache checks its key on every listing.
            Handle(std::shared_ptr<Session> session, std::shared_ptr<Unit> unit, View fixed,
                   std::shared_ptr<Descendants> descendants,
                   std::shared_ptr<core::MigrationRunner> runner)
                : Handle(std::move(session), std::move(unit), std::move(fixed), std::move(runner)) {
                descendants_ = std::move(descendants);
            }

            core::Uuid uuid() const override {
                session_->check();
                return unit_->id;
            }

            core::Uuid database_uuid() const override {
                session_->check();
                return session_->database->logical;
            }

            core::DatabaseIdentity database() const override {
                session_->check();
                return session_->database->identity;
            }

            std::string label() const override {
                admit_handle();
                return unit_->label;
            }

            core::Version version() const override {
                return current().version();
            }

            core::Pinning pinning() const override {
                session_->check();
                return fixed_ ? core::Pinning::fixed : core::Pinning::live;
            }

            core::ClosureState closure() const override {
                admit_handle();
                std::lock_guard lock(session_->database->metadata);
                session_->database->refresh_unlocked(unit_);
                return unit_->closed ? core::ClosureState::closed : core::ClosureState::open;
            }

            core::ViewIdentity view_identity() const override {
                return current().view_identity();
            }

            core::Handle at(core::ChangeNumber change) const override {
                session_->check_new_handle();
                admit_handle();
                if (fixed_ && change > fixed_->layers().front().change) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                const auto refresh = fixed_ || endpoint_->transaction
                                         ? State::Refresh::last_admitted
                                         : State::Refresh::current;
                return session_->with_storage_admission([&] {
                    return session_->handle(unit_,
                                            session_->database->historical(unit_, change, refresh),
                                            migration_runner());
                });
            }

            core::Handle at(const core::Version &view) const override {
                session_->check_new_handle();
                admit_handle();
                if (fixed_ || endpoint_->transaction) {
                    const auto frontier =
                        fixed_ ? *fixed_ : endpoint_->transaction->logical->base_view();
                    if (view.layers().front().handle != unit_->id ||
                        !capture::covers(frontier.version(), view)) {
                        throw core::KeyError(core::KeyFault::unknown_change);
                    }
                }
                const auto refresh = fixed_ || endpoint_->transaction
                                         ? State::Refresh::last_admitted
                                         : State::Refresh::current;
                return session_->with_storage_admission([&] {
                    return session_->handle(unit_,
                                            session_->database->historical(unit_, view, refresh),
                                            migration_runner());
                });
            }

            core::Handle fixed() const override {
                return snapshot(core::SnapshotState::committed);
            }

            core::Handle snapshot(core::SnapshotState state) const override {
                session_->check_new_handle();
                admit_handle();
                return session_->handle(unit_, snapshot_view(state), migration_runner());
            }

            View selected_view(const core::Version &graph) const {
                std::lock_guard lock(session_->database->metadata);
                return View(session_->database->resolve_unlocked(graph),
                            session_->database->identity);
            }

            core::Handle projected(const View &view, const core::Version &graph) const {
                if (view.version() == graph) {
                    return session_->handle(unit_, view, migration_runner());
                }
                auto runner = migration_runner();
                const auto occurrence = std::ranges::find_if(view.layers(), [&](const auto &layer) {
                    return layer.handle == graph.layers().front().handle && layer.capture &&
                           *layer.capture == graph;
                });
                if (occurrence == view.layers().end()) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                auto projected =
                    view.scope_view(static_cast<std::size_t>(occurrence - view.layers().begin()));
                auto unit = session_->registered_unit(graph.layers().front().handle);
                return session_->handle(std::move(unit), std::move(projected), std::move(runner));
            }

            core::Handle ancestor(const core::Uuid &identity) const override {
                const auto view = current();
                return projected(view, view.version().ancestor(identity));
            }

            core::Handle ancestor(const std::vector<core::Uuid> &path) const override {
                const auto view = current();
                return projected(view, view.version().ancestor(path));
            }

            core::Handle create_handle(core::HandleMode mode, base::TreeLayout layout) override {
                return lifecycle(
                    [&] { return session_->child({{unit_, mode}}, migration_runner(), layout); });
            }

            core::Handle
            create_handle(const std::vector<std::pair<core::Handle, core::HandleMode>> &links,
                          base::TreeLayout layout) override {
                return lifecycle([&] {
                    if (links.empty() || links.front().first.uuid() != unit_->id) {
                        throw core::ValueError(core::ValueFault::invalid_version);
                    }
                    std::vector<std::pair<std::shared_ptr<Unit>, core::HandleMode>> parents;
                    std::set<core::Uuid> seen;
                    for (const auto &[parent, mode] : links) {
                        if (parent.database() != session_->database->identity ||
                            !seen.insert(parent.uuid()).second) {
                            throw core::ValueError(core::ValueFault::invalid_version);
                        }
                        if (parent.pinning() != core::Pinning::live) {
                            throw core::StateError(core::StateFault::fixed_handle);
                        }
                        parents.emplace_back(session_->registered_unit(parent.uuid()), mode);
                    }
                    return session_->child(parents, migration_runner(), layout);
                });
            }

            core::Handle child_by_id(const core::Uuid &id) const override {
                admit_handle();
                return session_->with_storage_admission([&] {
                    std::shared_ptr<Unit> child;
                    {
                        std::lock_guard lock(session_->database->metadata);
                        session_->database->refresh_unlocked(unit_);
                        // Validate ownership before attempting to admit any storage by UUID.
                        const auto &ids = unit_->child_ids;
                        if (std::ranges::find(ids, id) == ids.end()) {
                            throw core::KeyError(core::KeyFault::unknown_instance);
                        }
                        if constexpr (requires(Factory &factory) { factory.check_handle_access(id); }) {
                            session_->database->factory.check_handle_access(id);
                        }
                        child = session_->database->ensure_unlocked(id);
                    }
                    return session_->handle(child, {}, migration_runner());
                });
            }

            std::vector<core::Handle> children() const override {
                admit_handle();
                return session_->with_storage_admission([&] {
                    std::vector<std::shared_ptr<Unit>> children;
                    {
                        std::lock_guard lock(session_->database->metadata);
                        session_->database->refresh_unlocked(unit_);
                        for (const auto id : unit_->child_ids) {
                            if constexpr (requires(Factory &factory) { factory.retired(id); }) {
                                if (session_->database->factory.retired(id)) {
                                    continue;
                                }
                            }
                            if (session_->database->draining.contains(id)) {
                                continue;
                            }
                            children.push_back(session_->database->ensure_unlocked(id));
                        }
                    }
                    std::vector<core::Handle> result;
                    for (const auto &child : children) {
                        result.push_back(session_->handle(child, {}, migration_runner()));
                    }
                    return result;
                });
            }

            void close() override {
                admit_writer();
                check_write_access();
                handle_lifecycle_failure([&] { session_->close_unit(unit_, endpoint_); });
            }

            core::InTransaction in_transaction() const override {
                session_->check();
                return !fixed_ && (endpoint_->transaction || endpoint_->rollback_error)
                           ? core::InTransaction::open
                           : core::InTransaction::none;
            }

            std::optional<core::TransactionInfo> transaction_info() const override {
                session_->check();
                if (fixed_) {
                    return std::nullopt;
                }
                if (const auto &attempt = endpoint_->rollback_attempt) {
                    return core::TransactionInfo{attempt->attempt, attempt->origin,
                                                 endpoint_->retained->version(),
                                                 attempt->revision, true};
                }
                if (const auto &open = endpoint_->transaction) {
                    const auto &logical = *open->logical;
                    return core::TransactionInfo{logical.attempt_id(), open->origin,
                                                 logical.base_view().version(),
                                                 logical.logical_revision(), false};
                }
                return std::nullopt;
            }

            void start_transaction() override {
                admit_writer();
                writable();
                session_->with_storage_admission([&] { session_->start(unit_, endpoint_); });
            }

            core::ChangeNumber commit() override {
                core::require_outside_migration_callback();
                session_->check();
                if (!fixed_) {
                    session_->acknowledge(unit_, endpoint_);
                }
                writable();
                attest_sealed_publication();
                return session_->commit(unit_, endpoint_, [&](const Txn &txn, auto &frontier) {
                    return guard_direct_migration_tail(txn.base_view(), txn.view(), {}, &frontier, true, &txn);
                });
            }

            void rollback() override {
                core::require_outside_migration_callback();
                session_->check();
                if (!fixed_) {
                    session_->acknowledge(unit_, endpoint_);
                }
                writable();
                if (!endpoint_->transaction) {
                    throw core::StateError(core::StateFault::no_transaction);
                }
                endpoint_->transaction->logical->rollback();
                session_->release(unit_, endpoint_, true);
            }

            void set_migration_runner(std::shared_ptr<core::MigrationRunner> runner) override {
                core::require_outside_migration_callback();
                session_->check();
                if (fixed_) {
                    throw core::StateError(core::StateFault::fixed_handle);
                }
                {
                    const std::lock_guard lock(session_->database->metadata);
                    if (endpoint_->transaction || endpoint_->rollback_error) {
                        throw core::StateError(core::StateFault::transaction_open);
                    }
                    endpoint_->migration_runner.swap(runner);
                }
            }

            void install_migrations() override {
                mutate([&](Txn &txn) {
                    const auto batch = migration::vocabulary_batch(txn.view());
                    txn.attach_migration_batch(batch.instances, batch.slots, batch.stores,
                                               Txn::MigrationBatchKind::logical);
                });
            }

            bool ensure_migrated(const core::Uuid &instance) override {
                (void)transaction();
                auto read = effective_capture();
                return materialize(*read, instance);
            }

            std::size_t run_migrations(const core::Uuid &concept_id) override {
                const auto attempt = transaction().attempt_id();
                auto read = migration_read(listing(), true);
                if (!read->owner || read->attempt != attempt) {
                    throw core::StateError(core::StateFault::migration_context_ended);
                }
                check_migration_admission(*read);
                const auto records = read->capture.instances_of(concept_id);
                if (records.empty() ||
                    !read->capture.instance_origin(migration::migration_concept)) {
                    return 0;
                }

                auto &converter = migration_converter(*read);
                std::vector<const migration::DetachedConversion *> results;
                for (const auto record : records) {
                    const auto batch = converter.batch(record);
                    results.insert(results.end(), batch.begin(), batch.end());
                }
                return attach_migration_results(*read, results);
            }

            core::PreparedMigration
            prepare_schema_change(const core::MigrationProposal &proposal) const override {
                session_->check();
                auto result =
                    std::make_shared<migration::Prepared<View>>(session_->database->identity);
                result->database = session_->database->logical;
                result->publisher = unit_->id;
                result->endpoint = migration_endpoint();
                try {
                    session_->with_storage_admission([&] { capture_migration_views(*result); });
                } catch (const base::Damaged &) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                migration::build(*result, proposal, [&] {
                    for (;;) {
                        const auto id = session_->next();
                        if (!result->effects.definitions.contains(id) &&
                            std::ranges::none_of(result->views, [&](const auto &pin) {
                                return pin.view.instance_origin(id).has_value();
                            })) {
                            return id;
                        }
                    }
                });
                migration::check_receiving_heads(*result);
                return core::PreparedMigration(std::move(result));
            }

            core::MigrationAssessment
            check_migrations(const core::PreparedMigration &prepared,
                             const core::MigrationReportSink &sink) const override {
                session_->check();
                auto selected =
                    std::dynamic_pointer_cast<const migration::Prepared<View>>(prepared.state());
                if (!selected || selected->endpoint != migration_endpoint() ||
                    selected->database_identity != session_->database->identity) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
                {
                    const std::lock_guard lock(session_->database->metadata);
                    require_idle_migration_endpoint_unlocked();
                }
                const auto captured_runner = selected->runner;
                return migration::assess<View>(
                    std::move(selected), sink, [&](const migration::PinnedView<View> &pin)
                        -> migration::PriorAssessmentReader<View> {
                        auto prior = std::make_shared<migration::ConversionCapture<View>>(
                            pin.view, session_->database->logical, pin.label,
                            captured_runner, core::MigrationMode::assessment, std::nullopt,
                            [view = pin.view](core::Uuid record, std::optional<core::Uuid> ending) {
                                return migration::resolve_stored_path(view, record, ending);
                            });
                        return [prior = std::move(prior)](core::Uuid record) {
                            return prior->projected(record);
                        };
                    });
            }

            void stage_schema_change(core::Uuid expected_attempt,
                                     const core::PreparedMigration &prepared,
                                     const core::MigrationAssessment &assessment) override {
                const auto selected =
                    std::dynamic_pointer_cast<const migration::Prepared<View>>(prepared.state());
                const auto checked = std::dynamic_pointer_cast<const migration::Assessment<View>>(
                    assessment.state());
                const auto require_attempt = [&]() -> Txn & {
                    auto &txn = transaction();
                    if (txn.attempt_id() != expected_attempt ||
                        endpoint_->transaction->publication) {
                        throw core::StateError(core::StateFault::migration_token_stale);
                    }
                    return txn;
                };
                auto &initial = require_attempt();
                if (!selected || !checked || checked->prepared != selected ||
                    selected->endpoint != migration_endpoint() ||
                    selected->publisher != unit_->id ||
                    selected->database_identity != session_->database->identity ||
                    selected->runner != migration_runner()) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
                const auto &source = migration::publication_detail::publisher_pin(*selected);
                if (initial.base_view().version() != source.topology.version) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
                if (!checked->complete()) {
                    throw core::StateError(core::StateFault::migration_scan_incomplete);
                }
                if (!checked->eligible()) {
                    throw core::StateError(core::StateFault::migration_token_stale);
                }
                attest_publication_runtime(*selected, *checked);
                auto &txn = require_attempt();
                const auto &committed = txn.base_view();
                auto authorities = session_->with_storage_admission([&] {
                    return session_->reserve_publication_units(
                        publication_units(selected->views, committed));
                });
                require_publication_pins(*selected, committed);
                const auto pending = txn.view();
                migration::require_publication_source(*selected, *checked, pending);
                for (const auto &[record, materialized] : endpoint_->transaction->materialized) {
                    (void)materialized;
                    if (schema::concept_is_a(pending, pending.concept_of(record),
                                             selected->normalized.subject_concept)) {
                        throw core::StateError(core::StateFault::migration_token_stale);
                    }
                }
                const auto next_change = committed.layers().front().change.next();
                const auto batch = migration::publication_batch(
                    *selected, *checked, pending, next_change, [&] { return session_->next(); });
                auto target = std::make_shared<const View>(committed.prospective_publication(
                    next_change, batch.instances, batch.slots, batch.stores));
                mutate_in(txn, endpoint_, [&](Txn &active) {
                    active.attach_migration_batch(batch.instances, batch.slots, batch.stores,
                                                  Txn::MigrationBatchKind::logical);
                });
                txn.set_staged_schema(std::move(target));
                endpoint_->transaction->publication.emplace(
                    PublicationSeal{checked, std::move(authorities), pending.pending(), txn.operation_count()});
            }

            core::Uuid concept_of(const core::Uuid &instance) const override {
                return current().concept_of(instance);
            }

            std::optional<core::Uuid> try_find_concept(std::string_view name) const override {
                const auto view = current();
                return read_index::derived_fact(view, view.derived_set(),
                                                read_index::DerivedSet::concepts_by_name(),
                                                std::string(name),
                                                [&] { return find_concept(view, name); });
            }

            static std::optional<core::Uuid> find_concept(const View &view,
                                                          std::string_view name) {
                for (const auto id : view.visible_concepts()) {
                    const auto value = view.try_get(id, "name");
                    if (value && value->is_string() && value->as_string() == name) {
                        return id;
                    }
                }
                return std::nullopt;
            }

            std::string concept_name(const core::Uuid &id) const override {
                const auto view = current();
                schema::detail::require_concept(view, id);
                const auto name = view.try_get(id, "name");
                if (!name || !name->is_string() || name->as_string().empty()) {
                    throw core::ValueError(core::ValueFault::wrong_value_kind);
                }
                return name->as_string();
            }

            core::Uuid create_instance(const core::Uuid &concept_id, std::string_view name,
                                       const std::vector<core::InitialProperty> &initial) override {
                (void)transaction();
                if (migration::is_metadata_concept(concept_id)) {
                    throw core::StateError(core::StateFault::immutable_migration_metadata);
                }
                const auto id = session_->next();
                mutate([&](Txn &txn) { create_current_record(txn, id, concept_id, name, initial); });
                return id;
            }

            core::Uuid
            create_property_definition(const core::Uuid &owner, std::string_view name,
                                       const std::vector<core::InitialProperty> &initial) override {
                (void)transaction();
                if (migration::is_metadata_concept(owner) ||
                    (owner == core::builtins::concept_id && name == migration::migration_head_property)) {
                    throw core::StateError(core::StateFault::immutable_migration_metadata);
                }
                return mutate([&](Txn &txn) {
                    const auto id = session_->next();
                    txn.create_property_definition(id, owner, name, initial);
                    return id;
                });
            }

            bool concept_is_a(const core::Uuid &id, const core::Uuid &ancestor) const override {
                return schema::concept_is_a(current(), id, ancestor);
            }

            std::optional<core::Value> try_get(const core::Uuid &instance,
                                               std::string_view property,
                                               const core::Key &key) const override {
                core::require_property_name(property);
                return read_record(instance, [&](const View &view) {
                    return view.try_get(instance, property, key);
                });
            }

            core::PropertyReading reading(const core::Uuid &instance,
                                          std::string_view property) const override {
                core::require_property_name(property);
                return read_record(instance, [&](const View &view) {
                    const auto definition =
                        schema::property_definition(view, view.concept_of(instance), property);
                    return core::PropertyReading{
                        view.try_get(instance, property),
                        definition ? std::optional(definition->definition) : std::nullopt,
                        definition ? definition->required : core::Required::optional,
                        definition ? definition->default_value : std::nullopt};
                });
            }

            void set(const core::Uuid &instance, std::string_view property, const core::Key &key,
                     const core::Value &value) override {
                (void)transaction();
                check_application_slot(instance, property, key);
                (void)ensure_migrated(instance);
                const auto original = writes_old_epoch(instance);
                mutate([&](Txn &txn) { txn.set({instance, std::string(property), key}, value, false, original); });
            }

            void move_map_entry(const core::Uuid &instance, std::string_view property,
                                const core::Key &key, const core::Value &value) override {
                (void)transaction();
                check_application_slot(instance, property, key);
                (void)ensure_migrated(instance);
                const auto original = writes_old_epoch(instance);
                mutate([&](Txn &txn) { txn.set({instance, std::string(property), key}, value, true, original); });
            }

            void remove(const core::Uuid &instance, std::string_view property,
                        const core::Key &key) override {
                (void)transaction();
                check_application_slot(instance, property, key);
                (void)ensure_migrated(instance);
                const auto original = writes_old_epoch(instance);
                mutate([&](Txn &txn) { txn.remove({instance, std::string(property), key}, original); });
            }

            bool writes_old_epoch(const core::Uuid &instance) const {
                const auto &open = *endpoint_->transaction;
                if (!open.publication) {
                    return false;
                }
                const auto view = open.logical->view();
                const auto subject = open.publication->assessed->prepared->normalized.subject_concept;
                return !schema::concept_is_a(view, view.concept_of(instance), subject);
            }

            std::vector<core::Key> keys(const core::Uuid &instance,
                                        std::string_view property) const override {
                core::require_property_name(property);
                return read_record(instance, [&](const View &view) {
                    return view.keys(instance, property);
                });
            }

            std::vector<core::Key> ordered_map_keys(const core::Uuid &instance,
                                                    std::string_view property) const override {
                return read_record(instance, [&](const View &view) {
                    return view.ordered_map_keys(instance, property);
                });
            }

            std::vector<core::PropertyDefinition>
            own_property_definitions(const core::Uuid &id) const override {
                return schema::own_property_definitions(current(), id);
            }

            std::vector<core::PropertyDefinition>
            all_property_definitions(const core::Uuid &id) const override {
                return schema::all_property_definitions(current(), id);
            }

            std::optional<core::PropertyDefinition>
            property_definition(const core::Uuid &id, std::string_view property) const override {
                return schema::property_definition(current(), id, property);
            }

            std::optional<core::Value> try_get_store(std::string_view property,
                                                     const core::Key &key) const override {
                session_->check();
                return !fixed_ && endpoint_->transaction
                           ? endpoint_->transaction->logical->try_get_store(property, key)
                           : current().try_get_store(property, key);
            }

            void set_store(std::string_view property, const core::Key &key,
                           const core::Value &value) override {
                (void)transaction();
                if (property == migration::applied_store_property) {
                    throw core::StateError(core::StateFault::immutable_migration_metadata);
                }
                mutate([&](Txn &txn) { txn.set_store(property, key, value); });
            }

            core::InstanceCursor instances_of(const core::Uuid &id) const override {
                const auto view = listing();
                return make_query_cursor(query_read(view), class_schema_for_query(view, id), id,
                                         std::nullopt, session_->guard());
            }

            core::InstanceCursor find(const core::Uuid &id,
                                      const core::Condition &condition,
                                      core::QueryOrder order) const override {
                const auto view = listing();
                return make_query_cursor(query_read(view), class_schema_for_query(view, id), id,
                                         condition, session_->guard(), std::move(order));
            }

            std::vector<core::Uuid> instance_ids(const core::Uuid &id) const override {
                return matching_instances(query_read(listing()), id, std::nullopt, session_->guard());
            }

            std::vector<core::Uuid> find_ids(const core::Uuid &id,
                                             const core::Condition &condition) const override {
                return matching_instances(query_read(listing()), id, condition, session_->guard());
            }

            std::optional<core::LayerChange>
            previous_transaction(core::ChangeNumber before) const override {
                const auto view = current();
                const auto frontier = view.layers().front();
                if (before > frontier.change) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                const auto get = lookup();
                (void)get({unit_->id, before});
                const auto raw = core::ChangeNumberCodec::to_external(before);
                if (raw <= 1) {
                    return std::nullopt;
                }
                const core::LayerChange previous{unit_->id,
                                                 core::ChangeNumberCodec::from_external(raw - 1)};
                (void)get(previous);
                return previous;
            }

            std::optional<core::LayerChange>
            next_transaction(core::ChangeNumber after) const override {
                const auto view = current();
                const auto frontier = view.layers().front();
                if (after > frontier.change) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                const auto get = lookup();
                (void)get({unit_->id, after});
                if (after == frontier.change) {
                    return std::nullopt;
                }
                const core::LayerChange next{unit_->id, after.next()};
                (void)get(next);
                return next;
            }

            // A path-local history entry is any creation or effective slot
            // write in that unit. It never needs the merged before/after
            // states used to decide visibility in an unqualified history.
            std::map<core::Uuid, core::LayerChange>
            local_changes(const std::set<core::Uuid> &instances,
                          const std::vector<core::Uuid> &path) const override {
                const auto graph = current().version().ancestor(path);
                const auto view = selected_view(graph);
                const auto &layer = view.layers().front();
                auto point = graph.layers().front();
                std::map<core::Uuid, core::LayerChange> result;
                std::set<core::Uuid> pending;
                for (const auto &instance : instances) {
                    if (!database_history_detail::concept_identity(view, instance)) {
                        continue;
                    }
                    std::optional<core::ChangeNumber> latest_write;
                    bool unstamped = false;
                    // Local writes, including removals, have an indexed slot in this snapshot.
                    Layout::for_slots(layer.storage, instance, std::nullopt,
                                      [&](const auto &, const auto &slot) {
                                          if (!slot.last_write) {
                                              unstamped = true;
                                          } else {
                                              latest_write = std::max(latest_write, slot.last_write);
                                          }
                                      });
                    if (latest_write && !unstamped) {
                        result.emplace(instance, core::LayerChange{point.handle, *latest_write});
                    } else if (unstamped || Layout::instance(layer.storage, instance)) {
                        // Creation without a stamped slot still needs its publication selector.
                        pending.insert(instance);
                    }
                }
                const auto remember = [&](const auto &instance) {
                    if (pending.erase(instance)) {
                        result.emplace(instance, point);
                    }
                };
                const auto get = lookup();
                while (!pending.empty() && point.change != core::ChangeNumber::before_first()) {
                    get(point)->visit_selectors(remember, [&](const auto &slot) {
                        remember(slot.instance);
                    });
                    point.change = database_history_detail::previous(point.change);
                }
                return result;
            }

            core::HistoryCursor instance_history(const core::Uuid &instance) const override {
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_instance_history(current(), lookup(), instance, guard), guard);
            }

            core::HistoryCursor property_history(const core::PropertyRef &property) const override {
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_property_history(current(), lookup(), property, guard), guard);
            }

            core::HistoryCursor instance_history(const core::Uuid &instance,
                                                 const core::Uuid &branch) const override {
                const auto graph = current().version().ancestor(branch);
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_instance_history(selected_view(graph), lookup(), instance, guard, true),
                    guard);
            }

            core::HistoryCursor
            instance_history(const core::Uuid &instance,
                             const std::vector<core::Uuid> &branch) const override {
                const auto graph = current().version().ancestor(branch);
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_instance_history(selected_view(graph), lookup(), instance, guard, true),
                    guard);
            }

            core::HistoryCursor property_history(const core::PropertyRef &property,
                                                 const core::Uuid &branch) const override {
                const auto graph = current().version().ancestor(branch);
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_property_history(selected_view(graph), lookup(), property, guard, true),
                    guard);
            }

            core::HistoryCursor
            property_history(const core::PropertyRef &property,
                             const std::vector<core::Uuid> &branch) const override {
                const auto graph = current().version().ancestor(branch);
                auto guard = session_->guard();
                return make_core_history_cursor(
                    make_property_history(selected_view(graph), lookup(), property, guard, true),
                    guard);
            }

            core::LayerChange last_change(const core::Uuid &instance) const override {
                return history_last_change(current(), lookup(), instance, session_->guard());
            }

            std::optional<core::LayerChange>
            change_before(const core::Uuid &instance,
                          const core::LayerChange &before) const override {
                return history_change_before(current(), lookup(), instance, before,
                                             session_->guard());
            }

            std::vector<core::LayerChange>
            changes_touching(const std::vector<core::PropertyRef> &selection) const override {
                return history_changes_touching(current(), lookup(), selection, session_->guard());
            }

            std::vector<core::PropertyRef>
            changed_properties(const core::LayerChange &change) const override {
                const auto point = selected_publication(change);
                using Metadata = UnitMetadata<Storage>;
                if (point->lazy_history) {
                    return Metadata::history_metadata(point->storage, Metadata::Lists::touched).touched;
                }
                return point->touched;
            }

            std::vector<core::Uuid>
            created_instances(const core::LayerChange &change) const override {
                const auto point = selected_publication(change);
                using Metadata = UnitMetadata<Storage>;
                if (point->lazy_history) {
                    return Metadata::history_metadata(point->storage, Metadata::Lists::creations).creations;
                }
                return point->creations;
            }

            std::shared_ptr<const Publication>
            selected_publication(const core::LayerChange &change) const {
                const auto view = current();
                const auto layer = std::ranges::find_if(view.layers(), [&](const auto &selected) {
                    return selected.handle == change.handle && selected.change >= change.change;
                });
                if (layer == view.layers().end()) {
                    throw core::KeyError(core::KeyFault::unknown_change);
                }
                return lookup()(change);
            }

            core::ChangeNumber
            merge_to_parent(const std::vector<core::PropertyRef> &selection) override {
                return lifecycle(
                    [&] { return session_->merge_unit(unit_, endpoint_, selection, false); });
            }

            core::ChangeNumber merge_all_to_parent() override {
                return lifecycle([&] { return session_->merge_unit(unit_, endpoint_, {}, true); });
            }

            core::ChangeNumber merge_to_parent(const std::vector<core::PropertyRef> &selection,
                                               const core::Handle &destination) override {
                return lifecycle([&] {
                    return session_->merge_unit(unit_, endpoint_, selection, false, &destination);
                });
            }

            core::ChangeNumber merge_all_to_parent(const core::Handle &destination) override {
                return lifecycle(
                    [&] { return session_->merge_unit(unit_, endpoint_, {}, true, &destination); });
            }

            auto lookup() const {
                return [database = session_->database](const core::LayerChange &coordinate) {
                    std::lock_guard lock(database->metadata);
                    const auto found = database->units.find(coordinate.handle);
                    if (found == database->units.end()) {
                        throw core::KeyError(core::KeyFault::unknown_change);
                    }
                    return database->checkpoint_unlocked(found->second, coordinate.change);
                };
            }
        };

        core::Handle handle(std::shared_ptr<Unit> unit, std::optional<View> fixed = {},
                            std::shared_ptr<core::MigrationRunner> runner = {}) {
            check_new_handle();
            return core::Handle(std::make_shared<Handle>(this->shared_from_this(), std::move(unit),
                                                         std::move(fixed), std::move(runner)));
        }

        void bootstrap_unit(const std::shared_ptr<Unit> &unit) {
            auto writer = begin_writer(unit);
            recover_if_needed(unit->id);
            LifecycleAttempt attempt(*this, unit->id, unit, core::ChangeNumber::first(), true);
            attempt.run([&] {
                const auto attempt_id = attempt.attempt;
                auto &durable = attempt.result;
                auto recording = journal.begin(unit->id, attempt_id);
                const auto base =
                    core::Version::compose({unit->id, core::ChangeNumber::before_first()});
                std::vector<core::Record> records{core::Records::begin(unit->id, base)};
                std::vector<core::ReplayDecision> decisions;
                std::vector<core::Uuid> identities;
                typename Txn::Prepared resolved;
                auto operation = core::OperationNumber::first();
                for (const auto &instance : core::builtins::instances()) {
                    std::map<std::string, std::uint64_t> ranks;
                    resolved.creations.push_back({instance.identity, instance.concept_identity});
                    identities.push_back(instance.identity);
                    records.push_back(
                        core::Records::create(instance.identity, instance.concept_identity));
                    decisions.push_back({operation, core::ReplayEffect::effective});
                    operation = operation.next();
                    database->drawn.insert(instance.identity);
                    for (const auto &property : instance.properties) {
                        core::PropertyRef slot{instance.identity, property.property, property.key};
                        std::optional<core::KeyedPlacement> position;
                        if (!slot.key.is_none()) {
                            const core::PlacementToken token{++ranks[slot.property], unit->id};
                            position = core::KeyedPlacement{token, core::MapPlacement{token, {}}};
                        }
                        resolved.writes.push_back({slot, property.value, position});
                        records.push_back(core::Records::set(slot, property.value, position));
                        decisions.push_back({operation, core::ReplayEffect::effective});
                        operation = operation.next();
                    }
                }
                resolved.change = core::ChangeNumber::first();
                resolved.body = core::Commits::make(
                    resolved.change, core::ChangeNumber::before_first(), decisions, identities);
                // Bootstrap's ordinary records establish state at change one, but
                // its touch metadata is omitted from history projections (ENG-122).
                auto publication =
                    std::make_shared<Publication>(Publication{unit->latest->storage,
                                                              *resolved.change,
                                                              {},
                                                              {},
                                                              {},
                                                              attempt_id,
                                                              recording.publication_bytes()});
                reserve_history(unit);
                try {
                    recording.add_batch(records);
                    Txn::apply(*writer, resolved);
                    Layout::publication(*writer, attempt_id, publication->prior);
                    record_metadata(*database, *writer, unit, *publication);
                    publication->storage = writer->commit(
                        [&] { observe(recording, *resolved.body, unit->id, attempt_id, durable); });
                    unit->latest = publication;
                    unit->history.push_back(publication);
                    database->outcomes.at({unit->id, attempt_id}) =
                        core::TransactionOutcome::committed(*resolved.change);
                } catch (...) {
                    publication_failed(unit, attempt_id, resolved.change, durable, true);
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                    throw;
                }
            });
        }

        core::Handle root(std::string_view name) {
            check();
            if (stale) {
                throw core::StateError(core::StateFault::stale_after_io_failure);
            }
            std::unique_lock lock(database->metadata);
            if (database->rebuilding) {
                throw core::StateError(core::StateFault::rebuilding);
            }
            const bool had_root = static_cast<bool>(database->root);
            if (!had_root) {
                if constexpr (requires { database->factory.lookup_root(name); }) {
                    if (auto storage = database->factory.lookup_root(name)) {
                        const auto latest = State::admission_view(*storage);
                        auto root = database->load_unlocked(std::move(*storage), latest);
                        database->root_name = root->label;
                        database->root = std::move(root);
                    }
                }
            }
            if (database->root) {
                if (database->root_name != name) {
                    throw core::KeyError(core::KeyFault::unknown_instance);
                }
                auto result = database->root;
                if (had_root) {
                    database->refresh_unlocked(result);
                }
                if (result->latest->change == core::ChangeNumber::before_first()) {
                    if constexpr (requires { database->factory.read_only(); }) {
                        if (database->factory.read_only()) {
                            throw core::StateError(core::StateFault::read_only);
                        }
                    }
                    bootstrap_unit(result);
                }
                lock.unlock();
                ready(result);
                return handle(result);
            }
            core::require_outside_migration_callback();
            if constexpr (requires { database->factory.read_only(); }) {
                if (database->factory.read_only()) {
                    throw core::StateError(core::StateFault::read_only);
                }
            }
            if constexpr (requires { database->factory.check_write(); }) {
                database->factory.check_write();
            }
            const auto id = [&] {
                if constexpr (requires { database->factory.root_uuid(); }) {
                    return database->factory.root_uuid();
                } else {
                    return database->logical;
                }
            }();
            {
                std::lock_guard source_lock(database->sources);
                database->drawn.insert(id);
            }
            std::shared_ptr<Unit> retry_unit;
            PrivateWriter retry_writer;
            if (const auto repair = repairs.find(id);
                repair != repairs.end() && repair->second.attempt) {
                retry_unit = repair->second.unit;
                if (!retry_unit) {
                    throw core::StateError(core::StateFault::rebuilding);
                }
                retry_writer.writer = begin_writer(retry_unit);
                recover_if_needed(id);
            }
            LifecycleAttempt attempt(*this, id, {}, std::nullopt, true);
            auto unit = attempt.run([&] {
                const auto attempt_id = attempt.attempt;
                auto &durable = attempt.result;
                auto unit = retry_unit
                                ? retry_unit
                                : std::make_shared<Unit>(
                                      id, make_storage(*database, {id, {}, std::string(name)}),
                                      std::string(name));
                attempt.affected = unit;
                auto writer =
                    retry_writer.writer ? std::move(retry_writer.writer) : begin_writer(unit);
                auto recording = journal.begin(id, attempt_id);
                recording.add(core::Records::root(id, name));
                const auto body =
                    core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
                auto publication =
                    std::make_shared<Publication>(Publication{unit->storage.latest(),
                                                              core::ChangeNumber::before_first(),
                                                              {},
                                                              {},
                                                              {},
                                                              attempt_id,
                                                              recording.publication_bytes()});
                Layout::publication(*writer, attempt_id, publication->prior);
                record_metadata(*database, *writer, unit, *publication);
                unit->history.reserve(1);
                database->units.emplace(id, unit);
                database->root_name = std::string(name);
                try {
                    publication->storage =
                        writer->commit([&] { observe(recording, body, id, attempt_id, durable); });
                    unit->latest = publication;
                    unit->history.push_back(publication);
                    database->outcomes.at({id, attempt_id}) = core::TransactionOutcome::committed();
                    database->root = unit;
                } catch (...) {
                    publication_failed(unit, attempt_id, std::nullopt, durable, true);
                    if (durable.durability == Durability::refused) {
                        database->units.erase(id);
                    } else {
                        unit->latest = publication;
                        database->root = unit;
                    }
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                    throw;
                }
                return unit;
            });
            bootstrap_unit(unit);
            lock.unlock();
            ready(unit);
            return handle(unit);
        }

        // Ask a lifecycle-aware provider for the short structural reservation
        // before taking writers. Include frozen graph nodes as well as the
        // smaller set of live layers needing writer exclusion.
        // Registration receives the relatives' writers this operation already
        // holds, so the provider never contends with its own authority.
        using HeldWriters = std::span<const PublicationHolds *const>;
        using RegisterIntent =
            std::function<void(core::Uuid, const core::Record &, HeldWriters)>;

        RegisterIntent reserve_structure(core::Uuid publisher,
                                         const std::vector<std::shared_ptr<Unit>> &sources) {
            if constexpr (requires { database->factory.structural_enabled(); }) {
                if (database->factory.structural_enabled()) {
                    std::set<core::Uuid> dependencies;
                    {
                        std::lock_guard lock(database->metadata);
                        for (const auto &source : sources) {
                            const auto graph =
                                View(database->capture_unlocked(source), database->identity).version();
                            for (size_t index = 0; index < graph.graph().nodes.size(); ++index) {
                                dependencies.insert(graph.layer(index).handle);
                            }
                        }
                    }
                    return database->factory.reserve_structure(publisher, dependencies);
                }
            }
            return {};
        }

        core::Handle
        child(const std::vector<std::pair<std::shared_ptr<Unit>, core::HandleMode>> &parents,
              std::shared_ptr<core::MigrationRunner> runner, base::TreeLayout layout) {
            check(true);
            if (!layout.valid()) {
                throw core::ValueError(core::ValueFault::invalid_tree_layout);
            }
            const auto &parent = parents.front().first;
            std::set<core::Uuid> reservation{parent->id};
            {
                std::lock_guard lock(database->metadata);
                for (const auto &[source, mode] : parents) {
                    if (source == parent && source->writer_open) {
                        throw core::StateError(core::StateFault::transaction_open);
                    }
                    database->refresh_unlocked(source);
                    if (source->closed) {
                        throw core::StateError(core::StateFault::closed_handle);
                    }
                    if (parents.size() > 1 && mode == core::HandleMode::overlay) {
                        reservation.insert(source->id);
                        const auto captured =
                            View(database->capture_unlocked(source), database->identity).version();
                        for (const auto index : capture::live_nodes(captured)) {
                            reservation.insert(captured.layer(index).handle);
                        }
                    }
                }
            }
            const std::vector<core::Uuid> units(reservation.begin(), reservation.end());
            RegisterIntent registration;
            if constexpr (requires { database->factory.structural_enabled(); }) {
                if (database->factory.structural_enabled()) {
                    std::vector<std::shared_ptr<Unit>> sources;
                    for (const auto &link : parents) {
                        sources.push_back(link.first);
                    }
                    registration = reserve_structure(parent->id, sources);
                }
            }
            auto admission = [&] {
                if constexpr (requires { database->factory.begin_birth(parent->id, units); }) {
                    return database->factory.begin_birth(parent->id, units);
                } else {
                    std::unique_ptr<typename Storage::Writer> owner;
                    std::vector<std::unique_ptr<PrivateWriter>> holds;
                    for (const auto id : units) {
                        auto writer = begin_writer(registered_unit(id));
                        if (id == parent->id) {
                            owner = std::move(writer);
                        } else {
                            auto hold = std::make_unique<PrivateWriter>();
                            hold->writer = std::move(writer);
                            holds.push_back(std::move(hold));
                        }
                    }
                    return std::pair{std::move(owner), std::move(holds)};
                }
            }();
            auto &parent_writer = admission.first;
            recover_if_needed(parent->id);
            const auto id = next();
            std::unique_lock lock(database->metadata);
            if (parent->closed) {
                throw core::StateError(core::StateFault::closed_handle);
            }
            LifecycleAttempt attempt(*this, parent->id, parent, std::nullopt, true);
            auto unit = attempt.run([&] {
                const auto attempt_id = attempt.attempt;
                auto &durable = attempt.result;
                std::vector<core::ParentLink> links;
                std::vector<Layer> base;
                for (const auto &[source, mode] : parents) {
                    auto layers = database->capture_unlocked(source);
                    if (source->closed) {
                        throw core::StateError(core::StateFault::closed_handle);
                    }
                    links.push_back({source->id, mode, *layers.front().capture});
                    if (base.empty()) {
                        base = std::move(layers);
                    }
                }
                const auto label =
                    parent->label + "." + std::to_string(parent->child_ids.size() + 1);
                UnitDefinition born{id, std::move(links), label};
                auto ancestors = database->birth_layers_unlocked(born);
                auto prospective = ancestors;
                // An unpublished root has no read-index lineage. Keep the prospective
                // schema read wholly detached until its owner adoption succeeds.
                for (auto &layer : prospective) {
                    layer.stamp = {};
                }
                prospective.insert(prospective.begin(), Layer{id,
                                                              core::ChangeNumber::before_first(),
                                                              base.front().storage.empty_model(),
                                                              {},
                                                              born.birth()});
                const View candidate(std::move(prospective), database->identity);
                if (parents.size() > 1) {
                    // Independently valid parents can compose an inheritance cycle,
                    // including when every edge is frozen. Refuse that candidate
                    // before recording the child or publishing owner adoption.
                    for (const auto concept_id : candidate.visible_concepts()) {
                        (void)schema::detail::ancestry(candidate, concept_id,
                                                      schema::detail::Purpose::candidate);
                    }
                }
                const auto conflicts = structural_conflicts(candidate);
                if (!conflicts.empty()) {
                    throw StructuralConflictError(conflicts.front());
                }
                const auto child_record = core::Records::child(id, born.links);
                if (registration) {
                    const std::array<const PublicationHolds *, 1> held_writers{&admission.second};
                    registration(attempt_id, child_record, held_writers);
                }
                auto unit =
                    std::make_shared<Unit>(id, make_storage(*database, born, layout), label);
                unit->parent = parent;
                unit->links = born.links;
                auto writer = unit->storage.begin();
                auto recording = journal.begin(parent->id, attempt_id);
                recording.add(child_record);
                const auto body = core::Commits::make(std::nullopt, base.front().change, {}, {});
                auto publication =
                    std::make_shared<Publication>(Publication{unit->storage.latest(),
                                                              core::ChangeNumber::before_first(),
                                                              ancestors,
                                                              {},
                                                              {},
                                                              std::nullopt,
                                                              {}});
                publication->capture = born.birth();
                record_metadata(*database, *writer, unit, *publication);
                auto parent_publication =
                    std::make_shared<Publication>(Publication{base.front().storage,
                                                              base.front().change,
                                                              {},
                                                              {},
                                                              {},
                                                              attempt_id,
                                                              recording.publication_bytes()});
                parent_publication->capture = *base.front().capture;
                parent_publication->base.assign(base.begin() + 1, base.end());
                Layout::publication(*parent_writer, attempt_id, parent_publication->prior);
                record_metadata(*database, *parent_writer, parent, *parent_publication, false,
                                definition(unit));
                parent->children.reserve(parent->children.size() + 1);
                parent->child_ids.reserve(parent->child_ids.size() + 1);
                unit->history.reserve(1);
                database->units.emplace(id, unit);
                try {
                    publication->storage = writer->commit();
                    parent_publication->storage = parent_writer->commit(
                        [&] { observe(recording, body, parent->id, attempt_id, durable); });
                    unit->latest = publication;
                    unit->history.push_back(publication);
                    parent->children.push_back(unit);
                    parent->child_ids.push_back(id);
                    parent->latest = parent_publication;
                    database->outcomes.at({parent->id, attempt_id}) =
                        core::TransactionOutcome::committed();
                } catch (...) {
                    publication_failed(parent, attempt_id, std::nullopt, durable, true);
                    database->units.erase(id);
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                    try {
                        parent_writer->abort();
                    } catch (...) {
                    }
                    throw;
                }
                return unit;
            });
            lock.unlock();
            ready(unit);
            return handle(unit, {}, std::move(runner));
        }

        void close_unit(const std::shared_ptr<Unit> &unit,
                        const std::shared_ptr<Endpoint> &endpoint) {
            check(true);
            {
                std::lock_guard lock(database->metadata);
                if (unit->closed) {
                    return;
                }
                if (unit->writer_open || endpoint->transaction) {
                    throw core::StateError(core::StateFault::transaction_open);
                }
                database->refresh_unlocked(unit);
                if (unit->closed) {
                    return;
                }
            }
            [[maybe_unused]] auto lifecycle = [&] {
                if constexpr (requires { database->factory.reserve_close(unit->id); }) {
                    return database->factory.reserve_close(unit->id);
                } else {
                    return nullptr;
                }
            }();
            auto writer = begin_writer(unit);
            {
                std::lock_guard lock(database->metadata);
                // Another owner may have closed the unit before we acquired its writer.
                database->refresh_unlocked(unit);
                if (unit->closed) {
                    return;
                }
            }
            prepare_failure_views();
            recover_if_needed(unit->id);
            const auto base = database->capture(unit);
            LifecycleAttempt attempt(*this, unit->id, unit, std::nullopt, false);
            attempt.run([&] {
                const auto attempt_id = attempt.attempt;
                auto &durable = attempt.result;
                auto recording = journal.begin(unit->id, attempt_id);
                recording.add(core::Records::close(unit->id));
                const auto body =
                    core::Commits::make(std::nullopt, base.layers().front().change, {}, {});
                auto publication =
                    std::make_shared<Publication>(Publication{base.layers().front().storage,
                                                              base.layers().front().change,
                                                              {},
                                                              {},
                                                              {},
                                                              attempt_id,
                                                              recording.publication_bytes()});
                publication->capture = unit->latest->capture;
                publication->base = unit->latest->base;
                prepare_publication(unit, publication);
                Layout::publication(*writer, attempt_id, publication->prior);
                record_metadata(*database, *writer, unit, *publication, true);
                try {
                    publication->storage = writer->commit(
                        [&] { observe(recording, body, unit->id, attempt_id, durable); });
                    install(unit, publication, PublicationKind::close);
                } catch (...) {
                    publication_failed(unit, attempt_id, std::nullopt, durable);
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                    throw;
                }
            });
        }

        struct MergeReader {
            View view;
            std::shared_ptr<Unit> unit;
            std::optional<core::Uuid> destination{};

            core::Uuid unit_uuid() const {
                return unit->id;
            }

            std::optional<core::Uuid> parent_uuid() const {
                if (destination) {
                    return destination;
                }
                const auto parent = unit->parent.lock();
                return parent ? std::optional(parent->id) : std::nullopt;
            }

            core::DatabaseIdentity database_identity() const {
                return view.database_identity();
            }

            bool fixed() const {
                return false;
            }

            bool closed() const {
                return unit->closed;
            }

            bool transaction_open() const {
                return unit->writer_open;
            }

            core::Uuid concept_of(core::Uuid id) const {
                return view.concept_of(id);
            }

            auto try_get(core::Uuid id, std::string_view name, const core::Key &key) const {
                return view.try_get(id, name, key);
            }

            auto keys(core::Uuid id, std::string_view name) const {
                return view.keys(id, name);
            }

            std::optional<core::MapPlacement> map_placement(const core::PropertyRef &slot) const {
                const auto binding = view.collection_definition(slot.instance, slot.property);
                return binding && binding->shape == "map" ? std::optional(view.map_placement(slot))
                                                           : std::nullopt;
            }

            auto own_creations() const {
                return view.own_creations();
            }

            auto own_slots(core::Uuid id) const {
                return view.own_slots(id);
            }

            template <class Visit> void for_each_own_slot(Visit &&visit) const {
                view.for_each_own_slot(std::forward<Visit>(visit));
            }

            auto visible_concepts() const {
                return view.visible_concepts();
            }
        };

        static std::vector<core::Uuid> merge_live_ancestors(const View &source,
                                                            const View &destination) {
            const auto child = source.layers().front().handle;
            const auto parent = destination.layers().front().handle;
            std::set<core::Uuid> units;
            for (const auto *view : {&source, &destination}) {
                const auto graph = view->version();
                for (const auto index : capture::live_nodes(graph)) {
                    const auto handle = graph.layer(index).handle;
                    if (handle != child && handle != parent) {
                        units.insert(handle);
                    }
                }
            }
            return {units.begin(), units.end()};
        }

        static void require_merge_capture(const View &expected, const View &observed) {
            const auto same_layer = [](const Layer &before, const Layer &after) {
                return before.handle == after.handle && before.change == after.change &&
                       before.storage.generation() == after.storage.generation();
            };
            if (!std::ranges::equal(expected.layers(), observed.layers(), same_layer)) {
                throw core::StateError(core::StateFault::migration_capture_changed);
            }
        }

        core::ChangeNumber merge_unit(const std::shared_ptr<Unit> &child,
                                      const std::shared_ptr<Endpoint> &endpoint,
                                      std::span<const core::PropertyRef> selection, bool all,
                                      const core::Handle *destination_handle = nullptr) {
            check(true);
            auto parent = child->parent.lock();
            if (destination_handle) {
                if (destination_handle->database() != database->identity ||
                    std::ranges::find(child->links, destination_handle->uuid(),
                                      &core::ParentLink::parent) == child->links.end()) {
                    throw core::ValueError(core::ValueFault::invalid_version);
                }
                if (destination_handle->pinning() != core::Pinning::live) {
                    throw core::StateError(core::StateFault::fixed_handle);
                }
                parent = registered_unit(destination_handle->uuid());
            } else if (child->links.size() > 1) {
                throw core::ValueError(core::ValueFault::invalid_version);
            }
            if (!parent) {
                throw core::StateError(core::StateFault::read_only);
            }
            {
                std::lock_guard lock(database->metadata);
                if (child->writer_open || parent->writer_open || endpoint->transaction) {
                    throw core::StateError(core::StateFault::transaction_open);
                }
                database->refresh_unlocked(child);
                database->refresh_unlocked(parent);
            }
            // Both authorities are held in UUID order. The source authority is
            // private and always abandoned; it never publishes or journals.
            RegisterIntent registration;
            if constexpr (requires { database->factory.structural_enabled(); }) {
                if (database->factory.structural_enabled()) {
                    registration = reserve_structure(parent->id, {child, parent});
                }
            }
            PrivateWriter source_authority, destination_authority;
            if (child->id < parent->id) {
                source_authority.writer = begin_writer(child);
                destination_authority.writer = begin_writer(parent);
            } else {
                destination_authority.writer = begin_writer(parent);
                source_authority.writer = begin_writer(child);
            }
            auto &writer = destination_authority.writer;
            recover_if_needed(parent->id);
            const auto source = database->capture(child);
            const auto destination = database->capture(parent);
            {
                std::lock_guard lock(database->metadata);
                if (child->closed || parent->closed) {
                    throw core::StateError(core::StateFault::closed_handle);
                }
            }
            const MergeReader from{source, child, parent->id}, to{destination, parent};
            MergePlan plan;
            std::vector<StoreDelta> stores;
            std::vector<std::pair<core::Uuid, core::MigrationRecordPatch>> merge_receipts;
            std::vector<core::Uuid> held{child->id, parent->id};
            std::shared_ptr<PublicationHolds> ancestor_writers;
            std::shared_ptr<core::MigrationRunner> source_runner, parent_runner;
            const bool migration_vocabulary = source.instance_origin(migration::migration_concept) ||
                                              destination.instance_origin(migration::migration_concept);
            if (migration_vocabulary) {
                auto ancestors = merge_live_ancestors(source, destination);
                ancestor_writers = reserve_publication_units(ancestors);
                held.insert(held.end(), ancestors.begin(), ancestors.end());
                require_merge_capture(source, database->capture(child));
                require_merge_capture(destination, database->capture(parent));
                {
                    std::lock_guard lock(database->metadata);
                    const auto receiving_endpoint = endpoints.find(parent->id);
                    source_runner = endpoint->migration_runner;
                    parent_runner = receiving_endpoint == endpoints.end()
                                        ? source_runner
                                        : receiving_endpoint->second->migration_runner;
                }
                std::set<core::Uuid> logical_owners;
                for (const auto &slot : selection) {
                    const auto origin = source.instance_origin(slot.instance);
                    if (origin && !destination.instance_origin(slot.instance) &&
                        migration::merge_detail::subject(source, origin->first)) {
                        logical_owners.insert(slot.instance);
                    }
                }
                auto effects = migration::prepare_migration_merge(
                    source, destination,
                    merge::detail::collect(from, to, selection, all, true, logical_owners), all,
                    database->logical, child->label, parent->label, source_runner, parent_runner,
                    [&] { return next(); }, selection);
                plan = std::move(effects.plan);
                stores = std::move(effects.stores);
                merge_receipts = std::move(effects.receipts);
                merge::validate(plan, to);
            } else {
                plan = all ? merge::plan_all(from, to)
                           : merge::plan_selected(from, to, selection);
            }
            const auto before = destination.layers().front().change;
            if (plan.empty() && stores.empty()) {
                writer->abort();
                return before;
            }
            std::vector<InstanceDelta> instances;
            std::vector<SlotDelta> slots;
            for (const auto &creation : plan.creates) {
                instances.push_back({creation.instance, creation.concept_id});
            }
            for (const auto &write : plan.writes) {
                slots.push_back({write.slot, write.value});
            }
            const auto prospective = destination.prospective_publication(before, instances, slots, stores);
            std::map<typename View::Collection, std::uint64_t> ranks;
            for (const auto &write : plan.writes) {
                if (write.transfer) {
                    auto &rank = ranks[{write.slot.instance, write.slot.property}];
                    rank = std::max(rank, write.transfer->token.rank);
                }
            }
            for (auto &write : plan.writes) {
                const auto &slot = write.slot;
                if (!write.value || slot.key.is_none() || write.intent) {
                    continue;
                }
                const auto binding = prospective.collection_definition(slot.instance, slot.property);
                const auto map = binding && binding->shape == "map";
                const auto previous = destination.resolve_slot(slot.instance, slot.property, slot.key);
                const auto prior_binding = destination.collection_definition(slot.instance, slot.property);
                const auto previous_position = previous.value && prior_binding && prior_binding->shape == "map"
                                                   ? std::optional(destination.map_placement(slot)) : std::nullopt;
                const auto transfer = map ? write.transfer : std::nullopt;
                if (previous.placement && (!transfer || transfer == previous_position)) {
                    write.placement = previous.placement;
                    if (map && !write.placement->authored) {
                        write.placement->authored = destination.inherited_map_fallback(slot, *write.placement);
                    }
                    continue;
                }
                auto &rank = ranks[{slot.instance, slot.property}];
                rank = std::max(rank, destination.high_water(slot.instance, slot.property));
                if (rank == std::numeric_limits<std::uint64_t>::max()) {
                    throw core::StateError(core::StateFault::number_exhausted);
                }
                const core::PlacementToken token{++rank, parent->id};
                auto position = transfer;
                if (!position && map) {
                    position = core::MapPlacement{token, {}};
                }
                write.placement = core::KeyedPlacement{token, position};
            }
            std::map<typename View::Collection, std::vector<MergeWrite *>> sequences;
            for (auto &write : plan.writes) {
                if (write.value && write.intent) {
                    sequences[{write.slot.instance, write.slot.property}].push_back(&write);
                }
            }
            for (auto &[address, writes] : sequences) {
                const auto &[instance, property] = address;
                auto &rank = ranks[address];
                rank = std::max(rank, destination.high_water(instance, property));
                const auto binding = destination.collection_definition(instance, property);
                std::ranges::sort(writes, {}, [](const auto *member) { return member->intent->sequence; });
                std::optional<core::PlacementToken> last;
                bool fresh_suffix = false;
                for (auto *write : writes) {
                    const auto raw = destination.resolve_slot(instance, property, write->slot.key);
                    if (!fresh_suffix && binding && binding->shape == "map" && raw.value && raw.placement) {
                        const auto placement = destination.map_placement(write->slot);
                        if (placement.recipe == write->intent->recipe && (!last || *last < placement.token)) {
                            write->placement = raw.placement;
                            last = placement.token;
                            continue;
                        }
                    }
                    fresh_suffix = true;
                    if (rank == std::numeric_limits<std::uint64_t>::max()) {
                        throw core::StateError(core::StateFault::number_exhausted);
                    }
                    const core::PlacementToken token{++rank, parent->id};
                    write->placement = core::KeyedPlacement{token, core::MapPlacement{token, write->intent->recipe}};
                }
            }
            slots.clear();
            for (const auto &write : plan.writes) {
                slots.push_back({write.slot, write.value, write.placement});
            }
            std::shared_ptr<PublicationHolds> schema_writers;
            std::vector<migration::PinnedView<View>> frontier;
            if (std::ranges::any_of(plan.creates, [](const auto &item) {
                    return item.concept_id == core::builtins::concept_id ||
                           item.concept_id == core::builtins::property_id;
                }) || std::ranges::any_of(plan.writes, [&](const auto &item) {
                    const auto origin = source.instance_origin(item.slot.instance);
                    return origin && (origin->first == core::builtins::concept_id ||
                                      origin->first == core::builtins::property_id);
                })) {
                const Handle receiving(this->shared_from_this(), parent);
                schema_writers = receiving.guard_direct_migration_tail(
                    destination, destination.prospective_publication(before, instances, slots, stores),
                    held, &frontier);
            }
            const auto change = before.next();
            const auto activations = plan_activations(destination, frontier, change, instances, slots, stores);
            if (!merge_receipts.empty()) {
                const auto final = destination.prospective_publication(change, instances, slots, stores)
                    .with_activations(activations.headers);
                for (const auto &[receipt, patch] : merge_receipts) {
                    const auto write = std::ranges::find_if(plan.writes, [&](const auto &entry) {
                        return entry.slot.instance == receipt && entry.slot.property == "writes_digest";
                    });
                    if (write == plan.writes.end()) {
                        throw base::Damaged(base::Damage::inconsistent, "missing merge receipt");
                    }
                    write->value = core::Value::string(migration::encoding::hex(
                        migration::ordered_patch_digest(final, patch)));
                }
                slots.clear();
                for (const auto &write : plan.writes) {
                    slots.push_back({write.slot, write.value, write.placement});
                }
            }
            LifecycleAttempt attempt(*this, parent->id, parent, change, false);
            return attempt.run([&] {
                const auto attempt_id = attempt.attempt;
                auto &durable = attempt.result;
                std::vector<core::Record> records{core::Records::merge(
                    child->id, parent->id, source.version(), destination.version())};
                if (registration) {
                    const std::array<const PublicationHolds *, 2> held_writers{
                        ancestor_writers.get(), schema_writers.get()};
                    registration(attempt_id, records.front(), held_writers);
                }
                auto recording = journal.begin(parent->id, attempt_id);
                std::vector<core::ReplayDecision> decisions;
                std::vector<core::Uuid> creations;
                auto operation = core::OperationNumber::first();
                for (const auto &creation : plan.creates) {
                    records.push_back(
                        core::Records::create(creation.instance, creation.concept_id));
                    creations.push_back(creation.instance);
                    decisions.push_back({operation, core::ReplayEffect::effective});
                    operation = operation.next();
                }
                for (const auto &write : plan.writes) {
                    records.push_back(write.value ? core::Records::set(write.slot, *write.value, write.placement)
                                                  : core::Records::remove(write.slot));
                    decisions.push_back({operation, core::ReplayEffect::effective});
                    operation = operation.next();
                }
                for (const auto &write : stores) {
                    records.push_back(core::Records::set_store(write.property, write.key, write.value));
                    decisions.push_back({operation, core::ReplayEffect::effective});
                    operation = operation.next();
                }
                const auto body = core::Commits::make(change, before, decisions, creations, activations.headers);
                if (activations.preserves_positions) {
                    require_replayable_carry(body);
                }
                auto publication =
                    std::make_shared<Publication>(Publication{destination.layers().front().storage,
                                                              change,
                                                              {},
                                                              {},
                                                              {},
                                                              attempt_id,
                                                              recording.publication_bytes()});
                publication->capture = capture::at_change(destination.version(), change);
                for (const auto &layer : source.layers()) {
                    capture::observe(publication->observations, {layer.handle, layer.change});
                    capture::observe(publication->observations,
                                     UnitMetadata<Storage>::frontier(layer.storage));
                }
                publication->base.assign(destination.layers().begin() + 1,
                                         destination.layers().end());
                prepare_publication(parent, publication);
                try {
                    try {
                        recording.add_batch(records);
                    } catch (const JournalError &error) {
                        durable = error.result();
                        throw;
                    }
                    const typename Txn::Prepared resolved{change, body, instances, slots, stores, activations.headers};
                    Txn::apply(*writer, resolved, &destination);
                    Layout::publication(*writer, attempt_id, publication->prior);
                    record_metadata(*database, *writer, parent, *publication, false, {},
                                    resolved.creations, resolved.writes);
                    publication->storage = writer->commit(
                        [&] { observe(recording, body, parent->id, attempt_id, durable); });
                    install(parent, publication, PublicationKind::numbered);
                    return change;
                } catch (...) {
                    publication_failed(parent, attempt_id, change, durable);
                    try {
                        writer->abort();
                    } catch (...) {
                    }
                    throw;
                }
            });
        }

        class Provider final : public core::StorageProvider<> {
            std::shared_ptr<Session> session_;

          public:
            explicit Provider(std::shared_ptr<Session> session) : session_(std::move(session)) {}

            ~Provider() override {
                session_->close_session();
            }

            core::Handle get_handle(std::string_view name) override {
                session_->check_new_handle();
                session_->prepare_failure_views();
                try {
                    return session_->with_storage_admission([&] { return session_->root(name); });
                } catch (const JournalError &error) {
                    session_->journal_failure(error);
                    throw;
                } catch (const core::CommitOutcomeUnknown &) {
                    session_->fail_session();
                    throw;
                }
            }

            core::TransactionOutcome transaction_outcome(const core::Uuid &handle,
                                                         const core::Uuid &attempt) const override {
                session_->check();
                if constexpr (requires { session_->journal.resolve(handle, attempt); }) {
                    return session_->journal.resolve(handle, attempt);
                }
                std::lock_guard lock(session_->database->metadata);
                const auto found = session_->database->outcomes.find({handle, attempt});
                return found == session_->database->outcomes.end()
                           ? core::TransactionOutcome::unknown()
                           : found->second;
            }
        };
    };

  public:
    enum class ReplayMode { fresh, catch_up };
    enum class ChildReplayPolicy { full, adoption_only };

    struct OrdinalMarkEncoding {
        base::Bytes operator()(JournalMark mark) const {
            base::Bytes bytes;
            model_detail::append_word(bytes, base::NumberAccess::raw(mark));
            return bytes;
        }
    };

    template <class MarkEncoding = OrdinalMarkEncoding> class BasicReplayReceiver {
        std::shared_ptr<State> state_;
        MarkEncoding marks_;
        ChildReplayPolicy children_;
        // Reuse only the last successfully published ordinary schema. A different
        // parent capture, metadata edit or interrupted publication forces a miss.
        std::shared_ptr<const Publication> verified_schema_;
        merge::detail::ReplaySchema replay_schema_;

        static void inconsistent() {
            throw base::Damaged(base::Damage::inconsistent, "replayed model state");
        }

      public:
        struct ImportHeader {
            ReplayKind kind;
            core::Uuid handle;
            core::Uuid transaction;
            base::Bytes before;
            std::optional<core::Version> base;
            std::optional<core::Version> source;
            std::optional<core::ChangeNumber> change;
            core::ChangeNumber after_change;
            std::vector<core::Uuid> creations;
            core::CommitBody commit;
            bool legacy_no_source_evidence = false;
        };

        struct Candidate {
            ImportHeader header;
            std::shared_ptr<Unit> unit{};
            std::shared_ptr<Unit> parent{};
            std::unique_ptr<typename Storage::Writer> writer{};
            std::optional<View> base{};
            std::vector<InstanceDelta> creations{};
            std::vector<SlotDelta> writes{};
            std::vector<StoreDelta> stores{};
            std::shared_ptr<const replay_detail::EffectDirectory> plain_stores{};
            bool lifecycle = false;
            bool published = false;
            std::unique_ptr<typename Storage::Writer> parent_writer{};
            bool registered_fresh = false;
            std::optional<UnitDefinition> child_definition{};
        };

      private:
        static void validate_replayed_migrations(const Candidate &candidate) {
            const auto &before = *candidate.base;
            // Consecutive slots of one instance share the same immutable origin.
            std::optional<core::Uuid> previous;
            std::optional<std::pair<core::Uuid, core::Uuid>> existing;
            const auto reserved_slot = [&](const SlotDelta &write) {
                const auto &slot = write.slot;
                if (previous != slot.instance) {
                    existing = before.instance_origin(slot.instance);
                    previous = slot.instance;
                }
                return (existing && migration::is_metadata_concept(existing->first)) ||
                       migration::is_vocabulary_record(slot.instance) ||
                       (existing && existing->first == core::builtins::concept_id &&
                        slot.property == migration::migration_head_property) ||
                       (slot.instance == core::builtins::concept_id && slot.property == "properties" &&
                        slot.key == core::Key::text(std::string(migration::migration_head_property)));
            };
            const auto reserved_store = [](const StoreDelta &write) {
                return write.property == migration::applied_store_property;
            };
            if (!std::ranges::any_of(candidate.creations, [](const auto &item) {
                    return migration::is_metadata_concept(item.concept_id) ||
                           migration::is_vocabulary_record(item.instance);
                }) &&
                !std::ranges::any_of(candidate.writes, reserved_slot) &&
                !std::ranges::any_of(candidate.stores, reserved_store)) {
                return;
            }
            if (!candidate.header.change) {
                inconsistent();
            }
            const auto after = before.prospective_publication(
                *candidate.header.change, candidate.creations, candidate.writes, candidate.stores);
            if (!migration::vocabulary_batch(after).instances.empty()) {
                inconsistent();
            }
            std::set<core::Uuid> created;
            std::set<core::Uuid> receipts;
            for (const auto &item : candidate.creations) {
                created.insert(item.instance);
            }
            for (const auto &write : candidate.writes) {
                if (!reserved_slot(write) || created.contains(write.slot.instance)) {
                    continue;
                }
                if (write.slot.property == migration::migration_head_property) {
                    const auto target = migration::migration_head(after, write.slot.instance);
                    if (target && created.contains(*target) &&
                        after.concept_of(*target) == migration::migration_concept) {
                        continue;
                    }
                }
                if (write.slot.instance == core::builtins::concept_id &&
                    write.slot.property == "properties" &&
                    !before.instance_origin(migration::migration_head_definition)) {
                    continue;
                }
                inconsistent();
            }
            for (const auto &item : candidate.creations) {
                if (item.concept_id == migration::migration_concept) {
                    const auto change = migration::read_transition(after, item.instance);
                    migration::validate_snapshot_view(
                        change.source, migration::pinned_version(before, change.source.anchor));
                    migration::validate_snapshot_view(change.target, after);
                    if (migration::migration_head(after, change.concept_id) != item.instance) {
                        inconsistent();
                    }
                } else if (item.concept_id == migration::migration_schema_concept) {
                    (void)migration::read_schema(after, item.instance);
                } else if (item.concept_id == migration::migration_applied_concept) {
                    const auto receipt = migration::read_receipt(after, item.instance);
                    const auto registered = migration::local_receipt(after, receipt.record,
                                                                      receipt.target_schema);
                    if (!registered || registered->id != receipt.id ||
                        receipt.owner != candidate.header.handle ||
                        (receipt.kind == migration::ReceiptKind::created &&
                         !created.contains(receipt.record))) {
                        inconsistent();
                    }
                    if (receipt.source_version) {
                        const auto transition = migration::read_transition(after, receipt.path.front());
                        const auto first = migration::receiving_step(transition, after);
                        if (migration::receiving_source(before, first.source).version() !=
                            *receipt.source_version) {
                            inconsistent();
                        }
                    } else {
                        const auto subject = migration::migration_subject(after, receipt.concept_id);
                        const auto head = subject ? migration::migration_head(after, *subject)
                                                  : std::nullopt;
                        if (!head ||
                            migration::receiving_step(migration::read_transition(after, *head), after)
                                    .target.id != receipt.target_schema) {
                            inconsistent();
                        }
                    }
                    receipts.insert(receipt.id);
                }
            }
            for (const auto &write : candidate.stores) {
                if (reserved_store(write) &&
                    (!write.value.is_reference() || !write.value.as_reference() ||
                     !receipts.contains(*write.value.as_reference()))) {
                    inconsistent();
                }
            }
        }

      public:
        explicit BasicReplayReceiver(BasicDatabase database, MarkEncoding marks = {},
                                     ReplayMode mode = ReplayMode::fresh,
                                     ChildReplayPolicy children = ChildReplayPolicy::full)
            : state_(std::move(database.state_)), marks_(std::move(marks)), children_(children) {
            std::lock_guard lock(state_->metadata);
            if (state_->rebuilding ||
                (mode == ReplayMode::fresh ? state_->root || !state_->units.empty()
                                           : !state_->root)) {
                inconsistent();
            }
            for (const auto &[id, unit] : state_->units) {
                (void)id;
                if (unit->writer_open) {
                    inconsistent();
                }
            }
            state_->rebuilder = std::this_thread::get_id();
            state_->rebuilding = true;
        }

        BasicReplayReceiver(BasicDatabase database, ReplayMode mode)
            : BasicReplayReceiver(std::move(database), MarkEncoding{}, mode) {}

        template <class Traits>
        void validate_source(std::span<const BasicChangeRecords<Traits>> changes) {
            if constexpr (requires { marks_.validate_source(changes); }) {
                marks_.validate_source(changes);
            } else {
                static_assert(std::same_as<typename Traits::mark_type, JournalMark>,
                              "opaque source marks require an assembly validation policy");
            }
        }

        template <class Mark>
        std::vector<core::LayerChange>
        required_dependencies(const BasicReplayHeader<Mark> &header) const {
            return replay_dependencies(header);
        }

        // Streaming input preflight can authorize a dependency produced by an
        // earlier eligible source unit that has not yet been applied. Witness
        // checks source evidence only; actual prepare still validates exact
        // current unit progression against the incrementally applied model.
        template <class Mark, class Witness>
        void validate_dependencies(const BasicReplayHeader<Mark> &header, Witness &&witness) const {
            std::vector<core::LayerChange> missing;
            {
                std::lock_guard lock(state_->metadata);
                for (const auto coordinate : required_dependencies(header)) {
                    const auto found = state_->units.find(coordinate.handle);
                    if (found == state_->units.end() ||
                        std::ranges::none_of(found->second->history, [&](const auto &publication) {
                            return publication->change == coordinate.change;
                        })) {
                        missing.push_back(coordinate);
                    }
                }
            }
            for (const auto coordinate : missing) {
                if (!std::invoke(witness, coordinate)) {
                    throw base::Damaged(base::Damage::missing, "replay dependency frontier");
                }
            }
        }

        template <class Mark>
        void validate_dependencies(const BasicReplayHeader<Mark> &header) const {
            validate_dependencies(header, [](const core::LayerChange &) { return false; });
        }

        template <class Mark> Candidate prepare(const BasicReplayHeader<Mark> &header) {
            if constexpr (requires { state_->factory.check_write(); }) {
                state_->factory.check_write();
            }
            Candidate candidate{ImportHeader{header.kind, header.handle, header.transaction,
                                             marks_(header.before), header.base, header.source,
                                             header.change, header.after_change, header.creations,
                                             header.commit, header.legacy_no_source_evidence}};
            if (header.kind == ReplayKind::root) {
                if (header.base || header.change) {
                    inconsistent();
                }
                if (!header.root_name) {
                    inconsistent();
                }
                const UnitDefinition definition{header.handle, {}, *header.root_name};
                if (state_->root) {
                    if (state_->root->id != header.handle ||
                        state_->root->recovery_attempt != header.transaction ||
                        !State::admission_view(state_->root->storage).empty()) {
                        inconsistent();
                    }
                    candidate.unit = state_->root;
                } else {
                    if (!state_->units.empty()) {
                        inconsistent();
                    }
                    candidate.unit = std::make_shared<Unit>(
                        header.handle, make_storage(*state_, definition), definition.label);
                }
            } else if (header.kind == ReplayKind::child) {
                if (state_->units.contains(header.handle) || !header.base || header.change) {
                    inconsistent();
                }
                const auto parent_id = header.base->layers().front().handle;
                candidate.parent = state_->ensure_unlocked(parent_id);
                if (candidate.parent->closed) {
                    inconsistent();
                }
                if (std::ranges::find(candidate.parent->child_ids, header.handle) !=
                    candidate.parent->child_ids.end()) {
                    inconsistent();
                }
                if (candidate.parent->latest->change != header.after_change ||
                    header.links.empty()) {
                    inconsistent();
                }
                candidate.base = state_->historical(candidate.parent, *header.base);
                const auto label = candidate.parent->label + "." +
                                   std::to_string(candidate.parent->child_ids.size() + 1);
                const UnitDefinition definition{header.handle, header.links, label};
                candidate.child_definition = definition;
                if (children_ == ChildReplayPolicy::full) {
                    for (const auto &link : header.links) {
                        const auto direct = state_->ensure_unlocked(link.parent);
                        (void)state_->historical(direct, link.capture);
                    }
                    candidate.unit = std::make_shared<Unit>(
                        header.handle, make_storage(*state_, definition), label);
                    candidate.unit->parent = candidate.parent;
                    candidate.unit->links = header.links;
                }
                candidate.parent_writer = candidate.parent->storage.begin();
            } else {
                candidate.unit = state_->ensure_unlocked(header.handle);
                if (candidate.unit->closed) {
                    inconsistent();
                }
                if (candidate.unit->latest->change != header.after_change) {
                    inconsistent();
                }
                if (header.kind == ReplayKind::close) {
                    if (header.change) {
                        inconsistent();
                    }
                    std::vector<Layer> layers{state_->stamped(candidate.unit->id,
                                                              candidate.unit->latest->change,
                                                              candidate.unit->latest->storage)};
                    // Close preserves the exact last checkpoint. Without its
                    // capture the raw stack would be interpreted as overlays,
                    // losing frozen edges and repeated ancestor occurrences.
                    layers.front().capture = *candidate.unit->latest->capture;
                    layers.insert(layers.end(), candidate.unit->latest->base.begin(),
                                  candidate.unit->latest->base.end());
                    candidate.base = View(std::move(layers), state_->identity);
                } else {
                    if (!header.change || !header.base) {
                        inconsistent();
                    }
                    candidate.base = state_->historical(candidate.unit, *header.base);
                }
                if (header.kind == ReplayKind::merge) {
                    if (!header.source) {
                        inconsistent();
                    }
                    if (!uses_plan_frontier()) {
                        const auto source =
                            state_->ensure_unlocked(header.source->layers().front().handle);
                        if (source->closed ||
                            std::ranges::find(source->links, candidate.unit->id,
                                              &core::ParentLink::parent) == source->links.end()) {
                            inconsistent();
                        }
                        (void)state_->historical(source, *header.source);
                    }
                }
            }
            if (candidate.unit) {
                candidate.writer = candidate.unit->storage.begin();
            }
            return candidate;
        }

        // Only for validated ordinary changes with no model, activation or
        // migration effects. Keep journal locations until the usual apply
        // point so opening and schema checks still precede physical writes.
        void defer_stores(Candidate &candidate,
                          std::shared_ptr<const replay_detail::EffectDirectory> stores) {
            candidate.plain_stores = std::move(stores);
        }

        void apply(Candidate &candidate, const core::Record &record,
                   std::optional<core::OperationNumber> operation) {
            const auto &wire = record.wire();
            if (wire.kind == core::RecordKind::Root) {
                if (candidate.header.kind != ReplayKind::root || operation || candidate.lifecycle) {
                    inconsistent();
                }
                candidate.unit->label = std::string(wire.root->name);
                candidate.lifecycle = true;
            } else if (wire.kind == core::RecordKind::Child) {
                if (candidate.header.kind != ReplayKind::child || operation ||
                    candidate.lifecycle || !candidate.child_definition ||
                    wire.child->links.empty() ||
                    core::RecordFields::uuid(wire.child->links.front().parent) !=
                        candidate.parent->id) {
                    inconsistent();
                }
                candidate.lifecycle = true;
            } else if (wire.kind == core::RecordKind::Close) {
                if (candidate.header.kind != ReplayKind::close || operation ||
                    candidate.lifecycle) {
                    inconsistent();
                }
                candidate.lifecycle = true;
            } else if (wire.kind == core::RecordKind::Create) {
                if (!operation) {
                    inconsistent();
                }
                candidate.creations.push_back({core::RecordFields::uuid(wire.create->instance),
                                               core::RecordFields::uuid(wire.create->concept_id)});
            } else if (wire.kind == core::RecordKind::Set) {
                if (!operation) {
                    inconsistent();
                }
                candidate.writes.push_back(
                    {{core::RecordFields::uuid(wire.set->instance), std::string(wire.set->property),
                      core::RecordFields::key(wire.set->key)},
                     core::RecordFields::value(wire.set->value),
                     core::RecordFields::keyed_placement(*wire.set)});
            } else if (wire.kind == core::RecordKind::Remove) {
                if (!operation) {
                    inconsistent();
                }
                candidate.writes.push_back({{core::RecordFields::uuid(wire.remove->instance),
                                             std::string(wire.remove->property),
                                             core::RecordFields::key(wire.remove->key)},
                                            std::nullopt});
            } else if (wire.kind == core::RecordKind::SetStore) {
                if (!operation) {
                    inconsistent();
                }
                candidate.stores.push_back({std::string(wire.set_store->property),
                                            core::RecordFields::key(wire.set_store->key),
                                            core::RecordFields::value(wire.set_store->value)});
            } else {
                inconsistent();
            }
        }

        bool uses_plan_frontier() const {
            return children_ == ChildReplayPolicy::adoption_only &&
                   requires(Factory &factory, const core::Version &source) {
                       factory.replay_frontier(source);
                   };
        }

        capture::Frontier source_frontier(const core::Version &source) const {
            if constexpr (requires { state_->factory.replay_frontier(source); }) {
                if (uses_plan_frontier()) {
                    return state_->factory.replay_frontier(source);
                }
            }
            capture::Frontier result;
            for (const auto &layer : state_->resolve_unlocked(source)) {
                capture::observe(result, {layer.handle, layer.change});
                capture::observe(result, UnitMetadata<Storage>::frontier(layer.storage));
            }
            return result;
        }

        void publish(Candidate &candidate) {
            const auto lifecycle = candidate.header.kind == ReplayKind::root ||
                                   candidate.header.kind == ReplayKind::child ||
                                   candidate.header.kind == ReplayKind::close;
            if (lifecycle != candidate.lifecycle) {
                inconsistent();
            }
            if (candidate.header.kind == ReplayKind::child &&
                children_ == ChildReplayPolicy::adoption_only) {
                if (!candidate.creations.empty() || !candidate.writes.empty() ||
                    !candidate.stores.empty()) {
                    inconsistent();
                }
                const auto &layers = candidate.base->layers();
                auto publication =
                    std::make_shared<Publication>(Publication{layers.front().storage,
                                                              layers.front().change,
                                                              {},
                                                              {},
                                                              {},
                                                              candidate.header.transaction,
                                                              candidate.header.before});
                publication->capture = candidate.base->version();
                publication->base.assign(layers.begin() + 1, layers.end());
                candidate.parent->child_ids.reserve(candidate.parent->child_ids.size() + 1);
                state_->outcomes.try_emplace(
                    std::pair{candidate.parent->id, candidate.header.transaction},
                    core::TransactionOutcome::unknown());
                Layout::publication(*candidate.parent_writer, candidate.header.transaction,
                                    candidate.header.before);
                record_metadata(*state_, *candidate.parent_writer, candidate.parent, *publication,
                                false, *candidate.child_definition);
                publication->storage = candidate.parent_writer->commit();
                candidate.parent->latest = publication;
                candidate.parent->child_ids.push_back(candidate.header.handle);
                state_->outcomes.at({candidate.parent->id, candidate.header.transaction}) =
                    core::TransactionOutcome::committed();
                {
                    std::lock_guard lock(state_->sources);
                    state_->drawn.insert(candidate.header.handle);
                    state_->drawn.insert(candidate.header.transaction);
                }
                candidate.published = true;
                return;
            }
            const auto &creation_ids = candidate.header.creations;
            if (!std::ranges::equal(candidate.creations, creation_ids, {}, &InstanceDelta::instance)) {
                inconsistent();
            }
            if (!lifecycle) {
                // Validation only reads the prospective values. Keep their
                // placement metadata and storage in the receiver until apply.
                struct ReplayView {
                    std::span<const InstanceDelta> creates;
                    std::span<const SlotDelta> writes;
                };
                const ReplayView plan{candidate.creations, candidate.writes};
                try {
                    if (candidate.header.kind == ReplayKind::transaction) {
                        if (!verified_schema_ || verified_schema_->capture != candidate.header.base) {
                            replay_schema_ = {};
                        }
                        verified_schema_.reset();
                        merge::validate_replayed_transaction(plan, *candidate.base, &replay_schema_);
                        validate_replayed_migrations(candidate);
                    } else {
                        merge::validate(plan, *candidate.base);
                        if (std::ranges::any_of(candidate.stores, [](const auto &store) {
                                return store.property != migration::applied_store_property;
                            })) {
                            inconsistent();
                        }
                        validate_replayed_migrations(candidate);
                    }
                } catch (const core::ValueError &) {
                    inconsistent();
                } catch (const core::KeyError &) {
                    inconsistent();
                }
            }
            const auto change = candidate.header.change.value_or(
                candidate.header.kind == ReplayKind::child ? core::ChangeNumber::before_first()
                                                           : candidate.header.after_change);
            std::vector<Layer> base;
            if (candidate.header.kind == ReplayKind::child) {
                base = state_->birth_layers_unlocked(*candidate.child_definition);
            } else if (candidate.base) {
                base.assign(candidate.base->layers().begin() + 1, candidate.base->layers().end());
            }
            auto latest = State::admission_view(candidate.unit->storage);
            auto publication =
                std::make_shared<Publication>(Publication{std::move(latest),
                                                          change,
                                                          std::move(base),
                                                          {},
                                                          {},
                                                          candidate.header.transaction,
                                                          candidate.header.before});
            if (candidate.header.kind == ReplayKind::child) {
                publication->attempt.reset();
                publication->prior.clear();
                publication->capture = candidate.child_definition->birth();
            } else if (candidate.base) {
                publication->capture = capture::at_change(candidate.base->version(), change);
            }
            if (candidate.header.source && !candidate.header.legacy_no_source_evidence) {
                capture::observe(publication->observations,
                                 source_frontier(*candidate.header.source));
            }
            reserve_history(candidate.unit);
            if (candidate.parent) {
                candidate.parent->children.reserve(candidate.parent->children.size() + 1);
                candidate.parent->child_ids.reserve(candidate.parent->child_ids.size() + 1);
            }
            const auto fresh = candidate.header.kind == ReplayKind::root ||
                               candidate.header.kind == ReplayKind::child;
            if (fresh) {
                candidate.registered_fresh =
                    state_->units.emplace(candidate.unit->id, candidate.unit).second;
            }
            const auto journal_owner =
                candidate.header.kind == ReplayKind::child ? candidate.parent : candidate.unit;
            state_->outcomes.try_emplace(std::pair{journal_owner->id, candidate.header.transaction},
                                         core::TransactionOutcome::unknown());
            // Register historical model identities without drawing new ones.
            state_->drawn.insert(candidate.unit->id);
            state_->drawn.insert(candidate.header.transaction);
            for (const auto id : creation_ids) {
                state_->drawn.insert(id);
            }
            using Apply = Transaction<Storage, typename NoJournal::Attempt>;
            typename Apply::Prepared resolved{candidate.header.change, candidate.header.commit,
                                              std::move(candidate.creations),
                                              std::move(candidate.writes),
                                              std::move(candidate.stores)};
            for (const auto &wire : candidate.header.commit.wire().map_activations) {
                auto activation = core::RecordFields::activation(wire);
                if (!candidate.base || activation.owner.handle != candidate.unit->id ||
                    activation.owner.change != change) {
                    inconsistent();
                }
                const auto selected = candidate.base->version();
                const auto &before = activation.before.layers();
                const auto at_owner = std::ranges::find(before, activation.owner.handle,
                                                        &core::LayerChange::handle);
                if (!std::ranges::equal(std::ranges::subrange(at_owner, before.end()), selected.layers())) {
                    inconsistent();
                }
                if (activation.scope == activation.owner.handle) {
                    const auto final = candidate.base->prospective_publication(change, resolved.creations,
                                                                                resolved.writes, resolved.store_writes);
                    if (final.map_binding(activation.instance, activation.property) != std::optional(activation.binding)) {
                        inconsistent();
                    }
                    const auto keys = final.keys(activation.instance, activation.property);
                    if (keys.size() != activation.entries.size()) {
                        inconsistent();
                    }
                    for (const auto &entry : activation.entries) {
                        const auto slot = final.resolve_slot(activation.instance, activation.property, entry.key);
                        if (!slot.value || !slot.placement || slot.placement->incarnation != entry.incarnation) {
                            inconsistent();
                        }
                    }
                }
                resolved.activations.push_back(std::move(activation));
            }
            std::map<typename View::Collection, bool> maps;
            const bool stable_schema =
                candidate.header.kind == ReplayKind::transaction && replay_schema_.verified;
            const auto map_schema_field = [](const auto &write) {
                const auto &name = write.slot.property;
                return name == "shape" || name == "value_type" || name == "target_concept" ||
                       name == "property_type" || name == "properties" || name == "extends";
            };
            if (candidate.base && std::ranges::any_of(resolved.writes, [&](const auto &write) {
                    return write.placement.has_value() || map_schema_field(write);
                })) {
                const auto final = candidate.base->prospective_publication(change, resolved.creations,
                    resolved.writes, resolved.store_writes).with_activations(resolved.activations);
                const bool check_activation = std::ranges::any_of(resolved.writes, [&](const auto &write) {
                    if (!map_schema_field(write)) {
                        return false;
                    }
                    const auto actual = final.concept_of(write.slot.instance);
                    return actual == core::builtins::concept_id || actual == core::builtins::property_id;
                });
                if (check_activation) {
                    for (const auto &[instance, property] : final.keyed_collections()) {
                        if (!final.activation_binding(*candidate.base, instance, property) ||
                            !final.needs_map_activation_rows(*candidate.base, instance, property)) {
                            continue;
                        }
                        const auto owner = candidate.unit->id;
                        if (std::ranges::none_of(resolved.activations, [&](const auto &activation) {
                                return activation.scope == owner && activation.instance == instance &&
                                       activation.property == property;
                            })) {
                            inconsistent();
                        }
                    }
                }
                // The shape belongs to the collection, not the individual key.
                // For ordinary writes against unchanged metadata, validation
                // already resolved the exact definition on this capture.
                const auto is_map = [&](const core::PropertyRef &slot) {
                    if (stable_schema) {
                        const auto type = final.concept_of(slot.instance);
                        const auto &definitions = replay_schema_.definitions;
                        const auto found = definitions.find({type, slot.property});
                        if (found != definitions.end()) {
                            return found->second.definition->shape == "map";
                        }
                    }
                    const auto binding = final.collection_definition(slot.instance, slot.property);
                    return binding && binding->shape == "map";
                };
                for (const auto &write : resolved.writes) {
                    if (!write.value || !write.placement) {
                        continue;
                    }
                    const auto &slot = write.slot;
                    const auto [item, inserted] = maps.try_emplace({slot.instance, slot.property});
                    if (inserted) {
                        item->second = is_map(slot);
                    }
                    if (item->second) {
                        (void)final.map_placement(slot);
                    }
                }
            }
            // A schema edit may give the baseline a different shape from the final view.
            if (!stable_schema) {
                maps.clear();
            }
            Apply::apply(*candidate.writer, resolved, candidate.base ? &*candidate.base : nullptr,
                         true, maps);
            if (candidate.plain_stores) {
                candidate.plain_stores->visit({}, [&](const core::Record &record, auto) {
                    const auto &row = *record.wire().set_store;
                    Layout::write_store(*candidate.writer, row.property,
                                        core::RecordFields::key(row.key),
                                        core::RecordFields::value(row.value));
                });
                candidate.plain_stores.reset();
            }
            if (publication->attempt) {
                Layout::publication(*candidate.writer, *publication->attempt, publication->prior);
            }
            // ENG-122 omits bootstrap selectors from history projections.
            if (candidate.unit->parent.expired() && change == core::ChangeNumber::first()) {
                record_metadata(*state_, *candidate.writer, candidate.unit, *publication,
                                candidate.header.kind == ReplayKind::close);
            } else {
                record_metadata(*state_, *candidate.writer, candidate.unit, *publication,
                                candidate.header.kind == ReplayKind::close, {},
                                resolved.creations, resolved.writes);
            }
            std::shared_ptr<Publication> parent_publication;
            if (candidate.parent) {
                const auto layers = candidate.base->layers();
                parent_publication =
                    std::make_shared<Publication>(Publication{layers.front().storage,
                                                              layers.front().change,
                                                              {},
                                                              {},
                                                              {},
                                                              candidate.header.transaction,
                                                              candidate.header.before});
                parent_publication->capture = candidate.base->version();
                parent_publication->base.assign(layers.begin() + 1, layers.end());
                Layout::publication(*candidate.parent_writer, candidate.header.transaction,
                                    candidate.header.before);
                record_metadata(*state_, *candidate.parent_writer, candidate.parent,
                                *parent_publication, false, *candidate.child_definition);
            }
            publication->storage = candidate.writer->commit();
            if (parent_publication) {
                parent_publication->storage = candidate.parent_writer->commit();
                candidate.parent->latest = parent_publication;
            }
            candidate.unit->latest = publication;
            if (candidate.unit->recovery_attempt == candidate.header.transaction) {
                candidate.unit->recovery_attempt.reset();
            }
            if (candidate.unit->recovery_change &&
                publication->change >= *candidate.unit->recovery_change) {
                candidate.unit->recovery_change.reset();
            }
            if (candidate.header.kind != ReplayKind::close) {
                candidate.unit->history.push_back(publication);
            }
            if (candidate.header.kind == ReplayKind::root) {
                state_->root = candidate.unit;
                state_->root_name = candidate.unit->label;
            }
            if (candidate.header.kind == ReplayKind::child) {
                candidate.parent->children.push_back(candidate.unit);
                candidate.parent->child_ids.push_back(candidate.unit->id);
            }
            if (candidate.header.kind == ReplayKind::close) {
                candidate.unit->closed = true;
            }
            state_->outcomes.at({journal_owner->id, candidate.header.transaction}) =
                core::TransactionOutcome::committed(candidate.header.change);
            if (candidate.header.kind == ReplayKind::transaction && replay_schema_.verified) {
                verified_schema_ = publication;
            } else {
                verified_schema_.reset();
            }
            candidate.published = true;
        }

        void abort(Candidate &candidate) noexcept {
            if (!candidate.published && candidate.writer) {
                try {
                    candidate.writer->abort();
                } catch (...) {
                }
            }
            if (!candidate.published && candidate.parent_writer) {
                try {
                    candidate.parent_writer->abort();
                } catch (...) {
                }
            }
            if (!candidate.published && candidate.registered_fresh) {
                state_->units.erase(candidate.unit->id);
            }
        }

        void initialize_required_unit(const UnitDefinition &unit_definition) {
            if constexpr (requires { state_->factory.check_write(); }) {
                state_->factory.check_write();
            }
            if (unit_definition.links.empty() || state_->units.contains(unit_definition.id)) {
                inconsistent();
            }
            const auto parent = state_->ensure_unlocked(*unit_definition.owner());
            const auto place = std::ranges::find(parent->child_ids, unit_definition.id);
            if (place == parent->child_ids.end()) {
                inconsistent();
            }
            const auto ordinal =
                static_cast<std::uint64_t>(std::distance(parent->child_ids.begin(), place)) + 1;
            if (unit_definition.label != parent->label + "." + std::to_string(ordinal)) {
                inconsistent();
            }
            const auto registered = UnitMetadata<Storage>::child_definition(parent->latest->storage,
                                                                            unit_definition.id);
            if (!registered || *registered != unit_definition) {
                inconsistent();
            }
            for (const auto &link : unit_definition.links) {
                (void)state_->historical(state_->ensure_unlocked(link.parent), link.capture);
            }
            auto layers = state_->birth_layers_unlocked(unit_definition);
            auto unit = std::make_shared<Unit>(
                unit_definition.id, make_storage(*state_, unit_definition), unit_definition.label);
            unit->parent = parent;
            unit->links = unit_definition.links;
            auto writer = unit->storage.begin();
            auto publication =
                std::make_shared<Publication>(Publication{State::admission_view(unit->storage),
                                                          core::ChangeNumber::before_first(),
                                                          std::move(layers),
                                                          {},
                                                          {},
                                                          {},
                                                          {}});
            publication->capture = unit_definition.birth();
            unit->history.reserve(1);
            parent->children.reserve(parent->children.size() + 1);
            state_->units.emplace(unit->id, unit);
            try {
                record_metadata(*state_, *writer, unit, *publication);
                publication->storage = writer->commit();
                unit->latest = publication;
                unit->history.push_back(publication);
                parent->children.push_back(unit);
            } catch (...) {
                state_->units.erase(unit->id);
                try {
                    writer->abort();
                } catch (...) {
                }
                throw;
            }
        }

        BasicDatabase finish() {
            if (!state_->root) {
                inconsistent();
            }
            if (state_->root->latest->change != core::ChangeNumber::before_first()) {
                const auto baseline = state_->historical(state_->root, core::ChangeNumber::first());
                try {
                    if (baseline.concept_of(core::builtins::concept_id) !=
                            core::builtins::concept_id ||
                        baseline.concept_of(core::builtins::property_id) !=
                            core::builtins::concept_id) {
                        inconsistent();
                    }
                    const std::vector<core::Uuid> concepts{core::builtins::concept_id,
                                                           core::builtins::property_id};
                    schema::validate_schema(baseline, concepts);
                } catch (const core::KeyError &) {
                    inconsistent();
                } catch (const core::ValueError &) {
                    inconsistent();
                }
                if constexpr (requires(const UnitDefinition &definition,
                                       const typename Storage::View &view) {
                                  state_->factory.ready(definition, view);
                              }) {
                    try {
                        for (const auto &[id, unit] : state_->units) {
                            (void)id;
                            state_->factory.ready(definition(unit), unit->latest->storage);
                        }
                    } catch (...) {
                        const auto cause = std::current_exception();
                        if constexpr (requires { state_->factory.mark_stale(); }) {
                            try {
                                state_->factory.mark_stale();
                            } catch (...) {
                            }
                        }
                        if constexpr (requires { state_->factory.retire_writing(); }) {
                            state_->factory.retire_writing();
                        }
                        throw JournalError(
                            JournalPhase::commit,
                            {Durability::confirmed, JournalFailure::ordinary, cause, {}});
                    }
                }
            }
            for (const auto &[id, unit] : state_->units) {
                (void)id;
                unit->recovery_attempt.reset();
                unit->recovery_change.reset();
            }
            state_->rebuilding = false;
            return BasicDatabase(state_);
        }
    };

    using ReplayReceiver = BasicReplayReceiver<>;

    BasicDatabase(core::Uuid logical_uuid, Factory factory)
        : state_(std::make_shared<State>(logical_uuid, std::move(factory))) {
        State::connect_read_index(state_);
    }

    // Provider-only eviction after lifecycle fencing. Keep child_ids and
    // archived birth order intact. New lookups must go through the fenced
    // factory, while existing views retain the exact resources they captured.
    void drain_unit(core::Uuid id) requires requires(Factory &factory) { factory.drain(id); } {
        std::shared_ptr<Unit> retired;
        {
            std::lock_guard held(state_->metadata);
            const auto found = state_->units.find(id);
            if (found != state_->units.end()) {
                retired = found->second;
                if (retired == state_->root || retired->writer_open || retired->recovery_attempt ||
                    !retired->children.empty()) {
                    throw core::WriterBusy(id);
                }
            }
            state_->factory.drain(id);
            state_->draining.insert(id);
            if (retired) {
                for (const auto &drop : retired->drop_failure_views) {
                    drop();
                }
                if (auto parent = retired->parent.lock()) {
                    std::erase(parent->children, retired);
                }
                state_->units.erase(found);
            }
        }
    }

    // The open database's read index: its switch and counters, for tests,
    // benchmarks and the bindings that report them.
    read_index::ReadIndex &read_index() const noexcept {
        return *state_->read_index;
    }

    // The same index, for an assembly that hands it to a binding and may be
    // asked about it after this object has been moved from.
    std::shared_ptr<read_index::ReadIndex> read_index_owner() const noexcept {
        return state_->read_index;
    }

    StructuralAudit audit_structural_bindings(const std::vector<core::Uuid> &scope = {}) const {
        StructuralAudit result;
        result.scope = scope;
        std::lock_guard lock(state_->metadata);
        const auto catalog = state_->catalog_unlocked(&result.missing);
        if (scope.empty()) {
            for (const auto &[id, evidence] : catalog) {
                (void)evidence;
                result.scope.push_back(id);
            }
            result.scope.insert(result.scope.end(), result.missing.begin(), result.missing.end());
        } else {
            std::erase_if(result.missing, [&](core::Uuid id) {
                return std::ranges::find(scope,id) == scope.end();
            });
        }
        for (const auto id : result.scope) {
            if (std::ranges::find(result.missing, id) != result.missing.end()) {
                continue;
            }
            try {
                const auto view = state_->evidence_view(catalog, id);
                result.captures.push_back(view.version());
                const auto findings = structural_conflicts(view);
                result.conflicts.insert(result.conflicts.end(), findings.begin(), findings.end());
            } catch (const std::bad_alloc &) {
                throw;
            } catch (const std::exception &) {
                result.missing.push_back(id);
            }
        }
        return result;
    }

    core::Uuid uuid() const noexcept {
        return state_->logical;
    }

    // The binding may supply the checked view it captured while admitting root.
    void adopt(Storage root, std::optional<typename Storage::View> captured = {}) const {
        std::lock_guard lock(state_->metadata);
        if (state_->root || !state_->units.empty() || state_->rebuilding) {
            throw core::StateError(core::StateFault::read_only);
        }
        const auto latest = captured ? std::move(*captured) : State::admission_view(root);
        auto unit = state_->load_unlocked(std::move(root), latest);
        state_->root_name = unit->label;
        state_->root = std::move(unit);
        for (const auto &instance : core::builtins::instances()) {
            state_->drawn.insert(instance.identity);
        }
    }

    void ensure_required_unit(core::Uuid id) const {
        std::lock_guard lock(state_->metadata);
        (void)state_->ensure_unlocked(id);
    }

    void adopt_required(core::Uuid id) const {
        ensure_required_unit(id);
    }

  private:
    template <base::UuidSource Uuids, class Journal = NoJournal>
    auto make_session(Uuids uuids, Journal journal,
                      std::shared_ptr<const core::ViewGuard> process_guard = {}) const {
        {
            std::lock_guard lock(state_->metadata);
            if (state_->rebuilding) {
                throw core::StateError(core::StateFault::rebuilding);
            }
        }
        if (!process_guard) {
            process_guard = std::make_shared<const NullGuard>();
        }
        process_guard->check();
        using S = Session<Uuids, Journal>;
        return std::make_shared<S>(state_, std::move(uuids), std::move(journal),
                                   std::move(process_guard));
    }

  public:
    template <base::UuidSource Uuids, class Journal = NoJournal>
    std::unique_ptr<core::Storage>
    open(Uuids uuids, Journal journal = {},
         std::shared_ptr<const core::ViewGuard> process_guard = {}) const {
        auto session = make_session(std::move(uuids), std::move(journal), std::move(process_guard));
        auto provider =
            std::make_shared<typename Session<Uuids, Journal>::Provider>(std::move(session));
        return std::make_unique<core::Storage>(std::move(provider));
    }
};
} // namespace gyldan::engine
