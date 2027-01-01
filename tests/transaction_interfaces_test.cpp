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

struct ChangeFixture final : es::Resolved {
    struct SnapshotFixture final : es::Snapshot {
        const Rows<cs::Operation> &rows;
        explicit SnapshotFixture(const Rows<cs::Operation> &input) : rows(input) {}
        es::Position position() const noexcept override {
            return {core::NumericCodec::from_external<core::RevisionNumber>(1), 2};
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
};

struct AttemptFixture final : es::Attempt<Mark> {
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
        check(std::get<core::ReplayDecision>(cursor->next().value()).effect ==
              core::ReplayEffect::effective);
        check(!cursor->next());
        return engine::JournalResult::confirmed();
    }
    bool poisoned() const noexcept override { return false; }
    void rollback() noexcept override {}
};

struct PublicationFixture final : es::Publication {
    bool published = false;
    bool installed = false;
    void publish_storage() override { published = true; }
    bool visible() const noexcept override { return published; }
    void install() noexcept override { installed = published; }
};

// Caller protocol fixture. The controller, not the codecs, owns this decision.
void finish(const engine::JournalResult &result, es::Publication &ready) {
    if (result.durability == engine::Durability::confirmed) {
        ready.publish_storage();
        ready.install();
    }
}

void exchange() {
    const auto owner = core::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto attempt = core::Uuid::parse("00000000-0000-4000-8000-000000000002");
    auto source = std::make_shared<ChangeFixture>(owner, attempt);
    const es::Resolved &change = *source;
    AttemptFixture sink({owner, 0});
    const auto position = change.snapshot().position();
    check(core::NumericCodec::to_external(position.revision) == 1 && position.operations == 2);
    sink.stage(change.snapshot().operations());
    check(!sink.poisoned());
    auto later = change.operations().open();
    auto other = change.operations().open();
    check(later->next()->number == other->next()->number);
    check(later->next()->number == core::OperationNumber::first().next());
    check(!later->next());
    PublicationFixture ready;
    finish({engine::Durability::unknown, engine::JournalFailure::io}, ready);
    check(!ready.visible() && !ready.installed);
    finish({engine::Durability::refused, engine::JournalFailure::ordinary}, ready);
    check(!ready.visible() && !ready.installed);
    finish(sink.make_durable(change.commit(), change.metadata()), ready);
    check(ready.visible() && ready.installed);
    auto effects = change.effects().open();
    auto capture = Rows<es::Captured<Mark>>(
        {{sink.before(), {owner, 1}, source},
         {{owner, 1}, {owner, 2}, es::Control{owner, owner, {1}}}}).open();
    source.reset();
    auto row = capture->next().value();
    check(row.before.position == 0 && row.end.position == 1);
    check(std::get<std::shared_ptr<const cs::Change>>(row.content)->commit().attempt == attempt);
    check(std::holds_alternative<es::Control>(capture->next()->content) && !capture->next());
    row.content = es::Control{owner, owner, {1}};
    const auto effect = effects->next().value();
    check(effect.number == core::OperationNumber::first().next() && !effects->next());
    check(core::RecordFields::value(effect.record.wire().set_store->value) ==
          core::Value::string("new"));
}
} // namespace

int main() {
    try {
        exchange();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
