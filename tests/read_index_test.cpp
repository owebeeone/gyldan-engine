// Differential tests of the read index (ENG-48). Two databases receive the
// same transactions from the same UUID source. One reads through its index and
// the other has it switched off. Every observation must agree.
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/engine/database.h>

namespace {
using namespace gyldan;
using core::ChangeNumber;
using core::Key;
using core::Uuid;
using core::Value;
using engine::read_index::EventCount;
using engine::read_index::Switch;

struct Factory {
    using Storage = engine::UnitStorage<generations::GenerationStore<>>;

    Storage make(Uuid) const {
        return Storage(
            std::make_shared<generations::GenerationStore<>>(generations::SegmentSize::smallest()));
    }
};

using Database = engine::BasicDatabase<Factory>;

const auto database_id = Uuid::parse("00000000-0000-4000-8000-000000000700");

void require(bool condition, const std::string &message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

Value integer(int value) {
    return Value::integer(core::NumericCodec::integer(value));
}

ChangeNumber change(std::uint64_t number) {
    return core::ChangeNumberCodec::from_external(number);
}

// Everything a handle can be asked about its schema and data.
struct Observation {
    std::vector<std::string> notes;
    std::vector<std::optional<Value>> values;
    std::vector<std::vector<Key>> keys;
    std::vector<std::vector<Uuid>> ids;
    std::vector<std::vector<core::PropertyDefinition>> definitions;

    friend bool operator==(const Observation &, const Observation &) = default;
};

// `probes` are identities the handle may or may not see yet. Asking about one
// before it exists makes a layer remember its absence.
Observation observe(const core::Handle &handle, const std::vector<Uuid> &probes = {}) {
    Observation seen;
    for (const auto probe : probes) {
        try {
            seen.ids.push_back({handle.concept_of(probe)});
        } catch (const std::exception &error) {
            seen.notes.push_back(std::string("unseen ") + error.what());
        }
    }
    std::vector<Uuid> concepts;
    try {
        concepts = handle.instance_ids(core::builtins::concept_id);
        seen.ids.push_back(concepts);
        seen.ids.push_back(handle.instance_ids(core::builtins::property_id));
    } catch (const std::exception &error) {
        // The state before bootstrap has no concepts at all.
        seen.notes.push_back(std::string("error ") + error.what());
    }
    for (const auto concept_id : concepts) {
        try {
            const auto name = handle.concept_name(concept_id);
            seen.notes.push_back("concept " + name);
            const auto found = handle.try_find_concept(name);
            seen.ids.push_back(found ? std::vector{*found} : std::vector<Uuid>{});
            const auto definitions = handle.all_property_definitions(concept_id);
            seen.definitions.push_back(definitions);
            seen.definitions.push_back(handle.own_property_definitions(concept_id));
            const auto members = handle.instance_ids(concept_id);
            seen.ids.push_back(members);
            for (const auto other : concepts) {
                seen.notes.push_back(handle.concept_is_a(concept_id, other) ? "is" : "is not");
            }
            for (const auto &definition : definitions) {
                const auto single = handle.property_definition(concept_id, definition.name);
                seen.definitions.push_back(single ? std::vector{*single}
                                                  : std::vector<core::PropertyDefinition>{});
                seen.ids.push_back(handle.find_ids(
                    concept_id,
                    core::Conditions::leaf(definition.name, core::Conditions::any_entry(),
                                           core::Conditions::exists())));
            }
            // Every concept and every property definition is a member of a
            // built-in concept. Reading all of them through every definition
            // dominates a checked debug run, so the built-in concepts' members
            // are sampled and the others are read in full.
            const auto builtin = concept_id == core::builtins::concept_id ||
                                 concept_id == core::builtins::property_id;
            std::size_t sampled = 0;
            for (const auto member : members) {
                seen.ids.push_back({handle.concept_of(member)});
                if (builtin && ++sampled > 3 && sampled + 2 <= members.size()) {
                    continue;
                }
                for (const auto &definition : definitions) {
                    seen.values.push_back(handle.try_get(member, definition.name));
                    seen.values.push_back(handle.reading(member, definition.name).value);
                    const auto keys = handle.keys(member, definition.name);
                    seen.keys.push_back(keys);
                    for (const auto &key : keys) {
                        seen.values.push_back(handle.try_get(member, definition.name, key));
                    }
                }
            }
        } catch (const std::exception &error) {
            seen.notes.push_back(std::string("error ") + error.what());
        }
    }
    return seen;
}

struct World {
    Database database{database_id, {}};
    decltype(database.open(base::CountingUuidSource{})) storage =
        database.open(base::CountingUuidSource{});
    std::map<std::string, core::Handle> handles;
    std::map<std::string, Uuid> ids;

    explicit World(Switch state) {
        database.read_index().set(state);
        handles.emplace("root", storage->get_handle("main"));
    }

    core::Handle &at(const std::string &name) {
        return handles.at(name);
    }

    Uuid id(const std::string &name) const {
        return ids.at(name);
    }

    std::vector<Uuid> known() const {
        std::vector<Uuid> result;
        for (const auto &[name, identity] : ids) {
            (void)name;
            result.push_back(identity);
        }
        return result;
    }
};

using Step = std::function<void(World &)>;
using Observer = std::function<core::Handle(World &)>;

struct Pair {
    World indexed{Switch::on};
    World direct{Switch::off};

    void apply(const Step &step) {
        step(indexed);
        step(direct);
    }

    // The indexed world is read twice, so that a served value is compared as
    // well as a fetched one.
    void agree(const std::string &what, const Observer &observer) {
        const auto expected = observe(observer(direct), direct.known());
        const auto first = observe(observer(indexed), indexed.known());
        const auto second = observe(observer(indexed), indexed.known());
        require(first == expected, what + ": first indexed read differs from direct");
        require(second == expected, what + ": repeated indexed read differs from direct");
    }

    void agree_everywhere(const std::string &what) {
        for (const auto &[name, handle] : indexed.handles) {
            (void)handle;
            agree(what + " on " + name, [name = name](World &world) { return world.at(name); });
        }
    }

    void served() {
        const auto statistics = indexed.database.read_index().statistics();
        require(!statistics.hits.is_none(), "the indexed world served nothing");
        require(direct.database.read_index().statistics().hits.is_none(),
                "the direct world used its index");
    }
};

ChangeNumber current(const core::Handle &handle) {
    return handle.version().layers().front().change;
}

Uuid define(core::Handle &handle, Uuid concept_id, const std::string &name) {
    const auto definition = handle.create_instance(
        core::builtins::property_id, name,
        {{"property_type", Key::none(), Value::string("unknown")},
         {"required", Key::none(), Value::boolean(false)}});
    handle.set(concept_id, "properties", Key::text(name), Value::reference(definition));
    return definition;
}

void populate(World &world) {
    auto &root = world.at("root");
    root.start_transaction();
    const auto thing = root.create_instance(core::builtins::concept_id, "Thing");
    world.ids["Thing"] = thing;
    world.ids["payload"] = define(root, thing, "payload");
    world.ids["tags"] = define(root, thing, "tags");
    world.ids["a"] = root.create_instance(thing, "");
    world.ids["b"] = root.create_instance(thing, "");
    root.commit();
}

void write_values(World &world) {
    auto &root = world.at("root");
    root.start_transaction();
    root.set(world.id("a"), "payload", Key::none(), integer(1));
    root.set(world.id("a"), "tags", Key::text("x"), integer(10));
    root.set(world.id("a"), "tags", Key::text("y"), integer(11));
    root.set(world.id("b"), "payload", Key::none(), Value::string("b"));
    root.commit();
}

void rewrite_and_remove(World &world) {
    auto &root = world.at("root");
    root.start_transaction();
    root.set(world.id("a"), "payload", Key::none(), integer(2));
    root.remove(world.id("a"), "tags", Key::text("x"));
    root.set(world.id("a"), "tags", Key::text("z"), integer(12));
    root.commit();
}

void ordered_maps_follow_the_full_capture() {
    Pair pair;
    pair.apply(populate);
    const auto first = Key::index(core::NumericCodec::position(2));
    const auto second = Key::index(core::NumericCodec::position(8));
    const std::vector initial{first, second};
    const std::vector moved{second, first};
    const auto check = [&](const std::string &view, const std::vector<Key> &expected) {
        pair.apply([&](World &world) {
            require(world.at(view).ordered_map_keys(world.id("a"), "tags") == expected,
                    "wrong ordered map keys in " + view);
        });
    };

    pair.apply([&](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("tags"), "shape", Key::none(), Value::string("list"));
        root.set(world.id("a"), "tags", second, integer(8));
        root.set(world.id("a"), "tags", first, integer(2));
        root.commit();
        root.start_transaction();
        root.set(world.id("tags"), "shape", Key::none(), Value::string("map"));
    });
    check("root", initial);
    check("root", initial);
    require(pair.indexed.database.read_index().statistics().ordered_map_hits.is_none(),
            "pending list activation used the committed cache");

    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.commit();
        world.handles.emplace("overlay", root.create_handle(core::HandleMode::overlay));
        auto &overlay = world.at("overlay");
        world.handles.emplace("fixed", overlay.at(overlay.version()));
    });
    check("overlay", initial);
    const auto before = pair.indexed.database.read_index().statistics().ordered_map_hits;
    check("overlay", initial);
    require(pair.indexed.database.read_index().statistics().ordered_map_hits > before,
            "a repeated committed read missed the ordered map cache");

    const auto own = current(pair.indexed.at("overlay"));
    pair.apply([&](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.move_map_entry(world.id("a"), "tags", first, integer(2));
        root.commit();
    });
    require(own == current(pair.indexed.at("overlay")), "parent update advanced the overlay");
    check("overlay", moved);
    check("fixed", initial);

    const auto third = Key::index(core::NumericCodec::position(5));
    pair.apply([&](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.remove(world.id("a"), "tags", second);
        root.set(world.id("a"), "tags", third, integer(5));
        root.commit();
    });
    const std::vector edited{first, third};
    check("overlay", edited);
    check("fixed", initial);

    pair.apply([&](World &world) {
        auto &overlay = world.at("overlay");
        overlay.start_transaction();
        overlay.move_map_entry(world.id("a"), "tags", first, integer(2));
    });
    check("overlay", {third, first});
    pair.apply([](World &world) { world.at("overlay").rollback(); });
    check("overlay", edited);
    require(pair.direct.database.read_index().statistics().ordered_map_hits.is_none(),
            "the direct world used the ordered map cache");

    auto &index = pair.indexed.database.read_index();
    index.history_replaced(pair.indexed.at("root").uuid());
    const auto before_replacement = index.statistics().ordered_map_hits;
    check("overlay", edited);
    require(index.statistics().ordered_map_hits == before_replacement,
            "a result from the old lineage was served");
    check("overlay", edited);
    require(index.statistics().ordered_map_hits > before_replacement,
            "the fresh lineage did not cache its result");
    index.set(Switch::off);
    index.set(Switch::on);
    const auto hits = index.statistics().ordered_map_hits;
    check("overlay", edited);
    require(index.statistics().ordered_map_hits == hits, "a dropped result was served");
}

