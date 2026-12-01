// One read-index entry: what a layer's storage holds for one slot, instance
// row, key listing or concept listing, kept per segment between the changes
// that rewrote it. A new change appends a touch mark; nothing is invalidated,
// and an older change inside the absorbed range selects its own segment
// (ENG-48, READ_INDEX_DESIGN.md).
#pragma once
#include <algorithm>
#include <compare>
#include <map>
#include <optional>
#include <utility>
#include <variant>
#include <vector>
#include <gyldan/core/numbers.h>

namespace gyldan::engine::read_index {
// The stretch of changes over which an entry's stored state is one value: from
// the change that last rewrote it up to the next one that does.
class Segment {
  public:
    static constexpr Segment before_any_touch() noexcept {
        return Segment(std::nullopt);
    }

    static constexpr Segment from(core::ChangeNumber touch) noexcept {
        return Segment(touch);
    }

    friend constexpr auto operator<=>(const Segment &, const Segment &) noexcept = default;

  private:
    explicit constexpr Segment(std::optional<core::ChangeNumber> start) noexcept : start_(start) {}

    std::optional<core::ChangeNumber> start_;
};

enum class Touch { recorded, already_recorded };

template <class Value, class Ticket = std::monostate> class VersionedEntry {
  public:
    struct Kept {
        Value value;
        Ticket ticket;
    };

    // Records that `change` rewrote this entry. Changes arrive in ascending
    // order, because a layer absorbs its history in order.
    Touch touch(core::ChangeNumber change) {
        if (!touches_.empty() && touches_.back() >= change) {
            return Touch::already_recorded;
        }
        touches_.push_back(change);
        return Touch::recorded;
    }

    Segment segment(core::ChangeNumber change) const noexcept {
        const auto after = std::ranges::upper_bound(touches_, change);
        return after == touches_.begin() ? Segment::before_any_touch()
                                         : Segment::from(*(after - 1));
    }

    const Value *find(Segment segment) const {
        const auto found = values_.find(segment);
        return found == values_.end() ? nullptr : &found->second.value;
    }

    Kept *find_kept(Segment segment) {
        const auto found = values_.find(segment);
        return found == values_.end() ? nullptr : &found->second;
    }

    // Keeps the value read for `segment`. The first value kept for a segment
    // stays: every reader of one segment reads the same stored state.
    const Value &keep(Segment segment, Value value) {
        return keep_entry(segment, std::move(value), Ticket{}).value;
    }

    Kept &keep_entry(Segment segment, Value value, Ticket ticket) {
        return values_.try_emplace(segment, std::move(value), std::move(ticket)).first->second;
    }

    bool holds_values() const noexcept {
        return !values_.empty();
    }

    bool has_touches() const noexcept {
        return !touches_.empty();
    }

    bool empty() const noexcept {
        return !has_touches() && !holds_values();
    }

    void forget(Segment segment) {
        values_.erase(segment);
    }

  private:
    std::vector<core::ChangeNumber> touches_;
    std::map<Segment, Kept> values_;
};
} // namespace gyldan::engine::read_index
