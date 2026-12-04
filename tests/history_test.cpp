#include <algorithm>
#include <compare>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/engine/history.h>

namespace {
using gyldan::base::Damage;
using gyldan::base::Damaged;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

enum class Layer { a, b, c };

struct Coordinate {
    Layer layer;
    unsigned change;
    auto operator<=>(const Coordinate &) const = default;
};

Coordinate a(unsigned change) {
    return {Layer::a, change};
}

Coordinate b(unsigned change) {
    return {Layer::b, change};
}

Coordinate c(unsigned change) {
    return {Layer::c, change};
}

struct SourceChange {
    Coordinate coordinate;
    std::string provenance;
};

struct Property {
    std::string name;
    std::string key;
    auto operator<=>(const Property &) const = default;
};

const Property existence{"$exists", {}};
const Property title{"title", {}};
const Property author{"author", {}};
const Property note{"note", {}};

struct Selector {
    std::string instance;
    std::optional<Property> property;
};

struct ItemValue {
    bool present;
    std::map<Property, std::string> fields;
    bool operator==(const ItemValue &) const = default;
};
struct Model;

struct ReaderFailure : std::runtime_error {
    ReaderFailure() : std::runtime_error("injected selected-item reader failure") {}
};

struct Counts {
    unsigned captures = 0;
    unsigned states = 0;
    unsigned evaluations = 0;
    std::optional<unsigned> fail_on_state;
    std::optional<unsigned> fail_on_evaluation;
    std::vector<Coordinate> checkpoints_read;
};

// This state is a lazy owned reader: only the small ancestry vector is copied.
// No record collection or materialized object snapshot is held by a cursor.
struct ItemState {
    std::shared_ptr<const Model> model;
    std::shared_ptr<Counts> counts;
    std::vector<Coordinate> frontier;
    Selector selector;
    ItemValue value() const;
};

struct Traits {
    using coordinate_type = Coordinate;
    using source_change_type = SourceChange;
    using item_state_type = ItemState;
    using selector_type = Selector;

    static bool same_layer(Coordinate left, Coordinate right) {
        return left.layer == right.layer;
    }

    static bool less(Coordinate left, Coordinate right) {
        require(same_layer(left, right), "compared independent layer transaction numbers");
        return left.change < right.change;
    }

    static bool is_initial(Coordinate coordinate) {
        return coordinate.change == 0;
    }

    static Coordinate initial_for(Coordinate coordinate) {
        return {coordinate.layer, 0};
    }
};

using Checkpoint = gyldan::engine::HistoryCheckpoint<Traits>;

struct Mutation {
    std::string instance;
    Property property;
    std::optional<std::string> value;
};

Mutation set(Property property, std::string value, std::string instance = "doc") {
    return {std::move(instance), std::move(property), std::move(value)};
}

Mutation remove(Property property) {
    return {"doc", std::move(property), std::nullopt};
}

struct Commit {
    Checkpoint checkpoint;
    std::vector<Mutation> changes;
};

struct Model {
    std::map<Coordinate, Commit> commits;
    std::map<Layer, Coordinate> latest;
    std::set<Property> property_names;

    void add(Coordinate coordinate, std::vector<Coordinate> ancestors,
             std::vector<Mutation> changes) {
        require(!commits.contains(coordinate), "duplicate fixture commit");
        const auto found = latest.find(coordinate.layer);
        const auto previous =
            found == latest.end() ? Traits::initial_for(coordinate) : found->second;
        for (const auto &change : changes) {
            property_names.insert(change.property);
        }
        commits.emplace(
            coordinate,
            Commit{{coordinate, previous, std::move(ancestors), {coordinate, "original-source"}},
                   std::move(changes)});
        latest.insert_or_assign(coordinate.layer, coordinate);
    }
};

ItemValue ItemState::value() const {
    ++counts->evaluations;
    if (counts->fail_on_evaluation == counts->evaluations) {
        throw ReaderFailure();
    }
    const auto resolve = [&](const Property &property) -> std::optional<std::string> {
        for (auto coordinate : frontier) {
            while (!Traits::is_initial(coordinate)) {
                const auto &commit = model->commits.at(coordinate);
                const auto found = std::find_if(
                    commit.changes.rbegin(), commit.changes.rend(), [&](const Mutation &change) {
                        return change.instance == selector.instance && change.property == property;
                    });
                if (found != commit.changes.rend()) {
                    return found->value;
                }
                coordinate = commit.checkpoint.previous;
            }
        }
        return std::nullopt;
    };
    if (!resolve(existence)) {
        return {false, {}};
    }
    ItemValue result{true, {}};
    if (selector.property) {
        const auto value = resolve(*selector.property);
        result.present = value.has_value();
        if (value) {
            result.fields.emplace(*selector.property, *value);
        }
    } else {
        for (const auto &property : model->property_names) {
            if (property == existence) {
                continue;
            }
            if (auto value = resolve(property)) {
                result.fields.emplace(property, std::move(*value));
            }
        }
    }
    return result;
}

struct Capture {
    std::shared_ptr<const Model> model;
    std::shared_ptr<Counts> counts;
    std::vector<Coordinate> coordinates;
    Selector selector;

