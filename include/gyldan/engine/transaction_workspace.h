// Boundaries for the writer, journal adapter and replay receiver.
// Implementations belong to the assembly. No production selection here.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <gyldan/core/transaction_stream.h>
#include <gyldan/engine/journal.h>

namespace gyldan::engine::stream {
using core::stream::Change;
using core::stream::Commit;
using core::stream::Cursor;
using core::stream::Metadata;
using core::stream::Operation;
using core::stream::Sequence;

// Scratch keys use canonical bytes within one table. Empty prefix scans all.
// Cells are bounded descriptors or fragments. Payloads may span many cells.
enum class Table {
    instances, slots, stores, originals, placements, schema, operations,
    creations, decisions, activations, receipts, effects, payloads
};

struct Cell {
    base::Bytes key;
    base::Bytes value;
};

struct View {
    virtual ~View() = default;
    // Direct lookup of a known accepted or speculative ordinal. The caller
    // owns the returned record and budgets it like a cursor result.
    virtual core::Record operation(core::OperationNumber number) const = 0;
    virtual std::optional<base::Bytes> find(Table table, base::ByteView key) const = 0;
    virtual std::unique_ptr<Cursor<Cell>> scan(Table table, base::ByteView prefix) const = 0;
};

// Revision advances by the number of accepted ordinary operations, even
// ones later superseded. Materialization contributes zero to revision.
// Operation count advances by the full batch size in either case.
struct Position {
    core::RevisionNumber revision;
    std::uint64_t operations;
};

struct Snapshot : View {
    virtual Position position() const noexcept = 0;
    virtual const Sequence<Operation> &operations() const = 0;
};

// Exactly one speculative batch per workspace. Destruction without install
// discards it. seal() completes all fallible local work before journal staging.
struct Batch : View {
    virtual void put(Table table, base::ByteView key, base::ByteView value) = 0;
    virtual void erase(Table table, base::ByteView key) = 0;
    virtual void append(const Operation &operation) = 0;
    virtual const Sequence<Operation> &seal(Position next) = 0;
    virtual void install() noexcept = 0;
};

struct Workspace {
    virtual ~Workspace() = default;
    virtual std::unique_ptr<Batch> begin() = 0;
    virtual std::shared_ptr<const Snapshot> snapshot() const = 0;
};

enum class Purpose { writer, recovery, conversion };
struct Admission {
    virtual ~Admission() = default;
    // Reserve worker memory, scratch and progress before returning. Pins
    // retain their charges after the worker releases the workspace.
    virtual std::unique_ptr<Workspace> acquire(Purpose purpose, core::Uuid owner,
                                               core::Uuid attempt) = 0;
};

// Opening has been staged by the assembly when it hands out the attempt.
// stage consumes only the current call. Commit never resends operations.
template <class Mark> struct Attempt {
    virtual ~Attempt() = default;
    virtual const Mark &before() const noexcept = 0;
    virtual void stage(const Sequence<Operation> &call) = 0;
    // After any staging exception, distinguish a retryable clean refusal
    // from partial emission requiring abandonment of this attempt.
    virtual bool poisoned() const noexcept = 0;
    // A proven noncommitting metadata append I/O failure poisons the
    // attempt and throws JournalError(staging, refused/io) per CORE-149.
    // Terminal commit I/O and uncertain outcomes return JournalResult
    // per CORE-143, never a staging exception. No terminal retry.
    virtual JournalResult make_durable(const Commit &terminal,
                                       const Sequence<Metadata> &metadata) = 0;
    virtual void rollback() noexcept = 0;
};

// A fixed capture, with opaque boundaries supplied by the journal adapter.
// A physical mark includes the preceding attempt where required.
struct Control {
    core::Uuid journal_owner;
    core::Uuid attempt;
    base::Bytes body;
};

template <class Mark> struct Captured {
    Mark before;
    Mark end;
    // The second alternative carries a bounded structural control body.
    std::variant<std::shared_ptr<const Change>, Control> content;
};

template <class Mark> struct Journal {
    virtual ~Journal() = default;
    virtual std::unique_ptr<Attempt<Mark>> begin(core::Uuid owner, core::Uuid attempt,
                                                 const core::Record &opening) = 0;
    // Complete structural transaction, used separately from model changes.
    virtual JournalResult write_control(const Control &control) = 0;
    // The caller supplies previously checked boundaries on this source.
    // Repeatable (after, through] input. Do not recapture a growing tail.
    virtual std::unique_ptr<Sequence<Captured<Mark>>> capture(const Mark &after,
                                                             const Mark &through) = 0;
};

// Replay consumes creations by rank, then effective writes by ordinal.
// Live resolution preserves the existing live order including equal rewrites.
// It may reopen effects or use the snapshot for prospective point reads.
// The opening carries lifecycle events without a synthetic operation.
struct Resolved : Change {
    virtual const Snapshot &snapshot() const = 0;
    // Only creations in this change. Receivers cannot interpret resolver cells.
    virtual std::optional<core::Uuid> created_concept(core::Uuid instance) const = 0;
    virtual const Sequence<Operation> &effects() const = 0;
    // Use a single physical order for installation and sealed reconstruction,
    // even if live observers see equal local rewrites at the end.
    virtual const Sequence<Operation> &physical_effects() const { return effects(); }
};

// Both providers bind their base model and journal authority at construction.
// An empty live result is a no-change rollback. Replay follows recorded
// decisions and must never reinterpret them as a new live transaction.
struct LiveResolver {
    virtual ~LiveResolver() = default;
    virtual std::unique_ptr<const Resolved> freeze(core::Uuid owner, core::Uuid attempt,
                                                   const core::Record &opening,
                                                   const Snapshot &accepted) = 0;
};

struct ReplayResolver {
    virtual ~ReplayResolver() = default;
    virtual std::unique_ptr<const Resolved> validate(const Change &input,
                                                     Workspace &scratch) = 0;
};

struct Publication {
    virtual ~Publication() = default;
    using BeforeVisible = std::function<void()>;

    // Bind this synchronous hook to the storage writer's final commit
    // boundary. Finish capacity preparation first. Invoke once, propagate
    // exceptions without publication and never retry after entering it.
    virtual void publish_storage(const BeforeVisible &before_visible) = 0;

    // Live publication retains journal evidence even if storage subsequently
    // throws. An empty result means no terminal outcome was returned.
    const std::optional<JournalResult> &outcome() const noexcept { return outcome_; }

    JournalResult commit(const std::function<JournalResult()> &make_durable) {
        struct Stop {};
        try {
            publish_storage([&] {
                outcome_ = make_durable();
                if (outcome_->durability != Durability::confirmed) {
                    throw Stop{};
                }
            });
        } catch (const Stop &) {
            return *outcome_;
        }
        install();
        return *outcome_;
    }

    // Recovery already validated and synchronized its captured input.
    void publish_recovered() {
        publish_storage([] {});
        install();
    }

    // May be true after a throwing storage publication. Never undo a
    // visible publication or turn an uncertain commit into a rollback.
    virtual bool visible() const noexcept = 0;
    virtual void install() noexcept = 0;

  private:
    std::optional<JournalResult> outcome_;
};

template <class Mark> struct Receiver {
    virtual ~Receiver() = default;
    virtual std::unique_ptr<Publication> prepare(const Mark &before,
                                                  const Resolved &change) = 0;
};
} // namespace gyldan::engine::stream
