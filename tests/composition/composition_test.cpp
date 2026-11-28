#include <algorithm>
#include <cstdint>
#include <array>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <string>
#include <vector>
#include <utility>
#include <gyldan/bplus_tree/bplus_tree.h>
#include <gyldan/bplus_tree/radix_binding.h>
#include <gyldan/generations/generations.h>
#include <gyldan/grow_list/grow_history.h>
#include <gyldan/object_table/table_store.h>
#include <gyldan/engine/storage.h>

namespace composition {
namespace base = gyldan::base;
namespace store = gyldan::store;
namespace generations = gyldan::generations;
namespace table = gyldan::object_table;
namespace bplus = gyldan::bplus_tree;
namespace grow = gyldan::grow_list;

using Word = base::Fixed<base::WireU64>;
const char *phase = "start";

struct Record {
    static constexpr auto store_type = store::ObjectType::named("engvalue");
    Word value{};
};

template <class S> struct Model {
    using Binding = bplus::RadixBinding<S>;
    using Value = typename S::template ref<Record>;
    using Index = bplus::BPlusTree<Binding, bplus::FixedKeys<Binding, std::uint64_t>, Value>;
    using List = grow::GrowList<S, std::uint64_t>;
    using History = grow::GrowHistory<S, std::uint64_t, std::uint64_t>;
};

// Every S-level field is in an S allocation. In particular, these fields
// cannot be installed directly in a Generations fixed-allocation root.
template <class S> struct ModelRoot {
    static constexpr auto store_type = store::ObjectType::named("engroot");
    typename Model<S>::Binding::StoredState index_domain;
    typename Model<S>::Index::StoredRoot index;
    typename grow::RadixSlots<S>::StoredRef list_domain;
    typename Model<S>::List::StoredRef list;
    typename Model<S>::History::StoredRef history;
};

// The only model coordinate outside the object table is a canonical object ID.
// The table's radix root and next-ID cursor use the Base store's own fields.
template <class S> struct Anchor {
    static constexpr auto store_type = store::ObjectType::named("enganchr");
    typename S::StoredTableState table;
    Word model_root{};
};
} // namespace composition

namespace gyldan::store {
template <class S>
struct ObjectLayout<composition::ModelRoot<S>, S>
    : MemberLayout<composition::ModelRoot<S>, S, &composition::ModelRoot<S>::index_domain,
                   &composition::ModelRoot<S>::index, &composition::ModelRoot<S>::list_domain,
                   &composition::ModelRoot<S>::list, &composition::ModelRoot<S>::history> {};
} // namespace gyldan::store