void pending_activation_and_mixed_placement_origins() {
    Pair pair;
    pair.apply(populate);
    const auto key = [](int n) { return Key::index(core::NumericCodec::position(n)); };
    const auto a = key(1), b = key(2), c = key(3), fresh = key(4), historical = key(5),
               authored = key(6);
    pair.apply([&](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("tags"), "shape", Key::none(), Value::string("list"));
        root.set(world.id("a"), "tags", a, integer(1));
        root.set(world.id("a"), "tags", b, integer(2));
        root.set(world.id("a"), "tags", c, integer(3));
        root.commit();
        auto &overlay =
            world.handles.emplace("overlay", root.create_handle(core::HandleMode::overlay))
                .first->second;
        overlay.start_transaction();
        overlay.set(world.id("a"), "tags", historical, integer(5));
        overlay.commit();
        root.start_transaction();
        root.set(world.id("tags"), "shape", Key::none(), Value::string("map"));
        root.remove(world.id("a"), "tags", b);
        root.set(world.id("a"), "tags", fresh, integer(4));
        root.move_map_entry(world.id("a"), "tags", a, integer(11));
    });
    const std::vector pending{c, fresh, a};
    pair.apply([&](World &world) {
        auto &root = world.at("root");
        const auto ordered = [&] { return root.ordered_map_keys(world.id("a"), "tags"); };
        require(ordered() == pending, "pending set, remove and move order");
        require(ordered() == pending, "repeat pending order");
        root.commit();
        require(ordered() == pending, "pending and committed order disagree");
        auto &overlay = world.at("overlay");
        overlay.start_transaction();
        overlay.set(world.id("a"), "tags", authored, integer(6));
        overlay.commit();
    });
    const auto ordered = [](World &world) {
        return world.at("overlay").ordered_map_keys(world.id("a"), "tags");
    };
    // The per-key placement resolver yields this order for the mixed capture.
    const std::vector expected{c, historical, fresh, a, authored};
    require(ordered(pair.direct) == expected, "wrong placement order in the direct view");
    require(ordered(pair.indexed) == expected && ordered(pair.indexed) == expected,
            "mixed activation, historical and authored placements disagree");
}

