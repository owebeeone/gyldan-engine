// Contract fixtures only. No file, schema, codec or storage implementation.
#include <gyldan/engine/transaction_workspace.h>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using namespace gyldan;
namespace cs = core::stream;
namespace es = engine::stream;

static_assert(noexcept(std::declval<es::Batch &>().install()));
static_assert(noexcept(std::declval<es::Publication &>().install()));
static_assert(noexcept(std::declval<es::Attempt<engine::JournalMark> &>().rollback()));
static_assert(std::is_abstract_v<es::Admission> && std::is_abstract_v<es::Workspace>);
static_assert(std::is_abstract_v<es::LiveResolver> && std::is_abstract_v<es::ReplayResolver>);

void check(bool ok) {
    if (!ok) {
        throw std::runtime_error("transaction interface fixture mismatch");
    }
}

template <class T> struct Rows final : cs::Sequence<T> {
    using Items = std::vector<T>;
    std::shared_ptr<const Items> items;
    explicit Rows(Items data) : items(std::make_shared<const Items>(std::move(data))) {}

    struct Reader final : cs::Cursor<T> {
        std::shared_ptr<const Items> data;
        std::size_t at = 0;
        explicit Reader(std::shared_ptr<const Items> input) : data(std::move(input)) {}
        std::optional<T> next() override {
            if (at == data->size()) {
                return {};
            }
            return data->at(at++);
        }
    };

    std::unique_ptr<cs::Cursor<T>> open() const override {
        return std::make_unique<Reader>(items);
    }
};

struct Mark {
    core::Uuid source;
    unsigned position;
};

// Model the two independent counters at the controller boundary.
es::Position accepted(es::Position prior, std::uint64_t count, bool materialization) {
    const auto logical = core::NumericCodec::to_external(prior.revision);
    return {core::NumericCodec::from_external<core::RevisionNumber>(
                materialization ? logical : logical + count),
            prior.operations + count};
}

void positions() {
    const es::Position initial{core::RevisionNumber::initial(), 0};
    const auto migrated = accepted(initial, 3, true);
    check(migrated.revision == initial.revision && migrated.operations == 3);
    const auto edited = accepted(migrated, 2, false);
    check(core::NumericCodec::to_external(edited.revision) == 2 && edited.operations == 5);
}

struct ChangeFixture final : es::Resolved {
    struct SnapshotFixture final : es::Snapshot {
        const Rows<cs::Operation> &rows;
        explicit SnapshotFixture(const Rows<cs::Operation> &input) : rows(input) {}
        es::Position position() const noexcept override {
            return accepted({core::RevisionNumber::initial(), 0}, 2, false);
        }
        core::Record operation(core::OperationNumber number) const override {
            return rows.items->at(core::NumericCodec::to_external(number) - 1).record;
        }
        const cs::Sequence<cs::Operation> &operations() const override { return rows; }
        std::optional<base::Bytes> find(es::Table, base::ByteView) const override { return {}; }
        std::unique_ptr<cs::Cursor<es::Cell>> scan(es::Table, base::ByteView) const override {
            return Rows<es::Cell>({}).open();
        }
    };

    core::Record first;
    cs::Commit terminal;
    Rows<cs::Operation> input;
    Rows<cs::Operation> output;
    Rows<cs::Metadata> decisions;
    SnapshotFixture view;

    ChangeFixture(core::Uuid owner, core::Uuid attempt)
        : first(core::Records::begin(owner, core::Version::compose(
              {owner, core::ChangeNumber::before_first()}))),
          terminal{owner, attempt, core::ChangeNumber::before_first(),
                   core::ChangeNumber::first(), {2, 0, 0, 0, 0}},
          input({{core::OperationNumber::first(), core::Records::set_store(
                    "k", core::Key::none(), core::Value::string("old"))},
                 {core::OperationNumber::first().next(), core::Records::set_store(
                    "k", core::Key::none(), core::Value::string("new"))}}),
          output({input.items->at(1)}),
          decisions({core::ReplayDecision{core::OperationNumber::first(), core::ReplayEffect::dropped},
                     core::ReplayDecision{core::OperationNumber::first().next(),
                                          core::ReplayEffect::effective}}), view(input) {}

    const core::Record &opening() const override { return first; }
    const cs::Commit &commit() const override { return terminal; }
    const cs::Sequence<cs::Operation> &operations() const override { return input; }
    const cs::Sequence<cs::Operation> &effects() const override { return output; }
    const cs::Sequence<cs::Metadata> &metadata() const override { return decisions; }
    const es::Snapshot &snapshot() const override { return view; }
    std::optional<core::Uuid> created_concept(core::Uuid) const override { return {}; }
};

