#include <gyldan/engine/stream_recovery.h>
#include <gyldan/engine/stream_live.h>
#include <iostream>
#include <stdexcept>
#include <source_location>

namespace {
using namespace gyldan;
namespace es = engine::stream;
namespace cs = core::stream;
using namespace gyldan::core;

void check(bool valid, std::source_location caller = std::source_location::current()) {
    if (!valid) {
        throw std::runtime_error("stream recovery fixture mismatch at line " + std::to_string(caller.line()));
    }
}

Uuid id(std::uint8_t suffix) {
    Uuid::Bytes bytes{};
    bytes.back() = suffix;
    return Uuid::from_bytes(bytes);
}

OperationNumber op(std::uint64_t number) {
    return NumericCodec::from_external<OperationNumber>(number);
}

template <class T> struct Rows final : cs::Sequence<T> {
    std::vector<T> data;

    struct Reader final : cs::Cursor<T> {
        std::vector<T> items;
        std::size_t at = 0;

        explicit Reader(std::vector<T> input) : items(std::move(input)) {}

        std::optional<T> next() override {
            if (at == items.size()) {
                return {};
            }
            return items.at(at++);
        }
    };

    std::unique_ptr<cs::Cursor<T>> open() const override {
        return std::make_unique<Reader>(data);
    }
};

struct ChangeFixture final : cs::Change {
    Record first = Records::begin(id(1), Version::compose({id(1), ChangeNumber::before_first()}));
    cs::Commit terminal{id(1), id(2), ChangeNumber::before_first(), ChangeNumber::first(), {}};
    Rows<cs::Operation> rows;
    Rows<cs::Metadata> items;

    const Record &opening() const override {
        return first;
    }

    const cs::Commit &commit() const override {
        return terminal;
    }

    const cs::Sequence<cs::Operation> &operations() const override {
        return rows;
    }

    const cs::Sequence<cs::Metadata> &metadata() const override {
        return items;
    }

    void add(Record record, ReplayEffect effect = ReplayEffect::effective) {
        const auto number = op(++terminal.totals.operations);
        rows.data.push_back({number, std::move(record)});
        items.data.push_back(ReplayDecision{number, effect});
    }

    void rank(Uuid instance) {
        items.data.push_back(cs::Creation{++terminal.totals.creations, instance});
    }
};

using CellKey = std::pair<es::Table, base::Bytes>;

struct Root final : es::Snapshot {
    std::map<CellKey, base::Bytes> cells;
    Rows<cs::Operation> log;
    es::Position mark{RevisionNumber::initial(), 0};

    Record operation(OperationNumber n) const override {
        return log.data.at(NumericCodec::to_external(n) - 1).record;
    }

    es::Position position() const noexcept override {
        return mark;
    }

    const cs::Sequence<cs::Operation> &operations() const override {
        return log;
    }

    std::optional<base::Bytes> find(es::Table table, base::ByteView key) const override {
        const auto found = cells.find({table, {key.begin(), key.end()}});
        if (found == cells.end()) {
            return {};
        }
        return found->second;
    }

    std::unique_ptr<cs::Cursor<es::Cell>> scan(es::Table table,
                                               base::ByteView prefix) const override {
        Rows<es::Cell> result;
        for (const auto &[where, value] : cells) {
            const auto &[kind, key] = where;
            if (kind == table && key.size() >= prefix.size() &&
                std::equal(prefix.begin(), prefix.end(), key.begin())) {
                result.data.push_back({key, value});
            }
        }
        return result.open();
    }
};

struct Workspace final : es::Workspace {
    std::shared_ptr<const Root> root = std::make_shared<Root>();
    bool fail_append = false;

    struct Batch final : es::Batch {
        Workspace &workspace;
        Rows<cs::Operation> appended;
        std::shared_ptr<Root> next = std::make_shared<Root>();

        explicit Batch(Workspace &owner)
            : workspace(owner), next(std::make_shared<Root>(*owner.root)) {}

        Record operation(OperationNumber n) const override {
            return next->operation(n);
        }

        std::optional<base::Bytes> find(es::Table table, base::ByteView key) const override {
            return next->find(table, key);
        }

        std::unique_ptr<cs::Cursor<es::Cell>> scan(es::Table table,
                                                   base::ByteView prefix) const override {
            return next->scan(table, prefix);
        }

        void put(es::Table table, base::ByteView key, base::ByteView value) override {
            next->cells[{table, {key.begin(), key.end()}}] =
                base::Bytes(value.begin(), value.end());
        }

        void erase(es::Table table, base::ByteView key) override {
            next->cells.erase(CellKey{table, {key.begin(), key.end()}});
        }

