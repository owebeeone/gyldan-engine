// The engine's process-private read index (ENG-48, READ_INDEX_DESIGN.md).
//
// One LayerIndex per handle holds what reads of that handle's published
// storage found. It is filled on demand, never stored, and never invalidated
// by a commit: a new change appends touch marks to the entries it rewrote.
//
// A layer of a view may use its handle's index only through a Stamp, which a
// database owner issues where a change and its storage are taken together from
// one publication of the unit it has hydrated. A layer without a stamp, or with
// a stamp that no longer matches its handle and change, reads storage directly.
#pragma once
#include <gyldan/core/map_order.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <gyldan/base/bytes.h>
#include <gyldan/base/byte_quantity.h>
#include <gyldan/base/number.h>
#include <gyldan/core/identities.h>
#include <gyldan/core/key.h>
#include <gyldan/core/numbers.h>
#include <gyldan/core/definition.h>
#include <gyldan/core/value.h>
#include <gyldan/engine/read_index_default.h>
#include <gyldan/engine/read_index_derived.h>
#include <gyldan/engine/read_index_entry.h>

namespace gyldan::engine::read_index {
// Which history of a handle a layer was captured from. A non-incremental
// re-hydration of the unit starts a new lineage.
class Lineage : public base::TypedNumber<Lineage, std::uint64_t> {
  public:
    static constexpr Lineage first() noexcept {
        return Lineage(1);
    }

  private:
    friend struct base::NumberAccess;
    friend class LineageCounter;

    explicit constexpr Lineage(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr Lineage from_representation(std::uint64_t value) noexcept {
        return Lineage(value);
    }
};

// Atomic because the catch-up replay receiver advances it without the
// database's metadata mutex. It only increases for the life of the open
// database.
class LineageCounter {
  public:
    Lineage current() const noexcept {
        return Lineage(value_.load(std::memory_order_acquire));
    }

    Lineage advance() noexcept {
        return Lineage(value_.fetch_add(1, std::memory_order_acq_rel) + 1);
    }

  private:
    std::atomic<std::uint64_t> value_{1};
};

// Changes each time a layer index drops its entries. It only increases for the
// life of the open database, including across switching the index off and on.
class RestartGeneration : public base::TypedNumber<RestartGeneration, std::uint64_t> {
  public:
    static constexpr RestartGeneration first() noexcept {
        return RestartGeneration(1);
    }

    constexpr RestartGeneration next() const noexcept {
        return RestartGeneration(raw() + 1);
    }

  private:
    friend struct base::NumberAccess;

    explicit constexpr RestartGeneration(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr RestartGeneration from_representation(std::uint64_t value) noexcept {
        return RestartGeneration(value);
    }
};

class EventCount : public base::TypedNumber<EventCount, std::uint64_t> {
  public:
    static constexpr EventCount none() noexcept {
        return EventCount(0);
    }

    constexpr bool is_none() const noexcept {
        return raw() == 0;
    }

  private:
    friend struct base::NumberAccess;
    friend class Tally;

    explicit constexpr EventCount(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr EventCount from_representation(std::uint64_t value) noexcept {
        return EventCount(value);
    }
};

class Tally {
  public:
    void add() noexcept {
        value_.fetch_add(1, std::memory_order_relaxed);
    }

    EventCount count() const noexcept {
        return EventCount(value_.load(std::memory_order_relaxed));
    }

  private:
    std::atomic<std::uint64_t> value_{0};
};

// How far a layer index catches up before it restarts instead (ENG-70).
class ChangeGap : public base::TypedNumber<ChangeGap, std::uint64_t> {
  public:
    static constexpr ChangeGap standard() noexcept {
        return ChangeGap(4096);
    }

    static constexpr ChangeGap between(core::ChangeNumber low, core::ChangeNumber high) noexcept {
        return ChangeGap(core::ChangeNumberCodec::to_external(high) -
                         core::ChangeNumberCodec::to_external(low));
    }

  private:
    friend struct base::NumberAccess;

    explicit constexpr ChangeGap(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr ChangeGap from_representation(std::uint64_t value) noexcept {
        return ChangeGap(value);
    }
};

struct Limits {
    EntryLimit values = EntryLimit::standard_values();
    EntryLimit marks = EntryLimit::standard_marks();
    EntryLimit derived_sets = EntryLimit::standard_derived_sets();
    base::ByteCount history_bytes = base::ByteCount::mebibytes(64);
};

// Conservative layer allowance for selectors, temporary histories, touch
// marks and unclassified instances. This is an admission estimate, not an
// allocator measurement. Charge even empty changes, and never count on two
// selectors sharing the same listing or instance mark.
class HistoryBudget {
    std::uint64_t marks_;
    std::uint64_t bytes_;