void differential_reads_under_cache_pressure() {
    Pair pair;
    namespace index = engine::read_index;
    pair.indexed.database.read_index().limits({base::NumberAccess::make<index::EntryLimit>(8),
                                               index::EntryLimit::standard_marks(),
                                               index::EntryLimit::standard_derived_sets()});
    pair.apply(populate);
    const auto check = [&](const std::string &name, bool map, int step) {
        const auto observe_map = [&](World &world) {
            const auto &handle = world.at(name);
            const auto members = handle.instance_ids(world.id("Thing"));
            const auto keys = handle.keys(world.id("a"), "tags");
            std::vector<std::optional<Value>> values;
            for (int i = 0; i < 12; ++i) {
                values.push_back(handle.try_get(world.id("a"), "tags",
                                                Key::index(core::NumericCodec::position(i))));
            }
            auto ordered =
                map ? handle.ordered_map_keys(world.id("a"), "tags") : std::vector<Key>{};
            return std::tuple{members, keys, std::move(ordered), std::move(values)};
        };
        const auto direct = observe_map(pair.direct);
        require(observe_map(pair.indexed) == direct && observe_map(pair.indexed) == direct,
                "pressure at step " + std::to_string(step) + " in " + name);
    };

    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("tags"), "shape", Key::none(), Value::string("map"));
        for (int i = 0; i < 12; ++i) {
            root.set(world.id("a"), "tags", Key::index(core::NumericCodec::position(i)),
                     integer(i));
        }
        root.commit();
        world.handles.emplace("overlay", root.create_handle(core::HandleMode::overlay));
        const auto &overlay = world.at("overlay");
        world.handles.emplace("pinned", overlay.at(overlay.version()));
    });
    std::mt19937 random(8128);
    bool map = true;
    for (int step = 0; step < 64; ++step) {
        const auto member =
            Key::index(core::NumericCodec::position(static_cast<int>(random() % 12)));
        const auto action = random() % 3;
        if (step % 11 == 0) {
            map = !map;
            pair.apply([&](World &world) {
                auto &root = world.at("root");
                root.start_transaction();
                root.set(world.id("tags"), "shape", Key::none(),
                         Value::string(map ? "map" : "list"));
                root.commit();
            });
        } else {
            const auto target = random() % 2 == 0 ? "root" : "overlay";
            pair.apply([&](World &world) {
                auto &handle = world.at(target);
                const auto present = handle.try_get(world.id("a"), "tags", member).has_value();
                handle.start_transaction();
                if (action == 0 && present) {
                    handle.remove(world.id("a"), "tags", member);
                } else if (action == 1 && map && present) {
                    handle.move_map_entry(world.id("a"), "tags", member, integer(step));
                } else {
                    handle.set(world.id("a"), "tags", member, integer(step));
                }
                handle.commit();
            });
        }
        if (step % 13 == 0) {
            auto &cache = pair.indexed.database.read_index();
            cache.set(Switch::off);
            cache.set(Switch::on);
        }
        check("root", map, step);
        check("overlay", map, step);
        check("pinned", true, step);
    }
    const auto stats = pair.indexed.database.read_index().statistics();
    require(!stats.value_drops.is_none(), "the differential run never evicted a value");
    require(!stats.ordered_map_hits.is_none(), "the differential run never hit the order cache");
    pair.served();
}

