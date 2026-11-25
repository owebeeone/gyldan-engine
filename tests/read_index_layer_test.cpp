// The read index's own rules (ENG-48), exercised without a database: lineage
// and stamps, the absorbed range, catching up from a history source, and
// every way a layer restarts. The interleavings that need a second reader are
// made deterministic by acting from inside a fetch, which runs outside the
// layer's lock.
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/core/definition.h>
#include <gyldan/core/key.h>
#include <gyldan/engine/read_index.h>

namespace {
using namespace gyldan;
using core::ChangeNumber;
using core::Uuid;
using core::Value;
namespace read_index = engine::read_index;
using read_index::Bypass;
using read_index::LayerIndex;
using read_index::SlotState;
using read_index::Stamp;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

Uuid id(std::uint16_t number) {
    Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(number >> 8);
    bytes[15] = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

ChangeNumber change(std::uint64_t number) {
    return core::ChangeNumberCodec::from_external(number);
}

std::uint64_t count(read_index::EventCount value) {
    return base::NumberAccess::raw(value);
}

core::PropertyRef slot(std::uint16_t instance, std::string property) {
    return {id(instance), std::move(property), core::Key::none()};
}

SlotState holding(std::string value) {
    return {true, false, Value::string(std::move(value))};
}

std::string held(const std::optional<SlotState> &state) {
    return state && state->value ? std::string(state->value->as_string()) : std::string("<direct>");
}

// A handle with a scripted history and a counter of what was asked of it.
struct Fixture {
    read_index::ReadIndex index;
    Uuid handle = id(100);
    std::map<std::uint64_t, read_index::AbsorbedChange> history;
    read_index::HistoryOutcome outcome = read_index::HistoryOutcome::fetched;
    std::function<void()> during_history;
    bool history_throws = false;
    int history_fetches = 0;
    int value_fetches = 0;

    Fixture() {
        index.history_source([this](const Uuid &asked, ChangeNumber after, ChangeNumber through) {
            ++history_fetches;
            if (history_throws) {
                throw std::runtime_error("history is damaged");
            }
            read_index::HistoryFetch fetched;
            fetched.outcome = outcome;
            fetched.lineage = index.lineage(asked);
            for (const auto &[number, item] : history) {
                if (after < change(number) && change(number) <= through) {
                    fetched.changes.push_back(item);
                }
            }
            if (during_history) {
                during_history();
            }
            return fetched;
        });
    }

    void commit(std::uint64_t number, std::vector<core::PropertyRef> touched,
                read_index::ChangeLists lists = read_index::ChangeLists::complete) {
        history.insert_or_assign(
            number, read_index::AbsorbedChange{change(number), std::move(touched), {}, lists});
    }

    Stamp stamp(std::uint64_t at) {
        return index.attest(handle, change(at));
    }

    // Reads a slot through `stamp`, which was issued for `at`. Empty when the
    // layer would read its storage directly.
    std::optional<SlotState> read(const Stamp &stamp, std::uint64_t at, const core::PropertyRef &item,
                                  const std::string &stored,
                                  const std::function<void()> &during_fetch = {}) {
        auto *layer = stamp.index_for(handle, change(at));
        require(layer != nullptr, "the stamp does not attest this layer");
        return layer->read(read_index::SlotAt{item}, stamp.claim(), change(at), [&] {
            ++value_fetches;
            if (during_fetch) {
                during_fetch();
            }
            return holding(stored);
        });
    }

    std::optional<SlotState> read(std::uint64_t at, const core::PropertyRef &item,
                                  const std::string &stored) {
        return read(stamp(at), at, item, stored);
    }

    read_index::LayerStatistics layer() const {
        return index.statistics(handle);
    }
};

void a_value_is_fetched_once_and_then_served() {
    Fixture fixture;
    const auto item = slot(1, "name");
    require(held(fixture.read(5, item, "first")) == "first", "first read");
    require(held(fixture.read(5, item, "changed underneath")) == "first", "second read served");
    require(fixture.value_fetches == 1, "storage was read twice");
    require(count(fixture.layer().hits) == 1 && count(fixture.layer().fetches) == 1, "counters");
    require(fixture.layer().range_low == change(5) && fixture.layer().range_high == change(5),
            "the first layer seeds the range");
}

void a_commit_appends_a_mark_and_older_versions_keep_their_segment() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto other = slot(2, "name");
    require(held(fixture.read(5, item, "old")) == "old", "seed");
    require(held(fixture.read(5, other, "untouched")) == "untouched", "seed other");
    fixture.commit(6, {item});
    require(held(fixture.read(6, item, "new")) == "new", "the rewritten slot is fetched again");
    require(held(fixture.read(6, other, "wrong")) == "untouched", "an untouched slot is carried");
    require(held(fixture.read(5, item, "wrong")) == "old", "the older version keeps its value");
    require(held(fixture.read(6, item, "wrong")) == "new", "the newer version keeps its value");
    require(fixture.history_fetches == 1, "one catch-up");
    require(count(fixture.layer().restarts) == 0, "a commit never restarts the layer");
    require(fixture.layer().range_high == change(6), "the range was extended");
}

void a_mark_is_recorded_for_an_entry_that_was_never_read() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto unread = slot(3, "name");
    require(held(fixture.read(5, item, "seed")) == "seed", "seed");
    fixture.commit(6, {unread});
    fixture.commit(7, {});
    require(held(fixture.read(7, unread, "after")) == "after", "first read after the rewrite");
    require(held(fixture.read(5, unread, "before")) == "before",
            "a first read at an older change must not be served the newer value");
}

