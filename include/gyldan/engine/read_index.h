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
    EventCount value_drops = EventCount::none();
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
                                                 core::ChangeNumber through)>;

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

// A layer's entries, by the identities the model already uses. No lookup
// builds a key or allocates.
struct PropertyEntries {
    VersionedEntry<KeyListing> listing;
    std::map<core::Key, VersionedEntry<SlotState>> slots;
};

struct InstanceEntries {
    VersionedEntry<InstanceState> row;
    std::map<std::string, PropertyEntries, std::less<>> properties;
};

struct Tables {
    std::unordered_map<core::Uuid, InstanceEntries> instances;
    std::unordered_map<core::Uuid, VersionedEntry<MemberListing>> members;

    void clear() noexcept {
        instances.clear();
        members.clear();
    }

    // Values can always be read again; marks cannot be reconstructed.
    void drop_values() noexcept {
        for (auto &instance : instances) {
            instance.second.row.drop_values();
            for (auto &property : instance.second.properties) {
                property.second.listing.drop_values();
                for (auto &slot : property.second.slots) {
                    slot.second.drop_values();
                }
            }
        }
        for (auto &listing : members) {
            listing.second.drop_values();
        }
    }
};

// Which entry a lookup wants: `find` without allocating, `make` on the first
// miss or when a change marks it.
struct SlotAt {
    using Value = SlotState;
    const core::PropertyRef &slot;

    VersionedEntry<Value> *find(Tables &tables) const {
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

    VersionedEntry<Value> &make(Tables &tables) const {
        auto &property =
            tables.instances[slot.instance].properties.try_emplace(slot.property).first->second;
        return property.slots.try_emplace(slot.key).first->second;
    }
};

struct ListingAt {
    using Value = KeyListing;
    core::Uuid instance;
    std::string_view property;

    VersionedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.instances.find(instance);
        if (found == tables.instances.end()) {
            return nullptr;
        }
        const auto entries = found->second.properties.find(property);
        return entries == found->second.properties.end() ? nullptr : &entries->second.listing;
    }

    VersionedEntry<Value> &make(Tables &tables) const {
        return tables.instances[instance]
            .properties.try_emplace(std::string(property))
            .first->second.listing;
    }
};

struct InstanceAt {
    using Value = InstanceState;
    core::Uuid instance;

    VersionedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.instances.find(instance);
        return found == tables.instances.end() ? nullptr : &found->second.row;
    }

    VersionedEntry<Value> &make(Tables &tables) const {
        return tables.instances[instance].row;
    }
};

struct MembersAt {
    using Value = MemberListing;
    core::Uuid concept_id;

    VersionedEntry<Value> *find(Tables &tables) const {
        const auto found = tables.members.find(concept_id);
        return found == tables.members.end() ? nullptr : &found->second;
    }

    VersionedEntry<Value> &make(Tables &tables) const {
        return tables.members[concept_id];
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
        if (const auto *entry = at.find(tables_)) {
            if (const auto *kept = entry->find(entry->segment(change))) {
                hits_.add();
                shared_->counters.hits.add();
                return *kept;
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
        if (generation_ == started && covers(change)) {
            if (shared_->limits.values.below(values_ + 1)) {
                // Over the bound: shed every kept value. The marks stay, so
                // each entry still selects the right segment when read again.
                tables_.drop_values();
                values_ = 0;
                shared_->counters.value_drops.add();
            }
            auto &entry = at.make(tables_);
            const auto segment = entry.segment(change);
            if (!entry.find(segment)) {
                ++values_;
            }
            return entry.keep(segment, std::move(value));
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
        // No index lock is held while the database's metadata mutex is taken.
        lock.unlock();
        HistoryFetch fetched;
        bool failed = false;
        try {
            if (shared_->history) {
                fetched = shared_->history(handle_, after, change);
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
        for (const auto &item : fetched.changes) {
            if (item.change <= range_->high) {
                continue;
            }
            if (item.change != range_->high.next() || item.lists == ChangeLists::incomplete) {
                restart(change);
                return std::nullopt;
            }
            absorb(item);
        }
        if (range_->high < change || shared_->limits.marks.below(marks_)) {
            // The marks cannot be shed without losing exactness, so a layer
            // over its bound starts again at the requested change.
            restart(change);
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
        if (at.make(tables_).touch(change) == Touch::recorded) {
            ++marks_;
        }
    }

    // Drops the entries and marks. With a change, the range restarts there;
    // without one it is left empty for the next eligible layer to seed.
    void restart(std::optional<core::ChangeNumber> change) {
        tables_.clear();
        values_ = 0;
        marks_ = 0;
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
    Tables tables_;
    std::uint64_t values_ = 0;
    std::uint64_t marks_ = 0;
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