void ordinary_commits_and_older_versions() {
    Pair pair;
    pair.agree_everywhere("fresh database");
    pair.apply(populate);
    pair.agree_everywhere("after populate");
    const auto populated = current(pair.indexed.at("root"));
    pair.apply(write_values);
    pair.agree_everywhere("after values");
    const auto written = current(pair.indexed.at("root"));
    pair.apply(rewrite_and_remove);
    pair.agree_everywhere("after rewrite and remove");
    for (const auto earlier : {written, populated, change(1), change(0)}) {
        pair.agree("an older version, newest first",
                   [earlier](World &world) { return world.at("root").at(earlier); });
    }
    pair.agree_everywhere("after older versions");
    pair.served();
}

// Root bootstrap publishes change 1 with empty change lists (ENG-122). A view
// at change 0 must not make the index believe change 1 touched nothing.
void root_bootstrap_in_both_orders() {
    for (const bool zero_first : {true, false}) {
        Pair pair;
        pair.apply(populate);
        const auto at = [](std::uint64_t number) {
            return [number](World &world) { return world.at("root").at(change(number)); };
        };
        if (zero_first) {
            pair.agree("root at change 0 first", at(0));
            pair.agree("root at change 1 second", at(1));
        } else {
            pair.agree("root at change 1 first", at(1));
            pair.agree("root at change 0 second", at(0));
        }
        pair.agree_everywhere("after bootstrap views");
    }
}