void changes_outside_the_range_read_directly() {
    Fixture fixture;
    const auto item = slot(1, "name");
    require(held(fixture.read(5, item, "seed")) == "seed", "seed");
    require(!fixture.read(4, item, "older"), "below the range");
    require(!fixture.read(0, item, "before the first change"), "the state before any change");
    require(fixture.layer().range_low == change(5), "the range does not move down");
    const auto statistics = fixture.index.statistics();
    require(count(statistics.bypass_below_range) == 2, "both were counted as below the range");

    Fixture fresh;
    require(!fresh.read(0, item, "zero"), "a root's change 0 never seeds a range");
    require(!fresh.layer().range_low, "no range was seeded");

    // A child's first change is an ordinary commit, so its range may start
    // before it.
    Fixture child;
    const auto zero = child.index.attest(child.handle, change(0), read_index::FirstChange::complete);
    require(held(child.read(zero, 0, item, "inherited")) == "inherited", "a child's change 0");
    child.commit(1, {item});
    const auto one = child.index.attest(child.handle, change(1), read_index::FirstChange::complete);
    require(held(child.read(one, 1, item, "written")) == "written", "its first change is absorbed");
    require(held(child.read(zero, 0, item, "wrong")) == "inherited", "and change 0 keeps its value");
}

void a_stamp_attests_one_handle_and_change() {
    Fixture fixture;
    const auto stamp = fixture.stamp(5);
    require(stamp.present(), "an attested stamp is present");
    require(stamp.index_for(fixture.handle, change(5)) != nullptr, "the attested layer");
    require(stamp.index_for(fixture.handle, change(6)) == nullptr, "a renamed change");
    require(stamp.index_for(id(101), change(5)) == nullptr, "another handle");
    const Stamp none;
    require(!none.present() && none.index_for(fixture.handle, change(5)) == nullptr,
            "a layer built from parts has no stamp");
}

void a_newer_lineage_restarts_and_an_older_one_reads_directly() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto retained = fixture.stamp(5);
    require(held(fixture.read(retained, 5, item, "lineage one")) == "lineage one", "seed");

    fixture.index.history_replaced(fixture.handle);
    // Before any layer of the new lineage arrives, the index still serves the
    // lineage it was filled from.
    require(held(fixture.read(retained, 5, item, "wrong")) == "lineage one", "still its lineage");

    const auto fresh = fixture.stamp(5);
    require(fresh.lineage() > retained.lineage(), "the new stamp names the new lineage");
    require(held(fixture.read(fresh, 5, item, "lineage two")) == "lineage two",
            "the new lineage does not see the old value");
    require(count(fixture.layer().restarts) == 1, "one restart");
    require(!fixture.read(retained, 5, item, "retained"), "the retained layer now reads directly");
    require(held(fixture.read(fresh, 5, item, "wrong")) == "lineage two",
            "the retained layer did not refill the index");
    require(count(fixture.index.statistics().bypass_older_stamp) == 1, "counted by reason");
}