    void reserve(std::uint64_t marks, std::uint64_t bytes) {
        if (marks > marks_ || bytes > bytes_) {
            throw Exceeded{};
        }
        marks_ -= marks;
        bytes_ -= bytes;
    }

    // Cover copies for history, validation, lookup and retained key storage.
    void payload(std::size_t length) {
        constexpr auto copies = 4U;
        if (length > bytes_ / copies) {
            throw Exceeded{};
        }
        bytes_ -= length * copies;
    }

  public:
    struct Exceeded {};

    explicit HistoryBudget(const Limits &limits)
        : marks_(base::NumberAccess::raw(limits.marks)),
          bytes_(base::NumberAccess::raw(limits.history_bytes)) {}

    void change() {
        reserve(0, 512);
    }

    void creation() {
        reserve(2, 1024);
    }

    void touch(const core::PropertyRef &slot) {
        reserve(3, 2048);
        payload(slot.property.size());
        if (slot.key.kind() == core::KeyKind::text) {
            payload(slot.key.as_text().size());
        } else if (slot.key.is_large_integer()) {
            // The bigint API exports magnitude by allocating a copy.
            throw Exceeded{};
        }
    }
};

struct OrderedMapLayer {
    core::Uuid handle;
    Lineage lineage;
    core::ChangeNumber change;

    friend auto operator<=>(const OrderedMapLayer &, const OrderedMapLayer &) = default;
};

struct OrderedMapAddress {
    std::vector<OrderedMapLayer> layers;
    core::Uuid instance;
    std::string property;

    std::string capture{};

    friend auto operator<=>(const OrderedMapAddress &, const OrderedMapAddress &) = default;
};

// One result accounts for its keys and an entry even when the map is empty.
// An exact capture never changes, so eviction is only a space policy.
class OrderedMapCache {
  public:
    using Keys = std::vector<core::Key>;

    std::shared_ptr<const Keys> find(const OrderedMapAddress &address) {
        const std::lock_guard guard(mutex_);
        const auto found = entries_.find(address);
        return found == entries_.end() ? nullptr : found->second;
    }

    void keep(OrderedMapAddress address, const Keys &keys, const Limits &limits,
              const std::atomic<bool> &enabled) {
        const auto weight = keys.size() + 1;
        if (limits.values.below(weight) || limits.derived_sets.below(1)) {
            return;
        }
        try {
            auto result = std::make_shared<const Keys>(keys);
            const std::lock_guard guard(mutex_);
            if (!enabled.load(std::memory_order_acquire) || entries_.contains(address)) {
                return;
            }
            if (limits.values.below(kept_ + weight) ||
                limits.derived_sets.below(entries_.size() + 1)) {
                entries_.clear();
                kept_ = 0;
            }
            entries_.emplace(std::move(address), std::move(result));
            kept_ += weight;
        } catch (const std::bad_alloc &) {
            // The caller already has the complete result.
        }
    }

    void clear() {
        const std::lock_guard guard(mutex_);
        entries_.clear();
        kept_ = 0;
    }