void children_share_a_parent() {
    Pair pair;
    pair.apply(populate);
    pair.apply(write_values);
    pair.apply([](World &world) {
        world.handles.emplace("overlay", world.at("root").create_handle(core::HandleMode::overlay));
        world.handles.emplace("cow", world.at("root").create_handle(core::HandleMode::cow));
    });
    pair.agree_everywhere("after children are created");
    pair.apply([](World &world) {
        auto &child = world.at("overlay");
        child.start_transaction();
        child.set(world.id("a"), "payload", Key::none(), integer(100));
        child.remove(world.id("a"), "tags", Key::text("y"));
        world.ids["c"] = child.create_instance(world.id("Thing"), "");
        child.set(world.id("c"), "payload", Key::none(), integer(101));
        child.commit();
    });
    pair.agree_everywhere("after the overlay child writes");
    pair.apply(rewrite_and_remove);
    pair.agree_everywhere("after the parent writes under its children");
    pair.apply([](World &world) {
        auto &child = world.at("cow");
        child.start_transaction();
        child.set(world.id("b"), "payload", Key::none(), integer(200));
        world.ids["d"] = child.create_instance(world.id("Thing"), "");
        child.commit();
    });
    pair.agree_everywhere("after the copy-on-write child writes");
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        world.ids["e"] = root.create_instance(world.id("Thing"), "");
        root.set(world.id("e"), "payload", Key::none(), integer(5));
        root.commit();
    });
    pair.agree_everywhere("after the parent creates an instance");
    pair.apply([](World &world) { world.at("overlay").merge_all_to_parent(); });
    pair.agree_everywhere("after the overlay child merges");
    pair.served();
}

void schema_changes() {
    Pair pair;
    pair.apply(populate);
    pair.apply(write_values);
    pair.apply([](World &world) {
        world.handles.emplace("cow", world.at("root").create_handle(core::HandleMode::cow));
        world.handles.emplace("overlay", world.at("root").create_handle(core::HandleMode::overlay));
    });
    pair.agree_everywhere("before schema changes");
    const auto before = current(pair.indexed.at("root"));
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        world.ids["extra"] = define(root, world.id("Thing"), "extra");
        root.commit();
    });
    pair.agree_everywhere("after a new property");
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        const auto sub = root.create_instance(core::builtins::concept_id, "Sub");
        root.set(sub, "extends", Key::text(world.id("Thing").text()),
                 Value::reference(world.id("Thing")));
        world.ids["Sub"] = sub;
        world.ids["own"] = define(root, sub, "own");
        world.ids["s"] = root.create_instance(sub, "");
        root.set(world.id("s"), "payload", Key::none(), integer(7));
        root.set(world.id("s"), "own", Key::none(), integer(8));
        root.commit();
    });
    pair.agree_everywhere("after a derived concept");
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("extra"), "required", Key::none(), Value::boolean(false));
        root.set(world.id("a"), "extra", Key::none(), Value::string("more"));
        root.commit();
    });
    pair.agree_everywhere("after a rewritten definition and a data write");
    pair.agree("the parent before its schema changed",
               [before](World &world) { return world.at("root").at(before); });
    pair.apply([](World &world) {
        auto &child = world.at("cow");
        child.start_transaction();
        child.set(world.id("a"), "payload", Key::none(), integer(300));
        child.commit();
    });
    pair.agree_everywhere("after the copy-on-write child writes under an older schema");
    pair.served();
}

