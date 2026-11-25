// Captured indexed model reads. Layers are nearest first; local intern IDs
// are resolved anew in every layer and never cross the owning unit boundary.
#pragma once
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/core/cursor.h>
#include <gyldan/engine/model_layout.h>
#include <gyldan/engine/pending_trie.h>
#include <gyldan/engine/read_index.h>
#include <gyldan/engine/schema.h>

namespace gyldan::engine {
struct InstanceDelta {
    core::Uuid instance;
    core::Uuid concept_id;
};

struct SlotDelta {
    core::PropertyRef slot;
    std::optional<core::Value> value;
};

struct StoreDelta {
    std::string property;
    core::Key key;
    core::Value value;
};

struct CreationLink {
    InstanceDelta instance;
    std::shared_ptr<const CreationLink> previous;
};

namespace model_detail {
inline base::Bytes pending_instance_key(core::Uuid instance) {
    key_encoding::KeyWriter key;
    key.uuid(instance.bytes());
    return key.take();
}

inline base::Bytes pending_slot_prefix(core::Uuid instance,
                                       std::optional<std::string_view> property = std::nullopt) {
    key_encoding::KeyWriter key;
    key.uuid(instance.bytes());
    if (property) {
        key.text(*property);
    }
    return key.take();
}

inline base::Bytes pending_slot_key(const core::PropertyRef &slot) {
    auto key = pending_slot_prefix(slot.instance, slot.property);
    key_encoding::KeyWriter entry;
    KeyCodec<>::append(entry, slot.key);
    base::append(key, entry.bytes());
    return key;
}

inline base::Bytes pending_store_key(std::string_view property, const core::Key &key) {
    key_encoding::KeyWriter row;
    row.text(property);
    KeyCodec<>::append(row, key);
    return row.take();
}

inline bool same_slot(const core::PropertyRef &a, const core::PropertyRef &b) {
    return a.instance == b.instance && a.property == b.property && a.key == b.key;
}
} // namespace model_detail

// Copying a delta copies immutable trie roots and one chain head. Each helper
// prepares new paths before returning; an exception leaves every old view and
// the caller's current delta untouched. These are process-private C++ objects.
struct PendingDelta {
    PendingTrie<SlotDelta> slots;
    PendingTrie<InstanceDelta> instances;
    PendingTrie<StoreDelta> stores;
    std::shared_ptr<const CreationLink> creations;

    bool empty() const noexcept {
        return slots.empty() && instances.empty() && stores.empty();
    }

    PendingDelta with_store(std::string property, core::Key key, core::Value value) const {
        core::require_property_name(property);
        const auto encoded = model_detail::pending_store_key(property, key);
        auto result = *this;
        result.stores =
            stores.with(encoded, StoreDelta{std::move(property), std::move(key), std::move(value)});
        return result;
    }

    PendingDelta with_slot(core::PropertyRef slot, std::optional<core::Value> value) const {
        core::require_property_name(slot.property);
        const auto key = model_detail::pending_slot_key(slot);
        auto result = *this;
        result.slots = slots.with(key, SlotDelta{std::move(slot), std::move(value)});
        return result;
    }

    PendingDelta without_slot(const core::PropertyRef &slot) const {
        const auto key = model_detail::pending_slot_key(slot);
        auto result = *this;
        result.slots = slots.without(key);
        return result;
    }

    PendingDelta with_instance(core::Uuid instance, core::Uuid concept_id) const {
        const auto key = model_detail::pending_instance_key(instance);
        if (instances.find(key)) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        const InstanceDelta value{instance, concept_id};
        auto result = *this;
        result.instances = instances.with(key, value);
        result.creations = std::make_shared<const CreationLink>(CreationLink{value, creations});
        return result;
    }

    std::vector<InstanceDelta> creation_order() const {
        std::vector<InstanceDelta> result;
        for (auto current = creations; current; current = current->previous) {
            result.push_back(current->instance);
        }
        std::ranges::reverse(result);
        return result;
    }
};

// The strict descendants of every visible concept, each list in
// visible_concepts() order. Built on first use from one ancestry walk per
// concept, so a view that carries it lists derived instances without walking
// every concept on each call. It describes only the schema state it was built
// from: its owner keys it by committed version and pending delta.
class ConceptDescendants {
  public:
    template <class View>
    const std::vector<core::Uuid> &of(const View &view, core::Uuid concept_id) {
        std::call_once(built_, [&] { build(view); });
        const auto found = descendants_.find(concept_id);
        return found == descendants_.end() ? none_ : found->second;
    }

