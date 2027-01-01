// An admitted ordinary transaction. The caller binds the captured schema,
// ownership and original-value rules and validates each prospective call.
#pragma once
#include <functional>
#include <limits>
#include <gyldan/engine/model_view.h>
#include <gyldan/engine/transaction_workspace.h>

namespace gyldan::engine::stream {
namespace writer_detail {
inline base::Bytes ordinal(std::uint64_t n) {
    base::Bytes key(8);
    for (std::size_t i = 8; i != 0; n >>= 8) {
        key[--i] = static_cast<std::uint8_t>(n & 255);
    }
    return key;
}

inline std::pair<Table, base::Bytes> target(const core::Record &document) {
    const auto &wire = document.wire();
    using Fields = core::RecordFields;
    if (wire.kind == core::RecordKind::SetStore) {
        const auto &store = *wire.set_store;
        return {Table::stores, model_detail::pending_store_key(store.property, Fields::key(store.key))};
    }
    const auto slot = [](const auto &item) {
        return model_detail::pending_slot_key({core::RecordFields::uuid(item.instance),
                                              std::string(item.property),
                                              core::RecordFields::key(item.key)});
    };
    switch (wire.kind) {
    case core::RecordKind::Set: return {Table::slots, slot(*wire.set)};
    case core::RecordKind::Remove: return {Table::slots, slot(*wire.remove)};
    case core::RecordKind::Create: {
        const auto id = Fields::uuid(wire.create->instance);
        return {Table::instances, {id.bytes().begin(), id.bytes().end()}};
    }
    default: throw core::StateError(core::StateFault::no_transaction);
    }
}
} // namespace writer_detail

// Equal local rewrites follow ordinary writes only if some other effect wins.
enum class Disposition : std::uint8_t { dropped, effective, equal_local };

// Build the entire speculative root before journal staging. The producer
// supplies one validated record at a time. A producer must propagate errors.
template <class Mark, class Produce>
void stage_call(Workspace &workspace, Attempt<Mark> &attempt, bool materialization,
                Produce &&produce) {
    auto position = workspace.snapshot()->position();
    auto batch = workspace.begin();
    auto logical = core::NumericCodec::to_external(position.revision);
    produce([&](const core::Record &document) {
        if (position.operations == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        auto [table, key] = writer_detail::target(document);
        if (table == Table::instances && batch->find(table, key)) {
            throw base::Damaged(base::Damage::inconsistent, "duplicate staged creation");
        }
        const auto n = ++position.operations;
        batch->append({core::NumericCodec::from_external<core::OperationNumber>(n), document});
        batch->put(table, key, writer_detail::ordinal(n));
        if (!materialization) {
            ++logical;
        }
    });
    position.revision = core::NumericCodec::from_external<core::RevisionNumber>(logical);
    const auto &call = batch->seal(position);
    attempt.stage(call);
    batch->install();
}

namespace writer_detail {
inline Disposition decision(const Snapshot &snapshot, const Operation &op) {
    const auto key = ordinal(core::NumericCodec::to_external(op.number));
    const auto bytes = snapshot.find(Table::decisions, key);
    if (!bytes || bytes->size() != 1) {
        throw base::Damaged(base::Damage::inconsistent, "missing resolved decision");
    }
    return static_cast<Disposition>(bytes->front());
}

// No in-memory operation directory. Reopen the immutable source at most
// three times to return creations, ordinary writes and equal local rewrites.
class Effects final : public Sequence<Operation> {
    std::shared_ptr<const Snapshot> root_;
    struct Reader final : Cursor<Operation> {
        std::shared_ptr<const Snapshot> root;
        std::unique_ptr<Cursor<Operation>> input;
        unsigned phase = 0;

        explicit Reader(std::shared_ptr<const Snapshot> source) : root(std::move(source)) {}
        std::optional<Operation> next() override {
            while (phase < 3) {
                if (!input) {
                    input = root->operations().open();
                }
                while (auto op = input->next()) {
                    const bool creation = op->record.wire().kind == core::RecordKind::Create;
                    if (phase == 0 && creation) {
                        return op;
                    }
                    if (phase != 0 && !creation &&
                        decision(*root, *op) == (phase == 1 ? Disposition::effective
                                                           : Disposition::equal_local)) {
                        return op;
                    }
                }
                input.reset();
                ++phase;
            }
            return {};
        }
    };
  public:
    explicit Effects(std::shared_ptr<const Snapshot> root) : root_(std::move(root)) {}
    std::unique_ptr<Cursor<Operation>> open() const override {
        return std::make_unique<Reader>(root_);
    }
};

class Decisions final : public Sequence<Metadata> {
    std::shared_ptr<const Snapshot> root_;
    struct Reader final : Cursor<Metadata> {
        std::shared_ptr<const Snapshot> root;
        std::unique_ptr<Cursor<Operation>> input;
        std::uint64_t rank = 0;
        bool creations = false;
        explicit Reader(std::shared_ptr<const Snapshot> source)
            : root(std::move(source)), input(root->operations().open()) {}
        std::optional<Metadata> next() override {
            if (!creations) {
                if (const auto op = input->next()) {
                    return core::ReplayDecision{op->number,
                        decision(*root, *op) == Disposition::dropped ? core::ReplayEffect::dropped
                                                                    : core::ReplayEffect::effective};
                }
                input.reset();
                input = root->operations().open();
                creations = true;
            }
            while (const auto op = input->next()) {
                const auto &row = op->record.wire();
                if (row.kind == core::RecordKind::Create) {
                    return core::stream::Creation{++rank, core::RecordFields::uuid(row.create->instance)};
                }
            }
            return {};
        }
    };
  public:
    explicit Decisions(std::shared_ptr<const Snapshot> root) : root_(std::move(root)) {}
    std::unique_ptr<Cursor<Metadata>> open() const override {
        return std::make_unique<Reader>(root_);
    }
};

class Frozen final : public Resolved {
    core::Record opening_;
    Commit commit_;
    std::shared_ptr<const Snapshot> root_;
    Decisions metadata_;
    Effects effects_;
  public:
    Frozen(core::Record opening, Commit terminal, std::shared_ptr<const Snapshot> root)
        : opening_(std::move(opening)), commit_(terminal), root_(std::move(root)),
          metadata_(root_), effects_(root_) {}
    const core::Record &opening() const override { return opening_; }
    const Commit &commit() const override { return commit_; }
    const Snapshot &snapshot() const override { return *root_; }
    const Sequence<Operation> &operations() const override { return root_->operations(); }
    const Sequence<Metadata> &metadata() const override { return metadata_; }
    const Sequence<Operation> &effects() const override { return effects_; }
};
} // namespace writer_detail

// For prevalidated ordinary Begin calls with no map activations. A separate
// resolver is required for merges, activations and lifecycle publications.
class OrdinaryResolver final : public LiveResolver {
    Workspace &workspace_;
    core::ChangeNumber after_;
    std::function<Disposition(const Snapshot &, const Operation &)> classify_;
  public:
    OrdinaryResolver(Workspace &workspace, core::ChangeNumber after,
                     std::function<Disposition(const Snapshot &, const Operation &)> classify)
        : workspace_(workspace), after_(after), classify_(std::move(classify)) {}

    // Bind the latest accepted root of this exclusive workspace.
    std::unique_ptr<const Resolved> freeze(core::Uuid owner, core::Uuid attempt,
                                           const core::Record &opening,
                                           const Snapshot &accepted) override {
        const auto position = accepted.position();
        auto batch = workspace_.begin();
        auto input = accepted.operations().open();
        std::uint64_t creations = 0;
        bool changed = false;
        while (const auto op = input->next()) {
            const auto [table, key] = writer_detail::target(op->record);
            const auto number = writer_detail::ordinal(core::NumericCodec::to_external(op->number));
            auto selected = Disposition::dropped;
            if (accepted.find(table, key) == number) {
                if (table == Table::instances) {
                    ++creations;
                    selected = Disposition::effective;
                } else {
                    selected = classify_(accepted, *op);
                }
            }
            changed |= selected == Disposition::effective;
            batch->put(Table::decisions, number, base::Bytes{static_cast<std::uint8_t>(selected)});
        }
        if (!changed) {
            return {};
        }
        const Commit terminal{owner, attempt, after_, after_.next(),
                              {position.operations, creations, 0, 0, 0}};
        static_cast<void>(batch->seal(position));
        batch->install();
        return std::make_unique<writer_detail::Frozen>(opening, terminal, workspace_.snapshot());
    }
};
} // namespace gyldan::engine::stream
