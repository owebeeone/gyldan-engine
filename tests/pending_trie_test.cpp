#include <iostream>
#include "byte_less.h"
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <gyldan/engine/pending_trie.h>

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Value {
    gyldan::base::Bytes key;
    unsigned payload;
};

struct AllocationState {
    std::optional<unsigned> remaining;
    std::size_t allocations = 0;
};

template <class T> struct FailingAllocator {
    using value_type = T;
    std::shared_ptr<AllocationState> state;

    FailingAllocator() : state(std::make_shared<AllocationState>()) {}

    explicit FailingAllocator(std::shared_ptr<AllocationState> s) : state(std::move(s)) {}

    template <class U> FailingAllocator(const FailingAllocator<U> &other) : state(other.state) {}

    T *allocate(std::size_t size) {
        if (state->remaining) {
            if (*state->remaining == 0) {
                throw std::bad_alloc();
            }
            --*state->remaining;
        }
        ++state->allocations;
        return std::allocator<T>{}.allocate(size);
    }

    void deallocate(T *address, std::size_t size) noexcept {
        std::allocator<T>{}.deallocate(address, size);
    }
    template <class U> friend struct FailingAllocator;
};

void retained_views_and_failure() {
    using namespace gyldan;
    const base::Bytes first{0, 255}, second{0, 1}, third{255, 0};
    const auto state = std::make_shared<AllocationState>();
    engine::PendingTrie<Value, FailingAllocator<Value>> trie{FailingAllocator<Value>(state)};
    trie = trie.with(first, {first, 1});
    const auto old = trie;
    trie = trie.with(second, {second, 2});
    require(!old.find(second) && old.find(first)->payload == 1, "captured pending view changed");
    state->remaining = 2;
    bool refused = false;
    try {
        trie = trie.with(third, {third, 3});
    } catch (const std::bad_alloc &) {
        refused = true;
    }
    require(refused && !trie.find(third), "failed preparation escaped");
    require(trie.find(first)->payload == 1 && trie.find(second)->payload == 2,
            "failure lost earlier edits");
    state->remaining.reset();
    std::vector<unsigned> ordered;
    trie.for_prefix(base::Bytes{0}, [&](const Value &value) { ordered.push_back(value.payload); });
    require(ordered == std::vector<unsigned>{2, 1}, "prefix traversal is not byte ordered");
    trie = trie.without(first);
    require(!trie.find(first) && old.find(first), "erase modified a retained view");
}

void randomized_independent_oracle() {
    using namespace gyldan;
    engine::PendingTrie<Value> trie;
    std::map<base::Bytes, unsigned, engine_test::ByteLess> oracle;
    std::mt19937 random(43903);
    for (unsigned step = 0; step < 2000; ++step) {
        base::Bytes key;
        const auto length = random() % 7;
        for (unsigned at = 0; at < length; ++at) {
            key.push_back(static_cast<std::uint8_t>(random() % 32));
        }
        if (random() % 3 == 0) {
            trie = trie.without(key);
            oracle.erase(key);
        } else {
            trie = trie.with(key, {key, step});
            oracle.insert_or_assign(key, step);
        }
        std::map<base::Bytes, unsigned, engine_test::ByteLess> actual;
        trie.for_each([&](const Value &value) { actual.emplace(value.key, value.payload); });
        require(actual == oracle, "pending trie differs from independent oracle");
    }
}

