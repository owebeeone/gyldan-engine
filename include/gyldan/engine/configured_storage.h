#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <gyldan/base/tree_layout.h>
#include <gyldan/engine/storage.h>

namespace gyldan::engine {

// Select the native storage specialization once per handle. Unit views and
// writers retain that specialization when handles use different layouts.
template <class Base> class ConfiguredUnitStorage {
    template <std::uint64_t Size> struct Capacity {
        static constexpr auto leaf = bplus_tree::EntryCount::of(Size);
        static constexpr auto branch = bplus_tree::EntryCount::of(Size);
    };
    using SmallTreeWideRadix = UnitStorage<Base, Capacity<8>, radix_map::Width64>;
    using SmallTreeNarrowRadix = UnitStorage<Base, Capacity<8>, radix_map::Width8>;
    using WideTreeWideRadix = UnitStorage<Base, Capacity<64>, radix_map::Width64>;
    using WideTreeNarrowRadix = UnitStorage<Base, Capacity<64>, radix_map::Width8>;
    using Storage =
        std::variant<SmallTreeWideRadix, SmallTreeNarrowRadix, WideTreeWideRadix, WideTreeNarrowRadix>;
    Storage storage_;

    static Storage make(std::shared_ptr<Base> provider, base::TreeLayout layout) {
        if (!layout.valid()) {
            throw base::Damaged(base::Damage::invalid_value, "handle tree layout");
        }
        if (layout.bplus_node_size == 8) {
            return layout.radix_node_size == 64 ? Storage(SmallTreeWideRadix(std::move(provider)))
                                                : Storage(SmallTreeNarrowRadix(std::move(provider)));
        }
        return layout.radix_node_size == 64 ? Storage(WideTreeWideRadix(std::move(provider)))
                                            : Storage(WideTreeNarrowRadix(std::move(provider)));
    }

  public:
    using KeyView = typename SmallTreeWideRadix::KeyView;
    using Bytes = typename SmallTreeWideRadix::Bytes;
    using InternId = typename SmallTreeWideRadix::InternId;
    using Visit = std::function<void(KeyView, Bytes)>;
    struct Row {
        KeyView key;
        Bytes value;
    };
    struct Record {
        RecordNumber number;
        Bytes value;
    };

    class Writer;
    class View {
        friend class ConfiguredUnitStorage;
        friend class Writer;
        std::variant<typename SmallTreeWideRadix::View, typename SmallTreeNarrowRadix::View,
                     typename WideTreeWideRadix::View, typename WideTreeNarrowRadix::View>
            view_;

        template <class T> explicit View(T view) : view_(std::move(view)) {}

      public:
        bool empty() const noexcept {
            return std::visit([](const auto &view) { return view.empty(); }, view_);
        }
        base::ByteCount payload_limit() const noexcept {
            return std::visit([](const auto &view) { return view.payload_limit(); }, view_);
        }
        auto generation() const {
            return std::visit([](const auto &view) { return view.generation(); }, view_);
        }
        std::optional<View> previous() const {
            return std::visit([](const auto &view) -> std::optional<View> {
                auto previous = view.previous();
                return previous ? std::optional(View(std::move(*previous))) : std::nullopt;
            }, view_);
        }
        std::optional<InternId> find_intern(KeyView key) const {
            return std::visit([&](const auto &view) { return view.find_intern(key); }, view_);
        }
        KeyView interned(InternId id) const {
            return std::visit([&](const auto &view) { return view.interned(id); }, view_);
        }
        std::optional<Bytes> get(KeyView key) const {
            return std::visit([&](const auto &view) { return view.get(key); }, view_);
        }
        std::optional<Row> first_at_or_after(KeyView key) const {
            return std::visit([&](const auto &view) -> std::optional<Row> {
                const auto row = view.first_at_or_after(key);
                return row ? std::optional(Row{row->key, row->value}) : std::nullopt;
            }, view_);
        }
        void for_prefix(KeyView prefix, const Visit &visit) const {
            std::visit([&](const auto &view) { view.for_prefix(prefix, visit); }, view_);
        }
        std::optional<Record> history_at_or_before(RecordNumber cutoff) const {
            return std::visit([&](const auto &view) -> std::optional<Record> {
                const auto record = view.history_at_or_before(cutoff);
                return record ? std::optional(Record{record->number, record->value}) : std::nullopt;
            }, view_);
        }
    };

    class Writer {
        friend class ConfiguredUnitStorage;
        std::variant<std::unique_ptr<typename SmallTreeWideRadix::Writer>,
                     std::unique_ptr<typename SmallTreeNarrowRadix::Writer>,
                     std::unique_ptr<typename WideTreeWideRadix::Writer>,
                     std::unique_ptr<typename WideTreeNarrowRadix::Writer>>
            writer_;
        template <class T> explicit Writer(std::unique_ptr<T> writer)
            : writer_(std::move(writer)) {}

      public:
        std::optional<InternId> find_intern(KeyView key) {
            return std::visit([&](auto &writer) { return writer->find_intern(key); }, writer_);
        }
        KeyView interned(InternId id) {
            return std::visit([&](auto &writer) { return writer->interned(id); }, writer_);
        }
        InternId intern(KeyView key) {
            return std::visit([&](auto &writer) { return writer->intern(key); }, writer_);
        }
        std::optional<Bytes> get(KeyView key) {
            return std::visit([&](auto &writer) { return writer->get(key); }, writer_);
        }
        std::optional<Row> first_at_or_after(KeyView key) {
            return std::visit([&](auto &writer) -> std::optional<Row> {
                const auto row = writer->first_at_or_after(key);
                return row ? std::optional(Row{row->key, row->value}) : std::nullopt;
            }, writer_);
        }
        void for_prefix(KeyView prefix, const Visit &visit) {
            std::visit([&](auto &writer) { writer->for_prefix(prefix, visit); }, writer_);
        }
        void put(KeyView key, Bytes value) {
            std::visit([&](auto &writer) { writer->put(key, value); }, writer_);
        }
        bool erase(KeyView key) {
            return std::visit([&](auto &writer) { return writer->erase(key); }, writer_);
        }
        void record(RecordNumber number, Bytes value) {
            std::visit([&](auto &writer) { writer->record(number, value); }, writer_);
        }
        void abort() {
            std::visit([](auto &writer) { writer->abort(); }, writer_);
        }
        View commit(const std::function<void(const typename Base::published &)> &before_publication) {
            return std::visit([&](auto &writer) {
                return View(writer->commit(before_publication));
            }, writer_);
        }
    };

    ConfiguredUnitStorage(std::shared_ptr<Base> provider, base::TreeLayout layout)
        : storage_(make(std::move(provider), layout)) {}

    View latest() const {
        return std::visit([](const auto &storage) { return View(storage.latest()); }, storage_);
    }
    View latest_from_checkpoint(const generations::Checkpoint &checkpoint) const {
        return std::visit([&](const auto &storage) {
            return View(storage.latest_from_checkpoint(checkpoint));
        }, storage_);
    }
    std::unique_ptr<Writer> begin() {
        return std::visit([](auto &storage) {
            return std::unique_ptr<Writer>(new Writer(storage.begin()));
        }, storage_);
    }
    std::unique_ptr<Writer> begin_from_checkpoint(const generations::Checkpoint &checkpoint) {
        return std::visit([&](auto &storage) {
            return std::unique_ptr<Writer>(new Writer(storage.begin_from_checkpoint(checkpoint)));
        }, storage_);
    }
};
} // namespace gyldan::engine
