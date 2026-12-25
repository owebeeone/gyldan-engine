// Captured indexed model reads. Layers are nearest first; local intern IDs
// are resolved anew in every layer and never cross the owning unit boundary.
#pragma once
#include <algorithm>
#include <map>
#include <memory>
#include <iterator>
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
#include <gyldan/engine/capture/graph.h>
#include <gyldan/engine/pending_trie.h>
#include <gyldan/engine/read_index.h>
#include <gyldan/engine/schema.h>
#include <gyldan/engine/unit_metadata.h>

namespace gyldan::engine {
struct InstanceDelta {
    core::Uuid instance;
    core::Uuid concept_id;
};

struct SlotDelta {
    core::PropertyRef slot;
    std::optional<core::Value> value;
    std::optional<core::KeyedPlacement> placement = std::nullopt;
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

inline bool schema_link(const core::PropertyRef &slot, const std::optional<core::Value> &value) {
    return !slot.key.is_none() && (slot.property == "properties" || slot.property == "extends") &&
           value && value->is_reference() && !value->is_null_reference();
}
} // namespace model_detail

// Copying a delta copies immutable trie roots and one chain head. Each helper
// prepares new paths before returning; an exception leaves every old view and
// the caller's current delta untouched. These are process-private C++ objects.
struct PendingDelta {
    PendingTrie<SlotDelta> slots;
    PendingTrie<InstanceDelta> instances;
    PendingTrie<StoreDelta> stores;
    PendingTrie<std::uint64_t> high_water;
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

    PendingDelta with_slot(core::PropertyRef slot, std::optional<core::Value> value,
                           std::optional<core::KeyedPlacement> placement = std::nullopt) const {
        core::require_property_name(slot.property);
        const auto key = model_detail::pending_slot_key(slot);
        auto result = *this;
        if (placement) {
            const auto prefix = model_detail::pending_slot_prefix(slot.instance, slot.property);
            const auto prior = high_water.find(prefix);
            const auto rank = std::max(placement->incarnation.rank,
                                       placement->authored ? placement->authored->token.rank : 0);
            if (!prior || *prior < rank) {
                result.high_water = high_water.with(prefix, rank);
            }
        }
        result.slots = slots.with(key, SlotDelta{std::move(slot), std::move(value), placement});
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
        capture::Subview capture{};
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
            auto placement = change.placement;
            if (change.value && !placement && !change.slot.key.is_none()) {
                const auto previous = resolve_slot(change.slot.instance, change.slot.property,
                                                   change.slot.key);
                placement = previous.placement;
            }
            delta = delta.with_slot(change.slot, change.value, placement);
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
            delta = delta.with_slot(write.slot, write.value, write.placement);
        }
        for (const auto &write : stores) {
            delta = delta.with_store(write.property, write.key, write.value);
        }
        auto result = ModelView(std::move(layers), database_,
                                std::make_shared<const PendingDelta>(std::move(delta)));
        result.pending_change_ = change;
        return result;
    }

    ModelView with_publisher_delta(const ModelView &publisher_base, core::ChangeNumber change,
                                   std::shared_ptr<const PendingDelta> delta) const {
        const auto publisher = publisher_base.layers_.front().handle;
        const auto version = this->version();
        const auto live = capture::live_nodes(version);
        const auto index = std::ranges::find_if(
            live, [&](auto i) { return version.layer(i).handle == publisher; });
        if (index == live.end()) {
            return *this;
        }
        const auto selected = version.subview(*index);
        const auto where = std::ranges::find_if(layers_, [&](const auto &layer) {
            return layer.handle == publisher && (!layer.capture || *layer.capture == selected);
        });
        if (where == layers_.end()) {
            throw base::Damaged(base::Damage::inconsistent, "missing activation publisher");
        }
        ModelView result(layers_, database_, std::move(delta));
        result.pending_position_ = static_cast<std::size_t>(where - layers_.begin());
        result.pending_change_ = change;
        result.pending_binding_base_ = std::make_shared<const ModelView>(publisher_base.committed());
        return result;
    }

    ModelView with_activations(std::vector<core::MapActivation> entries) && {
        pending_activations_ = std::make_shared<const std::vector<core::MapActivation>>(std::move(entries));
        return std::move(*this);
    }

    core::Version version() const {
        if (layers_.empty()) {
            throw core::ValueError(core::ValueFault::invalid_version);
        }
        if (layers_.front().capture) {
            return capture::at_change(*layers_.front().capture, layers_.front().change);
        }
        // Explicitly stacked raw storage layers (without a hydrated graph)
        // are an overlay stack in the order supplied by the caller.
        auto it = layers_.rbegin();
        auto graph = core::Version::compose({it->handle, it->change});
        while (++it != layers_.rend()) {
            graph = core::Version::compose({it->handle, it->change},
                                           {{core::HandleMode::overlay, graph}});
        }
        return graph;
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
        std::optional<core::KeyedPlacement> placement = std::nullopt;
        std::optional<core::ChangeNumber> run_start = std::nullopt;
        std::optional<core::LayerChange> continued_binding = std::nullopt;

        std::optional<core::LayerChange> binding_source() const {
            if (continued_binding) {
                return continued_binding;
            }
            return layer && run_start ? std::optional(core::LayerChange{*layer, *run_start})
                                      : std::nullopt;
        }
    };