  private:
    std::mutex mutex_;
    std::map<OrderedMapAddress, std::shared_ptr<const Keys>> entries_;
    std::size_t kept_ = 0;
};

// Why a layer read its storage directly.
enum class Bypass {
    switched_off,
    no_stamp,
    older_stamp,
    below_range,
    catching_up,
};

struct Statistics {
    EventCount hits = EventCount::none();
    EventCount fetches = EventCount::none();
    EventCount absorbed_changes = EventCount::none();
    EventCount restarts = EventCount::none();
    EventCount value_drops = EventCount::none(); // Individual versions evicted at capacity.
    EventCount history_fetches = EventCount::none();
    EventCount derived_hits = EventCount::none();
    EventCount derived_computed = EventCount::none();
    EventCount ordered_map_hits = EventCount::none();
    EventCount bypass_switched_off = EventCount::none();
    EventCount bypass_no_stamp = EventCount::none();
    EventCount bypass_older_stamp = EventCount::none();
    EventCount bypass_below_range = EventCount::none();
    EventCount bypass_catching_up = EventCount::none();
};

struct LayerStatistics {
    EventCount hits = EventCount::none();
    EventCount fetches = EventCount::none();
    EventCount restarts = EventCount::none();
    std::optional<core::ChangeNumber> range_low;
    std::optional<core::ChangeNumber> range_high;
};

// What one layer's storage holds for one slot.
struct SlotState {
    bool found = false;
    bool tombstone = false;
    std::optional<core::Value> value;
    std::optional<core::KeyedPlacement> placement = std::nullopt;
    std::optional<core::ChangeNumber> run_start = std::nullopt;
    std::optional<core::LayerChange> continued_binding = std::nullopt;
    std::optional<core::ChangeNumber> last_write = std::nullopt;
};

// The concept of an instance whose row is in the layer, if it has one there.
struct InstanceState {
    std::optional<core::Uuid> concept_id;
};

struct KeyRow {
    core::PropertyRef slot;
    bool tombstone = false;
};

using KeyListing = std::vector<KeyRow>;
using MemberListing = std::vector<core::Uuid>;

struct CreatedInstance {
    core::Uuid instance;
    core::Uuid concept_id;
};

enum class ChangeLists { complete, incomplete };

// What one publication of a handle changed, as the layer index absorbs it.
struct AbsorbedChange {
    core::ChangeNumber change;
    std::vector<core::PropertyRef> touched;
    std::vector<CreatedInstance> created;
    ChangeLists lists = ChangeLists::complete;
};

enum class HistoryOutcome { fetched, unavailable, rebuilding };

// History, the lineage it belongs to and the rebuilding state, all read in one
// metadata critical section of the database owner.
struct HistoryFetch {
    HistoryOutcome outcome = HistoryOutcome::unavailable;
    Lineage lineage = Lineage::first();
    std::vector<AbsorbedChange> changes;
};

// The changes of `handle` after `after` up to and including `through`.
using HistorySource = std::function<HistoryFetch(const core::Uuid &handle, core::ChangeNumber after,
                                                 core::ChangeNumber through, HistoryBudget budget)>;

namespace detail {
struct Counters {
    Tally hits, fetches, absorbed_changes, restarts, value_drops, history_fetches, derived_hits,
        derived_computed, ordered_map_hits, bypass_switched_off, bypass_no_stamp, bypass_older_stamp,
        bypass_below_range, bypass_catching_up;

    void bypass(Bypass reason) noexcept {
        switch (reason) {
        case Bypass::switched_off:
            bypass_switched_off.add();
            break;
        case Bypass::no_stamp:
            bypass_no_stamp.add();
            break;
        case Bypass::older_stamp:
            bypass_older_stamp.add();
            break;
        case Bypass::below_range:
            bypass_below_range.add();
            break;
        case Bypass::catching_up:
            bypass_catching_up.add();
            break;
        }
    }
};

// What every layer index of one database owner shares. It holds no layer, so
// a layer index may keep it alive.
struct Shared {
    HistorySource history;
    Counters counters;
    std::atomic<bool> on{read_index_default == Switch::on};
    ChangeGap gap_limit = ChangeGap::standard();
    Limits limits;
    DerivedStore<RestartGeneration> derived;
    OrderedMapCache ordered_maps;

    bool is_on() const noexcept {
        return on.load(std::memory_order_acquire);
    }
};
} // namespace detail

// Whether the lists of a handle's first change say everything that change
// did. Root bootstrap publishes change 1 with empty lists by requirement
// (ENG-122), so a root layer must not hold the state before it. A child's
// first change is an ordinary commit.
enum class FirstChange { complete, omitted };

// What a stamp entitles its layer to.
struct Claim {
    Lineage lineage;
    FirstChange first_change;
};

enum class CachedValueKind { slot, listing, instance, members };

// The property and key, if used, borrow the table's own keys. Those nodes
// stay alive while any cached version or touch mark refers to them.
struct CachedValueAddress {
    CachedValueKind kind;
    core::Uuid instance;
    std::string_view property{};
    const core::Key *key = nullptr;
};

struct ValueRecency {
    CachedValueAddress address;
    Segment segment;
    ValueRecency *newer = nullptr;
    ValueRecency *older = nullptr;
    bool protected_value = false;
};

// Intrusive links live in the segment's value node. All queue operations
// require the layer mutex, which already guards access to that node.
class ValueQueue {
  public:
    ValueQueue() = default;
    ValueQueue(const ValueQueue &) = delete;
    ValueQueue &operator=(const ValueQueue &) = delete;

    ~ValueQueue() {
        clear();
    }

