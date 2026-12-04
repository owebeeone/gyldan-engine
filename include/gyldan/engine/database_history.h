// History over actual ModelView/UnitStorage publications. Checkpoints contain
// roots and touched selectors; values remain in the indexed storage snapshots.
#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/engine/history.h>
#include <gyldan/engine/capture/temporal.h>
#include <gyldan/engine/model_view.h>

namespace gyldan::engine {
struct DatabaseHistorySelection {
    std::optional<core::Uuid> instance;
    std::vector<core::PropertyRef> properties;
    bool local_only = false;
};

namespace database_history_detail {
inline void check(const std::shared_ptr<const core::ViewGuard> &guard) {
    if (guard) {
        guard->check();
    }
}

inline core::ChangeNumber previous(core::ChangeNumber value) {
    const auto raw = core::ChangeNumberCodec::to_external(value);
    if (raw == 0) {
        throw core::KeyError(core::KeyFault::unknown_change);
    }
    return core::ChangeNumberCodec::from_external(raw - 1);
}

template <class View>
std::optional<core::Uuid> concept_identity(const View &view, core::Uuid instance) {
    try {
        return view.concept_of(instance);
    } catch (const core::KeyError &error) {
        if (error.reason() == core::KeyFault::unknown_instance) {
            return std::nullopt;
        }
        throw;
    }
}
} // namespace database_history_detail

template <class Storage> class DatabaseHistoryItem {
  public:
    using View = ModelView<Storage>;

    DatabaseHistoryItem(View view, std::vector<core::LayerChange> coordinates,
                        DatabaseHistorySelection selection,
                        std::shared_ptr<const core::ViewGuard> guard)
        : view_(std::move(view)), coordinates_(std::move(coordinates)),
          selection_(std::move(selection)), guard_(std::move(guard)) {}

    core::Version version() const {
        check();
        return view_.version();
    }

    core::ViewIdentity view_identity() const {
        check();
        return view_.view_identity();
    }

    core::Uuid instance_uuid() const {
        check();
        if (selection_.instance) {
            return *selection_.instance;
        }
        if (selection_.properties.size() == 1) {
            return selection_.properties.front().instance;
        }
        throw core::StateError(core::StateFault::invalid_cursor);
    }

    bool present() const {
        check();
        return selection_.instance
                   ? database_history_detail::concept_identity(view_, *selection_.instance)
                         .has_value()
                   : value().has_value();
    }

    core::Uuid concept_uuid() const {
        check();
        return view_.concept_of(instance_uuid());
    }

    std::optional<core::Value> try_get(std::string_view property,
                                       const core::Key &key = core::Key::none()) const {
        check();
        return view_.try_get(instance_uuid(), property, key);
    }

    std::vector<core::Key> keys(std::string_view property) const {
        check();
        return view_.keys(instance_uuid(), property);
    }

    core::PropertyReading reading(std::string_view property) const {
        check();
        const auto instance = instance_uuid();
        const auto definition =
            schema::property_definition(view_, view_.concept_of(instance), property);
        return {view_.try_get(instance, property),
                definition ? std::optional(definition->definition) : std::nullopt,
                definition ? definition->required : core::Required::optional,
                definition ? definition->default_value : std::nullopt};
    }

    // Exact-slot property cursor access. Null is a present Value, not absence.
    std::optional<core::Value> value() const {
        check();
        if (selection_.instance || selection_.properties.size() != 1) {
            throw core::StateError(core::StateFault::invalid_cursor);
        }
        return read(selection_.properties.front());
    }

  private:
    template <class, class> friend class DatabaseHistoryReader;

    void check() const {
        database_history_detail::check(guard_);
    }

    std::optional<core::Value> read(const core::PropertyRef &slot) const {
        if (!database_history_detail::concept_identity(view_, slot.instance)) {
            return std::nullopt;
        }
        return view_.try_get(slot.instance, slot.property, slot.key);
    }

    View view_;
    std::vector<core::LayerChange> coordinates_;
    DatabaseHistorySelection selection_;
    std::shared_ptr<const core::ViewGuard> guard_;
};

template <class Storage> struct DatabaseHistoryTraits {
    using coordinate_type = core::LayerChange;
    using source_change_type = core::LayerChange;
    using item_state_type = DatabaseHistoryItem<Storage>;
    using selector_type = DatabaseHistorySelection;

    static bool same_layer(const coordinate_type &a, const coordinate_type &b) {
        return a.handle == b.handle;
    }

    static bool less(const coordinate_type &a, const coordinate_type &b) {
        return a.change < b.change;
    }

    static bool is_initial(const coordinate_type &coordinate) {
        return coordinate.change == core::ChangeNumber::before_first();
    }

    static coordinate_type initial_for(const coordinate_type &coordinate) {
        return {coordinate.handle, core::ChangeNumber::before_first()};
    }
};

// Lookup is an owning copyable callable:
//   lookup(LayerChange) -> shared_ptr<const Publication>.
// Publication supplies storage, change, base(vector<ModelView::Layer>),
// creations(vector<Uuid>), touched(vector<PropertyRef>). Numbered checkpoints
// are contiguous; initial zero is retained but emits no synthetic history.
// Adopted roots may instead provide history_metadata()->{creations,touched};
// optional lazy_history==false selects the live vectors directly. Lazy results
// are cached as selectors only inside this capture, never as model Values.
// The callback must retain/pin the history owner; it may observe later appended
// immutable publications since traversal never exceeds its captured frontier.
template <class Storage, class Lookup> class DatabaseHistoryReader {
  public:
    using View = ModelView<Storage>;
    using Traits = DatabaseHistoryTraits<Storage>;
    using Coordinate = core::LayerChange;
    using Checkpoint = HistoryCheckpoint<Traits>;
    using Item = DatabaseHistoryItem<Storage>;

    class Capture {
      public:
        Capture(View view, Lookup lookup, DatabaseHistorySelection selection,
                std::shared_ptr<const core::ViewGuard> guard)
            : view_(std::move(view)), lookup_(std::move(lookup)), selection_(std::move(selection)),
              guard_(std::move(guard)) {
            for (const auto &layer : view_.layers()) {
                const auto prior = std::ranges::find(frontier_, layer.handle, &Coordinate::handle);
                if (prior == frontier_.end()) {
                    frontier_.push_back({layer.handle, layer.change});
                } else {
                    prior->change = std::max(prior->change, layer.change);
                }
            }
        }

        bool receiver_bound() const {
            return view_.layers().front().capture.has_value();
        }

        struct ReceiverStep {
            Coordinate source;
            Item state;
            bool visible;
            bool first;
        };

        const std::vector<ReceiverStep> &receiver_steps() const {
            check();
            std::call_once(order_->once, [&] {
                const auto timeline = capture::temporal_steps(
                    view_.version(),
                    [&](const auto &coordinate) {
                        return UnitMetadata<Storage>::frontier(get(coordinate)->storage);
                    },
                    [&](const auto &coordinate) {
                        return UnitMetadata<Storage>::require(get(coordinate)->storage).version();
                    });
                std::vector<ReceiverStep> steps;
                std::set<capture::EventKey> emitted;
                for (const auto &step : timeline) {
                    auto before = graph_state(step.before);
                    auto after = graph_state(step.after);
                    const capture::EventKey source{step.source.handle, step.source.change};
                    const bool visible = touches(checkpoint(step.source)) &&
                                         !equivalent_source(before, after, step.source) &&
                                         !emitted.contains(source);
                    if (visible) {
                        emitted.insert(source);
                    }
                    steps.push_back({step.source, std::move(after), visible, step.first});
                }
                order_->steps = std::move(steps);
            });
            return order_->steps;
        }

        std::span<const Coordinate> frontier() const {
            check();
            return frontier_;
        }

        Checkpoint checkpoint(const Coordinate &coordinate) const {
            check();
            const auto publication = get(coordinate);
            std::vector<Coordinate> ancestors;
            for (const auto &layer : publication->base) {
                ancestors.push_back({layer.handle, layer.change});
            }
            return {coordinate,
                    {coordinate.handle, database_history_detail::previous(coordinate.change)},
                    std::move(ancestors),
                    coordinate};
        }

        bool touches(const Checkpoint &checkpoint) const {
            check();
            if (selection_.local_only && checkpoint.at.handle != frontier_.front().handle) {
                return false;
            }
            const auto publication = get(checkpoint.at);
            return with_history(
                checkpoint.at, publication, [&](const auto &creations, const auto &touched) {
                    if (selection_.instance) {
                        if (std::ranges::find(creations, *selection_.instance) != creations.end()) {
                            return true;
                        }
                        return std::ranges::any_of(touched, [&](const auto &slot) {
                            return slot.instance == *selection_.instance;
                        });
                    }
                    return std::ranges::any_of(touched, [&](const auto &slot) {
                        return std::ranges::any_of(
                            selection_.properties, [&](const auto &selected) {
                                return model_detail::same_slot(slot, selected);
                            });
                    });
                });
        }

        Item state(std::span<const Coordinate> coordinates) const {
            check();
            std::vector<typename View::Layer> layers;
            for (const auto &coordinate : coordinates) {
                layers.push_back({coordinate.handle, coordinate.change, get(coordinate)->storage});
            }
            if (layers.empty()) {
                // Retain the actual initial root, never manufacture baseline
                // objects. Normal Engine root zero is empty; the journalled
                // bootstrap creates its builtin objects at change one.
                const Coordinate initial{frontier_.back().handle,
                                         core::ChangeNumber::before_first()};
                layers.push_back({initial.handle, initial.change, get(initial)->storage});
            }
            return Item(View(std::move(layers), view_.database_identity()),
                        {coordinates.begin(), coordinates.end()}, selection_, guard_);
        }

        bool equivalent(const Item &before, const Item &after) const {
            check();
            if (selection_.local_only) {
                return false;
            }
            if (!selection_.instance) {
                for (const auto &slot : selection_.properties) {
                    if (before.read(slot) != after.read(slot)) {
                        return false;
                    }
                }
                return true;
            }
            const auto old_concept =
                database_history_detail::concept_identity(before.view_, *selection_.instance);
            const auto new_concept =
                database_history_detail::concept_identity(after.view_, *selection_.instance);
            if (old_concept != new_concept) {
                return false;
            }
            if (!new_concept) {
                return true;
            }
            // Adjacent projections differ at one committed source checkpoint.
            // Inspect only that publication's effective selectors, not every
            // property of the object or a materialized object/value snapshot.
            std::optional<Coordinate> changed;
            for (const auto &coordinate : after.coordinates_) {
                if (Traits::is_initial(coordinate)) {
                    continue;
                }
                const auto old = std::ranges::find_if(before.coordinates_, [&](const auto &other) {
                    return other.handle == coordinate.handle;
                });
                if (old == before.coordinates_.end() || *old != coordinate) {
                    if (changed) {
                        history_detail::inconsistent();
                    }
                    changed = coordinate;
                }
            }
            if (!changed) {
                history_detail::inconsistent();
            }
            return with_history(*changed, get(*changed), [&](const auto &, const auto &touched) {
                for (const auto &slot : touched) {
                    if (slot.instance == *selection_.instance &&
                        before.read(slot) != after.read(slot)) {
                        return false;
                    }
                }
                return true;
            });
        }

        std::optional<Coordinate> next_local(const Coordinate &coordinate) const {
            check();
            if (coordinate.handle != frontier_.front().handle ||
                coordinate.change > frontier_.front().change) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
            static_cast<void>(get(coordinate));
            if (coordinate.change == frontier_.front().change) {
                return std::nullopt;
            }
            const Coordinate next{coordinate.handle, coordinate.change.next()};
            static_cast<void>(get(next));
            return next;
        }

        void check() const {
            database_history_detail::check(guard_);
        }

      private:
        Item graph_state(const core::Version &graph) const {
            std::vector<typename View::Layer> layers;
            for (const auto index : capture::precedence(graph)) {
                const auto point = graph.layer(index);
                layers.push_back({point.handle,
                                  point.change,
                                  get(point)->storage,
                                  {},
                                  capture::Subview(graph, index)});
            }
            return Item(View(std::move(layers), view_.database_identity()), graph.layers(),
                        selection_, guard_);
        }

        bool equivalent_source(const Item &before, const Item &after, Coordinate source) const {
            if (selection_.local_only) {
                return false;
            }
            if (!selection_.instance) {
                return std::ranges::all_of(selection_.properties, [&](const auto &slot) {
                    return before.read(slot) == after.read(slot);
                });
            }
            const auto old_kind =
                database_history_detail::concept_identity(before.view_, *selection_.instance);
            const auto new_kind =
                database_history_detail::concept_identity(after.view_, *selection_.instance);
            if (old_kind != new_kind) {
                return false;
            }
            if (!new_kind) {
                return true;
            }
            return with_history(source, get(source), [&](const auto &, const auto &touched) {
                return std::ranges::all_of(touched, [&](const auto &slot) {
                    return slot.instance != *selection_.instance ||
                           before.read(slot) == after.read(slot);
                });
            });
        }

        struct HistorySelectors {
            std::vector<core::Uuid> creations;
            std::vector<core::PropertyRef> touched;
        };

        struct SelectorCache {
            std::mutex mutex;
            std::map<std::pair<core::Uuid, core::ChangeNumber>,
                     std::shared_ptr<const HistorySelectors>>
                entries;
        };

        template <class Publication, class Visit>
        bool with_history(const Coordinate &coordinate, const Publication &publication,
                          Visit &&visit) const {
            if constexpr (requires { publication->history_metadata(); }) {
                if constexpr (requires { publication->lazy_history; }) {
                    if (!publication->lazy_history) {
                        return std::invoke(visit, publication->creations, publication->touched);
                    }
                }
                std::shared_ptr<const HistorySelectors> selectors;
                {
                    std::lock_guard lock(selector_cache_->mutex);
                    const auto key = std::pair{coordinate.handle, coordinate.change};
                    const auto found = selector_cache_->entries.find(key);
                    if (found != selector_cache_->entries.end()) {
                        selectors = found->second;
                    } else {
                        auto loaded = publication->history_metadata();
                        selectors = std::make_shared<const HistorySelectors>(HistorySelectors{
                            std::move(loaded.creations), std::move(loaded.touched)});
                        selector_cache_->entries.emplace(key, selectors);
                    }
                }
                return std::invoke(visit, selectors->creations, selectors->touched);
            } else {
                return std::invoke(visit, publication->creations, publication->touched);
            }
        }

        auto get(const Coordinate &coordinate) const {
            auto publication = std::invoke(lookup_, coordinate);
            if (!publication || publication->change != coordinate.change) {
                throw core::KeyError(core::KeyFault::unknown_change);
            }
            return publication;
        }

        View view_;
        Lookup lookup_;
        DatabaseHistorySelection selection_;
        std::shared_ptr<const core::ViewGuard> guard_;

        struct Order {
            std::once_flag once;
            std::vector<ReceiverStep> steps;
        };

        std::shared_ptr<Order> order_ = std::make_shared<Order>();
        std::vector<Coordinate> frontier_;
        std::shared_ptr<SelectorCache> selector_cache_ = std::make_shared<SelectorCache>();
    };

    DatabaseHistoryReader(View view, Lookup lookup,
                          std::shared_ptr<const core::ViewGuard> guard = {})
        : view_(std::move(view)), lookup_(std::move(lookup)), guard_(std::move(guard)) {}

    Capture capture(const DatabaseHistorySelection &selection) const {
        database_history_detail::check(guard_);
        if (selection.instance) {
            static_cast<void>(view_.concept_of(*selection.instance));
        }
        for (const auto &slot : selection.properties) {
            core::require_property_name(slot.property);
            static_cast<void>(view_.concept_of(slot.instance));
        }
        return Capture(view_.committed(), lookup_, selection, guard_);
    }

  private:
    View view_;
    Lookup lookup_;
    std::shared_ptr<const core::ViewGuard> guard_;
};

template <class Storage, class Lookup>
auto make_instance_history(ModelView<Storage> view, Lookup lookup, core::Uuid instance,
                           std::shared_ptr<const core::ViewGuard> guard = {},
                           bool local_only = false) {
    DatabaseHistoryReader<Storage, Lookup> reader(std::move(view), std::move(lookup),
                                                  std::move(guard));
    return HistoryCursor<DatabaseHistoryTraits<Storage>, decltype(reader)>(
        reader, DatabaseHistorySelection{instance, {}, local_only});
}

template <class Storage, class Lookup>
auto make_property_history(ModelView<Storage> view, Lookup lookup, core::PropertyRef property,
                           std::shared_ptr<const core::ViewGuard> guard = {},
                           bool local_only = false) {
    DatabaseHistoryReader<Storage, Lookup> reader(std::move(view), std::move(lookup),
                                                  std::move(guard));
    return HistoryCursor<DatabaseHistoryTraits<Storage>, decltype(reader)>(
        reader, DatabaseHistorySelection{std::nullopt, {std::move(property)}, local_only});
}

template <class Storage, class Lookup>
core::LayerChange history_last_change(ModelView<Storage> view, Lookup lookup, core::Uuid instance,
                                      std::shared_ptr<const core::ViewGuard> guard = {}) {
    auto cursor =
        make_instance_history(std::move(view), std::move(lookup), instance, std::move(guard));
    if (auto entry = cursor.next()) {
        return entry->source_change();
    }
    throw core::KeyError(core::KeyFault::unknown_change);
}

template <class Storage, class Lookup>
std::optional<core::LayerChange>
history_change_before(ModelView<Storage> view, Lookup lookup, core::Uuid instance,
                      core::LayerChange before, std::shared_ptr<const core::ViewGuard> guard = {}) {
    auto cursor =
        make_instance_history(std::move(view), std::move(lookup), instance, std::move(guard));
    if (!cursor.seek_before(before)) {
        throw core::KeyError(core::KeyFault::unknown_change);
    }
    if (auto entry = cursor.next()) {
        return entry->source_change();
    }
    return std::nullopt;
}

template <class Storage, class Lookup>
std::vector<core::LayerChange>
history_changes_touching(ModelView<Storage> view, Lookup lookup,
                         std::vector<core::PropertyRef> selection,
                         std::shared_ptr<const core::ViewGuard> guard = {}) {
    DatabaseHistoryReader<Storage, Lookup> reader(std::move(view), std::move(lookup),
                                                  std::move(guard));
    HistoryCursor<DatabaseHistoryTraits<Storage>, decltype(reader)> cursor(
        reader, {std::nullopt, std::move(selection)});
    std::vector<core::LayerChange> result;
    while (auto entry = cursor.next()) {
        result.push_back(entry->source_change());
    }
    // Existing Core convenience is oldest first (per-layer ascending). The new
    // explicit owned item cursors above retain newest-first traversal.
    std::ranges::reverse(result);
    return result;
}
} // namespace gyldan::engine