    std::span<const Coordinate> frontier() const {
        return coordinates;
    }

    Checkpoint checkpoint(Coordinate coordinate) const {
        counts->checkpoints_read.push_back(coordinate);
        const auto found = model->commits.find(coordinate);
        if (found == model->commits.end()) {
            throw Damaged(Damage::missing);
        }
        return found->second.checkpoint;
    }

    bool touches(const Checkpoint &checkpoint) const {
        const auto &changes = model->commits.at(checkpoint.at).changes;
        return std::any_of(changes.begin(), changes.end(), [&](const Mutation &change) {
            return change.instance == selector.instance &&
                   (!selector.property || change.property == *selector.property ||
                    change.property == existence);
        });
    }

    ItemState state(std::span<const Coordinate> frontier) const {
        ++counts->states;
        if (counts->fail_on_state == counts->states) {
            throw ReaderFailure();
        }
        return {model, counts, {frontier.begin(), frontier.end()}, selector};
    }

    bool equivalent(const ItemState &left, const ItemState &right) const {
        return left.value() == right.value();
    }

    std::optional<Coordinate> next_local(Coordinate coordinate) const {
        if (!Traits::is_initial(coordinate) && !model->commits.contains(coordinate)) {
            throw Damaged(Damage::missing);
        }
        for (auto it = model->commits.upper_bound(coordinate); it != model->commits.end(); ++it) {
            if (it->first.layer != coordinate.layer) {
                break;
            }
            if (!Traits::less(coordinates.front(), it->first)) {
                return it->first;
            }
        }
        return std::nullopt;
    }
};

struct Reader {
    std::shared_ptr<Model> model = std::make_shared<Model>();
    std::shared_ptr<Counts> counts = std::make_shared<Counts>();
    std::vector<Coordinate> frontier;