        void append(const cs::Operation &row) override {
            if (workspace.fail_append && !next->log.data.empty()) {
                throw std::bad_alloc();
            }
            next->log.data.push_back(row);
            appended.data.push_back(row);
        }

        const cs::Sequence<cs::Operation> &seal(es::Position mark) override {
            check(mark.operations == next->log.data.size());
            next->mark = mark;
            return appended;
        }

        void install() noexcept override {
            workspace.root = std::move(next);
        }
    };

    std::unique_ptr<es::Batch> begin() override {
        return std::make_unique<Batch>(*this);
    }

    std::shared_ptr<const es::Snapshot> snapshot() const override {
        return root;
    }
};

struct Journal final : es::Attempt<int> {
    int start = 0;
    unsigned count = 0;
    bool stopped = false;
    const int &before() const noexcept override { return start; }
    void stage(const cs::Sequence<cs::Operation> &call) override {
        auto reader = call.open();
        while (reader->next()) {
            ++count;
        }
    }
    bool poisoned() const noexcept override { return stopped; }
    engine::JournalResult make_durable(const cs::Commit &, const cs::Sequence<cs::Metadata> &) override {
        return engine::JournalResult::confirmed();
    }
    void rollback() noexcept override { stopped = true; }
};

void mixed_live() {
    using Provider = generations::GenerationStore<generations::HeapSegments>;
    using Storage = engine::UnitStorage<Provider>;
    using Layout = engine::ModelLayout<Storage>;
    Storage storage(std::make_shared<Provider>());
    const auto kind = id(21), definition = id(22), existing = id(23), added = id(24);
    const PropertyRef prior{existing, "name", Key::none()}, fresh{added, "name", Key::none()};
    auto writer = storage.begin();
    for (const auto &instance : builtins::instances()) {
        Layout::create(*writer, instance.identity, instance.concept_identity);
    }
    for (const auto &instance : builtins::instances()) {
        for (const auto &property : instance.properties) {
            Layout::write(*writer, {instance.identity, property.property, property.key}, property.value);
        }
    }
    Layout::create(*writer, kind, builtins::concept_id);
    Layout::create(*writer, definition, builtins::property_id);
    Layout::create(*writer, existing, kind);
    Layout::write(*writer, {kind, "name", Key::none()}, Value::string("Thing"));
    Layout::write(*writer, {kind, "properties", Key::text("name")}, Value::reference(definition));
    Layout::write(*writer, {definition, "name", Key::none()}, Value::string("name"));
    Layout::write(*writer, {definition, "property_type", Key::none()}, Value::string("string"));
    Layout::write(*writer, prior, Value::string("old"));
    static_cast<void>(writer->commit());
    const engine::ModelView<Storage> base({{id(1), ChangeNumber::before_first(), storage.latest()}},
                                           DatabaseIdentity::create());
    const auto opening = Records::begin(id(1), base.version());
    Workspace journal_root;
    Journal journal;
    es::LiveTransaction live(journal_root, journal, id(1), id(2), opening, base);
    live.stage_checked([&](auto put) {
        put(Records::create(added, kind));
        put(Records::set(fresh, Value::string("intermediate")));
    });
    auto pinned = live.view();
    try {
        live.stage_checked([&](auto put) {
            put(Records::remove(fresh));
            put(Records::set(fresh, Value::boolean(true)));
        });
        check(false);
    } catch (const ValueError &) {
        check(journal.count == 2 && live.view().try_get(added, "name") == Value::string("intermediate"));
    }
    live.stage_checked([&](auto put) {
        put(Records::set(prior, Value::string("old")));
        put(Records::remove(fresh));
        put(Records::set_store("ref", Key::none(), Value::reference(added)));
        put(Records::set(fresh, Value::string("final")));
    });
    check(live.view().try_get_store("ref") == Value::reference(added));
    check(live.view().try_get(added, "name") == Value::string("final"));
    std::shared_ptr<const es::Resolved> frozen = live.freeze();
    check(frozen && journal.count == 6);
    es::validate_fixed_effects(*frozen, base);
    auto order = [](const auto &sequence) {
        std::vector<std::uint64_t> numbers;
        auto cursor = sequence.open();
        while (auto row = cursor->next()) {
            numbers.push_back(NumericCodec::to_external(row->number));
        }
        return numbers;
    };
    check(order(frozen->effects()) == std::vector<std::uint64_t>{1, 5, 6, 3});
    check(order(frozen->physical_effects()) == std::vector<std::uint64_t>{1, 3, 5, 6});
    Workspace scratch;
    es::WorkspaceReplayResolver replay(frozen, [&](const es::Resolved &plan) {
        es::validate_fixed_effects(plan, base);
    });
    auto recovered = replay.validate(*frozen, scratch);
    // Live stores operation ordinals, replay stores concept UUIDs in its own
    // rank index. Both validated the scalar and the reference to this creation.
    check(frozen->created_concept(added) == kind && recovered->created_concept(added) == kind);
    check(!frozen->created_concept(existing) && !recovered->created_concept(existing));
    check(order(frozen->physical_effects()) == order(recovered->physical_effects()));
    check(pinned.try_get(added, "name") == Value::string("intermediate"));
    Workspace unchanged;
    Journal second;
    es::LiveTransaction no_op(unchanged, second, id(1), id(3), opening, base);
    no_op.stage_checked([&](auto put) {
        put(Records::remove(prior));
        put(Records::set(prior, Value::string("old")));
    });
    check(!no_op.freeze());
}

auto changes() {
    auto input = std::make_shared<ChangeFixture>();
    const PropertyRef address{id(3), "name", Key::none()};
    input->add(Records::create(id(3), id(8)));
    input->add(Records::set(address, Value::string("first")), ReplayEffect::dropped);
    input->add(Records::create(id(4), id(8)));
    input->add(Records::set_store("name", Key::none(), Value::string("store")));
    input->add(Records::set(address, Value::string(std::string(70000, 'x'))));
    input->rank(id(4));
    input->rank(id(3));
    return input;
}

void verify_order_and_pins() {
    std::unique_ptr<const es::Resolved> plan;
    std::weak_ptr<const es::Snapshot> prior;
    unsigned checked = 0;
    {
        Workspace workspace;
        auto input = changes();
        es::WorkspaceReplayResolver resolver(input, [&](const es::Resolved &candidate) {
            check(candidate.commit().journal_owner == id(1));
            check(candidate.effects().open()->next()->number == op(3));
            ++checked;
        });
        plan = resolver.validate(*input, workspace);
        prior = workspace.snapshot();
    }
    check(!prior.expired() && checked == 1 && plan->snapshot().position().operations == 5);
    auto all = plan->operations().open();
    auto metadata = plan->metadata().open();
    auto effects = plan->effects().open();
    auto again = plan->effects().open();
    const auto expected = changes();
    for (const std::uint64_t n : {3U, 1U, 4U, 5U}) {
        const auto row = effects->next();
        check(row && row->number == op(n) &&
              row->record.encoded() == expected->rows.data.at(n - 1).record.encoded());
    }
    check(!effects->next());
    plan.reset();
    check(again->next()->number == op(3));
    check(all->next()->number == op(1) && all->next()->number == op(2));
    check(std::get<ReplayDecision>(*metadata->next()).operation == op(1));
}

template <class Mutate> void reject(Mutate mutate) {
    Workspace workspace;
    auto input = changes();
    mutate(*input);
    const auto old = workspace.root;
    es::WorkspaceReplayResolver resolver(input, [](const es::Resolved &) { check(false); });
    try {
        (void)resolver.validate(*input, workspace);
    } catch (const base::Damaged &) {
        check(workspace.root == old);
        return;
    }
    check(false);
}

void failures() {
    reject([](auto &c) { c.terminal.journal_owner = id(7); });
    reject([](auto &c) { c.terminal.change = ChangeNumber::first().next(); });
    reject([](auto &c) { c.terminal.totals.operations = 4; });
    reject([](auto &c) { c.first = Records::close(id(1)); });
    reject([](auto &c) { c.rows.data[1].record = Records::close(id(1)); });
    reject([](auto &c) { c.rows.data[2].record = c.rows.data.front().record; });
    reject([](auto &c) { c.rows.data[2].number = op(2); });
    reject([](auto &c) { c.items.data[1] = ReplayDecision{op(2), ReplayEffect::effective}; });
    reject([](auto &c) { c.items.data[0] = ReplayDecision{op(1), ReplayEffect::dropped}; });
    reject([](auto &c) { c.items.data[1] = ReplayDecision{op(1), ReplayEffect::dropped}; });
    reject([](auto &c) { c.items.data[6] = cs::Creation{2, id(4)}; });
    reject([](auto &c) { c.items.data[6] = cs::Creation{1, id(3)}; });
    reject([](auto &c) { c.items.data.pop_back(); });
    reject([](auto &c) { c.terminal.totals.sources = 1; });
    reject([](auto &c) { c.items.data.push_back(cs::Creation{3, id(5)}); });
    reject([](auto &c) {
        c.rows.data[4].record = Records::remove({id(3), "name", Key::none()});
        c.items.data[1] = ReplayDecision{op(2), ReplayEffect::effective};
        c.items.data[4] = ReplayDecision{op(5), ReplayEffect::dropped};
    });
    reject([](auto &c) {
        c.rows.data[4].record = Records::set_store("name", Key::none(), Value::string("again"));
        c.items.data[4] = ReplayDecision{op(5), ReplayEffect::dropped};
    });
    Workspace workspace;
    const auto input = changes();
    workspace.fail_append = true;
    const auto old = workspace.root;

    struct Unavailable {};

    es::WorkspaceReplayResolver resolver(input, [](const es::Resolved &) { throw Unavailable{}; });
    try {
        (void)resolver.validate(*input, workspace);
        check(false);
    } catch (const std::bad_alloc &) {
        check(workspace.root == old);
    }
    workspace.fail_append = false;
    try {
        (void)resolver.validate(*input, workspace);
        check(false);
    } catch (const Unavailable &) {
        // A private workspace can be discarded. No resolution escaped.
    }
    Workspace limited;
    DecodeLimits limits;
    limits.record_bytes = base::ByteCount::kibibytes(64);
    es::WorkspaceReplayResolver restricted(input, [](const auto &) { check(false); }, limits);
    try {
        (void)restricted.validate(*input, limited);
        check(false);
    } catch (const DecodeBudgetExceeded &) {
        check(limited.root->position().operations == 0);
    }
}

void lifecycle() {
    const auto base = Version::compose({id(1), ChangeNumber::before_first()});
    for (const auto &opening : {Records::root(id(1), "main"), Records::close(id(1)),
                                Records::child(id(4), {{id(1), HandleMode::overlay, base}})}) {
        auto input = std::make_shared<ChangeFixture>();
        input->first = opening;
        input->terminal.change.reset();
        Workspace workspace;
        es::WorkspaceReplayResolver resolver(input, [&](const es::Resolved &plan) {
            check(plan.opening().encoded() == opening.encoded() && !plan.effects().open()->next());
        });
        check(!resolver.validate(*input, workspace)->commit().change);
    }
}

void activate(ChangeFixture &input, Uuid instance) {
    const LayerChange owner{id(1), ChangeNumber::first()};
    const auto base = Version::compose({id(1), ChangeNumber::before_first()});
    auto &totals = input.terminal.totals;
    ++totals.activations;
    totals.sources += 2;
    totals.entries += 2;
    auto &rows = input.items.data;
    rows.push_back(cs::Activation{owner, id(1), base, instance, id(8), id(9), "lookup", 2, 2});
    rows.push_back(BindingSource{{id(8), "properties", Key::text("lookup")}, owner});
    rows.push_back(BindingSource{{id(9), "shape", Key::none()}, owner});
    rows.push_back(MapActivationEntry{Key::text("a"), {1, id(1)}, {{1, id(1)}, {}}});
    rows.push_back(MapActivationEntry{Key::text("b"), {2, id(1)}, {{2, id(1)}, {}}});
}

void activation_groups() {
    auto input = changes();
    input->first = Records::merge(id(5), id(1), Version::compose({id(5), ChangeNumber::first()}),
                                  Version::compose({id(1), ChangeNumber::before_first()}));
    activate(*input, id(3));
    activate(*input, id(4));
    Workspace workspace;
    es::WorkspaceReplayResolver resolver(input, [](const es::Resolved &plan) {
        check(plan.opening().wire().kind == RecordKind::Merge);
    });
    check(resolver.validate(*input, workspace)->commit().totals.activations == 2);
    reject([](auto &c) {
        activate(c, id(3));
        activate(c, id(3));
    });
    reject([](auto &c) {
        activate(c, id(3));
        c.items.data[9] = c.items.data[8];
    });
    reject([](auto &c) {
        activate(c, id(3));
        std::get<MapActivationEntry>(c.items.data.back()).key = Key::text("a");
    });
    reject([](auto &c) {
        activate(c, id(3));
        std::get<MapActivationEntry>(c.items.data.back()).incarnation.rank = 1;
    });
    reject([](auto &c) {
        activate(c, id(3));
        c.items.data.pop_back();
    });
}

void ordinal_boundaries() {
    auto input = std::make_shared<ChangeFixture>();
    for (unsigned n = 0; n < 260; ++n) {
        input->add(Records::set_store("p", Key::text(std::to_string(259 - n)), Value::null()));
    }
    Workspace workspace;
    es::WorkspaceReplayResolver resolver(input, [](const es::Resolved &plan) {
        auto effects = plan.effects().open();
        for (unsigned n = 1; n <= 260; ++n) {
            check(effects->next()->number == op(n));
        }
        check(!effects->next());
    });
    (void)resolver.validate(*input, workspace);
}
} // namespace

int main() {
    try {
        mixed_live();
        verify_order_and_pins();
        failures();
        lifecycle();
        activation_groups();
        ordinal_boundaries();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
