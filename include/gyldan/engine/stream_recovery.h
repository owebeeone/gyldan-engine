// Logical recovery of a single captured change. Scratch is private to this
// validation. No replay cursor stages a journal record or publishes a model.
#pragma once
#include <gyldan/engine/replay.h>
#include <gyldan/engine/transaction_workspace.h>
#include <gyldan/engine/value_codec.h>

namespace gyldan::engine::stream {
namespace recovery_detail {
using replay_detail::inconsistent;
using core::NumericCodec;

inline void require(bool valid) {
    if (!valid) {
        inconsistent();
    }
}

// Creation keys sort by rank and end with the original operation number.
inline void append_number(base::Bytes &bytes, std::uint64_t value) {
    for (unsigned i = 8; i != 0; --i) {
        bytes.push_back(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
    }
}

inline std::uint64_t number(base::ByteView bytes) {
    std::uint64_t result = 0;
    for (const auto byte : bytes) {
        result = (result << 8) | byte;
    }
    return result;
}

template <class T> T take(Cursor<Metadata> &cursor) {
    auto row = cursor.next();
    require(row && std::holds_alternative<T>(*row));
    return std::get<T>(std::move(*row));
}

class Effects final : public Sequence<Operation> {
    std::shared_ptr<const Snapshot> snapshot_;
    const Sequence<Metadata> &metadata_;
    core::DecodeLimits limits_;

    struct Reader final : Cursor<Operation> {
        std::unique_ptr<Cursor<Cell>> rows;
        core::DecodeLimits limits;

        std::unique_ptr<Cursor<Operation>> operations;
        std::unique_ptr<Cursor<Metadata>> decisions;

        explicit Reader(const Effects &source)
            : rows(source.snapshot_->scan(Table::effects, {})), limits(source.limits_),
              operations(source.snapshot_->operations().open()),
              decisions(source.metadata_.open()) {}

        std::optional<Operation> next() override {
            // Creation rank is independent of journal order. Ordinary writes
            // follow in operation order, so zip the already validated streams
            // instead of copying each retained record into another tree.
            if (rows) {
                if (auto row = rows->next()) {
                    const auto ordinal = number(base::ByteView(row->key).last(8));
                    return Operation{NumericCodec::from_external<core::OperationNumber>(ordinal),
                                     core::decode_record(row->value, limits)};
                }
                rows.reset();
            }
            while (auto row = operations->next()) {
                const auto decision = take<core::ReplayDecision>(*decisions);
                if (decision.effect == core::ReplayEffect::effective &&
                    row->record.wire().kind != core::RecordKind::Create) {
                    return row;
                }
            }
            return {};
        }
    };

  public:
    Effects(std::shared_ptr<const Snapshot> snapshot, const Sequence<Metadata> &metadata,
            core::DecodeLimits limits)
        : snapshot_(std::move(snapshot)), metadata_(metadata), limits_(limits) {}

    const Snapshot &snapshot() const {
        return *snapshot_;
    }

    std::unique_ptr<Cursor<Operation>> open() const override {
        return std::make_unique<Reader>(*this);
    }
};

class Resolution final : public Resolved {
    std::shared_ptr<const Change> source_;
    Effects effects_;

  public:
    Resolution(std::shared_ptr<const Change> source, std::shared_ptr<const Snapshot> snapshot,
               core::DecodeLimits limits)
        : source_(std::move(source)), effects_(std::move(snapshot), source_->metadata(), limits) {}

    const core::Record &opening() const override {
        return source_->opening();
    }

    const Commit &commit() const override {
        return source_->commit();
    }

    const Sequence<Operation> &operations() const override {
        return snapshot().operations();
    }

    const Sequence<Metadata> &metadata() const override {
        return source_->metadata();
    }

    std::optional<core::Uuid> created_concept(core::Uuid instance) const override {
        if (auto kind = snapshot().find(Table::creations, instance.bytes())) {
            core::Uuid::Bytes bytes{};
            std::ranges::copy(*kind, bytes.begin());
            return core::Uuid::from_bytes(bytes);
        }
        return {};
    }

    const Sequence<Operation> &effects() const override {
        return effects_;
    }

    const Snapshot &snapshot() const override {
        return effects_.snapshot();
    }
};

inline void opening(const Change &input) {
    const auto &commit = input.commit();
    const auto &wire = input.opening().wire();
    const auto owner = commit.journal_owner;
    using Fields = core::RecordFields;
    using Kind = core::RecordKind;
    const auto check_base = [&](const auto &encoded) {
        const auto version = Fields::version(encoded);
        const auto &front = version.layers().front();
        require(front.handle == owner && front.change == commit.after_change);
    };
    switch (wire.kind) {
    case Kind::Root:
        require(Fields::uuid(wire.root->handle) == owner &&
                commit.after_change == core::ChangeNumber::before_first());
        break;
    case Kind::Child:
        require(Fields::uuid(wire.child->handle) != owner &&
                Fields::uuid(wire.child->links.front().parent) == owner);
        check_base(wire.child->links.front().capture);
        break;
    case Kind::Close:
        require(Fields::uuid(wire.close->handle) == owner);
        break;
    case Kind::Begin:
        require(Fields::uuid(wire.begin->handle) == owner);
        check_base(wire.begin->version);
        break;
    case Kind::Merge:
        require(Fields::uuid(wire.merge->destination) == owner);
        check_base(wire.merge->destination_version);
        break;
    default:
        inconsistent();
    }
    if (wire.kind == Kind::Begin || wire.kind == Kind::Merge) {
        require(commit.change && *commit.change > commit.after_change &&
                *commit.change == commit.after_change.next());
    } else {
        require(!commit.change && !commit.totals.operations && !commit.totals.activations);
    }
}

inline void claim(Batch &batch, Table table, base::ByteView key) {
    require(!batch.find(table, key));
    batch.put(table, key, {});
}

// Core admits the local grammar and ordering. Preserve uniqueness across
// the entire collection and within each proof without resident sets.
inline void groups(Batch &batch, const Commit &commit, Cursor<Metadata> &cursor) {
    auto sources = commit.totals.sources;
    auto entries = commit.totals.entries;
    for (auto left = commit.totals.activations; left; --left) {
        const auto group = take<core::stream::Activation>(cursor);
        require(group.owner.handle == commit.journal_owner && group.owner.change == commit.change &&
                group.source_count >= 2 && group.source_count <= sources &&
                group.entry_count <= entries);
        key_encoding::KeyWriter collection;
        collection.uuid(group.scope.bytes()).uuid(group.instance.bytes()).text(group.property);
        claim(batch, Table::activations, collection.bytes());
        sources -= group.source_count;
        entries -= group.entry_count;
        for (auto n = group.source_count; n; --n) {
            const auto source = take<core::BindingSource>(cursor);
            key_encoding::KeyWriter slot;
            slot.uuid(source.slot.instance.bytes()).text(source.slot.property);
            KeyCodec<>::append(slot, source.slot.key);
            auto address = slot.take();
            append_number(address, left);
            claim(batch, Table::schema, address);
        }
        for (auto n = group.entry_count; n; --n) {
            const auto entry = take<core::MapActivationEntry>(cursor);
            key_encoding::KeyWriter key;
            KeyCodec<>::append(key, entry.key);
            auto address = key.take();
            append_number(address, left);
            claim(batch, Table::placements, address);
            base::Bytes token;
            append_number(token, left);
            append_number(token, entry.incarnation.rank);
            base::append(token, entry.incarnation.origin.bytes());
            claim(batch, Table::originals, token);
        }
    }
    require(!sources && !entries && !cursor.next());
}

inline void index(Batch &batch, const Change &input, const core::DecodeLimits &limits) {
    const auto &commit = input.commit();
    auto rows = input.operations().open();
    auto metadata = input.metadata().open();
    std::uint64_t count = 0, created = 0;
    bool effective = false;
    while (auto row = rows->next()) {
        require(count < commit.totals.operations);
        ++count;
        const auto decision = take<core::ReplayDecision>(*metadata);
        require(NumericCodec::to_external(row->number) == count &&
                decision.operation == row->number);
        const bool keep = decision.effect == core::ReplayEffect::effective;
        effective |= keep;
        const auto &record = row->record;
        record.require_decode_limits(limits);
        if (record.wire().kind == core::RecordKind::Create) {
            const auto instance = core::RecordFields::uuid(record.wire().create->instance);
            require(keep && !batch.find(Table::creations, instance.bytes()));
            base::Bytes value;
            append_number(value, count);
            base::append(value, core::RecordFields::uuid(record.wire().create->concept_id).bytes());
            base::append(value, record.encoded());
            batch.put(Table::creations, instance.bytes(), value);
            ++created;
        } else {
            const auto slot = replay_detail::slot(record);
            require(slot.has_value());
            const auto &[instance, property, key] = *slot;
            key_encoding::KeyWriter identity;
            if (instance) {
                identity.uuid(instance->bytes());
            }
            identity.text(property);
            KeyCodec<>::append(identity, key);
            const auto table = instance ? Table::slots : Table::stores;
            // Any write after an effective write, including a dropped one,
            // contradicts the decision that selected that earlier operation.
            require(!batch.find(table, identity.bytes()));
            if (keep) {
                batch.put(table, identity.bytes(), {});
            }
        }
        batch.append(*row);
    }
    require(count == commit.totals.operations && created == commit.totals.creations &&
            effective == commit.change.has_value());
    for (std::uint64_t i = 0; i < created; ++i) {
        const auto row = take<core::stream::Creation>(*metadata);
        require(row.rank == i + 1);
        const auto pending = batch.find(Table::creations, row.instance.bytes());
        // Unranked entries hold ordinal, concept and record. After consuming
        // the rank only the concept UUID remains, excluding duplicate ranks.
        constexpr auto width = core::Uuid::Bytes{}.size();
        require(pending && pending->size() > 8 + width);
        base::Bytes order{0};
        append_number(order, row.rank);
        base::append(order, base::ByteView(*pending).first(8));
        batch.put(Table::effects, order, base::ByteView(*pending).subspan(8 + width));
        batch.put(Table::creations, row.instance.bytes(), base::ByteView(*pending).subspan(8, width));
    }
    groups(batch, commit, *metadata);
}
} // namespace recovery_detail

// The assembly binds a captured change and a read-only validator for the
// selected model and its dependency witnesses. Give each attempt a fresh
// workspace. Discard it on failure, including a failed model check after
// installing its private snapshot. Only a successful return permits prepare.
class WorkspaceReplayResolver final : public ReplayResolver {
    std::shared_ptr<const Change> captured_;
    std::function<void(const Resolved &)> validate_base_;
    core::DecodeLimits limits_;

  public:
    WorkspaceReplayResolver(std::shared_ptr<const Change> captured,
                            std::function<void(const Resolved &)> validate_base,
                            core::DecodeLimits limits = {})
        : captured_(std::move(captured)), validate_base_(std::move(validate_base)),
          limits_(limits) {}

    std::unique_ptr<const Resolved> validate(const Change &input, Workspace &scratch) override {
        recovery_detail::require(&input == captured_.get());
        input.opening().require_decode_limits(limits_);
        recovery_detail::opening(input);
        auto batch = scratch.begin();
        recovery_detail::index(*batch, input, limits_);
        // Replay has no live editing revision. Its ordinal count includes
        // every recorded operation, including dropped assignments.
        batch->seal({core::RevisionNumber::initial(), input.commit().totals.operations});
        batch->install();
        batch.reset();
        auto result =
            std::make_unique<recovery_detail::Resolution>(captured_, scratch.snapshot(), limits_);
        validate_base_(*result);
        return result;
    }
};
} // namespace gyldan::engine::stream