    void push_front(ValueRecency &value) noexcept {
        value.older = first_;
        if (first_) {
            first_->newer = &value;
        } else {
            last_ = &value;
        }
        first_ = &value;
        ++size_;
    }

    void unlink(ValueRecency &value) noexcept {
        if (value.newer) {
            value.newer->older = value.older;
        } else {
            first_ = value.older;
        }
        if (value.older) {
            value.older->newer = value.newer;
        } else {
            last_ = value.newer;
        }
        value.newer = nullptr;
        value.older = nullptr;
        --size_;
    }

    ValueRecency &back() const noexcept {
        return *last_;
    }

    std::uint64_t size() const noexcept {
        return size_;
    }

    void clear() noexcept {
        while (first_) {
            unlink(*first_);
        }
    }

  private:
    ValueRecency *first_ = nullptr;
    ValueRecency *last_ = nullptr;
    std::uint64_t size_ = 0;
};

template <class Value> using CachedEntry = VersionedEntry<Value, ValueRecency>;

template <class Value> struct CacheLocation {
    CachedEntry<Value> &entry;
    CachedValueAddress address;
};

// A layer's entries, by the identities the model already uses. No lookup
// builds a key or allocates.
struct PropertyEntries {
    CachedEntry<KeyListing> listing;
    std::map<core::Key, CachedEntry<SlotState>> slots;
};

struct InstanceEntries {
    CachedEntry<InstanceState> row;
    std::map<std::string, PropertyEntries, std::less<>> properties;
};

struct Tables {
    std::unordered_map<core::Uuid, InstanceEntries> instances;
    std::unordered_map<core::Uuid, CachedEntry<MemberListing>> members;

    void clear() noexcept {
        instances.clear();
        members.clear();
    }

    // Lose only this payload. Prune entries created by reads when they no
    // longer hold data, while preserving the marks that select each segment.
    void forget(CachedValueAddress address, Segment segment) {
        if (address.kind == CachedValueKind::members) {
            const auto found = members.find(address.instance);
            found->second.forget(segment);
            if (found->second.empty()) {
                members.erase(found);
            }
            return;
        }
        const auto instance = instances.find(address.instance);
        auto &record = instance->second;
        if (address.kind == CachedValueKind::instance) {
            record.row.forget(segment);
        } else {
            const auto property = record.properties.find(address.property);
            auto &entries = property->second;
            if (address.kind == CachedValueKind::listing) {
                entries.listing.forget(segment);
            } else {
                const auto slot = entries.slots.find(*address.key);
                slot->second.forget(segment);
                if (slot->second.empty()) {
                    entries.slots.erase(slot);
                }
            }
            if (entries.listing.empty() && entries.slots.empty()) {
                record.properties.erase(property);
            }
        }
        if (record.row.empty() && record.properties.empty()) {
            instances.erase(instance);
        }
    }
};

// Which entry a lookup wants: `find` without allocating, `make` on the first
// miss or when a change marks it.
struct SlotAt {
    using Value = SlotState;
    const core::PropertyRef &slot;

    CachedEntry<Value> *find(Tables &tables) const {
        const auto instance = tables.instances.find(slot.instance);
        if (instance == tables.instances.end()) {
            return nullptr;
        }
        const auto property = instance->second.properties.find(slot.property);
        if (property == instance->second.properties.end()) {
            return nullptr;
        }
        const auto found = property->second.slots.find(slot.key);
        return found == property->second.slots.end() ? nullptr : &found->second;
    }

    CacheLocation<Value> make(Tables &tables) const {
        const auto property =
            tables.instances[slot.instance].properties.try_emplace(slot.property).first;
        const auto entry = property->second.slots.try_emplace(slot.key).first;
        return {entry->second,
                {CachedValueKind::slot, slot.instance, property->first, &entry->first}};
    }
};

struct ListingAt {
    using Value = KeyListing;
    core::Uuid instance;
    std::string_view property;

    CachedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.instances.find(instance);
        if (found == tables.instances.end()) {
            return nullptr;
        }
        const auto entries = found->second.properties.find(property);
        return entries == found->second.properties.end() ? nullptr : &entries->second.listing;
    }

    CacheLocation<Value> make(Tables &tables) const {
        const auto entry =
            tables.instances[instance].properties.try_emplace(std::string(property)).first;
        return {entry->second.listing, {CachedValueKind::listing, instance, entry->first}};
    }
};

struct InstanceAt {
    using Value = InstanceState;
    core::Uuid instance;

    CachedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.instances.find(instance);
        return found == tables.instances.end() ? nullptr : &found->second.row;
    }

