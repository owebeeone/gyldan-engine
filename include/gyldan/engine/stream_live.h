// Ordinary v6 transactions over a pinned committed base and an exclusive
// workspace. Schema edits, migrations, keyed placements and handle control
// operations require separate planners. No fall-back after journal staging.
#pragma once
#include <gyldan/engine/migration_metadata.h>
#include <gyldan/engine/migration_store.h>
#include <gyldan/engine/stream_writer.h>

namespace gyldan::engine::stream {
namespace live_detail {
using Fields = core::RecordFields;
using Kind = core::RecordKind;

template <class Row> core::PropertyRef address(const Row &row) {
    return {Fields::uuid(row.instance), std::string(row.property), Fields::key(row.key)};
}

// Readers of an accepted root retain both the workspace and the captured
// model. During preflight, a borrowed reader also sees this call's prefix.
template <class Base> class Reader {
    std::shared_ptr<const Base> base_;
    std::shared_ptr<const Snapshot> pin_;
    const View *root_;
    const Resolved *final_ = nullptr;

    std::optional<core::Uuid> created_concept(core::Uuid id) const {
        if (final_) {
            return final_->created_concept(id);
        }
        if (auto row = writer_detail::latest(*root_, Table::instances, id.bytes())) {
            return Fields::uuid(row->wire().create->concept_id);
        }
        return {};
    }

    // Validation of the final projection only needs new identities.
    // Every scalar has a single decision and schema edits are excluded.
    std::optional<core::Record> latest(Table table, base::ByteView key) const {
        if (final_) {
            return {};
        }
        return writer_detail::latest(*root_, table, key);
    }

  public:
    Reader(std::shared_ptr<const Base> base, std::shared_ptr<const Snapshot> pin)
        : base_(std::move(base)), pin_(std::move(pin)), root_(pin_.get()) {}

    Reader(std::shared_ptr<const Base> base, const View &candidate)
        : base_(std::move(base)), root_(&candidate) {}

    Reader(std::shared_ptr<const Base> base, const Resolved &change)
        : base_(std::move(base)), root_(nullptr), final_(&change) {}

    bool already_created(core::Uuid id) const {
        return (!final_ && root_->find(Table::instances, id.bytes())) ||
               base_->instance_origin(id).has_value();
    }

    std::optional<core::Uuid> try_concept_of(core::Uuid id) const {
        if (auto kind = created_concept(id)) {
            return kind;
        }
        if (auto origin = base_->instance_origin(id)) {
            return origin->first;
        }
        return {};
    }

    core::Uuid concept_of(core::Uuid id) const {
        if (auto kind = try_concept_of(id)) {
            return *kind;
        }
        throw core::KeyError(core::KeyFault::unknown_instance);
    }

    std::optional<core::Value> try_get(core::Uuid id, std::string_view name,
                                       const core::Key &key = core::Key::none()) const {
        core::require_property_name(name);
        const auto slot = model_detail::pending_slot_key({id, std::string(name), key});
        if (auto hit = latest(Table::slots, slot)) {
            if (hit->wire().kind == Kind::Remove) {
                return {};
            }
            return Fields::value(hit->wire().set->value);
        }
        if (created_concept(id)) {
            return {};
        }
        return base_->try_get(id, name, key);
    }

    std::optional<core::Value> try_get_store(std::string_view name,
                                             const core::Key &key = core::Key::none()) const {
        core::require_property_name(name);
        if (auto hit = latest(Table::stores, model_detail::pending_store_key(name, key))) {
            return Fields::value(hit->wire().set_store->value);
        }
        return base_->try_get_store(name, key);
    }

    // The scalar path cannot introduce or remove collection entries.
    std::vector<core::Key> keys(core::Uuid id, std::string_view name) const {
        core::require_property_name(name);
        if (created_concept(id)) {
            return {};
        }
        return base_->keys(id, name);
    }
};

inline void require_data(core::Uuid instance, core::Uuid kind) {
    if (migration::is_metadata_concept(kind) || migration::is_vocabulary_record(instance)) {
        throw core::StateError(core::StateFault::immutable_migration_metadata);
    }
    if (kind == core::builtins::concept_id || kind == core::builtins::property_id) {
        throw std::invalid_argument("schema edits require a schema planner");
    }
}

template <class Base>
void check_operation(const Reader<Base> &reader, const core::Record &record) {
    const auto &wire = record.wire();
    if (wire.kind == Kind::Create) {
        const auto kind = Fields::uuid(wire.create->concept_id);
        const auto instance = Fields::uuid(wire.create->instance);
        require_data(instance, kind);
        if (reader.concept_of(kind) != core::builtins::concept_id) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        if (reader.already_created(instance)) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        return;
    }
    if (wire.kind == Kind::SetStore) {
        const auto &row = *wire.set_store;
        if (row.property == migration::applied_store_property) {
            throw core::StateError(core::StateFault::immutable_migration_metadata);
        }
        core::require_property_name(row.property);
        const auto value = Fields::value(row.value);
        if (value.is_reference() && value.as_reference() &&
            !reader.try_concept_of(*value.as_reference())) {
            throw core::ValueError(core::ValueFault::wrong_reference_target);
        }
        return;
    }
    if (wire.kind != Kind::Set && wire.kind != Kind::Remove) {
        throw std::invalid_argument("expected ordinary operation");
    }
    const auto slot = wire.set ? address(*wire.set) : address(*wire.remove);
    if (!slot.key.is_none() || (wire.set && Fields::keyed_placement(*wire.set))) {
        throw std::invalid_argument("keyed writes require a placement planner");
    }
    require_data(slot.instance, reader.concept_of(slot.instance));
    if (wire.set) {
        schema::validate_slot(reader, slot.instance, slot.property, slot.key,
                              Fields::value(wire.set->value));
    } else {
        if (!reader.try_get(slot.instance, slot.property, slot.key)) {
            throw core::KeyError(core::KeyFault::missing_value);
        }
        schema::validate_removal(reader, slot);
    }
}
} // namespace live_detail

// The resolver already proved uniqueness and creation rank coverage.
// All creations are addressable from this snapshot, including targets
// later in replay order. No transaction-sized prospective model is needed.
template <class Base> void validate_fixed_effects(const Resolved &change, const Base &base) {
    const live_detail::Reader<Base> reader(std::make_shared<const Base>(base), change);
    auto rows = change.physical_effects().open();
    try {
        while (const auto op = rows->next()) {
            live_detail::check_operation(reader, op->record);
        }
    } catch (const core::KeyError &) {
        throw base::Damaged(base::Damage::inconsistent, "missing transaction target");
    } catch (const core::ValueError &) {
        throw base::Damaged(base::Damage::inconsistent, "invalid transaction value");
    } catch (const core::StateError &) {
        throw base::Damaged(base::Damage::inconsistent, "reserved transaction effect");
    } catch (const std::invalid_argument &) {
        throw base::Damaged(base::Damage::inconsistent, "unsupported transaction effect");
    }
}

template <class Mark, class Base> class LiveTransaction {
    Workspace &workspace_;
    Attempt<Mark> &journal_;
    core::Uuid owner_;
    core::Uuid attempt_;
    core::Record opening_;
    std::shared_ptr<const Base> base_;
    bool frozen_ = false;

    void require_open() const {
        if (frozen_ || journal_.poisoned()) {
            throw core::StateError(core::StateFault::no_transaction);
        }
    }

    // Read each original only for the last accepted assignment. The pinned
    // baseline cannot move between the first call and final classification.
    Disposition classify(const Snapshot &root, const Operation &operation) const {
        using Fields = core::RecordFields;
        const auto &wire = operation.record.wire();
        if (wire.set_store) {
            const auto &row = *wire.set_store;
            return base_->try_get_store(row.property, Fields::key(row.key)) == Fields::value(row.value)
                       ? Disposition::dropped : Disposition::effective;
        }
        const auto slot = wire.set ? live_detail::address(*wire.set)
                                   : live_detail::address(*wire.remove);
        if (root.find(Table::instances, slot.instance.bytes())) {
            return wire.set ? Disposition::effective : Disposition::dropped;
        }
        const auto original = base_->resolve_slot(slot.instance, slot.property, slot.key);
        if (!wire.set) {
            return original.value ? Disposition::effective : Disposition::dropped;
        }
        if (original.value != Fields::value(wire.set->value)) {
            return Disposition::effective;
        }
        return original.layer == owner_ ? Disposition::equal_local : Disposition::dropped;
    }

  public:
    LiveTransaction(Workspace &workspace, Attempt<Mark> &journal, core::Uuid owner,
                    core::Uuid attempt, core::Record opening, const Base &base)
        : workspace_(workspace), journal_(journal), owner_(owner), attempt_(attempt),
          opening_(std::move(opening)), base_(std::make_shared<const Base>(base)) {
        const auto &begin = opening_.wire().begin;
        if (!begin || core::RecordFields::uuid(begin->handle) != owner ||
            base_->version().layers().front().handle != owner ||
            core::RecordFields::version(begin->version) != base_->version()) {
            throw std::invalid_argument("live transaction base mismatch");
        }
    }

    LiveTransaction(const LiveTransaction &) = delete;
    LiveTransaction &operator=(const LiveTransaction &) = delete;

    live_detail::Reader<Base> view() const {
        require_open();
        return {base_, workspace_.snapshot()};
    }

    template <class Produce> void stage_checked(Produce &&produce) {
        require_open();
        stage_call(workspace_, journal_, false, std::forward<Produce>(produce),
                   [&](const View &batch, const core::Record &row) {
                       live_detail::check_operation(live_detail::Reader<Base>(base_, batch), row);
                   });
    }

    // A null result asks the attempt owner to roll back without numbering.
    std::unique_ptr<const Resolved> freeze() {
        require_open();
        OrdinaryResolver resolver(workspace_, base_->version().layers().front().change,
                                  [&](const Snapshot &root, const Operation &op) {
                                      return classify(root, op);
                                  });
        auto result = resolver.freeze(owner_, attempt_, opening_, *workspace_.snapshot());
        frozen_ = true;
        return result;
    }
};
} // namespace gyldan::engine::stream
