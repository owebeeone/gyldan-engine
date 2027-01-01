// Logical transaction construction. Persistent allocation/publication stays with
// the caller; both live commit and replay install the same resolved effects.
#pragma once
#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <gyldan/core/records.h>
#include <gyldan/engine/journal.h>
#include <gyldan/engine/model_view.h>

namespace gyldan::engine {
template <class Storage, class Attempt> class Transaction {
  public:
    using View = ModelView<Storage>;
    using Layout = ModelLayout<Storage>;

    struct Prepared {
        std::optional<core::ChangeNumber> change;
        std::optional<core::CommitBody> body;
        std::vector<InstanceDelta> creations;
        std::vector<SlotDelta> writes;
        std::vector<StoreDelta> store_writes;
        std::vector<core::MapActivation> activations = {};
        // Indices into writes whose initial scalar value has no prior slot.
        std::vector<std::size_t> fresh_scalar_writes = {};
    };

    enum class MigrationBatchKind { logical, materialization };

  private:
    struct Operation {
        core::Record record;
        std::optional<core::PropertyRef> slot;
        std::optional<core::Uuid> created;
        bool store;
        core::OperationNumber number;
        bool old_epoch = false;
    };

    struct Original {
        std::optional<core::Value> value;
        bool preserve_ownership = false;
        std::optional<core::KeyedPlacement> placement = std::nullopt;
        bool locally_owned = false;
    };

    struct Concept {
        std::optional<core::Uuid> identity;
        typename View::LocalInstance local;
    };

    // One persistent key per slot. Rewrites share the original payload and
    // replace only the operation number until journal admission succeeds.
    struct Assignment {
        std::shared_ptr<const Original> original;
        core::OperationNumber last;
        bool initial_scalar = false;
    };

    using Assignments = PendingTrie<Assignment>;

    View base_;
    core::Uuid attempt_;
    Attempt journal_;
    std::shared_ptr<const PendingDelta> pending_ = std::make_shared<const PendingDelta>();
    Assignments assignments_;
    // These caches contain only the captured committed baseline. Every reader
    // checks its prospective pending delta first; staged schema never enters
    // the cache, including when validation or journal admission refuses a call.
    mutable std::unordered_map<core::Uuid, Concept> concepts_;
    mutable typename View::LocalNames local_names_;
    mutable schema::detail::WriteDefinitions write_definitions_;
    mutable PendingTrie<Original> schema_values_;
    mutable PendingTrie<std::vector<core::Key>> schema_keys_;
    mutable std::optional<std::vector<core::Uuid>> visible_concepts_;
    // The journal owns accepted records. Ordinary rewrites only replace the
    // assignment ordinal. Migration seals alone need earlier epoch payloads.
    std::size_t operation_count_ = 0;
    std::vector<core::OperationNumber> creation_numbers_;
    std::vector<Operation> old_epoch_;
    std::uint64_t logical_operations_ = 0;
    std::uint64_t materializations_ = 0;
    bool open_ = true;
    bool schema_dirty_ = false;
    std::shared_ptr<const View> staged_schema_;

    bool clean_schema() const noexcept {
        return !schema_dirty_ && !staged_schema_;
    }

    static bool schema_property(core::Uuid kind, std::string_view property) noexcept {
        if (kind == core::builtins::concept_id) {
            return property == "name" || property == "extends" || property == "properties";
        }
        if (kind != core::builtins::property_id) {
            return false;
        }
        return property == "name" || property == "property_type" || property == "required" ||
               property == "default" || property == "target_concept" || property == "python_name" ||
               property == "shape" || property == "element_type" || property == "value_type" ||
               property == "validator";
    }

    Concept &committed_concept(core::Uuid instance) const {
        if (const auto found = concepts_.find(instance); found != concepts_.end()) {
            return found->second;
        }
        Concept result;
        const auto &first = base_.layers().front();
        for (const auto &layer : base_.layers()) {
            auto *local = &layer == &first ? &result.local : nullptr;
            result.identity = base_.layer_instance(layer, instance, local).concept_id;
            if (result.identity) {
                break;
            }
        }
        return concepts_.emplace(instance, result).first->second;
    }

    Original committed_slot(const core::PropertyRef &slot, bool schema) const {
        const auto key = schema ? model_detail::pending_slot_key(slot) : base::Bytes{};
        if (schema) {
            if (const auto cached = schema_values_.find(key)) {
                return *cached;
            }
        }
        const typename View::LocalLookup lookup{committed_concept(slot.instance).local,
                                                local_names_};
        auto selected = base_.resolve_slot_impl(slot, false, nullptr, &lookup);
        Original result{std::move(selected.value), false, selected.placement,
                        selected.layer == base_.layers().front().handle};
        if (schema) {
            schema_values_ = schema_values_.with(key, result);
        }
        return result;
    }

    std::vector<core::Key> committed_keys(core::Uuid instance, std::string_view property,
                                          bool schema) const {
        const auto key = model_detail::pending_slot_prefix(instance, property);
        if (schema) {
            if (const auto cached = schema_keys_.find(key)) {
                return *cached;
            }
        }
        auto result = base_.keys(instance, property);
        if (schema) {
            schema_keys_ = schema_keys_.with(key, result);
        }
        return result;
    }

    const std::vector<core::Uuid> &committed_concepts() const {
        if (!visible_concepts_) {
            std::vector<core::Uuid> result;
            for (const auto &layer : base_.layers()) {
                for (const auto instance :
                     Layout::instances_of(layer.storage, core::builtins::concept_id)) {
                    if (std::ranges::find(result, instance) == result.end()) {
                        result.push_back(instance);
                    }
                }
            }
            visible_concepts_ = std::move(result);
        }
        return *visible_concepts_;
    }

    class SchemaReader {
        const Transaction &owner_;
        std::shared_ptr<const PendingDelta> pending_;
        bool schema_clean_ = false;

        bool created(core::Uuid instance) const {
            return pending_ && !pending_->instances.empty() &&
                   pending_->instances.find(model_detail::pending_instance_key(instance));
        }

      public:
        SchemaReader(const Transaction &owner, std::shared_ptr<const PendingDelta> pending,
                     bool schema_clean = false)
            : owner_(owner), pending_(std::move(pending)), schema_clean_(schema_clean) {}

        schema::detail::WriteDefinitions *write_definitions() const {
            return schema_clean_ ? &owner_.write_definitions_ : nullptr;
        }

        read_index::DerivedSet *derived_set() const {
            return schema_clean_ ? owner_.base_.derived_set() : nullptr;
        }

        void report_derived(read_index::DerivedSet::Source source) const {
            if (schema_clean_) {
                owner_.base_.report_derived(source);
            }
        }

        std::optional<core::Uuid> try_concept_of(core::Uuid instance) const {
            if (pending_ && !pending_->instances.empty()) {
                if (const auto found =
                        pending_->instances.find(model_detail::pending_instance_key(instance))) {
                    return found->concept_id;
                }
            }
            return owner_.committed_concept(instance).identity;
        }

        core::Uuid concept_of(core::Uuid instance) const {
            if (const auto found = try_concept_of(instance)) {
                return *found;
            }
            throw core::KeyError(core::KeyFault::unknown_instance);
        }

        std::optional<core::Value> try_get(core::Uuid instance, std::string_view property,
                                           const core::Key &key = core::Key::none()) const {
            return raw_slot({instance, std::string(property), key}).value;
        }

        Original raw_slot(const core::PropertyRef &slot) const {
            core::require_property_name(slot.property);
            const auto kind = concept_of(slot.instance);
            if (pending_) {
                if (const auto found = pending_->slots.find(model_detail::pending_slot_key(slot))) {
                    return {found->value, false, found->placement};
                }
            }
            if (created(slot.instance)) {
                return {};
            }
            return owner_.committed_slot(slot, schema_property(kind, slot.property));
        }

        std::vector<core::Key> keys(core::Uuid instance, std::string_view property) const {
            core::require_property_name(property);
            const auto kind = concept_of(instance);
            auto result =
                created(instance)
                    ? std::vector<core::Key>{}
                    : owner_.committed_keys(instance, property, schema_property(kind, property));
            if (pending_) {
                const auto prefix = model_detail::pending_slot_prefix(instance, property);
                pending_->slots.for_prefix(prefix, [&](const SlotDelta &slot) {
                    if (slot.slot.key.is_none()) {
                        return;
                    }
                    const auto found = std::ranges::find(result, slot.slot.key);
                    if (!slot.value && found != result.end()) {
                        result.erase(found);
                    }
                    if (slot.value && found == result.end()) {
                        result.push_back(slot.slot.key);
                    }
                });
            }
            std::ranges::sort(result);
            return result;
        }

        std::vector<core::Uuid> visible_concepts() const {
            auto result = owner_.committed_concepts();
            if (pending_) {
                for (const auto &created : pending_->creation_order()) {
                    if (created.concept_id == core::builtins::concept_id &&
                        std::ranges::find(result, created.instance) == result.end()) {
                        result.push_back(created.instance);
                    }
                }
            }
            return result;
        }
    };

    static base::Bytes operation_key(const core::PropertyRef &slot, bool store) {
        auto key =
            store ? model_detail::pending_store_key(slot.property, slot.key)
                  : model_detail::pending_slot_key(slot);
        key.insert(key.begin(), static_cast<std::uint8_t>(store));
        return key;
    }

    static Assignments remember_assignment(Assignments entries, const core::PropertyRef &slot,
                                           bool store, core::OperationNumber number,
                                           Original previous, bool initial_scalar = false) {
        const auto key = operation_key(slot, store);
        const auto *prior = entries.find(key);
        if (prior) {
            if (!previous.preserve_ownership || prior->original->preserve_ownership) {
                return entries.with(key, Assignment{prior->original, number});
            }
            previous = *prior->original;
            previous.preserve_ownership = true;
        }
        return entries.with(
            key, Assignment{std::make_shared<const Original>(std::move(previous)), number,
                            !prior && initial_scalar});
    }

    core::OperationNumber next_operation() const {
        if (operation_count_ == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        return core::NumericCodec::from_external<core::OperationNumber>(
            static_cast<std::uint64_t>(operation_count_) + 1);
    }

    core::Uuid revision() const {
        auto bytes = attempt_.bytes();
        auto count = logical_operations_;
        for (unsigned i = 0; i < 8; ++i) {
            bytes[bytes.size() - 1 - i] ^= static_cast<std::uint8_t>(count);
            count >>= 8;
        }
        return core::Uuid::from_bytes(bytes);
    }

    View with_pending(std::shared_ptr<const PendingDelta> delta) const {
        const auto logical = logical_operations_ == 0 ? std::nullopt : std::optional(revision());
        return View(base_.layers(), base_.database_identity(), std::move(delta), logical, attempt_,
                    logical_revision())
            .with_staged_schema(staged_schema_);
    }

    std::optional<core::KeyedPlacement>
    position_for_set(const View &before, const SchemaReader &schema_view,
                     const core::PropertyRef &slot, bool move = false,
                     const Original *captured = nullptr) const {
        if (slot.key.is_none()) {
            if (move) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
            return std::nullopt;
        }
        const auto concept_id = schema_view.concept_of(slot.instance);
        const auto binding = schema::property_definition(schema_view, concept_id, slot.property);
        const auto map = binding && binding->shape == "map";
        Original previous;
        if (captured) {
            previous = *captured;
        } else {
            const auto prior = before.resolve_slot(slot.instance, slot.property, slot.key);
            previous = {prior.value, false, prior.placement};
        }
        if (move && (!map || !previous.value)) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        auto position = previous.placement;
        if (!map && !previous.value) {
            if (const auto *starting = assignments_.find(operation_key(slot, false))) {
                position = starting->original->placement;
            }
        }
        if (move || !position) {
            const auto fresh = before.next_placement(slot.instance, slot.property);
            position = core::KeyedPlacement{fresh, map ? std::optional(core::MapPlacement{fresh, {}})
                                                      : std::nullopt};
        }
        if (map && previous.value && !position->authored) {
            position->authored = before.inherited_map_fallback(slot, *position);
        }
        if (binding && binding->shape == "list" && !position->authored && base_.instance_origin(slot.instance)) {
            const auto original = schema::property_definition(base_, concept_id, slot.property);
            if (original && original->shape == "map" && original->definition == binding->definition) {
                position->authored = core::MapPlacement{position->incarnation, {}};
            }
        }
        return position;
    }

    void require_open() const {
        if (!open_) {
            throw core::StateError(core::StateFault::no_transaction);
        }
    }

  public:
    std::size_t operation_count() const noexcept { return operation_count_; }

    std::shared_ptr<const PendingDelta> old_epoch_effects(std::size_t boundary,
        const std::shared_ptr<const PendingDelta> &admitted) const {
        auto result = *admitted;
        for (const auto &operation : old_epoch_) {
            if (core::NumericCodec::to_external(operation.number) <= boundary) {
                continue;
            }
            const auto &wire = operation.record.wire();
            if (wire.set) {
                result = result.with_slot(*operation.slot, core::RecordFields::value(wire.set->value),
                                          core::RecordFields::keyed_placement(*wire.set));
            } else {
                result = result.with_slot(*operation.slot, std::nullopt);
            }
        }
        return std::make_shared<const PendingDelta>(std::move(result));
    }

  private:
    template <class T>
    static void reserve_suffix(std::vector<T> &log, std::size_t extra) {
        if (extra > log.max_size() - log.size()) {
            throw std::bad_alloc();
        }
        const auto required = log.size() + extra;
        if (required > log.capacity()) {
            const auto increment = std::max(log.capacity(), std::size_t{8});
            const auto grown = increment > log.max_size() - log.capacity()
                                   ? log.max_size()
                                   : log.capacity() + increment;
            log.reserve(std::max(required, grown));
        }
    }

    void accept(std::shared_ptr<const PendingDelta> delta,
                Assignments assignments, std::vector<Operation> batch,
                bool materialization = false) {
        static_assert(std::is_nothrow_move_constructible_v<Operation>);
        std::vector<core::Record> records;
        records.reserve(batch.size());
        std::size_t creations = 0, epochs = 0;
        for (const auto &operation : batch) {
            records.push_back(operation.record);
            creations += operation.created.has_value();
            epochs += operation.old_epoch;
        }
        if (batch.size() > std::numeric_limits<std::size_t>::max() - operation_count_) {
            throw std::bad_alloc();
        }
        reserve_suffix(creation_numbers_, creations);
        reserve_suffix(old_epoch_, epochs);
        bool dirties_schema = schema_dirty_;
        if (!dirties_schema) {
            const SchemaReader after(*this, delta);
            for (const auto &operation : batch) {
                if (operation.created) {
                    const auto kind = after.try_concept_of(*operation.created);
                    if (kind == core::builtins::concept_id || kind == core::builtins::property_id) {
                        dirties_schema = true;
                        break;
                    }
                }
                if (operation.slot && !operation.store) {
                    const auto kind = after.try_concept_of(operation.slot->instance);
                    if (kind == core::builtins::concept_id || kind == core::builtins::property_id) {
                        dirties_schema = true;
                        break;
                    }
                }
            }
        }
        // Admission of the entire successful call precedes the no-throw install.
        journal_.add_batch(records);
        if (materialization) {
            ++materializations_;
        } else {
            logical_operations_ += static_cast<std::uint64_t>(batch.size());
        }
        operation_count_ += batch.size();
        for (auto &operation : batch) {
            if (operation.created) {
                creation_numbers_.push_back(operation.number);
            }
            if (operation.old_epoch) {
                old_epoch_.push_back(std::move(operation));
            }
        }
        assignments_ = std::move(assignments);
        pending_ = std::move(delta);
        schema_dirty_ = dirties_schema;
    }

    void validate_candidate(const SchemaReader &view, core::Uuid instance,
                            std::string_view property) const {
        if (schema::changes_concept_schema(view, instance, property)) {
            const auto concepts = view.visible_concepts();
            schema::validate_schema(view, concepts);
        }
    }

    static void validate_pending_schema(const SchemaReader &selected,
                                        const std::vector<SlotDelta> &writes) {
        schema::validate_schema(selected, selected.visible_concepts());
        for (const auto &write : writes) {
            if (write.value) {
                schema::validate_slot(selected, write.slot.instance, write.slot.property,
                                      write.slot.key, *write.value);
            } else {
                schema::validate_removal(selected, write.slot);
            }
        }
    }

  public:
    Transaction(View base, core::Uuid attempt, Attempt journal)
        : base_(std::move(base)), attempt_(attempt), journal_(std::move(journal)) {
        journal_.add(core::Records::begin(base_.layers().front().handle, base_.version()));
    }

    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;

    ~Transaction() {
        rollback();
    }

    const View &base_view() const noexcept {
        return base_;
    }

    core::Uuid attempt_id() const noexcept {
        return attempt_;
    }

    core::RevisionNumber logical_revision() const {
        return core::NumericCodec::from_external<core::RevisionNumber>(logical_operations_);
    }

    std::uint64_t materializations() const noexcept {
        return materializations_;
    }

    View view() const {
        return with_pending(pending_);
    }

    void set_staged_schema(std::shared_ptr<const View> schema) noexcept {
        staged_schema_ = std::move(schema);
    }

    void attach_migration_batch(std::span<const InstanceDelta> instances,
                                std::span<const SlotDelta> writes,
                                std::span<const StoreDelta> store_writes,
                                MigrationBatchKind kind) {
        require_open();
        if (instances.empty() && writes.empty() && store_writes.empty()) {
            return;
        }
        const bool materialization = kind == MigrationBatchKind::materialization;
        const auto before = view();
        auto delta = *pending_;
        auto assignments = assignments_;
        std::vector<Operation> records;
        std::optional<core::OperationNumber> number;
        const auto advance = [&] {
            number = number ? number->next() : next_operation();
            return *number;
        };
        bool schema_edited = false;
        for (const auto &item : instances) {
            if (before.instance_origin(item.instance)) {
                throw core::ValueError(core::ValueFault::conflicting_definition);
            }
            delta = delta.with_instance(item.instance, item.concept_id);
            records.push_back({core::Records::create(item.instance, item.concept_id), std::nullopt,
                               item.instance, false, advance()});
            schema_edited = schema_edited || item.concept_id == core::builtins::concept_id;
        }
        auto raw = delta;
        for (const auto &write : writes) {
            raw = raw.with_slot(write.slot, write.value, write.placement);
        }
        const SchemaReader binding_view(*this,
                                        std::make_shared<const PendingDelta>(std::move(raw)));
        for (const auto &write : writes) {
            const auto &slot = write.slot;
            const auto previous = before.resolve_slot(slot.instance, slot.property, slot.key);
            // A migrated output creates local ownership even when it equals an
            // inherited value, or is an explicit absence over an empty slot.
            const auto own = Layout::slot(base_.layers().front().storage, slot);
            const auto assigned = advance();
            assignments = remember_assignment(std::move(assignments), slot, false, assigned,
                                              {previous.value, materialization && !own.found,
                                               previous.placement,
                                               previous.layer == base_.layers().front().handle});
            const auto position =
                write.value && !write.placement
                    ? position_for_set(with_pending(std::make_shared<const PendingDelta>(delta)),
                                       binding_view, slot)
                    : write.placement;
            delta = delta.with_slot(slot, write.value, position);
            auto record = write.value ? core::Records::set(slot, *write.value, position)
                                      : core::Records::remove(slot);
            records.push_back({std::move(record), slot, std::nullopt, false, assigned});
        }
        auto candidate = std::make_shared<const PendingDelta>(std::move(delta));
        const SchemaReader selected(*this, candidate);
        for (const auto &item : instances) {
            if (selected.concept_of(item.concept_id) != core::builtins::concept_id) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
        }
        for (const auto &write : writes) {
            const auto &slot = write.slot;
            if (write.value) {
                schema::validate_slot(selected, slot.instance, slot.property, slot.key,
                                      *write.value);
            } else {
                schema::validate_removal(selected, slot);
            }
            schema_edited = schema_edited ||
                            schema::changes_concept_schema(selected, slot.instance, slot.property);
        }
        if (schema_edited) {
            schema::validate_schema(selected, selected.visible_concepts());
        }
        for (const auto &write : store_writes) {
            if (write.value.is_reference() && write.value.as_reference()) {
                try {
                    (void)selected.concept_of(*write.value.as_reference());
                } catch (const core::KeyError &) {
                    throw core::ValueError(core::ValueFault::wrong_reference_target);
                }
            }
            const core::PropertyRef slot{core::Uuid{}, write.property, write.key};
            const auto assigned = advance();
            assignments = remember_assignment(std::move(assignments), slot, true, assigned,
                                              {try_get_store(write.property, write.key)});
            candidate = std::make_shared<const PendingDelta>(
                candidate->with_store(write.property, write.key, write.value));
            records.push_back({core::Records::set_store(write.property, write.key, write.value),
                               slot, std::nullopt, true, assigned});
        }
        accept(std::move(candidate), std::move(assignments), std::move(records),
               materialization);
    }

    void set(core::PropertyRef slot, core::Value value, bool move_map_entry = false,
             bool old_epoch = false) {
        require_open();
        const SchemaReader current(*this, pending_, clean_schema());
        schema::validate_slot(current, slot.instance, slot.property, slot.key, value);
        auto previous = current.raw_slot(slot);
        // Accepted calls are journalled even when currently equal. Preparation
        // decides the final slot effect against its first captured original.
        const auto position =
            slot.key.is_none() && !move_map_entry
                ? std::nullopt
                : position_for_set(view(), current, slot, move_map_entry, &previous);
        const auto number = next_operation();
        auto assignments =
            remember_assignment(assignments_, slot, false, number, std::move(previous));
        auto candidate =
            std::make_shared<const PendingDelta>(pending_->with_slot(slot, value, position));
        validate_candidate(SchemaReader(*this, candidate), slot.instance, slot.property);
        const auto record = core::Records::set(slot, value, position);
        accept(std::move(candidate), std::move(assignments),
               {{record, std::move(slot), std::nullopt, false, number, old_epoch}});
    }

    void remove(core::PropertyRef slot, bool old_epoch = false) {
        require_open();
        auto previous = SchemaReader(*this, pending_).raw_slot(slot);
        if (!previous.value) {
            throw core::KeyError(core::KeyFault::missing_value);
        }
        const auto number = next_operation();
        auto assignments =
            remember_assignment(assignments_, slot, false, number, std::move(previous));
        auto candidate =
            std::make_shared<const PendingDelta>(pending_->with_slot(slot, std::nullopt));
        const SchemaReader prospective(*this, candidate);
        schema::validate_removal(prospective, slot);
        validate_candidate(prospective, slot.instance, slot.property);
        const auto record = core::Records::remove(slot);
        accept(std::move(candidate), std::move(assignments),
               {{record, std::move(slot), std::nullopt, false, number, old_epoch}});
    }

  private:
    void create(core::Uuid instance, core::Uuid concept_id, std::string_view name,
                std::span<const core::InitialProperty> initial, std::optional<core::Uuid> owner) {
        require_open();
        const SchemaReader current(*this, pending_, clean_schema());
        if (current.concept_of(concept_id) != core::builtins::concept_id) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        if (current.try_concept_of(instance)) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        auto delta = pending_->with_instance(instance, concept_id);
        std::vector<core::InitialProperty> named_values;
        std::span<const core::InitialProperty> values = initial;
        if (!name.empty()) {
            named_values.reserve(initial.size() + 1U);
            named_values.push_back(
                {"name", core::Key::none(), core::Value::string(std::string(name))});
            named_values.insert(named_values.end(), initial.begin(), initial.end());
            values = named_values;
        }
        const bool ordinary_record = concept_id != core::builtins::concept_id &&
                                     concept_id != core::builtins::property_id;
        std::shared_ptr<const PendingDelta> validation_delta;
        if (ordinary_record) {
            validation_delta = std::make_shared<const PendingDelta>(delta);
        } else {
            auto raw = delta;
            for (const auto &value : values) {
                raw = raw.with_slot({instance, value.property, value.key}, value.value);
            }
            validation_delta = std::make_shared<const PendingDelta>(std::move(raw));
        }
        const SchemaReader selected(*this, std::move(validation_delta),
                                    ordinary_record && clean_schema());
        std::vector<Operation> records;
        records.reserve(1U + values.size() + (owner ? 1U : 0U));
        auto assignments = assignments_;
        auto number = next_operation();
        records.push_back(
            {core::Records::create(instance, concept_id), std::nullopt, instance, false, number});
        for (const auto &value : values) {
            schema::validate_slot(selected, instance, value.property, value.key, value.value);
            number = number.next();
            core::PropertyRef slot{instance, value.property, value.key};
            const bool initial_scalar =
                ordinary_record && slot.key.is_none() && !value.value.is_reference();
            assignments = remember_assignment(std::move(assignments), slot, false, number, {},
                                              initial_scalar);
            const auto position =
                slot.key.is_none()
                    ? std::nullopt
                    : position_for_set(with_pending(std::make_shared<const PendingDelta>(delta)),
                                       selected, slot);
            delta = delta.with_slot(slot, value.value, position);
            records.push_back({core::Records::set(slot, value.value, position), std::move(slot),
                               std::nullopt, false, number});
        }
        auto candidate = std::make_shared<const PendingDelta>(std::move(delta));
        if (concept_id == core::builtins::concept_id) {
            const auto concepts = selected.visible_concepts();
            schema::validate_schema(selected, concepts);
        }
        if (owner) {
            schema::detail::require_concept(current, *owner);
            core::PropertyRef attachment{*owner, "properties", core::Key::text(std::string(name))};
            const auto previous = current.try_get(*owner, attachment.property, attachment.key);
            if (previous) {
                throw core::ValueError(core::ValueFault::conflicting_definition);
            }
            const auto reference = core::Value::reference(instance);
            schema::validate_slot(selected, *owner, attachment.property, attachment.key, reference);
            const auto position = position_for_set(with_pending(candidate), selected, attachment);
            candidate =
                std::make_shared<const PendingDelta>(candidate->with_slot(attachment, reference, position));
            validate_candidate(SchemaReader(*this, candidate), *owner, attachment.property);
            number = number.next();
            assignments =
                remember_assignment(std::move(assignments), attachment, false, number, {previous});
            records.push_back({core::Records::set(attachment, reference, position),
                               std::move(attachment), std::nullopt, false, number});
        }
        accept(std::move(candidate), std::move(assignments), std::move(records));
    }

  public:
    void create(core::Uuid instance, core::Uuid concept_id, std::string_view name,
                std::span<const core::InitialProperty> initial) {
        create(instance, concept_id, name, initial, std::nullopt);
    }

    void create_property_definition(core::Uuid instance, core::Uuid owner, std::string_view name,
                                    std::span<const core::InitialProperty> initial) {
        require_open();
        core::require_property_name(name);
        if (std::ranges::any_of(initial, [](const auto &field) { return field.property == "name"; })) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        create(instance, core::builtins::property_id, name, initial, owner);
    }

    std::optional<core::Value> try_get_store(std::string_view property,
                                             const core::Key &key) const {
        core::require_property_name(property);
        if (const auto value = pending_->stores.find(model_detail::pending_store_key(property, key))) {
            return value->value;
        }
        return Layout::store_slot(base_.layers().front().storage, property, key).value;
    }

    void set_store(std::string_view property, const core::Key &key, core::Value value) {
        require_open();
        core::require_property_name(property);
        if (value.is_reference() && value.as_reference()) {
            try {
                static_cast<void>(SchemaReader(*this, pending_).concept_of(*value.as_reference()));
            } catch (const core::KeyError &) {
                throw core::ValueError(core::ValueFault::wrong_reference_target);
            }
        }
        const auto previous = try_get_store(property, key);
        const core::PropertyRef slot{core::Uuid{}, std::string(property), key};
        const auto number = next_operation();
        auto assignments = remember_assignment(assignments_, slot, true, number, {previous});
        auto candidate = std::make_shared<const PendingDelta>(
            pending_->with_store(std::string(property), key, value));
        const auto record = core::Records::set_store(property, key, value);
        accept(std::move(candidate), std::move(assignments),
               {{record, slot, std::nullopt, true, number}});
    }

  private:
    bool publishes_slot(const SlotDelta &final, const Original &original,
                        const SchemaReader &selected) const {
        if (original.preserve_ownership || final.value != original.value) {
            return true;
        }
        if (!final.value || !final.placement) {
            return false;
        }
        const auto &slot = final.slot;
        const auto binding = schema::property_definition(
            selected, selected.concept_of(slot.instance), slot.property);
        if (!binding || binding->shape != "map" || original.placement == final.placement) {
            return false;
        }
        const auto &old = original.placement;
        const auto &next = *final.placement;
        return !old || !next.authored || old->incarnation != next.incarnation ||
               base_.inherited_map_fallback(slot, *old) != next.authored;
    }

  public:
    bool publishes_slot(const SlotDelta &final) const {
        const auto *assignment = assignments_.find(operation_key(final.slot, false));
        if (!assignment) {
            throw base::Damaged(base::Damage::inconsistent, "missing pending original");
        }
        return publishes_slot(final, *assignment->original,
                              SchemaReader(*this, pending_, clean_schema()));
    }

    Prepared prepare(core::ChangeNumber after, bool allow_fresh_scalar_writes = false) const {
        require_open();
        const bool collect_fresh_writes =
            allow_fresh_scalar_writes && !staged_schema_ && materializations_ == 0;
        Prepared result;
        result.creations = pending_->creation_order();
        const SchemaReader selected(*this, pending_, clean_schema());
        // Retain immutable roots during resolution. Visit only final slots,
        // in the same ordinal order as the accepted record stream.
        struct Final {
            const Assignment *assignment;
            const SlotDelta *slot;
            const StoreDelta *store;
        };
        const auto pending = pending_;
        const auto assignments = assignments_;
        std::vector<Final> finals;
        const auto lookup = [&](const core::PropertyRef &slot, bool store) {
            const auto *found = assignments.find(operation_key(slot, store));
            if (!found) {
                throw base::Damaged(base::Damage::inconsistent, "missing pending original");
            }
            return found;
        };
        pending->slots.for_each([&](const SlotDelta &slot) {
            finals.push_back({lookup(slot.slot, false), &slot, nullptr});
        });
        pending->stores.for_each([&](const StoreDelta &store) {
            finals.push_back({lookup({core::Uuid{}, store.property, store.key}, true),
                              nullptr, &store});
        });
        std::sort(finals.begin(), finals.end(), [](const Final &a, const Final &b) {
            return a.assignment->last < b.assignment->last;
        });
        std::vector<const SlotDelta *> equal_writes;
        bool schema_edited = false;
        for (auto &item : finals) {
            const auto &original = *item.assignment->original;
            if (item.store) {
                if (original.value != item.store->value) {
                    result.store_writes.push_back(*item.store);
                } else {
                    item.assignment = nullptr;
                }
                continue;
            }
            const auto &final = *item.slot;
            schema_edited = schema_edited ||
                            schema::changes_write_validation(selected, final.slot);
            if (publishes_slot(final, original, selected)) {
                if (collect_fresh_writes && item.assignment->initial_scalar) {
                    result.fresh_scalar_writes.push_back(result.writes.size());
                }
                result.writes.push_back(final);
            } else if (final.value && original.locally_owned) {
                equal_writes.push_back(&final);
            } else {
                item.assignment = nullptr;
            }
        }
        if (result.creations.empty() && result.writes.empty() && result.store_writes.empty()) {
            return result;
        }
        // Equal local rewrites follow other writes when a change wins.
        for (const auto *write : equal_writes) {
            result.writes.push_back(*write);
        }
        std::vector<core::ReplayDecision> decisions;
        decisions.reserve(operation_count_);
        for (std::size_t index = 0; index < operation_count_; ++index) {
            decisions.push_back({core::NumericCodec::from_external<core::OperationNumber>(index + 1),
                                 core::ReplayEffect::dropped});
        }
        const auto effective = [&](core::OperationNumber number) {
            decisions.at(core::NumericCodec::to_external(number) - 1).effect =
                core::ReplayEffect::effective;
        };
        for (const auto number : creation_numbers_) {
            effective(number);
        }
        for (const auto &item : finals) {
            if (item.assignment) {
                effective(item.assignment->last);
            }
        }
        if (schema_edited && !result.writes.empty()) {
            validate_pending_schema(selected, result.writes);
            result.fresh_scalar_writes.clear();
        }
        result.change = after.next();
        std::vector<core::Uuid> creations;
        for (const auto &value : result.creations) {
            creations.push_back(value.instance);
        }
        result.body = core::Commits::make(result.change, after, decisions, creations);
        return result;
    }

    static void apply(typename Storage::Writer &writer, const Prepared &prepared,
                      const View *publication_base = nullptr, bool replay = false,
                      const std::map<typename View::Collection, bool> &replay_shapes = {}) {
        struct Claim {
            core::Key key;
            std::optional<core::MapPlacement> pair;
        };
        std::map<typename View::Collection, std::map<core::PlacementToken, Claim>> seen;
        const auto claim = [&](const core::PropertyRef &slot, const core::PlacementToken &token,
                               const std::optional<core::MapPlacement> &pair) {
            auto &collection = seen[{slot.instance, slot.property}];
            const auto [prior, added] = collection.try_emplace(token, Claim{slot.key, pair});
            if (!added) {
                if (prior->second.key != slot.key || (pair && prior->second.pair && pair != prior->second.pair)) {
                    throw base::Damaged(base::Damage::inconsistent, "map placement identity");
                }
                if (pair) {
                    prior->second.pair = pair;
                }
            }
        };
        for (const auto &effect : prepared.writes) {
            const bool live_keyed = effect.value && !effect.slot.key.is_none();
            if (live_keyed != effect.placement.has_value()) {
                throw base::Damaged(base::Damage::inconsistent, "invalid live keyed placement");
            }
            if (effect.placement) {
                claim(effect.slot, effect.placement->incarnation, {});
                if (effect.placement->authored) {
                    claim(effect.slot, effect.placement->authored->token, effect.placement->authored);
                }
            }
        }
        for (const auto &activation : prepared.activations) {
            for (const auto &entry : activation.entries) {
                const core::PropertyRef slot{activation.instance, activation.property, entry.key};
                claim(slot, entry.incarnation, {});
                claim(slot, entry.placement.token, entry.placement);
            }
        }
        if (publication_base && replay) {
            for (const auto &[address, incoming] : seen) {
                const auto &[instance, property] = address;
                if (!publication_base->instance_origin(instance)) {
                    continue;
                }
                const auto verify = [&](const auto &key, const auto &token,
                                        const std::optional<core::MapPlacement> &pair) {
                    const auto found = incoming.find(token);
                    if (found != incoming.end() &&
                        (found->second.key != key || (pair && found->second.pair && pair != found->second.pair))) {
                        throw base::Damaged(base::Damage::inconsistent, "replayed map placement identity");
                    }
                };
                const auto is_map = [&] {
                    if (const auto known = replay_shapes.find(address); known != replay_shapes.end()) {
                        return known->second;
                    }
                    const auto binding = publication_base->collection_definition(instance, property);
                    return binding && binding->shape == "map";
                }();
                for (const auto &key : publication_base->keys(instance, property)) {
                    const auto raw = publication_base->resolve_slot(instance, property, key).placement;
                    if (!raw) {
                        throw base::Damaged(base::Damage::inconsistent, "missing replay baseline incarnation");
                    }
                    verify(key, raw->incarnation, {});
                    if (raw->authored) {
                        verify(key, raw->authored->token, raw->authored);
                    }
                    if (is_map) {
                        const auto effective = publication_base->map_placement({instance, property, key});
                        verify(key, effective.token, effective);
                    }
                }
            }
        }
        // Only ordinary live commits supply the fresh scalar proof. Keep the
        // standard creation sequence for replay, schema changes and mixed effects.
        const bool batch_creation_counter = !replay && !prepared.writes.empty() &&
            prepared.fresh_scalar_writes.size() == prepared.writes.size() &&
            prepared.store_writes.empty() && prepared.activations.empty();
        if (!batch_creation_counter || !Layout::try_create_batch(writer, prepared.creations)) {
            for (const auto &value : prepared.creations) {
                Layout::create(writer, value.instance, value.concept_id);
            }
        }
        const auto continued = [publication_base](const auto &value) {
            return publication_base
                ? publication_base->continued_link_binding(value.slot, value.value) : std::nullopt;
        };
        bool batched = false;
        if constexpr (requires(typename Storage::Writer &target) {
                          target.put_fresh(std::vector<typename Storage::Writer::FreshRow>{});
                      }) {
            constexpr std::size_t minimum_fresh_batch = 32;
            if (!replay && prepared.writes.size() >= minimum_fresh_batch &&
                prepared.fresh_scalar_writes.size() == prepared.writes.size()) {
                std::vector<typename Storage::Writer::FreshRow> rows;
                rows.reserve(prepared.writes.size());
                // Intern IDs in logical write order before the storage layer sorts keys.
                for (const auto &value : prepared.writes) {
                    rows.push_back(Layout::fresh_scalar_row(
                        writer, value.slot, value.value, prepared.change, continued(value)));
                }
                writer.put_fresh(std::move(rows));
                batched = true;
            }
        }
        if (!batched) {
            const auto fresh_end = prepared.fresh_scalar_writes.end();
            auto fresh = replay ? fresh_end : prepared.fresh_scalar_writes.begin();
            for (std::size_t index = 0; index < prepared.writes.size(); ++index) {
                const auto &value = prepared.writes[index];
                const bool prior_slot_known_absent = fresh != fresh_end && *fresh == index;
                if (prior_slot_known_absent) {
                    ++fresh;
                }
                Layout::write(writer, value.slot, value.value, value.placement, prepared.change,
                              continued(value), prior_slot_known_absent);
            }
        }
        for (const auto &value : prepared.store_writes) {
            Layout::write_store(writer, value.property, value.key, value.value);
        }
        for (const auto &activation : prepared.activations) {
            Layout::write_activation(writer, activation);
        }
    }

    JournalResult make_durable(const Prepared &prepared) {
        require_open();
        if (!prepared.body) {
            journal_.rollback();
            open_ = false;
            return JournalResult::confirmed();
        }
        const auto result = journal_.make_durable(*prepared.body);
        if (result.durability == Durability::confirmed) {
            open_ = false;
        }
        return result;
    }

    void rollback() noexcept {
        if (open_) {
            journal_.rollback();
            open_ = false;
        }
    }
};
} // namespace gyldan::engine