void long_binary_paths() {
    using namespace gyldan;
    const auto state = std::make_shared<AllocationState>();
    using Trie = engine::PendingTrie<Value, FailingAllocator<Value>>;
    Trie trie{FailingAllocator<Value>(state)};
    base::Bytes first(64 * 1024, 255);
    for (std::size_t at = 0; at < first.size(); at += 7) {
        first[at] = 0;
    }
    const auto before = state->allocations;
    trie = trie.with(first, {first, 1});
    require(state->allocations - before < 32, "one long key allocated an uncompressed path");
    const auto retained = trie;
    auto second = first;
    second[32 * 1024] ^= 1;
    auto extended = first;
    extended.push_back(0);
    const base::Bytes prefix(first.begin(), first.begin() + 32 * 1024);
    trie = trie.with(second, {second, 2});
    trie = trie.with({}, {{}, 3});
    trie = trie.with(prefix, {prefix, 4});
    trie = trie.with(extended, {extended, 5});
    require(trie.find(first)->payload == 1 && trie.find(second)->payload == 2,
            "long key split lost a branch");
    require(trie.find({})->payload == 3 && trie.find(prefix)->payload == 4,
            "empty/prefix value was lost");
    require(trie.find(extended)->payload == 5, "long extension was lost");
    require(!retained.find(second) && retained.find(first)->payload == 1,
            "long key split modified a captured root");
    std::map<base::Bytes, unsigned, engine_test::ByteLess> expected{
        {first, 1}, {second, 2}, {base::Bytes{}, 3}, {prefix, 4}, {extended, 5}};
    std::map<base::Bytes, unsigned, engine_test::ByteLess> actual;
    std::vector<base::Bytes> traversal;
    trie.for_each([&](const Value &value) {
        actual.emplace(value.key, value.payload);
        traversal.push_back(value.key);
    });
    require(actual == expected, "long binary traversal disagrees with byte-order oracle");
    std::vector<base::Bytes> ordered;
    for (const auto &[key, payload] : expected) {
        static_cast<void>(payload);
        ordered.push_back(key);
    }
    require(traversal == ordered, "long binary traversal is not lexically ordered");
    std::vector<unsigned> partial;
    trie.for_prefix(base::ByteView(first).first(12345),
                    [&](const Value &value) { partial.push_back(value.payload); });
    require(partial.size() == 4,
            "prefix ending inside a compressed path did not visit its subtree");
    trie = trie.without(first);
    require(!trie.find(first) && trie.find(extended) && retained.find(first),
            "long key erase broke a retained/extended path");
    trie = trie.without(second).without(prefix).without(extended).without({});
    require(trie.empty(), "long-key pruning retained an empty root");
}

void every_preparation_failure() {
    using namespace gyldan;
    const auto state = std::make_shared<AllocationState>();
    using Trie = engine::PendingTrie<Value, FailingAllocator<Value>>;
    const base::Bytes first{1, 2, 3, 4, 5}, prefix{1, 2}, other{1, 2, 3, 4, 6};
    Trie original{FailingAllocator<Value>(state)};
    original = original.with(first, {first, 1}).with(prefix, {prefix, 2});
    bool inserted = false;
    for (unsigned budget = 0; budget < 64; ++budget) {
        state->remaining = budget;
        try {
            const auto changed = original.with(other, {other, 3});
            require(changed.find(other)->payload == 3, "successful insertion lost its value");
            inserted = true;
        } catch (const std::bad_alloc &) {
        }
        state->remaining.reset();
        require(!original.find(other) && original.find(first)->payload == 1 &&
                    original.find(prefix)->payload == 2,
                "a preparation failure mutated its source root");
        if (inserted) {
            break;
        }
    }
    require(inserted, "failure sweep never reached successful preparation");
    bool erased = false;
    for (unsigned budget = 0; budget < 64; ++budget) {
        state->remaining = budget;
        try {
            const auto changed = original.without(first);
            require(!changed.find(first) && changed.find(prefix),
                    "successful erase lost a neighboring value");
            erased = true;
        } catch (const std::bad_alloc &) {
        }
        state->remaining.reset();
        require(original.find(first) && original.find(prefix),
                "failed erase mutated its source root");
        if (erased) {
            break;
        }
    }
    require(erased, "erase failure sweep never reached successful preparation");
}

void deep_prefix_release_and_callback_capture() {
    using namespace gyldan;
    const auto state = std::make_shared<AllocationState>();
    using Trie = engine::PendingTrie<Value, FailingAllocator<Value>>;
    Trie trie{FailingAllocator<Value>(state)};
    base::Bytes key;
    for (unsigned length = 0; length < 512; ++length) {
        key.push_back(1);
        trie = trie.with(key, {key, length});
    }
    const auto retained = trie;
    unsigned visited = 0;
    trie.for_each([&](const Value &) {
        trie = Trie{FailingAllocator<Value>(state)};
        ++visited;
    });
    require(visited == 512 && trie.empty(), "traversal did not pin its starting root");
    require(retained.find(key)->payload == 511, "callback mutation changed a retained root");
    state->remaining = 0;
    // Releasing retained destroys the deep path iteratively, with no
    // destructor allocations or stack proportional to key length.
}
} // namespace

int main() {
    try {
        retained_views_and_failure();
        randomized_independent_oracle();
        long_binary_paths();
        every_preparation_failure();
        deep_prefix_release_and_callback_capture();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
