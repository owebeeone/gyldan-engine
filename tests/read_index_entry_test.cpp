#include <iostream>
#include <stdexcept>
#include <string>
#include <gyldan/engine/read_index_entry.h>

namespace {
using namespace gyldan;
using core::ChangeNumber;
using engine::read_index::Segment;
using engine::read_index::Touch;
using Entry = engine::read_index::VersionedEntry<std::string>;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

ChangeNumber change(std::uint64_t number) {
    return core::ChangeNumberCodec::from_external(number);
}

void untouched_entry_has_one_segment() {
    Entry entry;
    require(entry.segment(change(0)) == Segment::before_any_touch(), "change 0 segment");
    require(entry.segment(change(9)) == Segment::before_any_touch(), "later change segment");
    require(entry.find(Segment::before_any_touch()) == nullptr, "nothing kept yet");
    require(!entry.holds_values() && !entry.has_touches(), "empty entry");
    entry.keep(Segment::before_any_touch(), "a");
    require(*entry.find(entry.segment(change(4))) == "a", "kept value served");
}

void touches_split_segments() {
    Entry entry;
    entry.keep(entry.segment(change(3)), "old");
    require(entry.touch(change(5)) == Touch::recorded, "first touch");
    require(entry.touch(change(8)) == Touch::recorded, "second touch");

    require(entry.segment(change(4)) == Segment::before_any_touch(), "below first touch");
    require(entry.segment(change(5)) == Segment::from(change(5)), "at first touch");
    require(entry.segment(change(7)) == Segment::from(change(5)), "between touches");
    require(entry.segment(change(8)) == Segment::from(change(8)), "at second touch");
    require(entry.segment(change(100)) == Segment::from(change(8)), "above last touch");

    require(*entry.find(entry.segment(change(4))) == "old", "old segment keeps its value");
    require(entry.find(entry.segment(change(5))) == nullptr, "new segment starts empty");
    entry.keep(entry.segment(change(6)), "mid");
    require(*entry.find(entry.segment(change(7))) == "mid", "value shared inside a segment");
    require(entry.find(entry.segment(change(8))) == nullptr, "later segment still empty");
    require(*entry.find(entry.segment(change(2))) == "old", "older reader still served");
}

void repeated_and_out_of_order_touches_are_ignored() {
    Entry entry;
    require(entry.touch(change(5)) == Touch::recorded, "touch");
    require(entry.touch(change(5)) == Touch::already_recorded, "same change twice");
    require(entry.touch(change(4)) == Touch::already_recorded, "earlier change");
    require(entry.segment(change(4)) == Segment::before_any_touch(), "no earlier split");
    require(entry.segment(change(5)) == Segment::from(change(5)), "one split");
}

void first_kept_value_stays_and_versions_are_forgotten_individually() {
    Entry entry;
    entry.keep(entry.segment(change(1)), "earlier");
    entry.touch(change(2));
    const auto segment = entry.segment(change(2));
    require(entry.keep(segment, "first") == "first", "kept");
    require(entry.keep(segment, "second") == "first", "first value stays");
    entry.forget(segment);
    require(entry.holds_values(), "earlier value retained");
    require(entry.has_touches(), "touches survive dropping values");
    require(entry.segment(change(3)) == segment, "segments unchanged by dropping values");
    require(entry.find(segment) == nullptr, "dropped value is not served");
    require(*entry.find(entry.segment(change(1))) == "earlier", "earlier version still served");
}
} // namespace

int main() {
    try {
        untouched_entry_has_one_segment();
        touches_split_segments();
        repeated_and_out_of_order_touches_are_ignored();
        first_kept_value_stays_and_versions_are_forgotten_individually();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
