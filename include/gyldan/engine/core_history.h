// The sole Core facade binding for owned Engine item-history projections.
#pragma once
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/history.h>
#include <gyldan/engine/database_history.h>

namespace gyldan::engine {
namespace core_history_detail {
template <class Item> class Snapshot final : public core::HistorySnapshotProvider {
    Item item_;

  public:
    explicit Snapshot(Item item) : item_(std::move(item)) {}

    core::Uuid instance_uuid() const override {
        return item_.instance_uuid();
    }

    core::Uuid concept_uuid() const override {
        return item_.concept_uuid();
    }

    std::optional<core::Value> try_get(std::string_view property,
                                       const core::Key &key) const override {
        return item_.try_get(property, key);
    }

    std::vector<core::Key> keys(std::string_view property) const override {
        return item_.keys(property);
    }

    core::PropertyReading reading(std::string_view property) const override {
        return item_.reading(property);
    }
};

template <class Cursor> class Provider final : public core::HistoryCursorProvider {
    using RawEntry = typename decltype(std::declval<Cursor &>().next())::value_type;
    using Item = std::remove_cvref_t<decltype(std::declval<const RawEntry &>().state())>;
    Cursor source_;
    std::shared_ptr<const core::ViewGuard> guard_;
    std::vector<core::HistoryEntry> visited_;
    std::optional<RawEntry> prepared_;
    std::size_t position_ = 0;

    bool load_older() {
        // Reserve before consuming an Engine entry. If allocating the Core
        // snapshot then fails, retain the raw entry so retry loses no event.
        if (visited_.size() == visited_.capacity()) {
            const auto available = visited_.max_size() - visited_.size();
            if (available == 0) {
                throw std::bad_alloc();
            }
            const auto growth = std::min(available, std::max(visited_.size(), std::size_t{1}));
            visited_.reserve(visited_.size() + growth);
        }
        if (!prepared_) {
            prepared_ = source_.next();
        }
        if (!prepared_) {
            return false;
        }
        auto state = std::make_shared<const Snapshot<Item>>(prepared_->state());
        core::HistoryEntry entry{prepared_->source_change(),
                                 core::HistorySnapshot(std::move(state), guard_)};
        visited_.push_back(std::move(entry));
        prepared_.reset();
        return true;
    }

  public:
    Provider(Cursor source, std::shared_ptr<const core::ViewGuard> guard)
        : source_(std::move(source)), guard_(std::move(guard)) {
        static_cast<void>(load_older());
    }

    std::optional<core::HistoryEntry> current() const override {
        if (visited_.empty()) {
            return std::nullopt;
        }
        return visited_[position_];
    }

    bool previous() override {
        if (visited_.empty()) {
            return false;
        }
        if (position_ + 1 < visited_.size()) {
            ++position_;
            return true;
        }
        if (!load_older()) {
            return false;
        }
        ++position_;
        return true;
    }

    bool next() override {
        if (visited_.empty() || position_ == 0) {
            return false;
        }
        --position_;
        return true;
    }
};
} // namespace core_history_detail

template <class Cursor>
core::HistoryCursor make_core_history_cursor(Cursor cursor,
                                             std::shared_ptr<const core::ViewGuard> guard) {
    if (!guard) {
        throw core::StateError(core::StateFault::no_provider);
    }
    guard->check();
    auto provider =
        std::make_unique<core_history_detail::Provider<Cursor>>(std::move(cursor), guard);
    return core::HistoryCursor(std::move(provider), std::move(guard));
}
} // namespace gyldan::engine