struct AttemptFixture final : es::Attempt<Mark> {
    enum class Fault { none, metadata, commit, uncertain };
    Fault fault = Fault::none;
    bool failed_stage = false;
    Mark mark;
    unsigned count = 0;
    explicit AttemptFixture(Mark prior) : mark(prior) {}
    const Mark &before() const noexcept override { return mark; }
    void stage(const cs::Sequence<cs::Operation> &call) override {
        auto cursor = call.open();
        while (auto row = cursor->next()) {
            ++count;
            check(core::NumericCodec::to_external(row->number) == count);
        }
    }
    engine::JournalResult make_durable(const cs::Commit &terminal,
                                       const cs::Sequence<cs::Metadata> &metadata) override {
        check(terminal.totals.operations == count && count == 2);
        auto cursor = metadata.open();
        check(std::get<core::ReplayDecision>(cursor->next().value()).effect ==
              core::ReplayEffect::dropped);
        if (fault == Fault::metadata) {
            failed_stage = true;
            throw engine::JournalError(engine::JournalPhase::staging,
                                       {engine::Durability::refused, engine::JournalFailure::io});
        }
        check(std::get<core::ReplayDecision>(cursor->next().value()).effect ==
              core::ReplayEffect::effective);
        check(!cursor->next());
        if (fault == Fault::commit || fault == Fault::uncertain) {
            return {fault == Fault::commit ? engine::Durability::refused
                                            : engine::Durability::unknown,
                    engine::JournalFailure::io};
        }
        return engine::JournalResult::confirmed();
    }
    bool poisoned() const noexcept override { return failed_stage; }
    void rollback() noexcept override {}
};

struct PublicationFixture final : es::Publication {
    bool published = false;
    bool installed = false;
    int fail = 0;
    bool prepared = false;
    struct Failure {};
    void publish_storage(const BeforeVisible &hook) override {
        if (fail == 1) {
            throw Failure{};
        }
        prepared = true;
        hook();
        if (fail == 2) {
            throw Failure{};
        }
        published = true;
        if (fail == 3) {
            throw Failure{};
        }
    }
    bool visible() const noexcept override { return published; }
    void install() noexcept override { installed = published; }
};

void storage_failures() {
    for (int step : {1, 2, 3}) {
        PublicationFixture ready;
        ready.fail = step;
        unsigned calls = 0;
        try {
            ready.commit([&] {
                check(ready.prepared && !ready.visible());
                ++calls;
                return engine::JournalResult::confirmed();
            });
            check(false);
        } catch (const PublicationFixture::Failure &) {
            check(calls == (step == 1 ? 0u : 1u));
            check(ready.outcome().has_value() == (step != 1));
            check(ready.visible() == (step == 3) && !ready.installed);
        }
    }
}

void exchange() {
    const auto owner = core::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto attempt = core::Uuid::parse("00000000-0000-4000-8000-000000000002");
    auto source = std::make_shared<ChangeFixture>(owner, attempt);
    const es::Resolved &change = *source;
    AttemptFixture sink({owner, 0});
    const auto position = change.snapshot().position();
    check(core::NumericCodec::to_external(position.revision) == 2 && position.operations == 2);
    sink.stage(change.snapshot().operations());
    check(!sink.poisoned());
    auto later = change.operations().open();
    auto other = change.operations().open();
    check(later->next()->number == other->next()->number);
    check(later->next()->number == core::OperationNumber::first().next());
    check(!later->next());
    using Fault = AttemptFixture::Fault;
    for (auto fault : {Fault::metadata, Fault::commit, Fault::uncertain}) {
        AttemptFixture failing({owner, 0});
        failing.fault = fault;
        failing.stage(change.operations());
        PublicationFixture private_state;
        bool staging = false;
        try {
            const auto result = private_state.commit([&] {
                return failing.make_durable(change.commit(), change.metadata());
            });
            check(result.failure == engine::JournalFailure::io);
            check(result.durability == (fault == Fault::commit ? engine::Durability::refused
                                                               : engine::Durability::unknown));
            check(private_state.outcome()->durability == result.durability);
        } catch (const engine::JournalError &error) {
            staging = true;
            check(error.phase() == engine::JournalPhase::staging && error.known_noncommit() &&
                  error.result().failure == engine::JournalFailure::io);
        }
        check(staging == (fault == Fault::metadata) && failing.poisoned() == staging);
        check(!private_state.visible() && !private_state.installed);
    }
    PublicationFixture ready;
    ready.commit([&] { return sink.make_durable(change.commit(), change.metadata()); });
    check(ready.visible() && ready.installed);
    auto effects = change.effects().open();
    auto capture = Rows<es::Captured<Mark>>(
        {{sink.before(), {owner, 1}, source},
         {{owner, 1}, {owner, 2}, es::Control{owner, owner, {1}}}}).open();
    const std::weak_ptr<ChangeFixture> lifetime = source;
    source.reset();
    auto row = capture->next().value();
    check(row.before.position == 0 && row.end.position == 1);
    check(std::get<std::shared_ptr<const cs::Change>>(row.content)->commit().attempt == attempt);
    check(std::holds_alternative<es::Control>(capture->next()->content) && !capture->next());
    row.content = es::Control{owner, owner, {1}};
    capture.reset();
    check(lifetime.expired());
    const auto effect = effects->next().value();
    check(effect.number == core::OperationNumber::first().next() && !effects->next());
    check(core::RecordFields::value(effect.record.wire().set_store->value) ==
          core::Value::string("new"));
}
} // namespace

int main() {
    try {
        positions();
        storage_failures();
        exchange();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