namespace composition {
void require(bool accepted, const char *message) {
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

template <class Action> void invalid_reference(Action &&action) {
    try {
        std::forward<Action>(action)();
    } catch (const store::InvalidReference &) {
        return;
    }
    throw std::runtime_error("expected a rejected object-table reference");
}

template <store::Checking Policy> class Owner {
  public:
    using Base =
        generations::GenerationStore<generations::HeapSegments, generations::HeapLock, Policy>;
    using Store = table::TableStore<Base, Policy>;
    using Root = ModelRoot<Store>;
    using RootRef = typename Store::template ref<Root>;
    using Bundle = Anchor<Store>;
    using Binding = typename Model<Store>::Binding;
    using Index = typename Model<Store>::Index;
    using List = typename Model<Store>::List;
    using History = typename Model<Store>::History;

    struct View {
        typename Store::published storage;
        RootRef model;
    };

  private:
    Base base_{generations::SegmentSize::smallest()};
    Store table_{base_};
    std::shared_ptr<typename Binding::Identity> identity_ =
        std::make_shared<typename Binding::Identity>();
    inline static constexpr auto root_slot = generations::RootSlot::at(0);
    inline static constexpr auto index_id = bplus::TreeId::of(1);

    auto bundle(const typename Base::published &view) const {
        return base_.root(view, root_slot).template as<Bundle>();
    }

    auto state_of(const typename Base::published &view) const {
        const auto anchor = bundle(view);
        return anchor.is_null() ? typename Store::TableState{}
                                : anchor.read(view)->table.load(view);
    }

    RootRef model_of(const typename Base::published &view) const {
        const auto anchor = bundle(view);
        if (anchor.is_null()) {
            return RootRef::null();
        }
        const auto id = base::NumberAccess::make<typename Store::object_id>(
            anchor.read(view)->model_root.value());
        return RootRef::to(id);
    }

  public:
    Owner() = default;
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;

    auto begin() {
        auto base = std::make_unique<typename Base::transaction>(base_.begin());
        // The predecessor must come from the acquired writer, not a latest()
        // read made before writer acquisition.
        const auto state = state_of(base->base());
        return typename Store::transaction(table_, std::move(base), state);
    }

    RootRef model(const typename Store::transaction &tx) const {
        return model_of(tx.base().base());
    }

    View latest() {
        const auto base = base_.latest();
        return {table_.hold(base, state_of(base)), model_of(base)};
    }

    auto mark(const typename Store::transaction &tx) const {
        return tx.base().mark();
    }

    void abandon(typename Store::transaction &&tx) {
        base_.abandon(std::move(tx.base()));
        table_.discarded(tx);
    }

    template <class Hook>
    View publish(typename Store::transaction &&tx, RootRef root, Hook &&hook) {
        // All object-table writes, including model-root installation, precede
        // the state export. Creating the Base anchor does not allocate IDs.
        const auto saved = tx.state();
        auto anchor = Base::template fixed_ref<Bundle>::create(tx.base(), [&](Bundle &value) {
            value.table.store(tx.base(), saved);
            value.model_root = base::NumberAccess::raw(root.id());
        });
        tx.base().set_root(root_slot, anchor.ref);
        auto published = base_.publish(std::move(tx.base()), std::forward<Hook>(hook));
        return {table_.complete(tx, std::move(published), saved), root};
    }

    View publish(typename Store::transaction &&tx, RootRef root) {
        return publish(std::move(tx), root, [] {});
    }

    RootRef initialise(typename Store::transaction &tx) {
        const auto root = RootRef::create(tx, [](Root &) {}).ref;
        auto domain = grow::RadixSlots<Store>::create(tx);
        const auto list = List::create(tx, domain, grow::BranchWidth::children(4));
        const auto history = History::create(tx, domain, grow::BranchWidth::children(4));
        auto lease = root.write(tx);
        lease.with_object([&](Root &value) {
            value.list_domain.store(tx, domain);
            value.list.store(tx, list);
            value.history.store(tx, history);
        });
        return root;
    }

    void append(typename Store::transaction &tx, RootRef ref, std::uint64_t first,
                std::uint64_t end) {
        phase = "append: acquire model root write lease";
        auto lease = ref.write(tx);
        phase = "append: load B+ stored state";
        const auto &root = ref.read(tx);
        auto state = root.index_domain.load(tx, identity_);
        typename Binding::Writer writer(tx, state);
        auto read = writer.tree(index_id);
        auto index = root.index.load(read);
        const auto list = root.list.load(tx);
        const auto history = root.history.load(tx);
        for (auto key = first; key < end; ++key) {
            phase = "append: create copied B+ value";
            const auto record = Store::template ref<Record>::create(tx, [&](Record &value) {
                                    value.value = key * 10;
                                }).ref;
            phase = "append: update B+ index";
            Index::insert_or_assign(writer, index_id, index, key, record);
            phase = "append: append GrowList value";
            List::append(tx, list, key);
            phase = "append: append GrowHistory value";
            History::append(tx, history, key * 2, key * 10);
        }
        phase = "append: prepare final B+ root/domain";
        auto index_write = Index::StoredRoot::prepare(read, lease.slot(&Root::index), index);
        auto state_write =
            Binding::StoredState::prepare(tx, lease.slot(&Root::index_domain), state);
        std::move(state_write).install();
        std::move(index_write).install();
        phase = "append: complete";
    }

    void check(const View &view, std::uint64_t count) const {
        const auto &root = view.model.read(view.storage);
        const auto state = root.index_domain.load(view.storage, identity_);
        typename Binding::template Reader<typename Store::published> read(view.storage, state,
                                                                          index_id);
        const auto index = root.index.load(read);
        const auto list = List::view(view.storage, root.list.load(view.storage));
        const auto history = History::view(view.storage, root.history.load(view.storage));
        require(base::NumberAccess::raw(list.length()) == count,
                "list length disagrees with bundle");
        require(base::NumberAccess::raw(history.length()) == count,
                "history length disagrees with bundle");
        for (std::uint64_t key = 0; key < count; ++key) {
            const auto found = Index::find(read, index, key);
            require(found.has_value(), "B+ index lost a committed key");
            require(found->read(view.storage).value.value() == key * 10,
                    "B+ target resolves through the wrong object table");
            require(list.at(grow::ListIndex::at(key)) == key, "list entry disagrees with bundle");
            const auto item = history.at_or_before(key * 2);
            require(item && item->key() == key * 2 && item->value() == key * 10,
                    "history entry disagrees with bundle");
        }
        require(!Index::find(read, index, count), "uncommitted key escaped publication");
    }

    void rollover(typename Store::transaction &tx) {
        const auto starting = tx.base().mark().segment();
        for (unsigned attempt = 0; attempt < 4 && tx.base().mark().segment() == starting;
             ++attempt) {
            Base::template fixed_ref<std::byte>::allocate(tx.base(), base::ByteCount::bytes(45000),
                                                          base::Alignment::word());
        }
        require(tx.base().mark().segment() > starting, "fixture did not cross a segment boundary");
    }
};

template <store::Checking Policy> void snapshots_and_rollback() {
    using Unit = Owner<Policy>;
    Unit unit;
    phase = "begin initial transaction";
    auto first_tx = unit.begin();
    phase = "initialise model root";
    const auto root = unit.initialise(first_tx);
    phase = "append first batch";
    unit.append(first_tx, root, 0, 20);
    phase = "publish first batch";
    const auto first = unit.publish(std::move(first_tx), root);
    phase = "read first publication";
    unit.check(first, 20);
    unit.check(unit.latest(), 20);

    auto second_tx = unit.begin();
    require(unit.model(second_tx) == root,
            "model root was not recovered from the generation anchor");
    unit.rollover(second_tx);
    phase = "append second batch";
    unit.append(second_tx, root, 20, 48);
    unit.rollover(second_tx);
    unit.check(first, 20);
    phase = "publish second batch";
    const auto second = unit.publish(std::move(second_tx), root);
    phase = "read second publication";
    unit.check(first, 20);
    unit.check(second, 48);
    unit.check(unit.latest(), 48);

    auto abandoned = unit.begin();
    phase = "append abandoned batch";
    const auto previous_mark = unit.mark(abandoned);
    const auto previous_table = abandoned.state();
    const auto pending = Unit::Store::template ref<Record>::create(abandoned, [](Record &value) {
                             value.value = std::uint64_t{999};
                         }).ref;
    unit.append(abandoned, root, 48, 71);
    unit.rollover(abandoned);
    unit.abandon(std::move(abandoned));
    phase = "read after abandonment";
    unit.check(unit.latest(), 48);
    if constexpr (Policy == store::Checking::checked) {
        const auto current = unit.latest();
        invalid_reference([&] { static_cast<void>(pending.read(current.storage)); });
    }
    auto retry = unit.begin();
    phase = "append retry batch";
    require(unit.mark(retry) == previous_mark, "rollback did not restore the allocation mark");
    require(retry.state() == previous_table, "rollback did not restore the object-table state");
    const auto replacement = Unit::Store::template ref<Record>::create(retry, [](Record &value) {
                                 value.value = std::uint64_t{1000};
                             }).ref;
    require(replacement.id() == pending.id(), "abandoned object IDs were not restored");
    unit.append(retry, root, 48, 64);
    const auto third = unit.publish(std::move(retry), root);
    phase = "read retry publication";
    unit.check(third, 64);
    unit.check(first, 20);
    unit.check(second, 48);
    unit.check(unit.latest(), 64);
}

void rejected_publication() {
    using Unit = Owner<store::Checking::checked>;
    Unit unit;
    phase = "rejected publication fixture";
    auto initial = unit.begin();
    const auto root = unit.initialise(initial);
    unit.append(initial, root, 0, 12);
    const auto first = unit.publish(std::move(initial), root);
    auto rejected = unit.begin();
    unit.append(rejected, root, 12, 24);

    struct Refused {};

    bool threw = false;
    const std::function<void()> publication_hook = [] { throw Refused{}; };
    try {
        static_cast<void>(unit.publish(std::move(rejected), root, publication_hook));
    } catch (const Refused &) {
        threw = true;
    }
    require(threw, "publication hook was not invoked");
    unit.check(first, 12);
    unit.check(unit.latest(), 12);
    unit.abandon(std::move(rejected));
    auto retry = unit.begin();
    unit.append(retry, root, 12, 16);
    const auto after = unit.publish(std::move(retry), root);
    unit.check(after, 16);
    unit.check(first, 12);
}

void fresh_branch_fields() {
    using Unit = Owner<store::Checking::checked>;
    Unit unit;
    auto tx = unit.begin();
    using Branch =
        gyldan::radix_map::detail::Branch<typename Unit::Store, gyldan::radix_map::Width64>;
    const auto node = Unit::Store::fixed_ref<Branch>::create(tx);
    for (const auto &child : node.ref.read(tx)->children) {
        require(child.load(tx).is_null(), "new branch contains a non-null child");
    }
    node.object.slot(&Branch::children)
        .element(store::ElementIndex::of(0))
        .store(Unit::Store::fixed_ref<std::byte>::null());
    require(node.ref.read(tx)->children[0].load(tx).is_null(),
            "explicit null fixed reference was not encoded as null");
    unit.abandon(std::move(tx));
}

void replaced_address_intervals() {
    struct Access {
        std::uintptr_t first;
        std::size_t size;
    };

    std::array<std::byte, 512> memory{};
    table::detail::AddressIndex<Access> index;
    Access before{reinterpret_cast<std::uintptr_t>(memory.data()), 16};
    Access interior{reinterpret_cast<std::uintptr_t>(memory.data() + 128), 16};
    Access replacement{reinterpret_cast<std::uintptr_t>(memory.data()), 256};
    index.insert(before.first, &before);
    index.insert(interior.first, &interior);
    index.insert(replacement.first, &replacement);
    require(index.containing(memory.data() + 160, 8) == &replacement,
            "abandoned interior allocation shadows its replacement owner");

    std::array<std::byte, 8192> larger{};
    table::detail::AddressIndex<Access> many;
    std::array<Access, 512> prior{};
    for (std::size_t item = 0; item < prior.size(); ++item) {
        prior[item] = {reinterpret_cast<std::uintptr_t>(larger.data() + item * 16), 8};
        many.insert(prior[item].first, &prior[item]);
    }
    Access covering{reinterpret_cast<std::uintptr_t>(larger.data() + 64), 8000};
    many.insert(covering.first, &covering);
    for (std::size_t item = 64; item < 8064; item += 17) {
        require(many.containing(larger.data() + item, 1) == &covering,
                "range detachment left a stale interior address");
    }
    require(many.containing(larger.data(), 8) == &prior[0],
            "range detachment removed an earlier allocation");
    require(many.containing(larger.data() + 8176, 8) == &prior[511],
            "range detachment removed a later allocation");
}

void reusable_storage_adapter() {
    namespace engine = gyldan::engine;
    using Provider = generations::GenerationStore<>;
    using Storage = engine::UnitStorage<Provider>;
    auto provider = std::make_shared<Provider>(generations::SegmentSize::smallest());
    Storage unit(provider);
    const auto text = [](std::string_view value) {
        return std::as_bytes(std::span(value.data(), value.size()));
    };
    const auto equals = [&](std::span<const std::byte> found, std::string_view expected) {
        const auto value = text(expected);
        return found.size() == value.size() &&
               (found.empty() || std::memcmp(found.data(), value.data(), value.size()) == 0);
    };
    phase = "adapter begin first";
    auto tx = unit.begin();
    phase = "adapter first puts";
    tx->put(text("book/title"), text("first"));
    tx->put(text("book/author"), text("writer"));
    tx->put(text("empty"), {});
    tx->put({}, text("empty key"));
    const std::array<std::byte, 3> binary_key{std::byte{0}, std::byte{1}, std::byte{255}};
    tx->put(binary_key, binary_key);
    tx->record(engine::RecordNumberCodec::from_external(1), text("commit one"));
    phase = "adapter first commit";
    const auto first = tx->commit();
    phase = "adapter first reads";
    require(first.get(text("empty"))->empty(), "empty payload did not round-trip");
    require(equals(*first.get({}), "empty key"), "empty key did not round-trip");
    require(first.get(binary_key)->size() == binary_key.size() &&
                (*first.get(binary_key))[2] == std::byte{255},
            "binary key/value did not round-trip");
    require(equals(*first.get(text("book/title")), "first"),
            "adapter did not publish the first title");
    phase = "adapter begin second";
    auto next = unit.begin();
    phase = "adapter second puts";
    next->put(text("book/title"), text("second"));
    next->put(text("book/edition"), text("one"));
    require(next->erase(text("empty")), "adapter erase did not report its existing key");
    next->record(engine::RecordNumberCodec::from_external(2), text("commit two"));
    require(equals(*next->get(text("book/title")), "second"), "writer cannot read its update");
    require(equals(*first.get(text("book/title")), "first"),
            "pending update changed the held view");
    phase = "adapter second commit";
    const auto second = next->commit();
    phase = "adapter second reads";
    require(!second.get(text("empty")), "deleted value remained visible");
    require(equals(*unit.latest().get(text("book/title")), "second"),
            "anchor reload lost the adapter update");
    Storage reopened(provider);
    require(equals(*reopened.latest().get(text("book/title")), "second"),
            "fresh adapter depended on private root caches");
    phase = "adapter lower bound";
    const auto row = second.first_at_or_after(text("book/auth"));
    require(row && equals(row->key, "book/author") && equals(row->value, "writer"),
            "lower-bound seek returned the wrong row");
    phase = "adapter prefix scan";
    unsigned books = 0;
    second.for_prefix(text("book/"), [&](auto key, auto) {
        require(key.size() >= 5, "prefix scan returned an unrelated row");
        ++books;
    });
    require(books == 3, "prefix scan skipped or duplicated a row");
    phase = "adapter history reads";
    const auto record = second.history_at_or_before(engine::RecordNumberCodec::from_external(1));
    require(record && equals(record->value, "commit one"),
            "record history cutoff lost its payload");
    const auto held_record =
        first.history_at_or_before(engine::RecordNumberCodec::from_external(2));
    require(held_record && engine::RecordNumberCodec::to_external(held_record->number) == 1,
            "record history leaked a later commit");
    phase = "adapter implicit abort";
    auto abandoned = unit.begin();
    abandoned->put(text("book/title"), text("abandoned"));
    abandoned.reset();
    require(equals(*unit.latest().get(text("book/title")), "second"),
            "writer destruction published abandoned state");
    phase = "adapter explicit abort";
    auto retry = unit.begin();
    phase = "adapter explicit abort put";
    retry->put(text("book/title"), text("retry"));
    phase = "adapter explicit abort call";
    retry->abort();
    phase = "adapter explicit abort read";
    require(equals(*unit.latest().get(text("book/title")), "second"),
            "explicit abort published candidate state");
}

void intern_dictionaries() {
    namespace engine = gyldan::engine;
    using Provider = generations::GenerationStore<>;
    using Storage = engine::UnitStorage<Provider>;
    auto provider = std::make_shared<Provider>(generations::SegmentSize::smallest());
    Storage unit(provider);
    const auto text = [](std::string_view value) {
        return std::as_bytes(std::span(value.data(), value.size()));
    };
    auto tx = unit.begin();
    const auto empty = tx->intern({});
    const std::array<std::byte, 5> with_zero{std::byte{1}, std::byte{0}, std::byte{1}, std::byte{0},
                                             std::byte{255}};
    const auto binary = tx->intern(with_zero);
    require(tx->intern(with_zero) == binary, "equal bytes received distinct intern IDs");
    require(tx->interned(binary).size() == with_zero.size(), "binary intern length was lost");
    std::vector<std::pair<std::string, Storage::InternId>> names;
    for (unsigned number = 0; number < 90; ++number) {
        auto name = std::string("name/") + std::to_string(number);
        const auto id = tx->intern(text(name));
        names.emplace_back(std::move(name), id);
    }
    const auto first = tx->commit();
    require(first.interned(empty).empty(), "empty intern was not persisted");
    const auto canonical = first.interned(binary);
    for (const auto &[name, id] : names) {
        require(first.find_intern(text(name)) == id, "forward intern index lost an ID");
        const auto bytes = first.interned(id);
        require(bytes.size() == name.size() &&
                    std::memcmp(bytes.data(), name.data(), name.size()) == 0,
                "reverse intern index lost its canonical bytes");
    }
    auto next = unit.begin();
    require(next->intern(with_zero) == binary, "existing intern changed across transactions");
    require(next->interned(binary).data() == canonical.data(),
            "existing intern copied its canonical byte allocation");
    const auto later = next->intern(text("later"));
    const auto second = next->commit();
    require(!first.find_intern(text("later")), "old intern view observed a later entry");
    invalid_reference([&] { static_cast<void>(first.interned(later)); });
    require(second.find_intern(text("later")) == later, "later intern was not published");
    require(second.interned(binary).data() == canonical.data(),
            "snapshot copied canonical intern bytes");
    Storage reopened(provider);
    require(reopened.latest().find_intern(with_zero) == binary,
            "reopened intern state depended on cached IDs");
    auto abandoned = unit.begin();
    const auto ghost = abandoned->intern(text("ghost"));
    abandoned->abort();
    require(!unit.latest().find_intern(text("ghost")), "abandoned intern escaped its transaction");
    invalid_reference([&] { static_cast<void>(unit.latest().interned(ghost)); });
    auto retry = unit.begin();
    const auto replacement = retry->intern(text("replacement-longer-than-ghost"));
    require(replacement == ghost, "aborted private intern cursor was not restored");
    const auto final = retry->commit();
    require(!final.find_intern(text("ghost")), "replacement intern resurrected an abandoned name");
    require(final.find_intern(text("replacement-longer-than-ghost")) == replacement,
            "replacement intern was not published");
}

void persistent_anchor_chain() {
    namespace engine = gyldan::engine;
    using Provider = generations::GenerationStore<>;
    using Storage = engine::UnitStorage<Provider>;
    auto provider = std::make_shared<Provider>(generations::SegmentSize::smallest());
    Storage unit(provider);
    const auto text = [](std::string_view value) {
        return std::as_bytes(std::span(value.data(), value.size()));
    };
    auto first_writer = unit.begin();
    first_writer->put(text("title"), text("first"));
    const auto first_name = first_writer->intern(text("first intern"));
    first_writer->record(engine::RecordNumberCodec::from_external(1), text("first record"));
    const auto first = first_writer->commit();
    require(!first.previous(), "first stored anchor acquired a fabricated predecessor");

    auto unnumbered_writer = unit.begin();
    unnumbered_writer->put(text("metadata"), text("unnumbered lifecycle operation"));
    const auto unnumbered = unnumbered_writer->commit();
    require(unnumbered.generation() > first.generation(),
            "metadata-only publication did not advance physical generation");
    auto last_writer = unit.begin();
    last_writer->put(text("title"), text("last"));
    const auto last_name = last_writer->intern(text("last intern"));
    last_writer->record(engine::RecordNumberCodec::from_external(2), text("last record"));
    const auto last = last_writer->commit();
    Storage reopened(provider);
    const auto latest = reopened.latest();
    const auto previous = latest.previous();
    require(previous && previous->generation() == unnumbered.generation(),
            "reopened anchor chain lost its immediate predecessor");
    require(previous->get(text("metadata")) && previous->get(text("title"))->size() == 5,
            "metadata-only predecessor reconstructed the wrong index");
    const auto earliest = previous->previous();
    require(earliest && earliest->generation() == first.generation() && !earliest->previous(),
            "anchor traversal lost its original generation or termination");
    require(!earliest->get(text("metadata")), "earlier anchor leaked later metadata");
    require(earliest->find_intern(text("first intern")) == first_name &&
                !earliest->find_intern(text("last intern")),
            "earlier anchor used the newest intern dictionaries");
    invalid_reference([&] { static_cast<void>(earliest->interned(last_name)); });
    const auto record = earliest->history_at_or_before(engine::RecordNumberCodec::from_external(2));
    require(record && engine::RecordNumberCodec::to_external(record->number) == 1,
            "earlier anchor leaked future record history");
    require(last.generation() == latest.generation() &&
                first.generation() == earliest->generation(),
            "anchor generation was replaced by the underlying latest pin number");
    const auto pinned = [&] {
        Storage temporary(std::make_shared<Provider>(generations::SegmentSize::smallest()));
        auto start = temporary.begin();
        start->put(text("pinned"), text("survives owner scope"));
        start->commit();
        auto finish = temporary.begin();
        finish->put(text("pinned"), text("latest"));
        const auto view = finish->commit();
        return *view.previous();
    }();
    require(pinned.get(text("pinned"))->size() == 20 && !pinned.previous(),
            "historical view did not retain its provider and anchor pin");
}

void runtime_tree_layouts() {
    using Provider = generations::GenerationStore<>;
    using Storage = gyldan::engine::UnitStorage<Provider>;
    const auto text = [](std::string_view value) {
        return std::as_bytes(std::span(value.data(), value.size()));
    };
    const std::array layouts{
        base::TreeLayout{.bplus_node_size = 2, .radix_node_size = 3},
        base::TreeLayout{.bplus_node_size = 5, .radix_node_size = 33},
        base::TreeLayout{.bplus_node_size = 33, .radix_node_size = 732},
    };
    for (const auto layout : layouts) {
        auto provider = std::make_shared<Provider>(generations::SegmentSize::standard());
        Storage storage(provider, layout);
        auto writer = storage.begin();
        for (int key = 189; key >= 100; --key) {
            const auto spelling = std::to_string(key);
            writer->put(text(spelling), text(spelling));
        }
        writer->record(gyldan::engine::RecordNumberCodec::from_external(1), text("before"));
        const auto earlier = writer->commit();

        auto edit = storage.begin();
        for (int key = 100; key < 190; key += 2) {
            require(edit->erase(text(std::to_string(key))), "runtime index failed to erase key");
        }
        edit->commit();
        Storage reopened(provider, layout);
        const auto current = reopened.latest();
        for (int key = 100; key < 190; ++key) {
            const auto spelling = std::to_string(key);
            require(earlier.get(text(spelling)).has_value(), "earlier runtime view lost key");
            require(current.get(text(spelling)).has_value() == (key % 2 != 0),
                    "reopened runtime view saw wrong index contents");
        }
        const auto recorded =
            current.history_at_or_before(gyldan::engine::RecordNumberCodec::from_external(1));
        require(recorded && std::ranges::equal(recorded->value, text("before")),
                "reopened runtime history lost its payload");
    }
}

void canonical_key_domain() {
    using Unit = Owner<store::Checking::checked>;
    using Binding = Unit::Binding;
    using Pool = bplus::InternPool<Binding>;
    using Index = bplus::BPlusTree<Binding, bplus::AdoptedByteKeys<Binding>, std::uint64_t>;
    Unit first;
    Unit second;
    auto first_tx = first.begin();
    auto second_tx = second.begin();
    Binding::State first_state;
    Binding::State second_state;
    Binding::Writer first_writer(first_tx, first_state);
    Binding::Writer second_writer(second_tx, second_state);
    Pool::Root pool;
    Index::Root index;
    const std::string_view text("same bytes");
    const auto key = Pool::intern(first_writer, bplus::TreeId::of(1), pool,
                                  std::as_bytes(std::span(text.data(), text.size())));
    bool refused = false;
    try {
        Index::insert_or_assign(second_writer, bplus::TreeId::of(2), index, key, std::uint64_t{1});
    } catch (const bplus::InvalidTreeUse &error) {
        refused = error.fault() == bplus::TreeFault::foreign_domain;
    }
    require(refused, "canonical key from a different unit was accepted");
}
} // namespace composition

int main() {
    try {
        composition::phase = "new branch default fields";
        composition::fresh_branch_fields();
        composition::phase = "reused diagnostic address intervals";
        composition::replaced_address_intervals();
        composition::snapshots_and_rollback<gyldan::store::Checking::checked>();
        composition::snapshots_and_rollback<gyldan::store::Checking::unchecked>();
        composition::rejected_publication();
        composition::phase = "reusable UnitStorage adapter";
        composition::reusable_storage_adapter();
        composition::phase = "intern dictionaries";
        composition::intern_dictionaries();
        composition::phase = "persistent storage anchor chain";
        composition::persistent_anchor_chain();
        composition::phase = "runtime tree layouts";
        composition::runtime_tree_layouts();
        composition::phase = "canonical key allocation domains";
        composition::canonical_key_domain();
        std::cout << "Engine storage composition: passed\n";
        return 0;
    } catch (const gyldan::store::InvalidReference &error) {
        std::cerr << "Engine storage composition: " << composition::phase << ": reference fault "
                  << static_cast<unsigned>(error.fault()) << '\n';
        return 1;
    } catch (const gyldan::store::InvalidTransaction &error) {
        std::cerr << "Engine storage composition: " << composition::phase << ": transaction fault "
                  << static_cast<unsigned>(error.fault()) << '\n';
        return 1;
    } catch (const gyldan::store::AllocationRefused &error) {
        std::cerr << "Engine storage composition: " << composition::phase << ": allocation fault "
                  << static_cast<unsigned>(error.fault()) << '\n';
        return 1;
    } catch (const gyldan::generations::InvalidUse &error) {
        std::cerr << "Engine storage composition: " << composition::phase
                  << ": generation usage fault " << static_cast<unsigned>(error.fault()) << '\n';
        return 1;
    } catch (const gyldan::generations::InvalidPointer &error) {
        std::cerr << "Engine storage composition: " << composition::phase
                  << ": segment pointer fault " << static_cast<unsigned>(error.fault()) << '\n';
        return 1;
    } catch (const std::exception &error) {
        std::cerr << "Engine storage composition: " << composition::phase << ": " << error.what()
                  << '\n';
        return 1;
    }
}