void an_absorber_that_meets_a_newer_lineage_empties_the_index_once() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto seed = fixture.stamp(5);
    const auto retained = fixture.stamp(7);
    require(held(fixture.read(seed, 5, item, "old")) == "old", "seed");
    fixture.commit(6, {});
    fixture.commit(7, {item});
    fixture.index.history_replaced(fixture.handle);

    for (int repeat = 0; repeat < 5; ++repeat) {
        require(!fixture.read(retained, 7, item, "retained"), "the retained layer reads directly");
    }
    require(fixture.history_fetches == 1, "absorption entered the history source once");
    require(!fixture.layer().range_low, "the index was emptied and not seeded by the old layer");
    require(count(fixture.layer().restarts) == 1, "one restart");

    const auto fresh = fixture.stamp(7);
    require(held(fixture.read(fresh, 7, item, "new")) == "new", "a new-lineage layer seeds it");
    require(fixture.layer().range_low == change(7), "seeded by the new lineage");
}

void a_value_fetched_across_a_restart_is_not_kept() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto retained = fixture.stamp(5);
    Stamp fresh;
    const auto late = fixture.read(retained, 5, item, "old lineage", [&] {
        // While the reader is in storage, the history is replaced and a
        // reader of the new lineage restarts the layer at the same change.
        fixture.index.history_replaced(fixture.handle);
        fresh = fixture.stamp(5);
        require(held(fixture.read(fresh, 5, slot(2, "name"), "other")) == "other", "restart");
    });
    require(held(late) == "old lineage", "the paused reader still gets what it read");
    require(held(fixture.read(fresh, 5, item, "new lineage")) == "new lineage",
            "the late value was not stored into the restarted layer");
}

void lists_fetched_across_a_restart_are_not_installed() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto seed = fixture.stamp(5);
    const auto reader = fixture.stamp(7);
    require(held(fixture.read(seed, 5, item, "old")) == "old", "seed");
    fixture.commit(6, {item});
    fixture.commit(7, {});
    Stamp fresh;
    bool interleaved = false;
    fixture.during_history = [&] {
        if (interleaved) {
            return;
        }
        interleaved = true;
        // The lists are already fetched. Now the history is replaced and a
        // second reader restarts the layer at the change the range ended at.
        fixture.index.history_replaced(fixture.handle);
        fresh = fixture.stamp(5);
        require(held(fixture.read(fresh, 5, item, "new at five")) == "new at five", "restart");
    };
    require(!fixture.read(reader, 7, item, "old at seven"), "the absorber reads directly");
    require(fixture.layer().range_high == change(5), "the old lists were not installed");
    require(held(fixture.read(fresh, 5, item, "wrong")) == "new at five", "the layer is intact");
}

void a_rebuilding_owner_makes_the_reader_read_directly() {
    Fixture fixture;
    const auto item = slot(1, "name");
    require(held(fixture.read(5, item, "seed")) == "seed", "seed");
    fixture.commit(6, {item});
    fixture.outcome = read_index::HistoryOutcome::rebuilding;
    require(!fixture.read(6, item, "direct"), "nothing is absorbed while rebuilding");
    require(fixture.layer().range_high == change(5) && count(fixture.layer().restarts) == 0,
            "the layer is untouched");
    fixture.outcome = read_index::HistoryOutcome::fetched;
    require(held(fixture.read(6, item, "after")) == "after", "absorbed once rebuilding ends");
    require(held(fixture.read(5, item, "wrong")) == "seed", "the older segment survived");
}

void every_failure_to_absorb_restarts_at_the_requested_change() {
    const auto item = slot(1, "name");
    const std::vector<std::pair<const char *, std::function<void(Fixture &)>>> failures{
        {"incomplete lists",
         [&](Fixture &fixture) {
             fixture.commit(6, {}, read_index::ChangeLists::incomplete);
             fixture.commit(7, {});
         }},
        {"history unavailable",
         [](Fixture &fixture) { fixture.outcome = read_index::HistoryOutcome::unavailable; }},
        {"history throws", [](Fixture &fixture) { fixture.history_throws = true; }},
        {"a change is missing from the history", [](Fixture &fixture) { fixture.commit(7, {}); }},
        {"the history stops short", [](Fixture &fixture) { fixture.commit(6, {}); }},
    };
    for (const auto &[name, arrange] : failures) {
        Fixture fixture;
        require(held(fixture.read(5, item, "stale")) == "stale", name);
        arrange(fixture);
        // The value may have been rewritten by a change whose lists were not
        // absorbed, so the kept one must not be served at the new change.
        require(held(fixture.read(7, item, "current")) == "current", name);
        require(count(fixture.layer().restarts) == 1, name);
        require(fixture.layer().range_low == change(7) && fixture.layer().range_high == change(7),
                name);
        require(!fixture.read(5, item, "older"), name);
    }
}

