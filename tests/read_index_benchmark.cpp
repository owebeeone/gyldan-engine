// An Engine-level read benchmark for the read index (ENG-48), on a synthetic
// database it builds itself: concepts in short inheritance chains, a root
// with an overlay child and a grandchild, and a few dozen instances per
// concept. It times the same reads with the index on and off.
//
// With no argument it runs the full size and prints the timings. With
// "check" it runs a small size and requires that the results agree and that
// the layers of an ordinary captured view are served from the index.
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <gyldan/engine/database.h>

namespace {
using namespace gyldan;
using core::Conditions;
using core::Key;
using core::Uuid;
using core::Value;
using engine::read_index::Switch;

struct Factory {
    using Storage = engine::UnitStorage<generations::GenerationStore<>>;

    Storage make(Uuid) const {
        return Storage(
            std::make_shared<generations::GenerationStore<>>(generations::SegmentSize::smallest()));
    }
};

using Database = engine::BasicDatabase<Factory>;

struct Size {
    int concepts;
    int instances;
    int passes;
};

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

Value integer(int value) {
    return Value::integer(core::NumericCodec::integer(value));
}

struct World {
    Database database{Uuid::parse("00000000-0000-4000-8000-000000000701"), {}};
    decltype(database.open(base::CountingUuidSource{})) storage =
        database.open(base::CountingUuidSource{});
    core::Handle root = storage->get_handle("main");
    std::vector<core::Handle> stack;
    std::vector<Uuid> concepts;
    std::vector<std::vector<Uuid>> members;

    World(Switch state, Size size) {
        database.read_index().set(state);
        root.start_transaction();
        for (int number = 0; number < size.concepts; ++number) {
            const auto name = "Kind" + std::to_string(number);
            const auto concept_id = root.create_instance(core::builtins::concept_id, name);
            // Every third concept starts a chain; the others extend their
            // predecessor, so most property lookups walk an ancestry.
            if (number % 3 != 0) {
                const auto parent = concepts.back();
                root.set(concept_id, "extends", Key::text(parent.text()), Value::reference(parent));
            }
            for (const std::string_view property : {"rank", "label"}) {
                const auto own = std::string(property) + std::to_string(number);
                const auto definition = root.create_instance(
                    core::builtins::property_id, own,
                    {{"property_type", Key::none(), Value::string("unknown")},
                     {"required", Key::none(), Value::boolean(false)}});
                root.set(concept_id, "properties", Key::text(own), Value::reference(definition));
            }
            concepts.push_back(concept_id);
        }
        root.commit();
        stack.push_back(root);
        stack.push_back(root.create_handle(core::HandleMode::overlay));
        stack.push_back(stack.back().create_handle(core::HandleMode::overlay));
        members.resize(concepts.size());
        // Instances are spread over the three layers.
        for (std::size_t layer = 0; layer < stack.size(); ++layer) {
            auto &handle = stack[layer];
            handle.start_transaction();
            for (std::size_t number = 0; number < concepts.size(); ++number) {
                for (int item = static_cast<int>(layer); item < size.instances; item += 3) {
                    const auto instance = handle.create_instance(concepts[number], "");
                    handle.set(instance, "rank" + std::to_string(number), Key::none(),
                               integer(item % 7));
                    handle.set(instance, "label" + std::to_string(number), Key::none(),
                               Value::string("item"));
                    members[number].push_back(instance);
                }
            }
            handle.commit();
        }
    }

