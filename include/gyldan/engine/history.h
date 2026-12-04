// Captured, view-relative item history. No Core model or storage binding is
// selected here: a reader supplies pinned checkpoint metadata and item views.
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/base/error.h>

namespace gyldan::engine {

// Traits supplies coordinate_type, source_change_type, item_state_type and
// selector_type. Coordinates are equality comparable. Its static operations
// are same_layer(a,b), less(a,b), is_initial(a), and initial_for(a). less is
// called only for coordinates in the same layer. Initial means before that
// layer's first committed transaction, not an invented transaction.
template <class Traits> struct HistoryCheckpoint {
    using coordinate_type = typename Traits::coordinate_type;
    coordinate_type at;
    coordinate_type previous;
    // Complete ancestry captured when this transaction began, parent first.
    std::vector<coordinate_type> ancestors;
    typename Traits::source_change_type source;
};

namespace history_detail {
[[noreturn]] inline void inconsistent() {
    throw base::Damaged(base::Damage::inconsistent, "captured history checkpoints");
}

template <class Traits>
void require_local(const typename Traits::coordinate_type &coordinate,
                   const typename Traits::coordinate_type &upper) {
    if (!Traits::same_layer(coordinate, upper) || Traits::less(upper, coordinate)) {
        inconsistent();
    }
    const auto initial = Traits::initial_for(upper);
    if (Traits::less(coordinate, initial)) {
        inconsistent();
    }
}

template <class Traits, class CapturedReader>
auto local_checkpoint(const CapturedReader &captured,
                      const typename Traits::coordinate_type &coordinate) {
    auto checkpoint = captured.checkpoint(coordinate);
    if (checkpoint.at != coordinate || !Traits::same_layer(checkpoint.previous, coordinate) ||
        !Traits::less(checkpoint.previous, coordinate) ||
        Traits::less(checkpoint.previous, Traits::initial_for(coordinate))) {
        inconsistent();
    }
    return checkpoint;
}
} // namespace history_detail

// These helpers navigate ONLY the nominated layer. The supplied capture has
// the same metadata protocol as HistoryCursor's captured reader. Initial is
// accepted as a starting position for next, but is never returned as a commit.
// Unknown local coordinates must be refused by checkpoint/next_local.
template <class Traits, class CapturedReader>
std::optional<typename Traits::coordinate_type>
previous_transaction(const CapturedReader &captured,
                     const typename Traits::coordinate_type &coordinate) {
    const auto frontier = captured.frontier();
    if (frontier.empty()) {
        history_detail::inconsistent();
    }
    history_detail::require_local<Traits>(coordinate, frontier.front());
    if (Traits::is_initial(coordinate)) {
        return std::nullopt;
    }
    const auto checkpoint = history_detail::local_checkpoint<Traits>(captured, coordinate);
    if (Traits::is_initial(checkpoint.previous)) {
        return std::nullopt;
    }
    return checkpoint.previous;
}

template <class Traits, class CapturedReader>
std::optional<typename Traits::coordinate_type>
next_transaction(const CapturedReader &captured,
                 const typename Traits::coordinate_type &coordinate) {
    const auto frontier = captured.frontier();
    if (frontier.empty()) {
        history_detail::inconsistent();
    }
    const auto &upper = frontier.front();
    history_detail::require_local<Traits>(coordinate, upper);
    if (coordinate == upper) {
        return std::nullopt;
    }
    const auto next = captured.next_local(coordinate);
    if (!next || !Traits::same_layer(*next, upper) || !Traits::less(coordinate, *next) ||
        Traits::less(upper, *next) || Traits::is_initial(*next)) {
        history_detail::inconsistent();
    }
    // Check the forward link against the committed backward chain as well.
    if (history_detail::local_checkpoint<Traits>(captured, *next).previous != coordinate) {
        history_detail::inconsistent();
    }
    return next;
}

// Reader protocol:
//   capture(selector) -> an owning captured reader, called exactly once.
// Captured reader const operations:
//   frontier() -> range of coordinates, nominated layer through root;
//   checkpoint(coordinate) -> HistoryCheckpoint<Traits>;
//   touches(checkpoint) -> bool for this exact selected instance/property slot;
//   state(span<const coordinate>) -> item_state_type;
//   equivalent(state,state) -> bool for that selected item only;
//   next_local(coordinate) -> optional<coordinate> for local navigation.
//   check() -> void, optional view/session guard (also checked at exhaustion).
//
// The captured reader owns immutable metadata and storage pins. It must supply
// EVERY committed checkpoint, including commits not touching this item, and
// retain their complete recorded ancestry. Pending, abandoned and no-op
// attempts are not checkpoints. source is the original source-layer change.
// state is an owning, immutable item projection, preferably a lazy reader over
// the supplied coordinates and pinned storage, not a copy of the full model.
// It interprets an empty span as the state before the first root commit (a
// binding retains any actual initial data there), and an ancestor-
// only span as a projection before a child existed. A property
// removal is an absent item state, not end of history. equivalent must include
// the selected item's visible identity/presence/value, ignoring unrelated data.
//
// Chronology is relative to this captured view, not a wall-clock order between
// independent writers. Ancestor changes after a local transaction's recorded
// base are visited before that transaction. Nested floors prevent an ancestor
// traversal from stepping behind the enclosing transaction's captured base.
// A COW capture simply supplies its frozen ancestry cutoff. Child overrides
// are respected by state/equivalent, so an invisible parent write is omitted.
template <class Traits, class Reader> class HistoryCursor {
  public:
    using coordinate_type = typename Traits::coordinate_type;
    using source_change_type = typename Traits::source_change_type;
    using item_state_type = typename Traits::item_state_type;
    using selector_type = typename Traits::selector_type;
    using captured_reader_type = std::remove_cvref_t<decltype(std::declval<Reader &>().capture(
        std::declval<const selector_type &>()))>;

    class Entry {
      public:
        const source_change_type &source_change() const noexcept {
            return source_;
        }

        const item_state_type &state() const noexcept {
            return state_;
        }

      private:
        friend class HistoryCursor;

        Entry(std::shared_ptr<const captured_reader_type> capture, source_change_type source,
              item_state_type state)
            : capture_(std::move(capture)), source_(std::move(source)), state_(std::move(state)) {}

        std::shared_ptr<const captured_reader_type> capture_;
        source_change_type source_;
        item_state_type state_;
    };

    HistoryCursor(Reader &reader, const selector_type &selector)
        : captured_(std::make_shared<const captured_reader_type>(reader.capture(selector))) {
        const auto captured_frontier = captured_->frontier();
        frontier_.assign(captured_frontier.begin(), captured_frontier.end());
        if (frontier_.empty()) {
            history_detail::inconsistent();
        }
        initial_.reserve(frontier_.size());
        for (std::size_t i = 0; i != frontier_.size(); ++i) {
            const auto initial = Traits::initial_for(frontier_[i]);
            if (!Traits::same_layer(initial, frontier_[i]) || !Traits::is_initial(initial) ||
                Traits::less(frontier_[i], initial)) {
                history_detail::inconsistent();
            }
            for (std::size_t j = 0; j != i; ++j) {
                if (Traits::same_layer(frontier_[i], frontier_[j])) {
                    history_detail::inconsistent();
                }
            }
            initial_.push_back(initial);
        }
    }

    // Copies only traversal metadata and shared capture ownership. Entries and
    // copied cursors remain usable after the originating facade is destroyed.
    const captured_reader_type &captured_reader() const noexcept {
        return *captured_;
    }

    // Move past a committed source checkpoint, even if it did not touch the
    // selected item or its effect was hidden. This uses ALL checkpoint bases.
    // Search begins at the current position; an initial/out-of-range/missing
    // anchor returns false and leaves that position unchanged. A Core-facing
    // adapter maps false to unknown_change rather than silently clamping it.
    bool seek_before(const coordinate_type &anchor) {
        if constexpr (requires { captured_->check(); }) {
            captured_->check();
        }
        if (Traits::is_initial(anchor)) {
            return false;
        }
        if constexpr (requires { captured_->receiver_steps(); }) {
            if (captured_->receiver_bound()) {
                const auto &steps = captured_->receiver_steps();
                const auto saved = receiver_position_.value_or(steps.size());
                for (auto position = saved; position != 0;) {
                    const auto &step = steps[--position];
                    if ((step.visible || step.first) && step.source == anchor) {
                        receiver_position_ = position;
                        return true;
                    }
                }
                return false;
            }
        }
        auto saved = frontier_;
        try {
            while (auto selected = select(0, initial_)) {
                frontier_[selected->index] = selected->checkpoint.previous;
                if (selected->checkpoint.at == anchor) {
                    return true;
                }
            }
        } catch (...) {
            frontier_.swap(saved);
            throw;
        }
        frontier_.swap(saved);
        return false;
    }

    std::optional<Entry> next() {
        if constexpr (requires { captured_->check(); }) {
            captured_->check();
        }
        if constexpr (requires { captured_->receiver_steps(); }) {
            if (captured_->receiver_bound()) {
                const auto &steps = captured_->receiver_steps();
                auto position = receiver_position_.value_or(steps.size());
                while (position != 0) {
                    const auto &step = steps[--position];
                    if (step.visible) {
                        Entry entry(captured_, step.source, step.state);
                        receiver_position_ = position;
                        return entry;
                    }
                }
                receiver_position_ = 0;
                return std::nullopt;
            }
        }
        for (;;) {
            auto selected = select(0, initial_);
            if (!selected) {
                return std::nullopt;
            }
            auto following = frontier_;
            following[selected->index] = selected->checkpoint.previous;
            if (!captured_->touches(selected->checkpoint)) {
                frontier_.swap(following);
                continue;
            }
            auto after = captured_->state(projection(frontier_));
            const auto before = captured_->state(projection(following));
            const bool visible = !captured_->equivalent(before, after);
            if (!visible) {
                frontier_.swap(following);
                continue;
            }
            // Reader failures above leave this selected event unconsumed.
            Entry entry(captured_, selected->checkpoint.source, std::move(after));
            frontier_.swap(following);
            return entry;
        }
    }

  private:
    using checkpoint_type = HistoryCheckpoint<Traits>;

    struct Selection {
        std::size_t index;
        checkpoint_type checkpoint;
    };

    std::span<const coordinate_type>
    projection(const std::vector<coordinate_type> &frontier) const {
        if constexpr (requires { captured_->receiver_bound(); }) {
            if (captured_->receiver_bound()) {
                return frontier;
            }
        }
        std::size_t first = 0;
        while (first != frontier.size() && Traits::is_initial(frontier[first])) {
            ++first;
        }
        return std::span<const coordinate_type>(frontier).subspan(first);
    }

    std::optional<Selection> select(std::size_t index,
                                    const std::vector<coordinate_type> &floor) const {
        if (index == frontier_.size()) {
            return std::nullopt;
        }
        const auto &current = frontier_[index];
        if (Traits::less(current, floor[index])) {
            history_detail::inconsistent();
        }
        if (current == floor[index]) {
            return select(index + 1, floor);
        }
        if (Traits::is_initial(current)) {
            history_detail::inconsistent();
        }
        auto checkpoint = history_detail::local_checkpoint<Traits>(*captured_, current);
        if (checkpoint.ancestors.size() != frontier_.size() - index - 1 ||
            Traits::less(checkpoint.previous, floor[index])) {
            history_detail::inconsistent();
        }
        auto ancestor_floor = floor;
        for (std::size_t j = index + 1; j != frontier_.size(); ++j) {
            const auto &base = checkpoint.ancestors[j - index - 1];
            if (!Traits::same_layer(base, frontier_[j]) || Traits::less(frontier_[j], base) ||
                Traits::less(base, initial_[j])) {
                history_detail::inconsistent();
            }
            if (Traits::less(ancestor_floor[j], base)) {
                ancestor_floor[j] = base;
            }
        }
        if (auto ancestor = select(index + 1, ancestor_floor)) {
            return ancestor;
        }
        return Selection{index, std::move(checkpoint)};
    }

    std::shared_ptr<const captured_reader_type> captured_;
    std::vector<coordinate_type> frontier_;
    std::vector<coordinate_type> initial_;
    std::optional<std::size_t> receiver_position_;
};

} // namespace gyldan::engine