  private:
    template <class View> void build(const View &view) {
        descendants_.clear();
        for (const auto candidate : view.visible_concepts()) {
            const auto ancestors =
                schema::detail::ancestry(view, candidate, schema::detail::Purpose::reading);
            for (const auto ancestor : ancestors) {
                if (ancestor != candidate) {
                    descendants_[ancestor].push_back(candidate);
                }
            }
        }
    }

    std::once_flag built_;
    std::map<core::Uuid, std::vector<core::Uuid>> descendants_;
    std::vector<core::Uuid> none_;
};

template <class Storage> class ModelView {
  public:
    using Layout = ModelLayout<Storage>;

    // `stamp` is the database owner's attestation that `change` and `storage`
    // come from one publication of the hydrated unit. A layer built from parts
    // has none and reads its storage directly (ENG-48).
    struct Layer {
        core::Uuid handle;
        core::ChangeNumber change;
        typename Storage::View storage;
        read_index::Stamp stamp{};
    };

    ModelView(std::vector<Layer> layers, core::DatabaseIdentity database,
              std::shared_ptr<const PendingDelta> pending = {},
              std::optional<core::Uuid> pending_revision = {},
              std::optional<core::Uuid> transaction_uuid = {},
              core::RevisionNumber revision = core::RevisionNumber::initial())
        : layers_(std::move(layers)), database_(std::move(database)), pending_(std::move(pending)),
          pending_revision_(pending_revision), transaction_uuid_(transaction_uuid),
          revision_(revision) {
        (void)version(); // Refuse empty/repeated ancestry before a captured view escapes.
        if (!pending_ || pending_->empty()) {
            pending_revision_.reset();
        }
    }

    const std::vector<Layer> &layers() const noexcept {
        return layers_;
    }

    const std::shared_ptr<const PendingDelta> &pending() const noexcept {
        return pending_;
    }

    const std::shared_ptr<const ModelView> &staged_schema() const noexcept {
        return staged_schema_;
    }

    ModelView with_staged_schema(std::shared_ptr<const ModelView> schema) && {
        staged_schema_ = std::move(schema);
        selection_.reset();
        return std::move(*this);
    }

    // The derived schema facts this view may share with every other view in
    // the same schema state, or null when it computes them itself: a view
    // with pending writes or a staged schema, or with a layer its index does
    // not serve (ENG-48).
    read_index::DerivedSet *derived_set() const {
        if (!selection_) {
            return nullptr;
        }
        std::call_once(selection_->once, [&] { selection_->set = select_derived(); });
        return selection_->set.get();
    }

    void report_derived(read_index::DerivedSet::Source source) const {
        if (counters_) {
            if (source == read_index::DerivedSet::Source::kept) {
                counters_->counters.derived_hits.add();
            } else {
                counters_->counters.derived_computed.add();
            }
        }
    }

    ModelView class_schema() const {
        if (!staged_schema_) {
            return committed();
        }
        auto result = *staged_schema_;
        result.transaction_uuid_ = transaction_uuid_;
        result.revision_ = revision_;
        return result;
    }

    core::DatabaseIdentity database_identity() const {
        return database_;
    }

    ModelView committed() const {
        return ModelView(layers_, database_);
    }

    ModelView project_slots(std::span<const SlotDelta> changes) const {
        auto result = *this;
        auto delta = pending_ ? *pending_ : PendingDelta{};
        for (const auto &change : changes) {
            delta = delta.with_slot(change.slot, change.value);
        }
        result.pending_ = std::make_shared<const PendingDelta>(std::move(delta));
        result.selection_.reset();
        return result;
    }

    ModelView project_instance(InstanceDelta item) const {
        auto result = *this;
        auto delta = pending_ ? *pending_ : PendingDelta{};
        result.pending_ = std::make_shared<const PendingDelta>(
            delta.with_instance(item.instance, item.concept_id));
        result.selection_.reset();
        return result;
    }

    ModelView prospective_publication(core::ChangeNumber change,
                                      std::span<const InstanceDelta> instances,
                                      std::span<const SlotDelta> slots,
                                      std::span<const StoreDelta> stores) const {
        auto layers = layers_;
        layers.front() = renamed(layers.front(), change);
        PendingDelta delta;
        for (const auto &record : instances) {
            delta = delta.with_instance(record.instance, record.concept_id);
        }
        for (const auto &write : slots) {
            delta = delta.with_slot(write.slot, write.value);
        }
        for (const auto &write : stores) {
            delta = delta.with_store(write.property, write.key, write.value);
        }
        return ModelView(std::move(layers), database_,
                         std::make_shared<const PendingDelta>(std::move(delta)));
    }

    core::Version version() const {
        std::vector<core::LayerChange> result;
        for (const auto &layer : layers_) {
            result.push_back({layer.handle, layer.change});
        }
        return core::Version(std::move(result));
    }

    core::ViewIdentity view_identity() const {
        return {database_, version(), pending_revision_, transaction_uuid_, revision_};
    }

    std::optional<core::Value> try_get_store(std::string_view property,
                                             const core::Key &key = core::Key::none()) const {
        core::require_property_name(property);
        if (pending_) {
            const auto encoded = model_detail::pending_store_key(property, key);
            if (const auto found = pending_->stores.find(encoded)) {
                return found->value;
            }
        }
        return Layout::store_slot(layers_.front().storage, property, key).value;
    }

    // A masking tombstone still has a supplying layer in migration evidence.
    struct ResolvedSlot {
        std::optional<core::Value> value;
        std::optional<core::Uuid> layer;
    };

    std::optional<std::pair<core::Uuid, core::Uuid>> instance_origin(core::Uuid instance) const {
        if (pending_) {
            const auto key = model_detail::pending_instance_key(instance);
            if (const auto found = pending_->instances.find(key)) {
                return std::pair{found->concept_id, layers_.front().handle};
            }
        }
        for (const auto &layer : layers_) {
            if (const auto found = layer_instance(layer, instance).concept_id) {
                return std::pair{*found, layer.handle};
            }
        }
        return std::nullopt;
    }

    core::Uuid concept_of(core::Uuid instance) const {
        if (const auto found = instance_origin(instance)) {
            return found->first;
        }
        throw core::KeyError(core::KeyFault::unknown_instance);
    }

    ResolvedSlot resolve_slot(core::Uuid instance, std::string_view property,
                              const core::Key &key) const {
        core::require_property_name(property);
        const core::PropertyRef slot{instance, std::string(property), key};
        if (pending_) {
            const auto encoded = model_detail::pending_slot_key(slot);
            if (const auto found = pending_->slots.find(encoded)) {
                return {found->value, layers_.front().handle};
            }
        }
        for (const auto &layer : layers_) {
            auto found = layer_slot(layer, slot);
            if (found.found) {
                return {std::move(found.value), layer.handle};
            }
        }
        return {};
    }

    std::optional<core::Value> try_get(core::Uuid instance, std::string_view property,
                                       const core::Key &key = core::Key::none()) const {
        core::require_property_name(property);
        (void)concept_of(instance);
        return resolve_slot(instance, property, key).value;
    }

    std::vector<core::Key> keys(core::Uuid instance, std::string_view property) const {
        core::require_property_name(property);
        (void)concept_of(instance);
        std::vector<core::Key> seen, result;
        const auto accept = [&](const core::PropertyRef &slot, bool present) {
            if (std::ranges::find(seen, slot.key) != seen.end()) {
                return;
            }
            seen.push_back(slot.key);
            // Single-valued data has no keyed entry in keys() (ENG-113).
            if (present && !slot.key.is_none()) {
                result.push_back(slot.key);
            }
        };
        if (pending_) {
            const auto prefix = model_detail::pending_slot_prefix(instance, property);
            pending_->slots.for_prefix(
                prefix, [&](const SlotDelta &slot) { accept(slot.slot, slot.value.has_value()); });
        }
        for (const auto &layer : layers_) {
            for (const auto &row : layer_listing(layer, instance, property)) {
                accept(row.slot, !row.tombstone);
            }
        }
        std::ranges::sort(result);
        return result;
    }

    std::vector<core::Uuid> own_creations() const {
        auto result = Layout::own_creations(layers_.front().storage);
        if (pending_) {
            for (const auto &created : pending_->creation_order()) {
                if (std::ranges::find(result, created.instance) == result.end()) {
                    result.push_back(created.instance);
                }
            }
        }
        return result;
    }

    std::vector<core::PropertyRef> own_slots(core::Uuid instance) const {
        auto result = Layout::own_slots(layers_.front().storage, instance);
        if (pending_) {
            const auto prefix = model_detail::pending_slot_prefix(instance);
            pending_->slots.for_prefix(prefix, [&](const SlotDelta &value) {
                if (std::ranges::none_of(result, [&](const auto &slot) {
                        return model_detail::same_slot(slot, value.slot);
                    })) {
                    result.push_back(value.slot);
                }
            });
        }
        return result;
    }

    template <class Visit> void for_each_own_slot(Visit &&visit) const {
        Layout::for_each_own_slot(
            layers_.front().storage,
            [&](const auto &slot, const typename Layout::Slot &) { std::invoke(visit, slot); });
        if (pending_) {
            pending_->slots.for_each([&](const SlotDelta &value) {
                // The local persisted slot already reports the same selector.
                if (!Layout::slot(layers_.front().storage, value.slot).found) {
                    std::invoke(visit, value.slot);
                }
            });
        }
    }

    bool has_own_slots(core::Uuid instance, std::string_view property) const {
        bool found = false;
        if (pending_) {
            pending_->slots.for_prefix(model_detail::pending_slot_prefix(instance, property),
                                       [&](const SlotDelta &) { found = true; });
        }
        if (!found) {
            Layout::for_slots(layers_.front().storage, instance, property,
                              [&](const auto &, const auto &) { found = true; });
        }
        return found;
    }

    bool has_slots(core::Uuid instance, std::string_view property) const {
        if (has_own_slots(instance, property)) {
            return true;
        }
        return std::ranges::any_of(layers_ | std::views::drop(1), [&](const auto &layer) {
            bool found = false;
            Layout::for_slots(layer.storage, instance, property,
                              [&](const auto &, const auto &) { found = true; });
            return found;
        });
    }

    std::vector<core::Uuid> visible_concepts() const {
        return exact_instances(core::builtins::concept_id);
    }

    // The same view, listing derived concepts from `descendants`, which must
    // describe this view's schema state.
    ModelView with_descendants(std::shared_ptr<ConceptDescendants> descendants) const {
        auto result = *this;
        result.descendants_ = std::move(descendants);
        return result;
    }

    std::vector<core::Uuid> instances_of(core::Uuid concept_id) const {
        schema::detail::require_concept(*this, concept_id);
        auto result = exact_instances(concept_id);
        const auto append = [&](core::Uuid candidate) {
            auto derived = exact_instances(candidate);
            result.insert(result.end(), derived.begin(), derived.end());
        };
        if (descendants_) {
            for (const auto candidate : descendants_->of(*this, concept_id)) {
                append(candidate);
            }
            return result;
        }
        for (const auto candidate : visible_concepts()) {
            if (candidate != concept_id && schema::concept_is_a(*this, candidate, concept_id)) {
                append(candidate);
            }
        }
        return result;
    }

  private:
    std::vector<core::Uuid> exact_instances(core::Uuid concept_id) const {
        std::vector<core::Uuid> result;
        std::set<core::Uuid> seen;
        const auto add = [&](core::Uuid instance) {
            if (seen.insert(instance).second) {
                result.push_back(instance);
            }
        };
        for (const auto &layer : layers_) {
            for (const auto instance : layer_members(layer, concept_id)) {
                add(instance);
            }
        }
        if (pending_) {
            for (const auto &created : pending_->creation_order()) {
                if (created.concept_id == concept_id) {
                    add(created.instance);
                }
            }
        }
        return result;
    }

    // The one way a layer's change is renamed. The result names a change its
    // storage does not hold, so it carries no stamp.
    static Layer renamed(const Layer &layer, core::ChangeNumber change) {
        return Layer{layer.handle, change, layer.storage, {}};
    }

    // The layer's index, if its stamp attests it. An unstamped or altered
    // layer reads its storage directly.
    read_index::LayerIndex *index_of(const Layer &layer) const noexcept {
        auto *index = layer.stamp.index_for(layer.handle, layer.change);
        if (!index && counters_) {
            counters_->counters.bypass(read_index::Bypass::no_stamp);
        }
        return index;
    }

    read_index::InstanceState layer_instance(const Layer &layer, core::Uuid instance) const {
        const auto direct = [&] {
            const auto found = Layout::instance(layer.storage, instance);
            return read_index::InstanceState{found ? std::optional(found->concept_id)
                                                   : std::nullopt};
        };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::LayerIndex::instances(), layer.stamp.lineage(),
                                        layer.change,
                                        model_detail::pending_instance_key(instance), direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    read_index::SlotState layer_slot(const Layer &layer, const core::PropertyRef &slot) const {
        const auto direct = [&] {
            auto found = Layout::slot(layer.storage, slot);
            return read_index::SlotState{found.found, found.tombstone, std::move(found.value)};
        };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::LayerIndex::slots(), layer.stamp.lineage(),
                                        layer.change, model_detail::pending_slot_key(slot),
                                        direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    read_index::KeyListing layer_listing(const Layer &layer, core::Uuid instance,
                                         std::string_view property) const {
        const auto direct = [&] {
            read_index::KeyListing rows;
            Layout::for_slots(layer.storage, instance, property,
                              [&](const auto &slot, const typename Layout::Slot &value) {
                                  rows.push_back({slot, value.tombstone});
                              });
            return rows;
        };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::LayerIndex::listings(), layer.stamp.lineage(),
                                        layer.change,
                                        model_detail::pending_slot_prefix(instance, property),
                                        direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    read_index::MemberListing layer_members(const Layer &layer, core::Uuid concept_id) const {
        const auto direct = [&] { return Layout::instances_of(layer.storage, concept_id); };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::LayerIndex::members(), layer.stamp.lineage(),
                                        layer.change,
                                        model_detail::pending_instance_key(concept_id), direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    static std::shared_ptr<read_index::detail::Shared>
    counters_of(const std::vector<Layer> &layers) {
        for (const auto &layer : layers) {
            if (layer.stamp.present()) {
                return layer.stamp.shared();
            }
        }
        return {};
    }

    std::vector<Layer> layers_;
    // The index counters of the first stamped layer, where a bypass by an
    // unstamped layer of this view is counted.
    std::shared_ptr<read_index::detail::Shared> counters_ = counters_of(layers_);
    core::DatabaseIdentity database_;
    std::shared_ptr<const PendingDelta> pending_;
    std::shared_ptr<const ModelView> staged_schema_;

    // A view's choice of derived set, made once on first use and shared by
    // its copies. Only a committed view whose layers are all stamped has one.
    struct Selection {
        std::once_flag once;
        std::shared_ptr<read_index::DerivedSet> set;
    };

    bool may_select() const {
        return (!pending_ || pending_->empty()) && !staged_schema_ && counters_ &&
               std::ranges::all_of(layers_,
                                   [](const Layer &layer) { return layer.stamp.present(); });
    }

    // Classifies the layer's absorbed changes through this view's change as
    // schema or data. A change is schema-touching if it touched or created a
    // concept or a property definition, or an instance this view cannot
    // resolve.
    void classify(read_index::LayerIndex &index, const Layer &layer) const {
        if (!index.serves(layer.stamp.lineage(), layer.change)) {
            return;
        }
        const auto generation = index.generation();
        for (const auto &pending : index.unclassified_through(layer.change)) {
            const auto schema = std::ranges::any_of(pending.instances, [&](core::Uuid instance) {
                const auto origin = instance_origin(instance);
                return !origin || origin->first == core::builtins::concept_id ||
                       origin->first == core::builtins::property_id;
            });
            index.classify(generation, pending.change,
                           schema ? read_index::LayerIndex::Classified::schema
                                  : read_index::LayerIndex::Classified::data);
        }
    }

    std::shared_ptr<read_index::DerivedSet> select_derived() const {
        try {
            typename decltype(counters_->derived)::State state;
            for (const auto &layer : layers_) {
                auto *index = layer.stamp.index_for(layer.handle, layer.change);
                if (!index) {
                    return {};
                }
                classify(*index, layer);
                const auto position =
                    index->schema_position(layer.stamp.lineage(), layer.change);
                if (!position) {
                    return {};
                }
                state.push_back({layer.handle, position->generation, position->epoch});
            }
            return counters_->derived.select(state);
        } catch (...) {
            // Selection is an optimisation. A view that cannot select reads
            // every fact directly and reports whatever that read finds.
            return {};
        }
    }

    std::shared_ptr<Selection> selection_ =
        may_select() ? std::make_shared<Selection>() : nullptr;
    std::shared_ptr<ConceptDescendants> descendants_;
    std::optional<core::Uuid> pending_revision_;
    std::optional<core::Uuid> transaction_uuid_;
    core::RevisionNumber revision_ = core::RevisionNumber::initial();
};
} // namespace gyldan::engine