    Capture capture(const Selector &selector) {
        ++counts->captures;
        return {model, counts, frontier, selector};
    }
};

using Cursor = gyldan::engine::HistoryCursor<Traits, Reader>;
using Entry = Cursor::Entry;
const Selector instance{"doc", std::nullopt};

Selector property(Property property) {
    return {"doc", std::move(property)};
}

std::vector<Entry> collect(Cursor &cursor) {
    std::vector<Entry> result;
    while (auto entry = cursor.next()) {
        result.push_back(std::move(*entry));
    }
    require(!cursor.next(), "exhausted cursor restarted");
    return result;
}

void expect_sources(const std::vector<Entry> &entries, std::vector<Coordinate> expected) {
    std::vector<Coordinate> actual;
    for (const auto &entry : entries) {
        actual.push_back(entry.source_change().coordinate);
        require(entry.source_change().provenance == "original-source", "lost source provenance");
    }
    require(actual == expected, "wrong view-relative history order");
}

std::string field(const Entry &entry, const Property &property) {
    return entry.state().value().fields.at(property);
}

Reader example(bool cow = false) {
    Reader reader;
    reader.model->add(a(5), {},
                      {set(existence, "present"), set(title, "A5"), set(author, "Alice")});
    reader.model->add(a(11), {}, {set(author, "Bob")});
    reader.model->add(b(15), {a(5)}, {set(title, "B15")});
    reader.model->add(b(20), {cow ? a(5) : a(11)}, {set(title, "B20")});
    reader.frontier = {b(20), cow ? a(5) : a(11)};
    return reader;
}

void overlay_and_cow_have_owned_mixed_item_states() {
    auto reader = example();
    Cursor cursor(reader, instance);
    require(reader.counts->captures == 1 && reader.counts->states == 0,
            "cursor captured more than once or eagerly read data");
    const auto entries = collect(cursor);
    expect_sources(entries, {b(20), a(11), b(15), a(5)});
    require(field(entries[0], title) == "B20" && field(entries[0], author) == "Bob",
            "wrong nominated item state");
    require(field(entries[1], title) == "B15" && field(entries[1], author) == "Bob",
            "lost mixed ancestor item state");
    require(field(entries[2], title) == "B15" && field(entries[2], author) == "Alice",
            "wrong older child state");
    require(entries[3].state().frontier == std::vector{a(5)},
            "pre-child state was fabricated as a child version");
    require(field(entries[3], title) == "A5", "pre-child ancestor projection failed");
    auto cow_reader = example(true);
    Cursor cow(cow_reader, instance);
    const auto frozen = collect(cow);
    expect_sources(frozen, {b(20), b(15), a(5)});
    for (const auto &entry : frozen) {
        require(field(entry, author) == "Alice", "COW crossed frozen parent cutoff");
    }
}

void property_history_is_exact_and_retains_non_touching_bases() {
    auto reader = example();
    // A real committed transaction changing another item still contributes its
    // base and predecessor. There is no fictitious local number 19 in this chain.
    reader.model->commits.erase(b(20));
    reader.model->latest[Layer::b] = b(15);
    reader.model->add(b(18), {a(11)}, {set(title, "unrelated", "other")});
    reader.model->add(b(20), {a(11)}, {set(title, "B20")});
    Cursor titles(reader, property(title));
    const auto title_entries = collect(titles);
    expect_sources(title_entries, {b(20), b(15), a(5)});
    require(std::find(reader.counts->checkpoints_read.begin(),
                      reader.counts->checkpoints_read.end(),
                      b(18)) != reader.counts->checkpoints_read.end(),
            "non-touching transaction metadata was discarded");
    Cursor authors(reader, property(author));
    const auto author_entries = collect(authors);
    expect_sources(author_entries, {a(11), a(5)});
    require(author_entries.front().state().frontier == std::vector{b(15), a(11)},
            "non-touching base did not advance projection");

    Reader keyed;
    const Property english{"title", "en"};
    const Property french{"title", "fr"};
    keyed.model->add(a(1), {}, {set(existence, "present"), set(english, "one")});
    keyed.model->add(a(2), {}, {set(french, "deux")});
    keyed.model->add(a(3), {}, {set(english, "three")});
    keyed.frontier = {a(3)};
    Cursor exact_slot(keyed, property(english));
    expect_sources(collect(exact_slot), {a(3), a(1)});
}

void hidden_parent_changes_and_equal_assignments_are_omitted() {
    Reader reader;
    reader.model->add(a(5), {}, {set(existence, "present"), set(title, "base")});
    reader.model->add(a(11), {}, {set(title, "hidden parent")});
    reader.model->add(b(15), {a(5)}, {set(title, "child")});
    reader.model->add(b(20), {a(11)}, {set(title, "child")});
    reader.frontier = {b(20), a(11)};
    Cursor cursor(reader, property(title));
    const auto entries = collect(cursor);
    expect_sources(entries, {b(15), a(5)});
    require(field(entries.front(), title) == "child", "child override was ignored");
}

void removal_is_an_absent_state_not_end_of_history() {
    Reader reader;
    reader.model->add(a(5), {}, {set(existence, "present"), set(title, "base")});
    reader.model->add(b(15), {a(5)}, {set(title, "child")});
    reader.model->add(b(20), {a(5)}, {remove(title)});
    reader.frontier = {b(20), a(5)};
    Cursor property_cursor(reader, property(title));
    const auto entries = collect(property_cursor);
    expect_sources(entries, {b(20), b(15), a(5)});
    require(!entries.front().state().value().present, "property removal did not expose absence");
    require(entries[1].state().value().present, "property removal terminated history");
    reader.model->add(b(25), {a(5)}, {remove(existence)});
    reader.frontier.front() = b(25);
    Cursor instance_cursor(reader, instance);
    const auto instances = collect(instance_cursor);
    expect_sources(instances, {b(25), b(20), b(15), a(5)});
    require(!instances.front().state().value().present && instances[1].state().value().present,
            "instance tombstone was treated as cursor exhaustion");
}

void nested_bases_clamp_ancestor_traversal_without_a_global_clock() {
    Reader reader;
    reader.model->add(a(5), {}, {set(existence, "present"), set(author, "A5")});
    reader.model->add(a(12), {}, {set(author, "A12")});
    reader.model->add(a(13), {}, {set(author, "A13")});
    reader.model->add(b(19), {a(5)}, {set(title, "B19")});
    // B20 began before A12; C10 began while B19 and A12 were visible.
    reader.model->add(b(20), {a(5)}, {set(title, "B20")});
    reader.model->add(c(10), {b(19), a(12)}, {set(note, "C10")});
    reader.frontier = {c(10), b(20), a(13)};
    Cursor cursor(reader, instance);
    const auto entries = collect(cursor);
    expect_sources(entries, {a(13), b(20), c(10), a(12), b(19), a(5)});
    require(entries[1].state().frontier == std::vector{c(10), b(20), a(12)},
            "ancestor floor was overshot");
    require(entries[2].state().frontier == std::vector{c(10), b(19), a(12)},
            "recorded full child base was lost");
    require(entries[3].state().frontier == std::vector{b(19), a(12)},
            "exhausted child was not removed from projection");
}

void capture_is_pinned_once_and_entries_outlive_source_and_cursor() {
    std::optional<Entry> retained;
    std::weak_ptr<Model> model;
    std::shared_ptr<Counts> counts;
    {
        auto reader = example();
        model = reader.model;
        counts = reader.counts;
        Cursor cursor(reader, instance);
        auto copy = cursor;
        retained = cursor.next();
        reader.model->add(a(12), {}, {set(author, "later")});
        reader.model->add(b(21), {a(12)}, {set(title, "later")});
        reader.frontier = {b(21), a(12)};
        const auto remaining = collect(cursor);
        expect_sources(remaining, {a(11), b(15), a(5)});
        expect_sources(collect(copy), {b(20), a(11), b(15), a(5)});
        require(counts->captures == 1, "cursor copy or traversal recaptured live roots");
    }
    require(!model.expired(), "entry failed to retain storage pins");
    require(field(*retained, title) == "B20" && field(*retained, author) == "Bob",
            "retained entry changed or became invalid");
    retained.reset();
    require(model.expired(), "history leaked a captured backend");
}

template <class Operation>
void expect_damage(Operation &&operation, Damage reason = Damage::inconsistent) {
    bool rejected = false;
    try {
        operation();
    } catch (const Damaged &error) {
        rejected = error.reason() == reason;
    }
    require(rejected, "malformed captured history was not refused with named reason");
}

void transaction_navigation_is_strictly_local_and_capture_bounded() {
    auto reader = example();
    Cursor cursor(reader, instance);
    const auto &captured = cursor.captured_reader();
    using gyldan::engine::next_transaction;
    using gyldan::engine::previous_transaction;
    require(previous_transaction<Traits>(captured, b(20)) == b(15), "wrong local predecessor");
    require(!previous_transaction<Traits>(captured, b(15)),
            "local predecessor crossed into parent history");
    require(!previous_transaction<Traits>(captured, b(0)), "initial position was a transaction");
    require(next_transaction<Traits>(captured, b(0)) == b(15),
            "initial position cannot navigate to first local commit");
    require(next_transaction<Traits>(captured, b(15)) == b(20), "wrong local successor");
    reader.model->add(b(21), {a(11)}, {set(title, "later")});
    require(!next_transaction<Traits>(captured, b(20)),
            "local successor escaped captured upper bound");
    expect_damage([&] { static_cast<void>(previous_transaction<Traits>(captured, a(11))); });
    expect_damage([&] { static_cast<void>(next_transaction<Traits>(captured, a(5))); });
    expect_damage([&] { static_cast<void>(previous_transaction<Traits>(captured, b(21))); });
    expect_damage([&] { static_cast<void>(previous_transaction<Traits>(captured, b(17))); },
                  Damage::missing);
    reader.model->commits.at(b(20)).checkpoint.previous = b(0);
    expect_damage([&] { static_cast<void>(next_transaction<Traits>(captured, b(15))); });
}

void selected_item_reader_failures_propagate_without_consuming_the_event() {
    for (bool fail_in_equivalence : {false, true}) {
        auto reader = example();
        if (fail_in_equivalence) {
            reader.counts->fail_on_evaluation = 2;
        } else {
            // Fail constructing the BEFORE projection, after AFTER succeeded.
            reader.counts->fail_on_state = 2;
        }
        Cursor cursor(reader, instance);
        bool failed = false;
        try {
            static_cast<void>(cursor.next());
        } catch (const ReaderFailure &) {
            failed = true;
        }
        require(failed, "reader failure was hidden or translated");
        reader.counts->fail_on_state.reset();
        reader.counts->fail_on_evaluation.reset();
        expect_sources(collect(cursor), {b(20), a(11), b(15), a(5)});
    }
}

void seeking_a_visible_catch_up_uses_its_emitted_position() {
    struct ReceiverTraits {
        using coordinate_type = Coordinate;
        using source_change_type = Coordinate;
        using item_state_type = int;
        using selector_type = int;
        static bool same_layer(Coordinate first, Coordinate last) { return first.layer == last.layer; }
        static bool less(Coordinate first, Coordinate last) { return first.change < last.change; }
        static bool is_initial(Coordinate point) { return point.change == 0; }
        static Coordinate initial_for(Coordinate point) { return {point.layer, 0}; }
    };
    struct Captured {
        struct Step { Coordinate source; int state; bool visible; bool first; };
        std::vector<Coordinate> bounds{c(1), b(1), a(1)};
        std::vector<Step> steps{{a(1), 0, false, true}, {b(1), 2, true, true},
                                {a(1), 3, true, false}, {c(1), 4, true, true}};
        const auto &frontier() const { return bounds; }
        bool receiver_bound() const { return true; }
        const auto &receiver_steps() const { return steps; }
        gyldan::engine::HistoryCheckpoint<ReceiverTraits> checkpoint(Coordinate point) const {
            return {point, {point.layer, point.change - 1}, {}, point};
        }
        bool touches(const gyldan::engine::HistoryCheckpoint<ReceiverTraits> &) const { return true; }
        int state(std::span<const Coordinate>) const { return 0; }
        bool equivalent(int first, int last) const { return first == last; }
        std::optional<Coordinate> next_local(Coordinate) const { return {}; }
    };
    struct Receiver {
        Captured capture(int) const { return {}; }
    } reader;
    using ReceiverCursor = gyldan::engine::HistoryCursor<ReceiverTraits, Receiver>;
    ReceiverCursor cursor(reader, 0);
    require(cursor.next()->source_change() == c(1), "receiver history lost its newest event");
    auto copy = cursor;
    require(cursor.seek_before(a(1)) && cursor.next()->source_change() == b(1) && !cursor.next(),
            "seek skipped the position where a consumed source became visible");
    require(copy.next()->source_change() == a(1) && copy.next()->source_change() == b(1),
            "seek retargeted a copied receiver cursor");
    ReceiverCursor replay(reader, 0);
    require(replay.seek_before(c(1)) && replay.next()->state() == 3,
            "replayed receiver steps lost the visible catch-up state");
}

void malformed_metadata_is_refused_and_empty_initial_history_is_valid() {
    {
        Reader reader;
        reader.frontier = {b(0), a(0)};
        Cursor cursor(reader, instance);
        require(!cursor.next(), "empty committed history was not empty");
    }
    {
        auto reader = example();
        reader.frontier.push_back(a(11));
        expect_damage([&] { Cursor cursor(reader, instance); });
    }
    {
        auto reader = example();
        reader.model->commits.at(b(20)).checkpoint.previous = b(20);
        Cursor cursor(reader, instance);
        expect_damage([&] { static_cast<void>(cursor.next()); });
    }
    {
        auto reader = example();
        reader.model->commits.at(b(20)).checkpoint.ancestors.clear();
        Cursor cursor(reader, instance);
        expect_damage([&] { static_cast<void>(cursor.next()); });
    }
    {
        auto reader = example();
        reader.model->commits.at(b(20)).checkpoint.ancestors = {a(12)};
        Cursor cursor(reader, instance);
        expect_damage([&] { static_cast<void>(cursor.next()); });
    }
    {
        auto reader = example();
        reader.model->commits.at(b(20)).checkpoint.at = b(15);
        Cursor cursor(reader, instance);
        expect_damage([&] { static_cast<void>(cursor.next()); });
    }
}
} // namespace

int main() {
    try {
        overlay_and_cow_have_owned_mixed_item_states();
        property_history_is_exact_and_retains_non_touching_bases();
        hidden_parent_changes_and_equal_assignments_are_omitted();
        removal_is_an_absent_state_not_end_of_history();
        nested_bases_clamp_ancestor_traversal_without_a_global_clock();
        capture_is_pinned_once_and_entries_outlive_source_and_cursor();
        transaction_navigation_is_strictly_local_and_capture_bounded();
        selected_item_reader_failures_propagate_without_consuming_the_event();
        seeking_a_visible_catch_up_uses_its_emitted_position();
        malformed_metadata_is_refused_and_empty_initial_history_is_valid();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