    CacheLocation<Value> make(Tables &tables) const {
        return {tables.instances[instance].row, {CachedValueKind::instance, instance}};
    }
};

struct MembersAt {
    using Value = MemberListing;
    core::Uuid concept_id;

    CachedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.members.find(concept_id);
        return found == tables.members.end() ? nullptr : &found->second;
    }

    CacheLocation<Value> make(Tables &tables) const {
        return {tables.members[concept_id], {CachedValueKind::members, concept_id}};
    }
};

class LayerIndex {
  public:
    LayerIndex(core::Uuid handle, std::shared_ptr<detail::Shared> shared)
        : handle_(handle), shared_(std::move(shared)) {}

    // What this index shares with the others of its database owner. It lives
    // as long as this index does.
    detail::Shared &shared() const noexcept {
        return *shared_;
    }

    // The entry `at` selects, as the layer's storage holds it at `change`,
    // read through `fetch` on first use. Empty when this layer must read its
    // storage directly for this call.
    template <class At, class Fetch>
    std::optional<typename At::Value> read(const At &at, Claim stamp, core::ChangeNumber change,
                                           Fetch &&fetch) {
        std::unique_lock lock(mutex_);
        if (const auto refused = admit(lock, stamp, change)) {
            shared_->counters.bypass(*refused);
            return std::nullopt;
        }
        if (auto *entry = at.find(tables_)) {
            if (auto *kept = entry->find_kept(entry->segment(change))) {
                refresh_value(kept->ticket);
                hits_.add();
                shared_->counters.hits.add();
                return kept->value;
            }
        }
        const auto started = generation_;
        lock.unlock();
        typename At::Value value = fetch();
        lock.lock();
        fetches_.add();
        shared_->counters.fetches.add();
        // A value fetched outside the lock is kept only if the layer did not
        // restart meanwhile and the reader's change is still inside the range.
        const auto capacity = base::NumberAccess::raw(shared_->limits.values);
        if (generation_ == started && covers(change) && capacity != 0) {
            // Another reader can fill the same segment while fetch is unlocked.
            if (const auto *entry = at.find(tables_)) {
                if (const auto *kept = entry->find(entry->segment(change))) {
                    return *kept;
                }
            }
            return keep_value(at, change, std::move(value), capacity);
        }
        return value;
    }

    // Where a layer stamped `stamp` at `change` stands in this index's schema
    // history, catching up as a lookup would. Empty when the layer is not
    // served, or when a change at or below `change` is still unclassified. A
    // view may select a derived set only if every one of its layers has one.
    struct SchemaPosition {
        RestartGeneration generation;
        core::ChangeNumber epoch;
    };

    std::optional<SchemaPosition> schema_position(Claim stamp, core::ChangeNumber change) {
        std::unique_lock lock(mutex_);
        if (admit(lock, stamp, change)) {
            return std::nullopt;
        }
        if (!unclassified_.empty() && unclassified_.front().change <= change) {
            return std::nullopt;
        }
        const auto after = std::ranges::upper_bound(schema_changes_, change);
        return SchemaPosition{generation_,
                              after == schema_changes_.begin() ? range_->low : *(after - 1)};
    }

    // Whether the layer is served, without regard to classification.
    bool serves(Claim stamp, core::ChangeNumber change) {
        std::unique_lock lock(mutex_);
        return !admit(lock, stamp, change).has_value();
    }

    RestartGeneration generation() const {
        const std::lock_guard lock(mutex_);
        return generation_;
    }

    // Changes absorbed but not yet classified as schema or data, oldest first,
    // with the instances each one touched or created.
    struct Unclassified {
        core::ChangeNumber change;
        std::vector<core::Uuid> instances;
    };

    std::vector<Unclassified> unclassified_through(core::ChangeNumber change) const {
        const std::lock_guard lock(mutex_);
        std::vector<Unclassified> result;
        for (const auto &item : unclassified_) {
            if (item.change <= change) {
                result.push_back(item);
            }
        }
        return result;
    }

    enum class Classified { schema, data };

    // Records the classification of the oldest unclassified change. Changes
    // are classified in order, so the schema epoch of a change is settled once
    // every change at or below it has been classified.
    void classify(RestartGeneration expected, core::ChangeNumber change, Classified kind) {
        const std::lock_guard lock(mutex_);
        if (generation_ != expected || unclassified_.empty() ||
            unclassified_.front().change != change) {
            return;
        }
        unclassified_.erase(unclassified_.begin());
        if (kind == Classified::schema) {
            schema_changes_.push_back(change);
        }
    }