void retained_views_stay_exact() {
    Pair pair;
    pair.apply(populate);
    pair.apply(write_values);
    std::vector<std::pair<core::Handle, core::Handle>> retained;
    const auto retain = [&] {
        retained.emplace_back(pair.indexed.at("root").snapshot(core::SnapshotState::committed),
                              pair.direct.at("root").snapshot(core::SnapshotState::committed));
    };
    retain();
    pair.apply(rewrite_and_remove);
    retain();
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("b"), "tags", Key::text("late"), integer(9));
        root.commit();
    });
    pair.agree_everywhere("after later commits");
    for (const auto &[indexed, direct] : retained) {
        require(observe(indexed) == observe(direct), "a retained snapshot changed");
        require(observe(indexed) == observe(direct), "a retained snapshot changed when served");
    }
}

void open_transactions_read_their_own_writes() {
    Pair pair;
    pair.apply(populate);
    pair.apply(write_values);
    pair.agree_everywhere("before the transaction");
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("a"), "payload", Key::none(), integer(50));
        root.remove(world.id("a"), "tags", Key::text("x"));
        world.ids["pending"] = root.create_instance(world.id("Thing"), "");
        world.ids["staged"] = define(root, world.id("Thing"), "staged");
    });
    pair.agree_everywhere("inside the transaction");
    pair.apply([](World &world) { world.at("root").rollback(); });
    pair.agree_everywhere("after rollback");
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        root.set(world.id("a"), "payload", Key::none(), integer(51));
        root.commit();
    });
    pair.agree_everywhere("after the next commit");
}

void an_ordinary_view_is_served() {
    World world{Switch::on};
    populate(world);
    write_values(world);
    auto &index = world.database.read_index();
    const auto root = world.at("root").uuid();
    (void)observe(world.at("root"));
    const auto cold = index.statistics(root);
    (void)observe(world.at("root"));
    const auto warm = index.statistics(root);
    require(warm.hits > cold.hits, "a repeated read was not served from the root layer's index");
    require(warm.fetches == cold.fetches, "a repeated read fetched from storage again");
    require(index.statistics().bypass_no_stamp.is_none(), "a captured layer had no stamp");
    rewrite_and_remove(world);
    (void)observe(world.at("root"));
    const auto after = index.statistics(root);
    require(after.restarts == warm.restarts, "an ordinary commit restarted the layer index");
    require(!index.statistics().absorbed_changes.is_none(), "the commit was not absorbed");
}
// A factory whose storage outlives a database owner, so that a second owner
// can adopt the same units. It stands in for another process.
struct SharedFactory {
    using Storage = Factory::Storage;

    struct State {
        std::map<Uuid, Storage> units;
        std::optional<Uuid> root;
    };

    std::shared_ptr<State> state = std::make_shared<State>();

    Storage make(const engine::UnitDefinition &definition) const {
        auto storage = Factory{}.make(definition.id);
        state->units.insert_or_assign(definition.id, storage);
        if (!definition.owner()) {
            state->root = definition.id;
        }
        return storage;
    }

    Storage open(Uuid id) const {
        return state->units.at(id);
    }
};

struct SharedSource {
    std::shared_ptr<base::CountingUuidSource> source = std::make_shared<base::CountingUuidSource>();

    Uuid next() {
        return source->next();
    }
};

// One world of several owners over the same storage.
struct SharedWorld {
    using Owner = engine::BasicDatabase<SharedFactory>;