void a_gap_above_the_limit_restarts_without_reading_history() {
    Fixture fixture;
    const auto item = slot(1, "name");
    fixture.index.gap_limit(read_index::ChangeGap::between(change(0), change(3)));
    require(held(fixture.read(5, item, "seed")) == "seed", "seed");
    for (std::uint64_t number = 6; number <= 20; ++number) {
        fixture.commit(number, {});
    }
    require(held(fixture.read(8, item, "wrong")) == "seed", "a gap at the limit is absorbed");
    require(fixture.history_fetches == 1, "one catch-up");
    require(held(fixture.read(20, item, "far")) == "far", "a larger gap restarts");
    require(fixture.history_fetches == 1, "no history was read for the large gap");
    require(count(fixture.layer().restarts) == 1 && fixture.layer().range_low == change(20),
            "restarted at the requested change");
}

void switching_off_drops_entries_and_generations_only_increase() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto stamp = fixture.stamp(5);
    auto *layer = stamp.index_for(fixture.handle, change(5));
    require(held(fixture.read(stamp, 5, item, "kept")) == "kept", "seed");
    const auto before = layer->generation();
    fixture.index.set(read_index::Switch::off);
    require(!fixture.read(stamp, 5, item, "off"), "a switched-off index serves nothing");
    require(!fixture.layer().range_low, "its entries were dropped");
    fixture.index.set(read_index::Switch::on);
    require(held(fixture.read(stamp, 5, item, "again")) == "again", "nothing kept from before");
    require(layer->generation() > before, "the restart generation did not go back");
    require(count(fixture.index.statistics().bypass_switched_off) == 1, "counted by reason");
}

read_index::EntryLimit limit(std::uint64_t entries) {
    return base::NumberAccess::make<read_index::EntryLimit>(entries);
}

void kept_values_are_shed_at_the_bound_and_read_again() {
    Fixture fixture;
    fixture.index.limits({limit(3), limit(1000), limit(8)});
    require(held(fixture.read(5, slot(1, "name"), "one")) == "one", "first");
    require(held(fixture.read(5, slot(2, "name"), "two")) == "two", "second");
    require(held(fixture.read(5, slot(3, "name"), "three")) == "three", "third");
    require(count(fixture.index.statistics().value_drops) == 0, "within the bound");
    require(held(fixture.read(5, slot(4, "name"), "four")) == "four", "fourth sheds the others");
    require(count(fixture.index.statistics().value_drops) == 1, "one shedding");
    require(count(fixture.layer().restarts) == 0, "shedding values is not a restart");
    const auto fetched = fixture.value_fetches;
    require(held(fixture.read(5, slot(1, "name"), "one")) == "one", "read again from storage");
    require(fixture.value_fetches == fetched + 1, "the shed value was fetched again");
    require(held(fixture.read(5, slot(4, "name"), "wrong")) == "four", "the newest was kept");
}

void marks_over_the_bound_restart_the_layer() {
    Fixture fixture;
    const auto item = slot(1, "name");
    fixture.index.limits({limit(1000), limit(4), limit(8)});
    require(held(fixture.read(5, item, "seed")) == "seed", "seed");
    // One touched slot marks its slot, its key listing and its instance row.
    fixture.commit(6, {slot(2, "name")});
    require(held(fixture.read(6, item, "wrong")) == "seed", "three marks are within the bound");
    require(count(fixture.layer().restarts) == 0, "no restart yet");
    fixture.commit(7, {slot(3, "name")});
    require(held(fixture.read(7, item, "current")) == "current", "six marks restart the layer");
    require(count(fixture.layer().restarts) == 1 && fixture.layer().range_low == change(7),
            "restarted at the requested change");
}