    void drop() {
        const std::lock_guard lock(mutex_);
        restart(std::nullopt);
        lineage_.reset();
    }

    LayerStatistics statistics() const {
        const std::lock_guard lock(mutex_);
        LayerStatistics result;
        result.hits = hits_.count();
        result.fetches = fetches_.count();
        result.restarts = restarts_.count();
        if (range_) {
            result.range_low = range_->low;
            result.range_high = range_->high;
        }
        return result;
    }

  private:
    void refresh_value(ValueRecency &value) {
        if (value.protected_value) {
            protected_.unlink(value);
            protected_.push_front(value);
            return;
        }
        // Reserve a fifth for probation, rounding up so there is always
        // somewhere to admit a cold value. Probation may borrow unused space.
        const auto capacity = base::NumberAccess::raw(shared_->limits.values);
        const auto protected_limit = capacity - capacity / 5 - (capacity % 5 != 0 ? 1U : 0U);
        probation_.unlink(value);
        if (protected_limit == 0) {
            probation_.push_front(value);
            return;
        }
        value.protected_value = true;
        protected_.push_front(value);
        if (protected_.size() > protected_limit) {
            auto &oldest = protected_.back();
            protected_.unlink(oldest);
            oldest.protected_value = false;
            probation_.push_front(oldest);
        }
    }

    template <class At>
    const typename At::Value &keep_value(const At &at, core::ChangeNumber change,
                                         typename At::Value value, std::uint64_t capacity) {
        auto [entry, address] = at.make(tables_);
        const auto segment = entry.segment(change);
        typename CachedEntry<typename At::Value>::Kept *kept = nullptr;
        try {
            kept = &entry.keep_entry(segment, std::move(value), {address, segment});
        } catch (...) {
            tables_.forget(address, segment);
            throw;
        }
        probation_.push_front(kept->ticket);
        if (probation_.size() + protected_.size() > capacity) {
            // A cache at capacity has at least one probationary value, so
            // this never evicts the value just inserted at the front.
            auto &victim = probation_.back();
            probation_.unlink(victim);
            tables_.forget(victim.address, victim.segment);
            shared_->counters.value_drops.add();
        }
        return kept->value;
    }

    struct Range {
        core::ChangeNumber low;
        core::ChangeNumber high;
    };

    bool covers(core::ChangeNumber change) const noexcept {
        return range_ && range_->low <= change && change <= range_->high;
    }

    // Empty when the layer is served. Catches the range up to `change`, which
    // releases and retakes `lock` around the history fetch.
    std::optional<Bypass> admit(std::unique_lock<std::mutex> &lock, Claim claim,
                                core::ChangeNumber change) {
        const auto stamp = claim.lineage;
        if (!shared_->is_on()) {
            return Bypass::switched_off;
        }
        if (!lineage_) {
            lineage_ = stamp;
        } else if (stamp > *lineage_) {
            // The unit's history was replaced since this index was filled.
            restart(std::nullopt);
            lineage_ = stamp;
        } else if (stamp < *lineage_) {
            return Bypass::older_stamp;
        }
        // A root's first change carries no lists (ENG-122), so a root's
        // range never includes the state before it.
        if (claim.first_change == FirstChange::omitted &&
            change == core::ChangeNumber::before_first()) {
            return Bypass::below_range;
        }
        if (!range_) {
            range_ = Range{change, change};
            return std::nullopt;
        }
        if (change < range_->low) {
            return Bypass::below_range;
        }
        if (change <= range_->high) {
            return std::nullopt;
        }
        if (ChangeGap::between(range_->high, change) > shared_->gap_limit) {
            restart(change);
            return std::nullopt;
        }
        return catch_up(lock, stamp, change);
    }