    std::optional<std::pair<core::Uuid, core::Uuid>> instance_origin(core::Uuid instance) const {
        if (pending_) {
            const auto key = model_detail::pending_instance_key(instance);
            if (const auto found = pending_->instances.find(key)) {
                return std::pair{found->concept_id, layers_[pending_position_].handle};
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

    ResolvedSlot resolve_slot(core::Uuid instance, std::string_view property, const core::Key &key,
                              bool binding_proof = false,
                              capture::TraversalWork *work = nullptr) const {
        return resolve_slot_impl({instance, std::string(property), key}, binding_proof, work,
                                 nullptr);
    }

  private:
    template <class, class> friend class Transaction;

    // A transaction owns these lookups for its immutable first layer only.
    // Inherited slots must resolve their names in the supplying layer's pool.
    using InternId = typename Layout::InternId;
    using LocalNames = std::map<std::string, std::optional<InternId>, std::less<>>;

    // The stamped index can answer both the instance and the slot. Only
    // consult the captured layer's intern pool if a storage read is needed.
    class LocalInstance {
        bool resolved_ = false;
        std::optional<InternId> id_;

      public:
        std::optional<InternId> resolve(const Layer &layer, core::Uuid instance) {
            if (!resolved_) {
                id_ = Layout::find_uuid(layer.storage, instance);
                resolved_ = true;
            }
            return id_;
        }
    };

    struct LocalLookup {
        LocalInstance &local;
        LocalNames &names;

        typename Layout::Slot read(const Layer &layer, const core::PropertyRef &slot) const {
            const auto instance = local.resolve(layer, slot.instance);
            if (!instance) {
                return {};
            }
            auto it = names.find(slot.property);
            if (it == names.end()) {
                const auto name = Layout::find_name(layer.storage, slot.property);
                it = names.emplace(slot.property, name).first;
            }
            return it->second ? Layout::slot(layer.storage, *instance, *it->second, slot.key)
                              : typename Layout::Slot{};
        }
    };

    ResolvedSlot resolve_slot_impl(const core::PropertyRef &slot, bool binding_proof,
                                   capture::TraversalWork *work, const LocalLookup *lookup) const {
        core::require_property_name(slot.property);
        struct Candidate {
            const Layer *layer;
            core::ChangeNumber write;
            ResolvedSlot slot;
            std::size_t first;
            capture::Frontier past;
            bool projected = false;
        };

        std::map<core::Uuid, const Layer *> latest;
        // A root or a direct child with one distinct parent cannot repeat a handle.
        if (layers_.size() > 2 ||
            (layers_.size() == 2 && layers_.front().handle == layers_.back().handle)) {
            for (const auto &layer : layers_) {
                const auto [it, inserted] = latest.emplace(layer.handle, &layer);
                if (!inserted && it->second->change < layer.change) {
                    it->second = &layer;
                }
            }
        }
        std::vector<Candidate> candidates;
        for (std::size_t index = 0; index < layers_.size(); ++index) {
            const auto &layer = layers_[index];
            if (index == pending_position_ && pending_) {
                const auto encoded = model_detail::pending_slot_key(slot);
                if (const auto found = pending_->slots.find(encoded)) {
                    const auto change = pending_change_ ? *pending_change_ : layer.change.next();
                    ResolvedSlot staged{found->value, layer.handle, found->placement};
                    if (binding_proof) {
                        const auto local = layer_slot(layer, slot);
                        if (found->value == local.value && local.run_start) {
                            staged.run_start = local.run_start;
                            staged.continued_binding = local.continued_binding;
                        } else {
                            staged.run_start = change;
                            if (model_detail::schema_link(slot, found->value)) {
                                const auto before =
                                    pending_binding_base_ ? *pending_binding_base_ : committed();
                                staged.continued_binding =
                                    before.continued_link_binding(slot, found->value);
                            }
                        }
                    }
                    if (index == 0 || !layers_.front().capture) {
                        return staged;
                    }
                    capture::Frontier past;
                    if (pending_binding_base_) {
                        const auto base = pending_binding_base_->version();
                        for (const auto &observed : base.layers()) {
                            capture::observe(past, observed);
                        }
                    }
                    candidates.push_back(
                        {&layer, change, std::move(staged), index, std::move(past), true});
                    continue;
                }
            }
            if (!latest.empty() && latest.at(layer.handle) != &layer) {
                continue;
            }
            if (work) {
                ++work->local_slots;
            }
            auto found = layer_slot(layer, slot, index == 0 ? lookup : nullptr);
            if (!found.found) {
                continue;
            }
            ResolvedSlot resolved{std::move(found.value), layer.handle, found.placement,
                                  found.run_start, found.continued_binding};
            if (index == 0 || !layers_.front().capture) {
                return resolved;
            }
            const auto write = found.last_write.value_or(layer.change);
            const auto first = std::ranges::find_if(layers_, [&](const Layer &at) {
                return at.handle == layer.handle && at.change >= write;
            });
            candidates.push_back({&layer,
                                  write,
                                  std::move(resolved),
                                  static_cast<std::size_t>(first - layers_.begin()),
                                  {}});
        }
        if (candidates.size() == 1) {
            return candidates.front().slot;
        }
        for (auto &candidate : candidates) {
            if (candidate.projected) {
                continue;
            }
            const auto publication = numbered_root(*candidate.layer, candidate.write).first;
            candidate.past = UnitMetadata<Storage>::frontier(publication.storage);
        }
        const Candidate *winner = nullptr;
        for (const auto &candidate : candidates) {
            const bool superseded = std::ranges::any_of(candidates, [&](const Candidate &other) {
                const auto bound = other.past.find(candidate.layer->handle);
                return other.layer->handle == candidate.layer->handle
                           ? other.write > candidate.write
                           : bound != other.past.end() && bound->second >= candidate.write;
            });
            if (!superseded && (!winner || candidate.first < winner->first)) {
                winner = &candidate;
            }
        }
        if (winner) {
            return winner->slot;
        }
        return {};
    }

  public:
    std::optional<core::LayerChange>
    continued_link_binding(const core::PropertyRef &slot, const std::optional<core::Value> &value) const {
        if (model_detail::schema_link(slot, value)) {
            const auto instance = instance_origin(slot.instance);
            if (instance && instance->first == core::builtins::concept_id) {
                const auto prior = resolve_slot(slot.instance, slot.property, slot.key, true);
                const auto source = prior.binding_source();
                if (prior.value == value && source && source->handle != layers_.front().handle) {
                    return source;
                }
            }
        }
        return std::nullopt;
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
        std::set<core::Key> candidates;
        const auto add = [&](const core::PropertyRef &slot) {
            if (!slot.key.is_none()) {
                candidates.insert(slot.key);
            }
        };
        if (pending_) {
            const auto prefix = model_detail::pending_slot_prefix(instance, property);
            pending_->slots.for_prefix(prefix, [&](const SlotDelta &slot) { add(slot.slot); });
        }
        for (const auto &layer : layers_) {
            for (const auto &row : layer_listing(layer, instance, property)) {
                add(row.slot);
            }
        }
        std::vector<core::Key> result;
        for (const auto &key : candidates) {
            if (resolve_slot(instance, property, key).value) {
                result.push_back(key);
            }
        }
        return result;
    }

    std::uint64_t high_water(core::Uuid instance, std::string_view property) const {
        std::uint64_t result{};
        if (pending_) {
            const auto prefix = model_detail::pending_slot_prefix(instance, property);
            if (const auto retained = pending_->high_water.find(prefix)) {
                result = *retained;
            }
        }
        for (const auto &layer : layers_) {
            result = std::max(result, Layout::high_water(layer.storage, instance, property));
        }
        return result;
    }

    core::PlacementToken next_placement(core::Uuid instance, std::string_view property) const {
        const auto rank = high_water(instance, property);
        if (rank == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        return {rank + 1, layers_.front().handle};
    }

    using Collection = std::pair<core::Uuid, std::string>;

    std::set<Collection> keyed_collections() const {
        std::set<Collection> result;
        for (const auto &layer : layers_) {
            Layout::for_each_own_slot(layer.storage, [&](const auto &slot, const auto &) {
                if (!slot.key.is_none()) {
                    result.emplace(slot.instance, slot.property);
                }
            });
        }
        if (pending_) {
            pending_->slots.for_each([&](const SlotDelta &write) {
                if (!write.slot.key.is_none()) {
                    result.emplace(write.slot.instance, write.slot.property);
                }
            });
        }
        return result;
    }

    bool has_activation_input(core::Uuid instance, std::string_view property) const {
        if (instance_origin(instance) && !keys(instance, property).empty()) {
            return true;
        }
        return std::ranges::any_of(layers_, [&](const auto &layer) {
            return Layout::activation(layer.storage, layers_.front().handle, instance, property)
                .has_value();
        });
    }

    bool needs_map_activation_rows(const ModelView &before, core::Uuid instance,
                                   std::string_view property) const {
        if (before.has_activation_input(instance, property)) {
            return true;
        }
        return std::ranges::any_of(keys(instance, property), [&](const auto &key) {
            const auto raw = resolve_slot(instance, property, key).placement;
            return !raw || !raw->authored;
        });
    }

    std::optional<core::PropertyDefinition>
    collection_definition(core::Uuid instance, std::string_view property) const {
        const auto actual = instance_origin(instance);
        return actual ? schema::property_definition(*this, actual->first, property) : std::nullopt;
    }

    std::optional<core::MapBinding> map_binding(core::Uuid instance, std::string_view property) const {
        const auto definition = collection_definition(instance, property);
        if (!definition || definition->shape != "map") {
            return std::nullopt;
        }
        return concept_map_binding(concept_of(instance), *definition);
    }

    core::MapBinding concept_map_binding(core::Uuid actual,
                                         const core::PropertyDefinition &definition,
                                         std::optional<core::ChangeNumber> *takeover = nullptr) const {
        const auto &property = definition.name;
        core::MapBinding result{actual, definition.definition, {}};
        const auto add = [&](const core::PropertyRef &slot, const ResolvedSlot &resolved) {
            const auto source = resolved.binding_source();
            if (!resolved.value || !source) {
                throw base::Damaged(base::Damage::inconsistent, "missing map binding provenance");
            }
            result.sources.push_back({slot, *source});
        };
        std::set<core::Uuid> visited;
        const auto find = [&](const auto &self, core::Uuid concept_id) -> bool {
            if (!visited.insert(concept_id).second) {
                return false;
            }
            const core::PropertyRef own{concept_id, "properties", core::Key::text(std::string(property))};
            const auto resolved = resolve_slot(own.instance, own.property, own.key, true);
            if (resolved.value && resolved.value->as_reference() == definition.definition) {
                add(own, resolved);
                return true;
            }
            for (const auto parent : schema::detail::parents(*this, concept_id)) {
                const core::PropertyRef edge{concept_id, "extends", core::Key::text(parent.text())};
                const auto start = std::ssize(result.sources);
                add(edge, resolve_slot(edge.instance, edge.property, edge.key, true));
                if (self(self, parent)) {
                    return true;
                }
                result.sources.erase(result.sources.begin() + start, result.sources.end());
            }
            return false;
        };
        if (!find(find, result.concept_id)) {
            throw base::Damaged(base::Damage::inconsistent, "missing map definition route");
        }
        const core::PropertyRef shape{result.definition, "shape", core::Key::none()};
        add(shape, resolve_slot(shape.instance, shape.property, shape.key, true));
        if (takeover) {
            for (const auto &source : result.sources) {
                if (source.supplied_by.handle == layers_.front().handle) {
                    continue;
                }
                const auto &slot = source.slot;
                const auto read = resolve_slot(slot.instance, slot.property, slot.key, true);
                if (read.layer == layers_.front().handle && read.continued_binding &&
                    (!*takeover || *read.run_start > **takeover)) {
                    *takeover = read.run_start;
                }
            }
        }
        return result;
    }

    bool can_change_map_binding(const ModelView &before) const {
        // A writer in a live overlay can populate an existing concept while
        // the collection is empty in the sampled publication.
        for (const auto actual : before.visible_concepts()) {
            for (const auto &next : schema::detail::definitions(*this, actual, schema::detail::Purpose::candidate)) {
                if (next.shape != "map") {
                    continue;
                }
                const auto old = schema::property_definition(before, actual, next.name);
                if (!old || old->shape != "map" || old->type != next.type ||
                    old->value_type != next.value_type || old->target_concept != next.target_concept ||
                    concept_map_binding(actual, next) != before.concept_map_binding(actual, *old)) {
                    return true;
                }
            }
            if (std::ranges::any_of(schema::detail::definitions(before, actual, schema::detail::Purpose::candidate),
                                    [&](const auto &old) {
                if (old.shape != "map") {
                    return false;
                }
                const auto next = schema::property_definition(*this, actual, old.name);
                return !next || next->shape != "map";
            })) {
                return true;
            }
        }
        return false;
    }

    std::optional<core::MapBinding> activation_binding(const ModelView &before, core::Uuid instance,
                                                       std::string_view property) const {
        auto binding = map_binding(instance, property);
        if (!binding || binding != before.map_binding(instance, property)) {
            return binding;
        }
        const auto old = before.collection_definition(instance, property);
        const auto next = collection_definition(instance, property);
        if (old->type != next->type || old->value_type != next->value_type ||
            old->target_concept != next->target_concept) {
            return binding;
        }
        return std::nullopt;
    }

    ModelView scope_view(std::size_t start) const {
        if (start == 0) {
            return *this;
        }
        const auto &root = layers_.at(start);
        std::vector<Layer> layers;
        std::optional<std::size_t> pending_position;
        if (root.capture) {
            const auto &graph = root.capture.graph();
            for (const auto i : capture::precedence(graph, root.capture.index())) {
                const auto point = graph.layer(i);
                const auto found = std::ranges::find_if(layers_, [&](const auto &layer) {
                    if (layer.handle != point.handle || layer.change != point.change ||
                        !layer.capture) {
                        return false;
                    }
                    if (&layer.capture.graph().graph() == &graph.graph()) {
                        return layer.capture.index() == i;
                    }
                    return *layer.capture == graph.subview(i);
                });
                if (found == layers_.end()) {
                    throw base::Damaged(base::Damage::inconsistent,
                                        "subview missing from read plan");
                }
                if (static_cast<std::size_t>(found - layers_.begin()) == pending_position_) {
                    pending_position = layers.size();
                }
                layers.push_back(*found);
            }
        } else {
            layers.assign(layers_.begin() + static_cast<std::ptrdiff_t>(start), layers_.end());
            if (pending_position_ >= start) {
                pending_position = pending_position_ - start;
            }
        }
        ModelView result(std::move(layers), database_);
        if (pending_ && pending_position) {
            result.pending_ = pending_;
            result.pending_position_ = *pending_position;
            result.pending_change_ = pending_change_;
            result.pending_binding_base_ = pending_binding_base_;
            result.selection_.reset();
        }
        return result;
    }

    static bool covers(const core::MapActivation &later, const core::MapActivation &prior) {
        const auto has = [&](const core::LayerChange &coordinate) {
            const auto &layers = later.before.layers();
            const auto found = std::ranges::find(layers, coordinate.handle, &core::LayerChange::handle);
            return found != layers.end() && found->change >= coordinate.change;
        };
        return has(prior.owner) && std::ranges::all_of(prior.before.layers(), has);
    }

    // The oldest root at a change is its numbered publication. A later child
    // registration can share its change while capturing newer ancestors.
    static std::pair<Layer, UnitDescriptor> numbered_root(const Layer &layer,
                                                          core::ChangeNumber change) {
        std::optional<std::pair<Layer, UnitDescriptor>> result;
        for (auto storage = std::optional(layer.storage); storage; storage = storage->previous()) {
            if (storage->empty()) {
                break;
            }
            auto descriptor = UnitMetadata<Storage>::require(*storage);
            if (descriptor.definition.id != layer.handle) {
                throw base::Damaged(base::Damage::inconsistent, "binding continuation unit");
            }
            if (descriptor.change < change) {
                break;
            }
            if (descriptor.change == change) {
                result.emplace(Layer{layer.handle, change, *storage}, std::move(descriptor));
            }
        }
        if (!result) {
            throw base::Damaged(base::Damage::inconsistent, "missing binding continuation root");
        }
        return std::move(*result);
    }

    std::optional<ModelView> captured_publication(Layer own, const core::Version &version) const {
        if (!capture::at_least(this->version(), version)) {
            return std::nullopt;
        }
        std::vector<Layer> layers;
        for (const auto index : capture::precedence(version)) {
            const auto point = version.layer(index);
            auto selected = own;
            if (index + 1 != version.graph().nodes.size()) {
                const auto source = std::ranges::find_if(layers_, [&](const auto &item) {
                    return item.handle == point.handle && item.change >= point.change;
                });
                if (source == layers_.end()) {
                    return std::nullopt;
                }
                selected = numbered_root(*source, point.change).first;
            }
            selected.capture = capture::Subview(version, index);
            layers.push_back(std::move(selected));
        }
        return ModelView(std::move(layers), database_);
    }

    std::optional<ModelView> binding_predecessor(core::ChangeNumber takeover) const {
        if (pending_ && pending_position_ == 0 &&
            takeover == (pending_change_ ? *pending_change_ : layers_.front().change.next())) {
            auto before = pending_binding_base_ ? *pending_binding_base_ : committed();
            const auto captured = before.version();
            if (capture::at_least(version(), captured)) {
                return before;
            }
            return std::nullopt;
        }
        const auto [own, published] = numbered_root(layers_.front(), takeover);
        const auto previous = core::ChangeNumberCodec::from_external(
            core::ChangeNumberCodec::to_external(takeover) - 1);
        return captured_publication(numbered_root(own, previous).first,
                                    capture::at_change(published.version(), previous));
    }

    static bool same_map_definition(const core::PropertyDefinition &a,
                                    const core::PropertyDefinition &b) {
        return a.shape == "map" && b.shape == "map" && a.definition == b.definition &&
               a.type == b.type && a.value_type == b.value_type && a.target_concept == b.target_concept;
    }

    struct PlacementRead;

    std::optional<core::MapPlacement> retained_raw_before_activation(const core::PropertyRef &slot,
        const core::PlacementToken &incarnation, const core::PropertyDefinition &full,
        std::size_t lower_index, const core::MapActivation &activation, PlacementRead *read) const {
        const auto binding = placement_binding(slot, read);
        if (!binding || *binding == activation.binding) {
            return std::nullopt;
        }
        const core::MapPlacement fallback{incarnation, {}};
        const auto winning = resolve_slot(slot.instance, slot.property, slot.key).placement;
        if (!winning || (winning->authored && *winning->authored != fallback)) {
            return std::nullopt;
        }
        const auto &cut = activation.before.layers();
        const auto lower = scope_view(lower_index);
        if (cut.front().handle != lower.layers_.front().handle) {
            throw base::Damaged(base::Damage::inconsistent, "map activation scope");
        }
        if (cut.front().change > lower.layers_.front().change) {
            return std::nullopt;
        }
        const auto earlier = lower.captured_publication(
            numbered_root(lower.layers_.front(), cut.front().change).first, activation.before);
        if (!earlier) {
            return std::nullopt;
        }
        const auto old_definition = earlier->collection_definition(slot.instance, slot.property);
        const auto old_slot = earlier->resolve_slot(slot.instance, slot.property, slot.key).placement;
        if (!old_definition || old_definition->shape != "list" ||
            !old_slot || old_slot->incarnation != incarnation || old_slot->authored) {
            return std::nullopt;
        }

        // The reconstructed view must precede the lower conversion within the
        // already-established upper scope, including an initially empty map.
        const auto prefix_end = layers_.begin() + static_cast<std::ptrdiff_t>(lower_index);
        const auto within_cut = [&](std::span<const core::LayerChange> points) {
            return std::ranges::none_of(points, [&](const auto &point) {
                const auto old = std::ranges::find(cut, point.handle, &core::LayerChange::handle);
                return old != cut.end() && old->change < point.change;
            });
        };
        for (auto layer = layers_.begin(); layer != prefix_end; ++layer) {
            if (!within_cut(
                    UnitMetadata<Storage>::require(layer->storage).definition.birth().layers())) {
                return std::nullopt;
            }
        }
        bool upper_source = false;
        for (const auto &source : binding->sources) {
            const auto &point = source.supplied_by;
            const auto layer = std::ranges::find(std::ranges::subrange(layers_.begin(), prefix_end),
                                                 point.handle, &Layer::handle);
            if (layer != prefix_end) {
                upper_source = true;
                const auto pending = pending_ && std::cmp_equal(layer - layers_.begin(), pending_position_) &&
                    point.change == (pending_change_ ? *pending_change_ : layer->change.next());
                if (pending ||
                    !within_cut(numbered_root(*layer, point.change).second.ancestors())) {
                    return std::nullopt;
                }
            } else if (!within_cut(std::span(&point, 1))) {
                return std::nullopt;
            }
        }
        if (!upper_source) {
            return std::nullopt;
        }
        std::vector<Layer> layers(layers_.begin(), prefix_end);
        layers.insert(layers.end(), earlier->layers_.begin(), earlier->layers_.end());
        const ModelView before(std::move(layers), database_);
        const auto before_definition = before.collection_definition(slot.instance, slot.property);
        const auto before_slot = before.resolve_slot(slot.instance, slot.property, slot.key).placement;
        if (before_definition && same_map_definition(*before_definition, full) && before_slot &&
            before_slot->incarnation == incarnation && before.map_binding(slot.instance, slot.property) == binding &&
            before.persisted_map_placement(slot) == fallback) {
            return fallback;
        }
        return std::nullopt;
    }

    struct ActivationPredecessor {
        core::Uuid publisher;
        core::Version before;
    };

    struct ScopedActivation {
        core::MapBinding binding;
        std::optional<core::ChangeNumber> takeover;
        const core::MapActivation *staged = nullptr;
        std::optional<core::MapActivation> latest{};
        std::vector<ActivationPredecessor> predecessors{};
        std::map<core::Key, std::size_t> rows{};

        const core::MapActivation *header() const {
            return staged ? staged : latest ? &*latest : nullptr;
        }
    };

    // Local to one collection in one capture. Historic predecessor views
    // resolve independently because their visible placements can differ.
    struct PlacementRead {
        struct Scope {
            std::unique_ptr<ModelView> view;
            std::optional<std::optional<core::PropertyDefinition>> definition;
            std::optional<ScopedActivation> activation;
            std::optional<bool> has_activation;
        };
        std::vector<Scope> scopes;
        std::optional<std::optional<core::MapBinding>> binding;

        explicit PlacementRead(std::size_t layers) : scopes(layers) {}
    };

    const ModelView &placement_scope(std::size_t index, PlacementRead *read,
                                     std::optional<ModelView> &local) const {
        if (!read) {
            return local.emplace(scope_view(index));
        }
        auto &view = read->scopes[index].view;
        if (!view) {
            view = std::make_unique<ModelView>(scope_view(index));
        }
        return *view;
    }

    const std::optional<core::PropertyDefinition> &placement_definition(
        const ModelView &scope, std::size_t index, const core::PropertyRef &slot,
        PlacementRead *read, std::optional<std::optional<core::PropertyDefinition>> &local) const {
        auto &definition = read ? read->scopes[index].definition : local;
        if (!definition) {
            definition.emplace(scope.collection_definition(slot.instance, slot.property));
        }
        return *definition;
    }

    std::optional<core::MapBinding> placement_binding(const core::PropertyRef &slot,
                                                       PlacementRead *read) const {
        if (!read) {
            return map_binding(slot.instance, slot.property);
        }
        if (!read->binding) {
            read->binding.emplace(map_binding(slot.instance, slot.property));
        }
        return *read->binding;
    }

    ScopedActivation select_map_activation(const core::PropertyRef &slot,
        const core::PropertyDefinition &definition, std::span<const core::MapActivation> planned,
        bool index_rows) const {
        std::optional<core::ChangeNumber> takeover;
        auto binding = concept_map_binding(concept_of(slot.instance), definition, &takeover);
        ScopedActivation selected{std::move(binding), takeover};
        const auto staged = std::ranges::find_if(planned, [&](const auto &entry) {
            return entry.scope == layers_.front().handle && entry.instance == slot.instance &&
                   entry.property == slot.property && entry.binding == selected.binding;
        });
        if (staged != planned.end()) {
            selected.staged = &*staged;
        } else {
            for (const auto &layer : layers_) {
                auto candidate = activation_for_capture(layer, slot, selected.binding,
                                                        selected.predecessors);
                if (!candidate || selected.binding != candidate->binding) {
                    continue;
                }
                if (!selected.latest || covers(*candidate, *selected.latest)) {
                    selected.latest = std::move(candidate);
                } else if (!covers(*selected.latest, *candidate)) {
                    throw base::Damaged(base::Damage::inconsistent, "incomparable map activations");
                }
            }
        }
        if (const auto *header = selected.header(); index_rows && header) {
            for (std::size_t row = 0; row < header->entries.size(); ++row) {
                selected.rows.try_emplace(header->entries[row].key, row);
            }
        }
        return selected;
    }

    std::optional<core::MapPlacement> recorded_map_placement(const core::PropertyRef &slot,
        const core::PlacementToken &incarnation, const core::PropertyDefinition &full,
        std::span<const core::MapActivation> planned = {}, PlacementRead *read = nullptr) const {
        std::vector<ActivationPredecessor> predecessors;
        for (std::size_t index = 0; index < layers_.size(); ++index) {
            std::optional<ModelView> local_scope;
            const auto &scope = placement_scope(index, read, local_scope);
            const auto local = scope.resolve_slot(slot.instance, slot.property, slot.key);
            if (!local.placement || local.placement->incarnation != incarnation) {
                continue;
            }
            std::optional<std::optional<core::PropertyDefinition>> local_definition;
            const auto &definition = placement_definition(scope, index, slot, read, local_definition);
            if (definition && same_map_definition(*definition, full)) {
                std::optional<ScopedActivation> local_activation;
                auto &selected = read ? read->scopes[index].activation : local_activation;
                if (!selected) {
                    selected.emplace(scope.select_map_activation(slot, *definition, planned, read != nullptr));
                }
                predecessors.insert(predecessors.end(), selected->predecessors.begin(),
                                    selected->predecessors.end());
                const auto &binding = selected->binding;
                if (const auto *header = selected->header()) {
                    const core::MapActivationEntry *row = nullptr;
                    if (read) {
                        const auto found = selected->rows.find(slot.key);
                        if (found != selected->rows.end()) {
                            row = &header->entries[found->second];
                        }
                    } else {
                        const auto found = std::ranges::find(header->entries, slot.key,
                                                             &core::MapActivationEntry::key);
                        if (found != header->entries.end()) {
                            row = &*found;
                        }
                    }
                    if (row && row->incarnation == incarnation) {
                        // Compare with the planned lower position before applying
                        // any historical fallback in the continuing upper view.
                        if (index != 0 && !selected->staged) {
                            if (const auto established = retained_raw_before_activation(
                                    slot, incarnation, full, index, *header, read)) {
                                return established;
                            }
                        }
                        return row->placement;
                    }
                }
                if (selected->takeover) {
                    // The ordinary lower scope still owns this exact binding
                    // while its proof is unchanged. Consult history only when
                    // current ancestry can no longer supply that occurrence.
                    if (scope.layers_.size() > 1) {
                        const auto lower = scope.scope_view(1);
                        const auto below = lower.resolve_slot(slot.instance, slot.property, slot.key).placement;
                        const auto lower_definition = lower.collection_definition(slot.instance, slot.property);
                        if (below && below->incarnation == incarnation && lower_definition &&
                            same_map_definition(*lower_definition, *definition) &&
                            lower.map_binding(slot.instance, slot.property) == std::optional(binding)) {
                            continue;
                        }
                    }
                    if (const auto predecessor = scope.binding_predecessor(*selected->takeover)) {
                        const auto old = predecessor->collection_definition(slot.instance, slot.property);
                        if (old && same_map_definition(*old, *definition) &&
                            predecessor->map_binding(slot.instance, slot.property) == std::optional(binding)) {
                            if (const auto retained = predecessor->recorded_map_placement(slot, incarnation, *old)) {
                                return retained;
                            }
                        }
                    }
                }
            }
        }
        if (!predecessors.empty()) {
            const auto binding = placement_binding(slot, read);
            for (const auto &point : predecessors) {
                if (const auto before = activation_predecessor(point)) {
                    const auto old = before->collection_definition(slot.instance, slot.property);
                    const auto raw = before->resolve_slot(slot.instance, slot.property, slot.key).placement;
                    if (old && same_map_definition(*old, full) && raw && raw->incarnation == incarnation &&
                        before->map_binding(slot.instance, slot.property) == binding) {
                        if (const auto prior = before->recorded_map_placement(slot, incarnation, full)) {
                            return prior;
                        }
                    }
                }
            }
        }
        return std::nullopt;
    }

    std::optional<core::MapActivation> activation_for_capture(const Layer &layer,
        const core::PropertyRef &slot, const core::MapBinding &binding,
        std::vector<ActivationPredecessor> &predecessors) const {
        const auto &head = layers_.front();
        auto through = layer.change;
        for (auto storage = std::optional(layer.storage); storage && !storage->empty();) {
            auto activation = Layout::activation(*storage, head.handle, slot.instance, slot.property);
            if (!activation) {
                return std::nullopt;
            }
            if (activation->owner.handle != layer.handle || activation->owner.change > through) {
                throw base::Damaged(base::Damage::inconsistent, "activation owner coordinate");
            }
            if (capture::at_least(version(), activation->before)) {
                return activation;
            }
            if (activation->binding == binding && layer.handle != head.handle) {
                predecessors.push_back({layer.handle, activation->before});
            }
            // An explicit selection can predate this publication on another
            // layer. Only an in-cut header can supersede earlier evidence.
            const auto published = numbered_root(Layer{layer.handle, through, *storage},
                                                  activation->owner.change);
            storage = published.first.storage.previous();
            through = core::ChangeNumberCodec::from_external(
                core::ChangeNumberCodec::to_external(activation->owner.change) - 1);
        }
        return std::nullopt;
    }

    std::optional<ModelView> activation_predecessor(const ActivationPredecessor &point,
                                                    const Layer *archived = nullptr) const {
        const auto source = point.before.ancestor(point.publisher);
        const auto upper = version();
        const auto earlier = capture::replace_live(upper, source);
        if (upper == earlier || !capture::at_least(upper, earlier)) {
            return std::nullopt;
        }
        std::vector<Layer> layers;
        for (const auto index : capture::precedence(earlier)) {
            const auto at = earlier.layer(index);
            const auto selected = std::ranges::find_if(layers_, [&](const Layer &layer) {
                return layer.handle == at.handle && layer.change >= at.change;
            });
            if (selected == layers_.end()) {
                return std::nullopt;
            }
            auto local = archived && at.handle == point.publisher && archived->change == at.change
                             ? *archived
                             : numbered_root(*selected, at.change).first;
            const auto descriptor = UnitMetadata<Storage>::require(local.storage);
            const auto subview = earlier.subview(index);
            if (!capture::at_least(subview, descriptor.definition.birth()) ||
                !capture::at_least(subview, descriptor.version())) {
                return std::nullopt;
            }
            local.capture = subview;
            layers.push_back(std::move(local));
        }
        return ModelView(std::move(layers), database_);
    }

    std::optional<core::MapPlacement> retained_lower_activation(const core::PropertyRef &slot,
        const core::PlacementToken &incarnation, const core::PropertyDefinition &full,
        PlacementRead *read) const {
        const auto binding = placement_binding(slot, read);
        for (std::size_t index = 1; index < layers_.size(); ++index) {
            std::optional<ModelView> local_scope;
            const auto &scope = placement_scope(index, read, local_scope);
            std::optional<std::optional<core::PropertyDefinition>> local_definition;
            const auto &lower = placement_definition(scope, index, slot, read, local_definition);
            const auto raw = scope.resolve_slot(slot.instance, slot.property, slot.key).placement;
            if ((lower && same_map_definition(*lower, full)) || !raw || raw->incarnation != incarnation) {
                continue;
            }
            std::optional<bool> local_presence;
            auto &has_activation = read ? read->scopes[index].has_activation : local_presence;
            if (!has_activation) {
                has_activation = std::ranges::any_of(scope.layers_, [&](const auto &layer) {
                    return Layout::activation(layer.storage, scope.layers_.front().handle,
                                              slot.instance, slot.property).has_value();
                });
            }
            if (!*has_activation) {
                continue;
            }
            const auto &head = scope.layers_.front();
            auto floor = core::ChangeNumber::before_first();
            const auto include = [&](std::span<const core::LayerChange> coordinates) {
                const auto point = std::ranges::find(coordinates, head.handle, &core::LayerChange::handle);
                if (point != coordinates.end()) {
                    floor = std::max(floor, point->change);
                }
            };
            for (const auto &upper : std::span(layers_).first(index)) {
                const auto published = numbered_root(upper, upper.change).second;
                include(published.ancestors());
                include(published.definition.birth().layers());
            }
            auto change = head.change;
            // This scope no longer exposes the map. Its numbered roots may
            // still own a genuine activation for the unchanged incarnation.
            for (auto storage = std::optional(head.storage);
                 storage && !storage->empty() && change >= floor;) {
                const auto [archived, published] = numbered_root(
                    Layer{head.handle, change, *storage}, change);
                const ActivationPredecessor point{head.handle, published.version()};
                if (const auto before = activation_predecessor(point, &archived)) {
                    const auto before_lower = before->scope_view(index);
                    const auto old = before_lower.collection_definition(slot.instance, slot.property);
                    const auto old_raw = before->resolve_slot(slot.instance, slot.property, slot.key).placement;
                    const auto old_upper = before->collection_definition(slot.instance, slot.property);
                    if (old && same_map_definition(*old, full) && old_upper &&
                        same_map_definition(*old_upper, full) && old_raw &&
                        old_raw->incarnation == incarnation &&
                        before->map_binding(slot.instance, slot.property) == binding) {
                        if (const auto retained = before->recorded_map_placement(slot, incarnation, full)) {
                            return retained;
                        }
                    }
                }
                if (change == floor) {
                    break;
                }
                storage = archived.storage.previous();
                change = core::ChangeNumberCodec::from_external(
                    core::ChangeNumberCodec::to_external(change) - 1);
            }
        }
        return std::nullopt;
    }

    bool authored_as_non_map(const core::PropertyRef &slot, const core::PlacementToken &incarnation) const {
        const auto &owner = layers_.front();
        std::optional<typename Storage::View> birth;
        for (auto storage = std::optional(owner.storage); storage && !storage->empty();
             storage = storage->previous()) {
            const auto local = Layout::slot(*storage, slot);
            if (!local.placement || local.placement->incarnation != incarnation) {
                break;
            }
            if (local.placement->authored) {
                return false;
            }
            birth = *storage;
        }
        if (!birth) {
            return false;
        }
        const auto published = UnitMetadata<Storage>::require(*birth);
        if (published.definition.id != owner.handle || published.change > owner.change) {
            throw base::Damaged(base::Damage::inconsistent, "raw incarnation birth");
        }
        const auto capture =
            captured_publication({owner.handle, published.change, *birth}, published.version());
        if (!capture) {
            return false;
        }
        const auto original = capture->collection_definition(slot.instance, slot.property);
        if (original && original->shape == "map") {
            return false;
        }
        if (incarnation.origin == owner.handle) {
            return true;
        }
        if (published.change == core::ChangeNumber::before_first()) {
            return false;
        }
        const auto previous = core::ChangeNumberCodec::from_external(
            core::ChangeNumberCodec::to_external(published.change) - 1);
        auto layers = capture->layers_;
        layers.front() = numbered_root(layers.front(), previous).first;
        const ModelView predecessor(std::move(layers), database_);
        const auto inherited = predecessor.resolve_slot(slot.instance, slot.property, slot.key);
        if (!inherited.value || !inherited.placement || inherited.placement->authored ||
            inherited.placement->incarnation != incarnation || !inherited.layer || inherited.layer == owner.handle) {
            return false;
        }
        const auto layer = std::ranges::find(predecessor.layers_, *inherited.layer, &Layer::handle);
        return predecessor.scope_view(static_cast<std::size_t>(layer - predecessor.layers_.begin()))
            .authored_as_non_map(slot, incarnation);
    }

    std::optional<core::MapPlacement> resolved_map_placement(const core::PropertyRef &slot,
        std::span<const core::MapActivation> planned = {}) const {
        const auto raw = resolve_slot(slot.instance, slot.property, slot.key);
        if (!raw.value || !raw.placement) {
            throw base::Damaged(base::Damage::inconsistent, "missing keyed placement");
        }
        const auto full = collection_definition(slot.instance, slot.property);
        if (!full || full->shape != "map") {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        return resolved_map_placement(slot, raw, *full, planned, nullptr);
    }

    std::optional<core::MapPlacement> resolved_map_placement(const core::PropertyRef &slot,
        const ResolvedSlot &raw, const core::PropertyDefinition &full,
        std::span<const core::MapActivation> planned, PlacementRead *read) const {
        if (const auto recorded = recorded_map_placement(slot, raw.placement->incarnation, full,
                                                         planned, read)) {
            return recorded;
        }
        if (!pending_ && layers_.size() > 1) {
            if (const auto retained = retained_lower_activation(slot, raw.placement->incarnation, full, read)) {
                return retained;
            }
        }
        if (raw.placement->authored) {
            return *raw.placement->authored;
        }
        const auto owner = std::ranges::find(layers_, *raw.layer, &Layer::handle);
        const auto index = static_cast<std::size_t>(owner - layers_.begin());
        std::optional<ModelView> local_scope;
        const auto &author = placement_scope(index, read, local_scope);
        std::optional<std::optional<core::PropertyDefinition>> local_definition;
        const auto &authored_binding = placement_definition(author, index, slot, read, local_definition);
        if (!authored_binding || authored_binding->shape != "map") {
            return core::MapPlacement{raw.placement->incarnation, {}};
        }
        if (owner != layers_.begin() && !same_map_definition(*authored_binding, full) &&
            author.authored_as_non_map(slot, raw.placement->incarnation)) {
            return core::MapPlacement{raw.placement->incarnation, {}};
        }
        return std::nullopt;
    }

    core::MapPlacement persisted_map_placement(const core::PropertyRef &slot,
        std::span<const core::MapActivation> planned = {}) const {
        if (const auto position = resolved_map_placement(slot, planned)) {
            return *position;
        }
        throw base::Damaged(base::Damage::inconsistent, "missing map placement");
    }

    std::vector<core::MapActivationEntry> initialize_map(const ModelView &before, core::Uuid instance,
                                                        std::string_view property, core::Uuid owner,
                                                        std::uint64_t &rank) const {
        return initialize_map(before, instance, property, owner, rank, keys(instance, property));
    }

    std::vector<core::MapActivationEntry> initialize_map(const ModelView &before, core::Uuid instance,
        std::string_view property, core::Uuid owner, std::uint64_t &rank,
        std::span<const core::Key> visible) const {
        const auto address = [&](const auto &key) {
            return core::PropertyRef{instance, std::string(property), key};
        };
        struct Member {
            core::Key key;
            core::KeyedPlacement raw;
            std::optional<core::PlacementToken> prior;
            bool fresh;
        };
        std::vector<Member> members;
        const auto previous = before.collection_definition(instance, property);
        members.reserve(visible.size());
        for (const auto &key : visible) {
            const auto now = resolve_slot(instance, property, key).placement;
            if (!now) {
                throw base::Damaged(base::Damage::inconsistent, "no incarnation at activation");
            }
            const auto old = before.resolve_slot(instance, property, key).placement;
            const auto same = old && old->incarnation == now->incarnation;
            const auto prior = same && previous && previous->shape == "map"
                                   ? std::optional(before.persisted_map_placement(address(key)).token)
                                   : std::nullopt;
            members.push_back({key, *now, prior, !same && now->authored.has_value()});
        }
        std::ranges::stable_sort(members, [](const Member &a, const Member &b) {
            if (a.fresh != b.fresh) {
                return !a.fresh;
            }
            if (a.fresh) {
                return a.raw.authored->token < b.raw.authored->token;
            }
            if (a.prior && b.prior) {
                return *a.prior < *b.prior;
            }
            return a.prior.has_value() && !b.prior.has_value();
        });
        std::vector<core::MapActivationEntry> rows;
        auto last_rank = before.high_water(instance, property);
        rank = std::max(rank, last_rank);
        for (const auto &member : members) {
            if (!member.fresh || !member.raw.authored->recipe) {
                rank = std::max(rank, member.raw.incarnation.rank);
                if (member.raw.authored) {
                    rank = std::max(rank, member.raw.authored->token.rank);
                }
            }
        }
        for (const auto &member : members) {
            const auto recipe = member.fresh ? member.raw.authored->recipe : std::nullopt;
            if (recipe && member.raw.authored->token.origin == owner &&
                member.raw.authored->token.rank > last_rank) {
                last_rank = member.raw.authored->token.rank;
                rank = std::max(rank, last_rank);
                rows.push_back({member.key, member.raw.incarnation, *member.raw.authored});
                continue;
            }
            if (rank == std::numeric_limits<std::uint64_t>::max()) {
                throw core::StateError(core::StateFault::number_exhausted);
            }
            rows.push_back({member.key, member.raw.incarnation, {{++rank, owner}, recipe}});
            last_rank = rank;
        }
        return rows;
    }

    core::MapPlacement map_placement(const core::PropertyRef &slot) const {
        if (pending_activations_) {
            return persisted_map_placement(slot, *pending_activations_);
        }
        if (const auto rows = pending_map_order(slot.instance, slot.property)) {
            const auto found = std::ranges::find(*rows, slot.key, &core::MapActivationEntry::key);
            if (found != rows->end()) {
                return found->placement;
            }
        }
        return persisted_map_placement(slot);
    }

    std::optional<std::vector<core::MapActivationEntry>>
    pending_map_order(core::Uuid instance, std::string_view property,
                      std::optional<std::span<const core::Key>> visible = std::nullopt) const {
        if (pending_ && !pending_activations_) {
            const auto before = committed();
            if (activation_binding(before, instance, property)) {
                std::uint64_t rank{};
                const auto owner = layers_[pending_position_].handle;
                return visible ? initialize_map(before, instance, property, owner, rank, *visible)
                               : initialize_map(before, instance, property, owner, rank);
            }
        }
        return std::nullopt;
    }

    std::optional<core::MapPlacement> inherited_map_fallback(const core::PropertyRef &slot,
                                                             const core::KeyedPlacement &raw) const {
        if (!raw.authored && raw.incarnation.origin != layers_.front().handle) {
            const auto binding = collection_definition(slot.instance, slot.property);
            if (binding && binding->shape == "map") {
                const core::MapPlacement fallback{raw.incarnation, {}};
                if (map_placement(slot) == fallback) {
                    return fallback;
                }
            }
        }
        return std::nullopt;
    }

    std::vector<core::Key> ordered_map_keys(core::Uuid instance, std::string_view property) const {
        const auto compute = [&] { return compute_ordered_map_keys(instance, property); };
        if (pending_ || pending_activations_ || staged_schema_ || !counters_ || !counters_->is_on()) {
            return compute();
        }
        read_index::OrderedMapAddress address{{}, instance, std::string(property)};
        address.capture = mixed_cache_key();
        address.layers.reserve(layers_.size());
        for (const auto &layer : layers_) {
            if (!layer.stamp.index_for(layer.handle, layer.change) || layer.stamp.shared() != counters_) {
                return compute();
            }
            address.layers.push_back({layer.handle, layer.stamp.lineage(), layer.change});
        }
        if (auto kept = counters_->ordered_maps.find(address)) {
            counters_->counters.ordered_map_hits.add();
            return *kept;
        }
        auto result = compute();
        if (counters_->is_on()) {
            counters_->ordered_maps.keep(std::move(address), result, counters_->limits, counters_->on);
        }
        return result;
    }

    std::vector<core::Key> compute_ordered_map_keys(core::Uuid instance, std::string_view property) const {
        const auto definition = schema::property_definition(*this, concept_of(instance), property);
        if (!definition || definition->shape != "map") {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        auto visible = keys(instance, property);
        if (visible.empty()) {
            return visible;
        }
        if (auto rows = pending_map_order(instance, property, std::span<const core::Key>(visible))) {
            // initialize_map emits every visible key in strictly increasing token order.
            visible.clear();
            for (auto &row : *rows) {
                visible.push_back(std::move(row.key));
            }
            return visible;
        }
        const auto planned = pending_activations_ ? std::span<const core::MapActivation>(*pending_activations_)
                                                   : std::span<const core::MapActivation>{};
        PlacementRead read(layers_.size());
        std::vector<std::pair<core::PlacementToken, core::Key>> placed;
        std::set<core::PlacementToken> tokens;
        placed.reserve(visible.size());
        for (auto &key : visible) {
            const core::PropertyRef slot{instance, std::string(property), key};
            const auto raw = resolve_slot(instance, property, key);
            if (!raw.value || !raw.placement) {
                throw base::Damaged(base::Damage::inconsistent, "missing keyed placement");
            }
            const auto position = resolved_map_placement(slot, raw, *definition, planned, &read);
            if (!position) {
                throw base::Damaged(base::Damage::inconsistent, "missing map placement");
            }
            if (!tokens.insert(position->token).second) {
                throw base::Damaged(base::Damage::inconsistent, "duplicate map placement");
            }
            placed.emplace_back(position->token, std::move(key));
        }
        std::ranges::sort(placed, {}, &decltype(placed)::value_type::first);
        visible.clear();
        for (auto &row : placed) {
            visible.push_back(std::move(row.second));
        }
        return visible;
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
        auto result = Layer{layer.handle, change, layer.storage, {}, {}};
        if (layer.capture) {
            result.capture = capture::at_change(*layer.capture, change);
        }
        return result;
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

    read_index::InstanceState layer_instance(const Layer &layer, core::Uuid instance,
                                             LocalInstance *local = nullptr) const {
        const auto direct = [&] {
            const auto id = local ? local->resolve(layer, instance)
                                  : Layout::find_uuid(layer.storage, instance);
            const auto found = id ? Layout::instance(layer.storage, *id) : std::nullopt;
            return read_index::InstanceState{found ? std::optional(found->concept_id)
                                                   : std::nullopt};
        };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::InstanceAt{instance}, layer.stamp.claim(),
                                        layer.change, direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    read_index::SlotState layer_slot(const Layer &layer, const core::PropertyRef &slot,
                                     const LocalLookup *lookup = nullptr) const {
        const auto direct = [&] {
            auto found = lookup ? lookup->read(layer, slot) : Layout::slot(layer.storage, slot);
            return read_index::SlotState{found.found,     found.tombstone, std::move(found.value),
                                         found.placement, found.run_start, found.continued_binding,
                                         found.last_write};
        };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::SlotAt{slot}, layer.stamp.claim(),
                                        layer.change, direct)) {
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
            if (auto kept = index->read(read_index::ListingAt{instance, property},
                                        layer.stamp.claim(), layer.change, direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    read_index::MemberListing layer_members(const Layer &layer, core::Uuid concept_id) const {
        const auto direct = [&] { return Layout::instances_of(layer.storage, concept_id); };
        if (auto *index = index_of(layer)) {
            if (auto kept = index->read(read_index::MembersAt{concept_id}, layer.stamp.claim(),
                                        layer.change, direct)) {
                return std::move(*kept);
            }
        }
        return direct();
    }

    static read_index::detail::Shared *counters_of(const std::vector<Layer> &layers) noexcept {
        for (const auto &layer : layers) {
            if (auto *shared = layer.stamp.shared()) {
                return shared;
            }
        }
        return nullptr;
    }

    std::vector<Layer> layers_;
    // What the first stamped layer's index shares with its database owner:
    // the counters and the derived sets. The layer's stamp keeps it alive.
    read_index::detail::Shared *counters_ = counters_of(layers_);
    core::DatabaseIdentity database_;
    std::shared_ptr<const PendingDelta> pending_;
    std::size_t pending_position_ = 0;
    std::optional<core::ChangeNumber> pending_change_;
    std::shared_ptr<const ModelView> pending_binding_base_;
    std::shared_ptr<const std::vector<core::MapActivation>> pending_activations_;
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
        if (!index.serves(layer.stamp.claim(), layer.change)) {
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

    std::string mixed_cache_key() const {
        if (!layers_.front().capture) {
            return {};
        }
        const auto &graph = *layers_.front().capture;
        if (!std::ranges::any_of(graph.graph().nodes,
                                 [](const auto &node) { return node.links.size() > 1; })) {
            return {};
        }
        return graph.to_text();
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
                    index->schema_position(layer.stamp.claim(), layer.change);
                if (!position) {
                    return {};
                }
                state.push_back({layer.handle, position->generation, position->epoch});
            }
            state.front().capture = mixed_cache_key();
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
