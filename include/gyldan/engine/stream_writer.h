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

inline std::optional<core::Record> latest(const View &root, Table table, base::ByteView key) {
    const auto hit = root.find(table, key);
    if (!hit) {
        return {};
    }
    std::uint64_t number = 0;
    for (const auto byte : *hit) {
        number = (number << 8) | byte;
    }
    return root.operation(core::NumericCodec::from_external<core::OperationNumber>(number));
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
template <class Mark, class Produce, class Validate>
void stage_call(Workspace &workspace, Attempt<Mark> &attempt, bool materialization,
                Produce &&produce, Validate &&validate) {
    auto position = workspace.snapshot()->position();
    auto batch = workspace.begin();
    auto logical = core::NumericCodec::to_external(position.revision);
    produce([&](const core::Record &document) {
        if (position.operations == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        validate(std::as_const(*batch), document);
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

template <class Mark, class Produce>
void stage_call(Workspace &workspace, Attempt<Mark> &attempt, bool materialization,
                Produce &&produce) {
    stage_call(workspace, attempt, materialization, std::forward<Produce>(produce),
               [](const View &, const core::Record &) {});
}

namespace writer_detail {
// Keep consecutive decisions in one scratch cell. Each repeatable cursor
// caches one block, independent of the width of the change.
inline constexpr std::size_t decision_count = 256;

struct DecisionBlock {
    base::Bytes values;
    std::uint64_t first = 0;

    Disposition get(const Snapshot &snapshot, const Operation &op) {
        const auto number = core::NumericCodec::to_external(op.number);
        const auto offset = (number - 1) % decision_count;
        if (first != number - offset) {
            auto bytes = snapshot.find(Table::decisions, ordinal(number - offset));
            if (!bytes) {
                throw base::Damaged(base::Damage::inconsistent, "missing resolved decision");
            }
            values = std::move(*bytes);
            first = number - offset;
        }
        return static_cast<Disposition>(values.at(offset));
    }
};

// No in-memory operation directory. Reopen the immutable source at most
// three times to return creations, ordinary writes and equal local rewrites.
class Effects final : public Sequence<Operation> {
    std::shared_ptr<const Snapshot> root_;
    bool physical_;
    struct Reader final : Cursor<Operation> {
        bool physical;
        std::shared_ptr<const Snapshot> root;
        std::unique_ptr<Cursor<Operation>> input;
        DecisionBlock decisions;
        unsigned phase = 0;

        Reader(std::shared_ptr<const Snapshot> source, bool canonical)
            : physical(canonical), root(std::move(source)) {}
        std::optional<Operation> next() override {
            while (phase < (physical ? 2u : 3u)) {
                if (!input) {
                    input = root->operations().open();
                }
                while (auto op = input->next()) {
                    const bool creation = op->record.wire().kind == core::RecordKind::Create;
                    if (phase == 0 && creation) {
                        return op;
                    }
                    if (phase != 0 && !creation) {
                        const auto decision = decisions.get(*root, *op);
                        if ((decision == Disposition::effective && phase == 1) ||
                            (decision == Disposition::equal_local && (physical || phase == 2))) {
                            return op;
                        }
                    }
                }
                input.reset();
                ++phase;
            }
            return {};
        }
    };
  public:
    Effects(std::shared_ptr<const Snapshot> root, bool physical)
        : root_(std::move(root)), physical_(physical) {}
    std::unique_ptr<Cursor<Operation>> open() const override {
        return std::make_unique<Reader>(root_, physical_);
    }
};

class Decisions final : public Sequence<Metadata> {
    std::shared_ptr<const Snapshot> root_;
    struct Reader final : Cursor<Metadata> {
        std::shared_ptr<const Snapshot> root;
        std::unique_ptr<Cursor<Operation>> input;
        DecisionBlock decisions;
        std::uint64_t rank = 0;
        bool creations = false;
        explicit Reader(std::shared_ptr<const Snapshot> source)
            : root(std::move(source)), input(root->operations().open()) {}
        std::optional<Metadata> next() override {
            if (!creations) {
                if (const auto op = input->next()) {
                    return core::ReplayDecision{op->number,
                        decisions.get(*root, *op) == Disposition::dropped ? core::ReplayEffect::dropped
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
    Effects physical_;
  public:
    Frozen(core::Record opening, Commit terminal, std::shared_ptr<const Snapshot> root)
        : opening_(std::move(opening)), commit_(terminal), root_(std::move(root)),
          metadata_(root_), effects_(root_, false), physical_(root_, true) {}
    const core::Record &opening() const override { return opening_; }
    const Commit &commit() const override { return commit_; }
    const Snapshot &snapshot() const override { return *root_; }
    std::optional<core::Uuid> created_concept(core::Uuid instance) const override {
        if (auto row = latest(*root_, Table::instances, instance.bytes())) {
            return core::RecordFields::uuid(row->wire().create->concept_id);
        }
        return {};
    }
    const Sequence<Operation> &operations() const override { return root_->operations(); }
    const Sequence<Metadata> &metadata() const override { return metadata_; }
    const Sequence<Operation> &effects() const override { return effects_; }
    const Sequence<Operation> &physical_effects() const override { return physical_; }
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
        base::Bytes block;
        block.reserve(writer_detail::decision_count);
        std::uint64_t first = 1;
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
            block.push_back(static_cast<std::uint8_t>(selected));
            if (block.size() == writer_detail::decision_count) {
                batch->put(Table::decisions, writer_detail::ordinal(first), block);
                first += block.size();
                block.clear();
            }
        }
        if (!changed) {
            return {};
        }
        if (!block.empty()) {
            batch->put(Table::decisions, writer_detail::ordinal(first), block);
        }
        const Commit terminal{owner, attempt, after_, after_.next(),
                              {position.operations, creations, 0, 0, 0}};
        static_cast<void>(batch->seal(position));
        batch->install();
        return std::make_unique<writer_detail::Frozen>(opening, terminal, workspace_.snapshot());
    }
};
} // namespace gyldan::engine::stream