    std::optional<Bypass> catch_up(std::unique_lock<std::mutex> &lock, Lineage stamp,
                                   core::ChangeNumber change) {
        const auto started = generation_;
        const auto after = range_->high;
        const auto allowance = history_budget_.value_or(HistoryBudget(shared_->limits));
        // No index lock is held while the database's metadata mutex is taken.
        lock.unlock();
        HistoryFetch fetched;
        bool failed = false;
        try {
            if (shared_->history) {
                fetched = shared_->history(handle_, after, change, allowance);
            }
        } catch (...) {
            failed = true;
        }
        lock.lock();
        shared_->counters.history_fetches.add();
        if (fetched.outcome == HistoryOutcome::rebuilding) {
            return Bypass::catching_up;
        }
        if (!failed && shared_->history && fetched.lineage > stamp) {
            // The history was replaced after this layer was captured. The
            // layer is now of an older lineage and must not seed the range.
            if (!lineage_ || fetched.lineage > *lineage_) {
                restart(std::nullopt);
                lineage_ = fetched.lineage;
            }
            return Bypass::older_stamp;
        }
        if (generation_ != started || !lineage_ || *lineage_ != stamp) {
            return Bypass::catching_up;
        }
        if (failed || fetched.outcome != HistoryOutcome::fetched || fetched.lineage != stamp) {
            restart(change);
            return std::nullopt;
        }
        // A concurrent catch-up may have advanced the range while unlocked.
        // Validate the remaining suffix against the current allowance before
        // recording its first mark. Never install a partial suffix.
        auto budget = history_budget_.value_or(HistoryBudget(shared_->limits));
        auto high = range_->high;
        try {
            for (const auto &item : fetched.changes) {
                if (item.change <= range_->high) {
                    continue;
                }
                if (item.change > change || item.change != high.next() ||
                    item.lists == ChangeLists::incomplete) {
                    throw HistoryBudget::Exceeded{};
                }
                budget.change();
                for (const auto &slot : item.touched) {
                    budget.touch(slot);
                }
                for (std::size_t i = 0; i < item.created.size(); ++i) {
                    budget.creation();
                }
                high = item.change;
            }
            if (high < change) {
                throw HistoryBudget::Exceeded{};
            }
            for (const auto &item : fetched.changes) {
                if (item.change > range_->high) {
                    absorb(item);
                }
            }
            history_budget_ = budget;
        } catch (const HistoryBudget::Exceeded &) {
            restart(change);
        } catch (...) {
            restart(change);
            throw;
        }
        return std::nullopt;
    }

    void absorb(const AbsorbedChange &item) {
        Unclassified pending{item.change, {}};
        // A mark is recorded for every entry a change rewrote, read or not: an
        // entry first read later must still select the right segment.
        for (const auto &slot : item.touched) {
            mark(SlotAt{slot}, item.change);
            mark(ListingAt{slot.instance, slot.property}, item.change);
            mark(InstanceAt{slot.instance}, item.change);
            pending.instances.push_back(slot.instance);
        }
        for (const auto &created : item.created) {
            mark(InstanceAt{created.instance}, item.change);
            mark(MembersAt{created.concept_id}, item.change);
            pending.instances.push_back(created.instance);
        }
        unclassified_.push_back(std::move(pending));
        range_->high = item.change;
        shared_->counters.absorbed_changes.add();
    }

    template <class At> void mark(const At &at, core::ChangeNumber change) {
        static_cast<void>(at.make(tables_).entry.touch(change));
    }

    // Drops the entries and marks. With a change, the range restarts there;
    // without one it is left empty for the next eligible layer to seed.
    void restart(std::optional<core::ChangeNumber> change) {
        probation_.clear();
        protected_.clear();
        tables_.clear();
        history_budget_.reset();
        unclassified_.clear();
        schema_changes_.clear();
        generation_ = generation_.next();
        range_ = change ? std::optional(Range{*change, *change}) : std::nullopt;
        restarts_.add();
        shared_->counters.restarts.add();
    }

    core::Uuid handle_;
    std::shared_ptr<detail::Shared> shared_;
    mutable std::mutex mutex_;
    std::optional<Lineage> lineage_;
    std::optional<Range> range_;
    RestartGeneration generation_ = RestartGeneration::first();
    // The queues unlink their hooks before the tables destroy them.
    Tables tables_;
    ValueQueue probation_;
    ValueQueue protected_;
    std::optional<HistoryBudget> history_budget_;
    std::vector<Unclassified> unclassified_;
    std::vector<core::ChangeNumber> schema_changes_;
    Tally hits_, fetches_, restarts_;
};

class ReadIndex;

// A database owner's attestation that a layer's change and storage were taken
// together from one publication of the unit it has hydrated, under the lineage
// the stamp names. It attests one handle and change: a layer that is altered
// afterwards no longer matches its stamp and reads directly.
class Stamp {
  public:
    Stamp() = default;

    // The index and lineage this layer may use, if the stamp attests it.
    LayerIndex *index_for(const core::Uuid &handle, core::ChangeNumber change) const noexcept {
        return index_ && handle_ == handle && change_ == change ? index_.get() : nullptr;
    }

    Lineage lineage() const noexcept {
        return claim_.lineage;
    }

