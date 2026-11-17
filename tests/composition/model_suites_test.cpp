#include <memory>
#include <stdexcept>
#include <utility>
#include <gtest/gtest.h>
#include <gyldan/bplus_tree/radix_binding.h>
#include <gyldan/bplus_tree/testing/model.h>
#include <gyldan/generations/generations.h>
#include <gyldan/grow_list/testing/model.h>
#include <gyldan/object_table/testing/model.h>
#include <gyldan/radix_map/testing/model.h>

namespace engine_model_suites {
namespace base = gyldan::base;
namespace generations = gyldan::generations;
namespace object_table = gyldan::object_table;
namespace store = gyldan::store;

template <store::Checking Check>
using HeapProvider =
    generations::GenerationStore<generations::HeapSegments, generations::HeapLock, Check>;

template <class Table> struct TableAnchor {
    static constexpr auto store_type = store::ObjectType::named("engtests");
    typename Table::StoredTableState table;
};

// The exported models supply their own roots/oracles. This adapter only wires
// the real publication protocol: a Base address anchors the final TableState,
// including its object-ID radix root and reservation cursor.
template <class Table> struct TableLifecycle {
    using Base = typename Table::base_store;
    using Anchor = TableAnchor<Table>;
    inline static constexpr auto root_slot = generations::RootSlot::at(0);

    static auto state(const Table &table, const typename Base::published &view) {
        const auto root = table.base_store_instance().root(view, root_slot).template as<Anchor>();
        return root.is_null() ? typename Table::TableState{} : root.read(view)->table.load(view);
    }

    static auto latest(const Table &table) {
        const auto view = table.base_store_instance().latest();
        return const_cast<Table &>(table).hold(view, state(table, view));
    }

    static auto begin(Table &table) {
        auto tx = std::make_unique<typename Base::transaction>(table.base_store_instance().begin());
        const auto previous = state(table, tx->base());
        return typename Table::transaction(table, std::move(tx), previous);
    }

    static auto publish(Table &table, typename Table::transaction &&tx) {
        const auto saved = tx.state();
        const auto anchor = Base::template fixed_ref<Anchor>::create(
            tx.base(), [&](Anchor &target) { target.table.store(tx.base(), saved); });
        tx.base().set_root(root_slot, anchor.ref);
        return table.complete(tx, table.base_store_instance().publish(std::move(tx.base())), saved);
    }

    static void abandon(Table &table, typename Table::transaction &&tx) {
        table.base_store_instance().abandon(std::move(tx.base()));
        table.discarded(tx);
    }
};

template <store::Checking Check> struct HeapBacking {
    HeapProvider<Check> provider{generations::SegmentSize::smallest()};
};

// BPT-60's exported protocol default-constructs its owner. The first base is
// constructed before TableStore and destroyed after it, so the borrowed Base
// stays alive for the entire table, transaction and snapshot lifetime.
template <store::Checking Check>
class BPlusOwner : private HeapBacking<Check>,
                   public object_table::TableStore<HeapProvider<Check>> {
    using Backing = HeapBacking<Check>;
    using Table = object_table::TableStore<HeapProvider<Check>>;
    using Lifecycle = TableLifecycle<Table>;

  public:
    BPlusOwner() : Backing(), Table(Backing::provider) {}

    auto latest() const {
        return Lifecycle::latest(*this);
    }

    auto begin() {
        return Lifecycle::begin(*this);
    }

    auto publish(typename Table::transaction &&tx) {
        return Lifecycle::publish(*this, std::move(tx));
    }

    void abandon(typename Table::transaction &&tx) {
        Lifecycle::abandon(*this, std::move(tx));
    }
};

template <store::Checking Check> struct BPlusWorld {
    using Store = BPlusOwner<Check>;
    // Use the exact provider type that owns the references/leases, rather
    // than treating the lifecycle convenience owner as another store.
    using Binding = gyldan::bplus_tree::RadixBinding<object_table::TableStore<HeapProvider<Check>>>;
};

// GROW-70 returns unique_ptr<the exact copying store>. Its external provider
// is therefore owned by a lexical fixture around run(); the suite's table is
// destroyed before that fixture. Only the test factory is scoped, never a
// production current transaction or published view.
template <store::Checking Check> struct GrowWorld {
    using Base = HeapProvider<Check>;
    using store = object_table::TableStore<Base>;
    using Lifecycle = TableLifecycle<store>;
    inline static thread_local Base *active_provider = nullptr;

    class Fixture {
        Base provider_{generations::SegmentSize::smallest()};
        Base *previous_;

      public:
        Fixture() : previous_(std::exchange(active_provider, &provider_)) {}

        Fixture(const Fixture &) = delete;
        Fixture &operator=(const Fixture &) = delete;

        ~Fixture() {
            active_provider = previous_;
        }
    };

    static std::unique_ptr<store> make_store() {
        if (!active_provider) {
            throw std::logic_error("exported model requires its heap-provider fixture");
        }
        return std::make_unique<store>(*active_provider);
    }

    static auto latest(const store &table) {
        return Lifecycle::latest(table);
    }

    static auto begin(store &table) {
        return Lifecycle::begin(table);
    }

    static auto publish(store &table, typename store::transaction &&tx) {
        return Lifecycle::publish(table, std::move(tx));
    }

    static void abandon(store &table, typename store::transaction &&tx) {
        Lifecycle::abandon(table, std::move(tx));
    }
};

using BPlusWorlds =
    ::testing::Types<BPlusWorld<store::Checking::checked>, BPlusWorld<store::Checking::unchecked>>;
using BaseWorlds = ::testing::Types<store::BasicWorld<HeapProvider<store::Checking::checked>>,
                                    store::BasicWorld<HeapProvider<store::Checking::unchecked>>>;
using CheckedGrow = GrowWorld<store::Checking::checked>;
using UncheckedGrow = GrowWorld<store::Checking::unchecked>;
static_assert(store::StoreWorld<CheckedGrow>);
static_assert(store::StoreWorld<UncheckedGrow>);
} // namespace engine_model_suites

namespace gyldan::bplus_tree::testing {
INSTANTIATE_TYPED_TEST_SUITE_P(EngineHeap, OrderedModel, ::engine_model_suites::BPlusWorlds);
}

namespace gyldan::radix_map::testing {
INSTANTIATE_TYPED_TEST_SUITE_P(EngineHeap, MapAgainstModel, ::engine_model_suites::BaseWorlds);
}

namespace gyldan::object_table::testing {
INSTANTIATE_TYPED_TEST_SUITE_P(EngineHeap, TableAgainstModel, ::engine_model_suites::BaseWorlds);
}

TEST(EngineExportedModels, GrowListCheckedHeap) {
    engine_model_suites::CheckedGrow::Fixture provider;
    gyldan::grow_list::model_test::ListAgainstModel<engine_model_suites::CheckedGrow>::run();
}

TEST(EngineExportedModels, GrowHistoryCheckedHeap) {
    engine_model_suites::CheckedGrow::Fixture provider;
    gyldan::grow_list::model_test::HistoryAgainstModel<engine_model_suites::CheckedGrow>::run();
}

TEST(EngineExportedModels, GrowListUncheckedHeap) {
    engine_model_suites::UncheckedGrow::Fixture provider;
    gyldan::grow_list::model_test::ListAgainstModel<engine_model_suites::UncheckedGrow>::run();
}

TEST(EngineExportedModels, GrowHistoryUncheckedHeap) {
    engine_model_suites::UncheckedGrow::Fixture provider;
    gyldan::grow_list::model_test::HistoryAgainstModel<engine_model_suites::UncheckedGrow>::run();
}