    Switch state;
    SharedFactory factory;
    SharedSource source;
    std::vector<std::unique_ptr<Owner>> owners;
    std::vector<decltype(std::declval<Owner &>().open(SharedSource{}))> sessions;
    std::map<std::string, Uuid> ids;

    explicit SharedWorld(Switch chosen) : state(chosen) {}

    // The first owner creates the database. A later one adopts its root.
    core::Handle open() {
        owners.push_back(std::make_unique<Owner>(database_id, factory));
        auto &owner = *owners.back();
        owner.read_index().set(state);
        if (factory.state->root) {
            owner.adopt(factory.open(*factory.state->root));
        }
        sessions.push_back(owner.open(source));
        return sessions.back()->get_handle("main");
    }

    std::vector<Uuid> known() const {
        std::vector<Uuid> result;
        for (const auto &[name, identity] : ids) {
            (void)name;
            result.push_back(identity);
        }
        return result;
    }
};

void owners_over_one_storage_agree() {
    SharedWorld indexed{Switch::on};
    SharedWorld direct{Switch::off};
    struct Handles {
        core::Handle first, peer;
    };
    const auto start = [](SharedWorld &world) {
        auto first = world.open();
        first.start_transaction();
        const auto thing = first.create_instance(core::builtins::concept_id, "Thing");
        world.ids["Thing"] = thing;
        world.ids["payload"] = define(first, thing, "payload");
        world.ids["a"] = first.create_instance(thing, "");
        first.set(world.ids["a"], "payload", Key::none(), integer(1));
        first.commit();
        auto peer = world.open();
        return Handles{std::move(first), std::move(peer)};
    };
    auto with_index = start(indexed);
    auto without = start(direct);
    const auto agree = [&](const std::string &what) {
        for (const auto select : {&Handles::first, &Handles::peer}) {
            const auto expected = observe(without.*select, direct.known());
            require(observe(with_index.*select, indexed.known()) == expected, what + ": first read");
            require(observe(with_index.*select, indexed.known()) == expected, what + ": repeat");
        }
    };
    agree("after the peer adopts");
    // The peer commits. The first owner learns of it only from storage.
    const auto peer_writes = [](SharedWorld &world, Handles &handles, int value) {
        handles.peer.start_transaction();
        handles.peer.set(world.ids["a"], "payload", Key::none(), integer(value));
        world.ids["made" + std::to_string(value)] =
            handles.peer.create_instance(world.ids["Thing"], "");
        handles.peer.commit();
    };
    for (const int value : {2, 3}) {
        peer_writes(indexed, with_index, value);
        peer_writes(direct, without, value);
        agree("after the peer commits");
    }
    // The first owner changes the schema. The peer learns of it from storage.
    const auto first_changes_schema = [](SharedWorld &world, Handles &handles) {
        handles.first.start_transaction();
        world.ids["extra"] = define(handles.first, world.ids["Thing"], "extra");
        handles.first.set(world.ids["a"], "extra", Key::none(), Value::string("more"));
        handles.first.commit();
    };
    first_changes_schema(indexed, with_index);
    first_changes_schema(direct, without);
    agree("after the first owner changes the schema");

    const auto branch = [](Handles &handles) {
        return std::pair{handles.first.create_handle(core::HandleMode::cow),
                         handles.first.version().layers().front().change};
    };
    auto [indexed_child, indexed_birth] = branch(with_index);
    auto [direct_child, direct_birth] = branch(without);
    peer_writes(indexed, with_index, 4);
    peer_writes(direct, without, 4);
    agree("after a child is created and the peer commits again");

    // A third owner opens what the others stored: every one of its layers
    // comes from hydration.
    auto reopened = indexed.open();
    auto reopened_direct = direct.open();
    require(observe(reopened, indexed.known()) == observe(reopened_direct, direct.known()),
            "a reopened owner reads differently");
    const auto children = reopened.children();
    const auto direct_children = reopened_direct.children();
    require(children.size() == 1 && direct_children.size() == 1, "the child was not found");
    require(observe(children.front(), indexed.known()) ==
                observe(direct_children.front(), direct.known()),
            "a reopened copy-on-write child reads differently");
    require(observe(reopened.at(indexed_birth), indexed.known()) ==
                observe(reopened_direct.at(direct_birth), direct.known()),
            "a reopened historical view reads differently");
    (void)observe(children.front());
    (void)observe(reopened.at(indexed_birth));
    auto &index = indexed.owners.back()->read_index();
    require(index.statistics().bypass_no_stamp.is_none(), "a hydrated layer had no stamp");
    require(!index.statistics(reopened.uuid()).hits.is_none(),
            "the root layer of a reopened owner was not served");
    require(observe(indexed_child) == observe(direct_child), "the original child");
}