void derived_sets_are_forgotten_at_the_bound() {
    read_index::DerivedStore<int> store;
    store.limit(limit(2));
    const auto state = [](std::uint16_t handle) {
        return read_index::DerivedStore<int>::State{{id(handle), 1, change(1)}};
    };
    const auto first = store.select(state(1));
    require(store.select(state(1)) == first, "one state selects one set");
    const auto second = store.select(state(2));
    require(store.size() == 2, "two sets within the bound");
    const auto third = store.select(state(3));
    require(store.size() == 1, "the bound forgets the earlier sets");
    require(store.select(state(1)) != first, "a forgotten state is selected afresh");
    require(first && second && third, "selected sets stay alive for their views");
}

void schema_positions_follow_classification_in_order() {
    Fixture fixture;
    const auto item = slot(1, "name");
    const auto seed = fixture.stamp(5);
    auto *layer = seed.index_for(fixture.handle, change(5));
    require(held(fixture.read(seed, 5, item, "seed")) == "seed", "seed");
    fixture.commit(6, {slot(1, "name")});
    fixture.commit(7, {slot(2, "name")});
    fixture.commit(8, {slot(3, "name")});
    const auto at_eight = fixture.stamp(8);
    require(!layer->schema_position(at_eight.claim(), change(8)),
            "no position while absorbed changes are unclassified");
    const auto base = layer->schema_position(seed.claim(), change(5));
    require(base && base->epoch == change(5), "the start of the range is the first epoch");

    const auto pending = layer->unclassified_through(change(8));
    require(pending.size() == 3 && pending.front().change == change(6), "three to classify");
    const auto generation = layer->generation();
    layer->classify(generation, change(7), LayerIndex::Classified::schema);
    require(layer->unclassified_through(change(8)).size() == 3, "out of order is ignored");
    layer->classify(generation, change(6), LayerIndex::Classified::data);
    layer->classify(generation, change(7), LayerIndex::Classified::schema);
    require(!layer->schema_position(at_eight.claim(), change(8)), "change 8 is still open");
    const auto at_six = layer->schema_position(fixture.stamp(6).claim(), change(6));
    const auto at_seven = layer->schema_position(fixture.stamp(7).claim(), change(7));
    require(at_six && at_six->epoch == change(5), "a data change keeps the epoch");
    require(at_seven && at_seven->epoch == change(7), "a schema change starts an epoch");
    layer->classify(generation, change(8), LayerIndex::Classified::data);
    const auto last = layer->schema_position(at_eight.claim(), change(8));
    require(last && last->epoch == change(7) && last->generation == generation, "settled");
}
} // namespace

int main() {
    const std::vector<std::pair<const char *, void (*)()>> cases{
        {"a value is fetched once", a_value_is_fetched_once_and_then_served},
        {"a commit appends a mark", a_commit_appends_a_mark_and_older_versions_keep_their_segment},
        {"a mark for an unread entry", a_mark_is_recorded_for_an_entry_that_was_never_read},
        {"outside the range", changes_outside_the_range_read_directly},
        {"what a stamp attests", a_stamp_attests_one_handle_and_change},
        {"lineages", a_newer_lineage_restarts_and_an_older_one_reads_directly},
        {"an absorber meets a newer lineage",
         an_absorber_that_meets_a_newer_lineage_empties_the_index_once},
        {"a value across a restart", a_value_fetched_across_a_restart_is_not_kept},
        {"lists across a restart", lists_fetched_across_a_restart_are_not_installed},
        {"rebuilding", a_rebuilding_owner_makes_the_reader_read_directly},
        {"failures to absorb", every_failure_to_absorb_restarts_at_the_requested_change},
        {"the gap limit", a_gap_above_the_limit_restarts_without_reading_history},
        {"the switch", switching_off_drops_entries_and_generations_only_increase},
        {"value bound", kept_values_are_shed_at_the_bound_and_read_again},
        {"mark bound", marks_over_the_bound_restart_the_layer},
        {"derived set bound", derived_sets_are_forgotten_at_the_bound},
        {"schema positions", schema_positions_follow_classification_in_order},
    };
    for (const auto &[name, run] : cases) {
        try {
            run();
        } catch (const std::exception &error) {
            std::cerr << name << ": " << error.what() << '\n';
            return 1;
        }
    }
}