    Claim claim() const noexcept {
        return claim_;
    }

    // Null without a stamp. Valid for as long as the stamp is held.
    detail::Shared *shared() const noexcept {
        return index_ ? &index_->shared() : nullptr;
    }

    bool present() const noexcept {
        return static_cast<bool>(index_);
    }

  private:
    friend class ReadIndex;

    Stamp(std::shared_ptr<LayerIndex> index, Claim claim, core::Uuid handle,
          core::ChangeNumber change)
        : index_(std::move(index)), claim_(claim), handle_(handle), change_(change) {}

    std::shared_ptr<LayerIndex> index_;
    Claim claim_{Lineage::first(), FirstChange::omitted};
    core::Uuid handle_{};
    core::ChangeNumber change_ = core::ChangeNumber::before_first();
};

// The read index of one open database. The database owner holds it for as
// long as it is open.
class ReadIndex {
  public:
    ReadIndex() : shared_(std::make_shared<detail::Shared>()) {}

    // Set once, before the first view is captured.
    void history_source(HistorySource source) {
        shared_->history = std::move(source);
    }

    // The stamp for a layer of `handle` at `change`. The caller holds the
    // critical section in which it looked that publication up, so that the
    // lineage read here is the publication's.
    Stamp attest(const core::Uuid &handle, core::ChangeNumber change,
                 FirstChange first_change = FirstChange::omitted) {
        // The build's own header decides whether a stamp is issued at all.
        return StampIssue::stamp([&] {
            const std::lock_guard lock(registry_);
            auto &record = records_[handle];
            if (!record.index) {
                record.index = std::make_shared<LayerIndex>(handle, shared_);
            }
            return Stamp(record.index, {record.lineage.current(), first_change}, handle, change);
        });
    }

    Lineage lineage(const core::Uuid &handle) {
        const std::lock_guard lock(registry_);
        return records_[handle].lineage.current();
    }

    // Called where a unit's history is replaced, before the replacement.
    void history_replaced(const core::Uuid &handle) {
        const std::lock_guard lock(registry_);
        records_[handle].lineage.advance();
    }

    // For tests and benchmarks. Switching off drops every layer's entries.
    void set(Switch chosen) {
        shared_->on.store(chosen == Switch::on, std::memory_order_release);
        if (chosen == Switch::off) {
            shared_->derived.clear();
            shared_->ordered_maps.clear();
            const std::lock_guard lock(registry_);
            for (auto &record : records_) {
                if (record.second.index) {
                    record.second.index->drop();
                }
            }
        }
    }

    Switch state() const noexcept {
        return shared_->is_on() ? Switch::on : Switch::off;
    }

    void gap_limit(ChangeGap limit) {
        shared_->gap_limit = limit;
    }

    // Set before the first view is captured.
    void limits(Limits bounds) {
        shared_->limits = bounds;
        shared_->derived.limit(bounds.derived_sets);
    }

    Statistics statistics() const {
        const auto &counters = shared_->counters;
        Statistics result;
        result.hits = counters.hits.count();
        result.fetches = counters.fetches.count();
        result.absorbed_changes = counters.absorbed_changes.count();
        result.restarts = counters.restarts.count();
        result.value_drops = counters.value_drops.count();
        result.history_fetches = counters.history_fetches.count();
        result.derived_hits = counters.derived_hits.count();
        result.derived_computed = counters.derived_computed.count();
        result.ordered_map_hits = counters.ordered_map_hits.count();
        result.bypass_switched_off = counters.bypass_switched_off.count();
        result.bypass_no_stamp = counters.bypass_no_stamp.count();
        result.bypass_older_stamp = counters.bypass_older_stamp.count();
        result.bypass_below_range = counters.bypass_below_range.count();
        result.bypass_catching_up = counters.bypass_catching_up.count();
        return result;
    }

    LayerStatistics statistics(const core::Uuid &handle) const {
        const std::lock_guard lock(registry_);
        const auto found = records_.find(handle);
        return found == records_.end() || !found->second.index ? LayerStatistics{}
                                                               : found->second.index->statistics();
    }

  private:
    struct Record {
        std::shared_ptr<LayerIndex> index;
        LineageCounter lineage;
    };

    std::shared_ptr<detail::Shared> shared_;
    // Never held while the metadata mutex is acquired. Only a layer's own lock
    // is taken under it, when the index is switched off.
    mutable std::mutex registry_;
    std::map<core::Uuid, Record> records_;
};
} // namespace gyldan::engine::read_index