// Readers hold fixed views of several versions and read them repeatedly while
// the writer commits and reads the newest state. Every read must equal what
// the direct world reads at the same version.
void concurrent_readers_and_a_writer() {
    Pair pair;
    pair.apply(populate);
    pair.apply(write_values);
    struct Fixed {
        core::Handle handle;
        Observation expected;
    };
    std::vector<Fixed> fixed;
    const auto pin = [&] {
        const auto at = current(pair.indexed.at("root"));
        fixed.push_back({pair.indexed.at("root").at(at), observe(pair.direct.at("root").at(at))});
    };
    pin();
    pair.apply(rewrite_and_remove);
    pin();
    pair.apply([](World &world) {
        auto &root = world.at("root");
        root.start_transaction();
        world.ids["extra"] = define(root, world.id("Thing"), "extra");
        root.commit();
    });
    pin();

    std::vector<std::string> failures(fixed.size() * 2);
    std::vector<std::thread> readers;
    for (std::size_t reader = 0; reader < failures.size(); ++reader) {
        readers.emplace_back([&, reader] {
            const auto &view = fixed[reader % fixed.size()];
            try {
                for (int repeat = 0; repeat < 12; ++repeat) {
                    if (!(observe(view.handle) == view.expected)) {
                        failures[reader] = "a fixed view changed under a concurrent writer";
                        return;
                    }
                }
            } catch (const std::exception &error) {
                failures[reader] = error.what();
            }
        });
    }
    for (int number = 0; number < 10; ++number) {
        pair.apply([number](World &world) {
            auto &root = world.at("root");
            root.start_transaction();
            root.set(world.id("a"), "payload", Key::none(), integer(1000 + number));
            if (number % 5 == 0) {
                world.ids["late" + std::to_string(number)] =
                    root.create_instance(world.id("Thing"), "");
            }
            root.commit();
        });
        pair.agree("the newest state under concurrent readers",
                   [](World &world) { return world.at("root"); });
    }
    for (auto &reader : readers) {
        reader.join();
    }
    for (const auto &failure : failures) {
        require(failure.empty(), failure);
    }
}
} // namespace

// With an argument, only the cases whose name contains it are run.
int main(int count, char **arguments) {
    const std::string only = count > 1 ? arguments[1] : "";
    const std::vector<std::pair<const char *, void (*)()>> cases{
        {"ordinary commits and older versions", ordinary_commits_and_older_versions},
        {"root bootstrap in both orders", root_bootstrap_in_both_orders},
        {"children share a parent", children_share_a_parent},
        {"schema changes", schema_changes},
        {"retained views stay exact", retained_views_stay_exact},
        {"open transactions read their own writes", open_transactions_read_their_own_writes},
        {"an ordinary view is served", an_ordinary_view_is_served},
        {"owners over one storage agree", owners_over_one_storage_agree},
        {"concurrent readers and a writer", concurrent_readers_and_a_writer},
        {"ordered maps follow the full capture", ordered_maps_follow_the_full_capture},
        {"ordered maps during activation and across placement origins",
         pending_activation_and_mixed_placement_origins},
        {"differential reads under pressure", differential_reads_under_cache_pressure},
    };
    bool ran = false;
    for (const auto &[name, run] : cases) {
        if (std::string(name).find(only) == std::string::npos) {
            continue;
        }
        ran = true;
        try {
            run();
        } catch (const std::exception &error) {
            std::cerr << name << ": " << error.what() << '\n';
            return 1;
        }
    }
    if (!ran) {
        std::cerr << "no case is named " << only << '\n';
        return 1;
    }
}