    core::Handle &leaf() {
        return stack.back();
    }
};

// One pass of every kind of read. The checksum makes the reads observable and
// lets the two modes be compared.
std::uint64_t pass(World &world) {
    std::uint64_t checksum = 0;
    auto &handle = world.leaf();
    for (std::size_t number = 0; number < world.concepts.size(); ++number) {
        const auto concept_id = world.concepts[number];
        const auto rank = "rank" + std::to_string(number);
        checksum += handle.all_property_definitions(concept_id).size();
        checksum += handle.property_definition(concept_id, rank).has_value() ? 1U : 0U;
        const auto listed = handle.instance_ids(concept_id);
        checksum += listed.size();
        for (const auto instance : listed) {
            checksum += handle.try_get(instance, rank).has_value() ? 1U : 0U;
            checksum += handle.reading(instance, rank).value.has_value() ? 1U : 0U;
        }
        checksum +=
            handle.find_ids(concept_id, Conditions::leaf(rank, Conditions::equals(integer(3))))
                .size();
    }
    return checksum;
}

// Equality queries alone, each one testing every instance of its concept.
std::uint64_t query_pass(World &world) {
    std::uint64_t matched = 0;
    auto &handle = world.leaf();
    for (std::size_t number = 0; number < world.concepts.size(); ++number) {
        const auto rank = "rank" + std::to_string(number);
        for (int value = 0; value < 7; ++value) {
            matched += handle
                           .find_ids(world.concepts[number],
                                     Conditions::leaf(rank, Conditions::equals(integer(value))))
                           .size();
        }
    }
    return matched;
}

std::chrono::steady_clock::duration time_queries(World &world, std::uint64_t &matched) {
    (void)query_pass(world);
    const auto start = std::chrono::steady_clock::now();
    matched = query_pass(world);
    return std::chrono::steady_clock::now() - start;
}

struct Timed {
    std::uint64_t checksum = 0;
    std::chrono::steady_clock::duration first{};
    std::chrono::steady_clock::duration repeated{};
};

Timed run(World &world, int passes) {
    Timed result;
    const auto start = std::chrono::steady_clock::now();
    result.checksum = pass(world);
    const auto warm = std::chrono::steady_clock::now();
    for (int repeat = 1; repeat < passes; ++repeat) {
        require(pass(world) == result.checksum, "a repeated pass read something different");
    }
    result.first = warm - start;
    if (passes > 1) {
        result.repeated = (std::chrono::steady_clock::now() - warm) / (passes - 1);
    }
    return result;
}

double milliseconds(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

void benchmark(Size size, bool check) {
    World indexed(Switch::on, size);
    World direct(Switch::off, size);
    const auto with_index = run(indexed, size.passes);
    const auto without = run(direct, size.passes);
    require(with_index.checksum == without.checksum, "indexed and direct reads disagree");

    auto &index = indexed.database.read_index();
    for (const auto &handle : indexed.stack) {
        const auto layer = index.statistics(handle.uuid());
        require(!layer.hits.is_none(), "a layer of the captured view was not served");
    }
    require(index.statistics().bypass_no_stamp.is_none(), "a captured layer had no stamp");
    require(!index.statistics().derived_hits.is_none(), "no derived fact was served");
    if (check) {
        return;
    }
    std::cout << "concepts " << size.concepts << ", instances per concept " << size.instances
              << ", layers 3\n"
              << "direct   first " << milliseconds(without.first) << " ms, repeated "
              << milliseconds(without.repeated) << " ms\n"
              << "indexed  first " << milliseconds(with_index.first) << " ms, repeated "
              << milliseconds(with_index.repeated) << " ms\n";
    std::uint64_t matched_indexed = 0;
    std::uint64_t matched_direct = 0;
    const auto indexed_queries = time_queries(indexed, matched_indexed);
    const auto direct_queries = time_queries(direct, matched_direct);
    require(matched_indexed == matched_direct, "indexed and direct queries disagree");
    const auto queries = static_cast<double>(size.concepts) * 7;
    std::cout << "equality queries, repeated: " << queries << " queries matching "
              << matched_indexed << " instances\n"
              << "direct   " << milliseconds(direct_queries) / queries << " ms per query\n"
              << "indexed  " << milliseconds(indexed_queries) / queries << " ms per query\n";
}
} // namespace

int main(int count, char **arguments) {
    try {
        const auto check = count > 1 && std::string_view(arguments[1]) == "check";
        // Optional arguments: concepts, instances per concept, passes.
        Size size = check ? Size{9, 6, 2} : Size{70, 36, 4};
        if (!check && count == 4) {
            size = {std::stoi(arguments[1]), std::stoi(arguments[2]), std::stoi(arguments[3])};
        }
        benchmark(size, check);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
