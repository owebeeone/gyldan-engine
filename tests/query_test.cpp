#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/engine/query.h>

namespace {
using namespace gyldan;
using core::Condition;
using core::Conditions;
using core::Key;
using core::Uuid;
using core::Value;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Reason, class Operation>
void refuses(Reason reason, Operation &&operation) {
    try {
        operation();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong named query refusal");
        return;
    }
    throw std::runtime_error("expected named query refusal");
}

Uuid id(std::uint16_t number) {
    Uuid::Bytes bytes{};
    bytes[14] = static_cast<std::uint8_t>(number >> 8);
    bytes[15] = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

const Uuid person = id(1), manager = id(2), organization = id(3);
const Uuid payload_definition = id(101), title_definition = id(102), reference_definition = id(103);
const Uuid number_definition = id(104), bigint_definition = id(105), bonus_definition = id(108);
const Uuid first_instance_id = id(201), derived = id(202), missing = id(203);

Value integer(std::int64_t value) {
    return Value::integer(core::NumericCodec::integer(value));
}

// An independent small model oracle, not an Engine storage implementation.
// Copies below stand for publishing a different immutable captured reader.
struct World {
    struct Instance {
        Uuid concept_id;
        std::map<std::pair<std::string, Key>, Value> values;
    };

    std::map<Uuid, Instance> instances;
    std::vector<Uuid> order;
    std::set<Uuid> ordinary;

    World() {
        for (const auto &builtin : core::builtins::instances()) {
            add(builtin.identity, builtin.concept_identity);
            for (const auto &property : builtin.properties) {
                set(builtin.identity, property.property, property.key, property.value);
            }
        }
    }

    void add(Uuid identity, Uuid concept_id, bool model_object = false) {
        require(instances.emplace(identity, Instance{concept_id, {}}).second,
                "duplicate fixture identity");
        order.push_back(identity);
        if (model_object) {
            ordinary.insert(identity);
        }
    }

    void set(Uuid identity, std::string_view name, const Key &key, Value value) {
        instances.at(identity).values.insert_or_assign({std::string(name), key}, std::move(value));
    }

    void set(Uuid identity, std::string_view name, Value value) {
        set(identity, name, Key::none(), std::move(value));
    }

    void concept_type(Uuid identity, std::string name) {
        add(identity, core::builtins::concept_id);
        set(identity, "name", Value::string(std::move(name)));
    }

    void definition(Uuid identity, std::string name, core::PropertyType type) {
        add(identity, core::builtins::property_id);
        set(identity, "name", Value::string(std::move(name)));
        set(identity, "property_type", Value::string(std::string(core::type_name(type))));
    }

    void attach(Uuid concept_id, std::string name, Uuid definition_id) {
        set(concept_id, "properties", Key::text(std::move(name)), Value::reference(definition_id));
    }

    void extend(Uuid child, Uuid parent) {
        set(child, "extends", Key::text(parent.text()), Value::reference(parent));
    }
};

std::shared_ptr<World> world() {
    auto result = std::make_shared<World>();
    result->concept_type(person, "Person");
    result->concept_type(manager, "Manager");
    result->concept_type(organization, "Organization");
    result->extend(manager, person);
    result->definition(payload_definition, "payload", core::PropertyType::unknown);
    result->definition(title_definition, "title", core::PropertyType::string);
    result->set(title_definition, "default", Value::string("fallback"));
    result->set(title_definition, "required", Value::boolean(true));
    result->definition(reference_definition, "reference", core::PropertyType::concept_instance);
    result->set(reference_definition, "target_concept", Value::reference(organization));
    result->definition(number_definition, "number", core::PropertyType::number);
    result->definition(bigint_definition, "bigint", core::PropertyType::bigint);
    result->definition(bonus_definition, "bonus", core::PropertyType::number);
    for (const auto &[name, definition] :
         std::vector<std::pair<std::string, Uuid>>{{"payload", payload_definition},
                                                   {"title", title_definition},
                                                   {"reference", reference_definition},
                                                   {"number", number_definition},
                                                   {"bigint", bigint_definition}}) {
        result->attach(person, name, definition);
    }
    result->attach(manager, "bonus", bonus_definition);
    // Recursive type relationships remain finite identity-based metadata.
    result->attach(organization, "reference", reference_definition);
    result->add(first_instance_id, person, true);
    result->add(derived, manager, true);
    result->add(missing, person, true);
    result->set(first_instance_id, "payload", integer(5));
    result->set(derived, "payload", integer(6));
    result->set(derived, "title", Value::string("manager"));
    return result;
}

struct ReaderFailure : std::runtime_error {
    ReaderFailure() : std::runtime_error("injected raw slot read failure") {}
};

struct Counts {
    unsigned enumerations = 0;
    unsigned ordinary_identities = 0;
    unsigned ordinary_keys = 0;
    unsigned schema_requests = 0;
    std::vector<std::tuple<Uuid, std::string, Key>> ordinary_slots;
    bool fail_next_slot = false;
};

core::ViewIdentity view(core::DatabaseIdentity database, bool pending = false, bool later = false) {
    return {std::move(database),
            core::Version({{id(900), later ? core::ChangeNumber::first().next()
                                           : core::ChangeNumber::first()}}),
            pending ? std::optional(id(901)) : std::nullopt};
}

struct Reader {
    std::shared_ptr<const World> model;
    core::ViewIdentity identity;
    std::shared_ptr<Counts> counts;
    std::shared_ptr<const World> committed_model;
    std::optional<core::ViewIdentity> committed_identity;
    std::optional<std::vector<Uuid>> forced_candidates;

    Uuid concept_of(Uuid instance) const {
        const auto found = model->instances.find(instance);
        if (found == model->instances.end()) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        if (model->ordinary.contains(instance)) {
            ++counts->ordinary_identities;
        }
        return found->second.concept_id;
    }

    std::optional<Value> try_get(Uuid instance, std::string_view name, const Key &key) const {
        if (!model->instances.contains(instance)) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        if (model->ordinary.contains(instance)) {
            counts->ordinary_slots.emplace_back(instance, std::string(name), key);
            if (std::exchange(counts->fail_next_slot, false)) {
                throw ReaderFailure();
            }
        }
        const auto &values = model->instances.at(instance).values;
        const auto found = values.find({std::string(name), key});
        return found == values.end() ? std::nullopt : std::optional(found->second);
    }

    std::vector<Key> keys(Uuid instance, std::string_view name) const {
        if (!model->instances.contains(instance)) {
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
        if (model->ordinary.contains(instance)) {
            ++counts->ordinary_keys;
        }
        std::vector<Key> result;
        for (const auto &[slot, value] : model->instances.at(instance).values) {
            static_cast<void>(value);
            if (slot.first == name) {
                result.push_back(slot.second);
            }
        }
        return result;
    }

    std::vector<Uuid> instances_of(Uuid concept_id) const {
        ++counts->enumerations;
        if (forced_candidates) {
            return *forced_candidates;
        }
        std::vector<Uuid> result;
        for (const auto instance : model->order) {
            if (engine::schema::concept_is_a(*this, model->instances.at(instance).concept_id,
                                             concept_id)) {
                result.push_back(instance);
            }
        }
        return result;
    }

    core::ViewIdentity view_identity() const {
        return identity;
    }

    Reader schema_reader() const {
        ++counts->schema_requests;
        return {committed_model ? committed_model : model,
                committed_identity.value_or(identity),
                counts,
                {},
                {},
                {}};
    }
};

Reader reader(std::shared_ptr<const World> model) {
    return {std::move(model),
            view(core::DatabaseIdentity::create()),
            std::make_shared<Counts>(),
            {},
            {},
            {}};
}

struct Guard final : core::ViewGuard {
    bool open = true;
    mutable unsigned checks = 0;

    void check() const override {
        ++checks;
        if (!open) {
            throw core::StateError(core::StateFault::closed_handle);
        }
    }
};

std::shared_ptr<Guard> guard() {
    return std::make_shared<Guard>();
}

std::vector<core::QueryResult> collect(core::InstanceCursor &cursor) {
    std::vector<core::QueryResult> result;
    while (auto row = cursor.next()) {
        result.push_back(std::move(*row));
    }
    require(!cursor.next(), "exhausted query cursor restarted");
    return result;
}

std::vector<Uuid> identities(const std::vector<core::QueryResult> &results) {
    std::vector<Uuid> output;
    for (const auto &result : results) {
        output.push_back(result.instance_uuid());
    }
    return output;
}

std::vector<Uuid> run(Reader source, std::optional<Condition> condition) {
    auto cursor =
        engine::make_query_cursor(std::move(source), person, std::move(condition), guard());
    return identities(collect(cursor));
}

Condition equals(std::string property, Value value) {
    return Conditions::leaf(std::move(property), Conditions::equals(std::move(value)));
}

void direct_shared_ast_handles_independent_any_entries_and_exact_keys() {
    auto model = world();
    model->set(first_instance_id, "payload", Key::text("left"), integer(2));
    model->set(first_instance_id, "payload", Key::text("right"), integer(3));
    model->set(derived, "payload", integer(2)); // Single value is not any entry.
    const auto both = Conditions::all_of(
        {Conditions::leaf("payload", Conditions::any_entry(), Conditions::equals(integer(2))),
         Conditions::leaf("payload", Conditions::any_entry(), Conditions::equals(integer(3)))});
    auto source = reader(model);
    require(run(source, both) == std::vector{first_instance_id},
            "any-entry leaves incorrectly share an entry or use the single slot");
    require(run(source, Conditions::leaf("payload", Conditions::entry(Key::text("left")),
                                         Conditions::equals(integer(2)))) ==
                std::vector{first_instance_id},
            "entry look searched a different slot");
    model->set(derived, "payload", Key::flag(false), integer(3));
    model->set(derived, "payload", Key::index(core::NumericCodec::position(0)), integer(4));
    require(run(source, Conditions::leaf("payload", Conditions::entry(Key::flag(false)),
                                         Conditions::equals(integer(3)))) == std::vector{derived},
            "boolean entry key was confused with integer zero");
    require(run(source, Conditions::leaf(
                            "payload", Conditions::entry(Key::integer(core::BigInt::from_int64(0))),
                            Conditions::equals(integer(4)))) == std::vector{derived},
            "canonical integer entry key did not select position zero");
    refuses<core::ValueError>(core::ValueFault::no_entry_key,
                              [&] { static_cast<void>(Conditions::entry(Key::none())); });
}

void raw_absence_defaults_nulls_and_empty_boolean_nodes_keep_query_semantics() {
    auto model = world();
    model->set(first_instance_id, "payload", Value::null());
    model->set(derived, "payload", Value::null_reference());
    auto source = reader(model);
    require(run(source, equals("payload", Value::null())) == std::vector{first_instance_id},
            "explicit null lost its identity");
    require(run(source, equals("payload", Value::null_reference())) == std::vector{derived},
            "null reference became explicit null");
    require(run(source, equals("title", Value::string("fallback"))).empty(),
            "default replaced an absent raw value");
    require(run(source, Conditions::negation(Conditions::leaf("title", Conditions::exists()))) ==
                std::vector{first_instance_id, missing},
            "negated existence did not include raw absence");
    require(run(source, Conditions::negation(equals("payload", integer(5)))) ==
                std::vector{first_instance_id, derived, missing},
            "negation did not include a missing value");
    require(run(source, Conditions::all_of({})) == std::vector{first_instance_id, derived, missing},
            "empty conjunction is not true");
    require(run(source, Conditions::any_of({})).empty(), "empty disjunction is not false");
    require(
        run(source, Conditions::leaf("payload", Conditions::in_range(std::nullopt, std::nullopt)))
            .empty(),
        "null, reference or absence entered an unbounded range");
}

void query_uses_exact_cross_numeric_comparison_without_narrowing() {
    auto model = world();
    model->set(first_instance_id, "payload", integer(5));
    model->set(derived, "payload", Value::bigint(core::BigInt::from_int64(5)));
    model->set(missing, "payload", Value::real(5.0));
    auto source = reader(model);
    require(run(source, equals("payload", Value::real(5.0))) ==
                std::vector{first_instance_id, derived, missing},
            "shared evaluator lost cross-numeric equality");
    const auto large = core::BigInt::from_int64(9007199254740993LL);
    model->set(first_instance_id, "payload", Value::bigint(large));
    model->set(derived, "payload", Value::real(9007199254740992.0));
    require(run(source, equals("payload", Value::bigint(large))) == std::vector{first_instance_id},
            "numeric comparison rounded away a significant bit");
    require(run(source, Conditions::leaf(
                            "payload", Conditions::in_range(Conditions::exclusive(integer(4)),
                                                            Conditions::inclusive(integer(5))))) ==
                std::vector{missing},
            "range inclusions or exact numeric comparison changed");
}

void all_invalid_leaves_are_refused_before_candidates_are_enumerated() {
    auto source = reader(world());
    const std::vector<Condition> invalid{
        Conditions::any_of({Conditions::all_of({}), equals("undefined", integer(1))}),
        Conditions::all_of({Conditions::any_of({}), equals("title", integer(1))}),
        Conditions::negation(Conditions::all_of({equals("title", integer(1))})),
        Conditions::leaf(
            "number",
            Conditions::in_range(Conditions::inclusive(Value::string("wrong")), std::nullopt)),
        equals("bigint", integer(1))};
    for (const auto &condition : invalid) {
        refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
            static_cast<void>(engine::make_query_cursor(source, person, condition, guard()));
        });
        require(source.counts->enumerations == 0 && source.counts->ordinary_identities == 0 &&
                    source.counts->ordinary_slots.empty() && source.counts->ordinary_keys == 0,
                "invalid condition read an instance or enumerated candidates");
    }
    refuses<core::ValueError>(core::ValueFault::unordered_condition_range, [&] {
        static_cast<void>(engine::make_query_cursor(
            source, person,
            Conditions::leaf("reference", Conditions::in_range(std::nullopt, std::nullopt)),
            guard()));
    });
    require(source.counts->enumerations == 0, "reference-range refusal happened after scanning");
    refuses<core::ValueError>(core::ValueFault::wrong_value_kind, [&] {
        static_cast<void>(
            engine::make_query_cursor(source, first_instance_id, std::nullopt, guard()));
    });
}

const core::PropertyDefinition &definition(const core::ConceptDescriptor &descriptor,
                                           std::string_view name) {
    const auto found = std::ranges::find_if(
        descriptor.properties, [&](const auto &property) { return property.name == name; });
    require(found != descriptor.properties.end(),
            "descriptor omitted a required inherited definition");
    return *found;
}

void descriptors_are_complete_deduplicated_and_do_not_gather_instance_properties() {
    auto model = world();
    model->set(person, "python_name", Value::string("PersonClass"));
    model->set(title_definition, "python_name", Value::string("caption"));
    model->set(title_definition, "shape", Value::string("scalar"));
    model->set(title_definition, "element_type", Value::string("element metadata"));
    model->set(title_definition, "value_type", Value::string("value metadata"));
    // A duplicated candidate is ignored without changing the creation order.
    model->order.push_back(first_instance_id);
    auto source = reader(model);
    auto cursor = engine::make_query_cursor(source, person, std::nullopt, guard());
    require(source.counts->ordinary_slots.empty() && source.counts->ordinary_keys == 0,
            "preparing descriptors gathered ordinary object properties");
    const auto results = collect(cursor);
    require(identities(results) == std::vector{first_instance_id, derived, missing},
            "listing order or candidate deduplication changed");
    require(results[1].concept_uuid() == manager,
            "result replaced its actual derived concept with the queried base");
    const auto &metadata = results[0].metadata();
    require(metadata.concepts().size() == 3 && metadata.concept_descriptor(person) &&
                metadata.concept_descriptor(manager) && metadata.concept_descriptor(organization),
            "complete recursive schema graph was not captured before results escaped");
    const auto *child = metadata.concept_descriptor(manager);
    require(child->extends == std::vector{person} &&
                definition(*child, "title").default_value == Value::string("fallback") &&
                definition(*child, "bonus").type == core::PropertyType::number,
            "derived schema metadata was incomplete");
    require(&results[0].metadata() == &results[1].metadata(),
            "results duplicated the query metadata graph");
    const auto &typed_title = definition(*child, "title");
    require(metadata.concept_descriptor(person)->python_name == "PersonClass" &&
                typed_title.python_name == "caption" && typed_title.shape == "scalar" &&
                typed_title.element_type == "element metadata" &&
                typed_title.value_type == "value metadata",
            "stored class/property materialization metadata was omitted");
    require(source.counts->ordinary_slots.empty(),
            "condition-free query eagerly gathered instance values");
}

void matching_pending_and_committed_schema_views_remain_separate() {
    auto committed = world();
    auto pending = std::make_shared<World>(*committed);
    pending->set(title_definition, "property_type", Value::string("number"));
    pending->set(title_definition, "default", integer(17));
    pending->set(first_instance_id, "title", integer(17));
    auto source = reader(pending);
    source.committed_model = committed;
    source.committed_identity = source.identity;
    source.identity = view(source.identity.database, true);
    auto cursor = engine::make_query_cursor(source, person, equals("title", integer(17)), guard());
    const auto result = cursor.next();
    require(result && result->instance_uuid() == first_instance_id,
            "matching used committed rather than pending schema/values");
    const auto &metadata = result->metadata();
    require(metadata.matching_view() == source.identity &&
                metadata.schema_view() == *source.committed_identity,
            "matching and class-schema view identities were conflated");
    require(definition(*metadata.concept_descriptor(person), "title").type ==
                    core::PropertyType::string &&
                definition(*metadata.concept_descriptor(person), "title").default_value ==
                    Value::string("fallback"),
            "pending schema leaked into committed class descriptors");
    require(source.counts->schema_requests == 1,
            "convenience entry point did not capture its schema reader once");
    for (const auto &slot : source.counts->ordinary_slots) {
        require(std::get<1>(slot) == "title" && std::get<2>(slot).is_none(),
                "predicate read an unrelated ordinary slot");
    }
}

void pending_only_concept_is_reported_without_hiding_the_match() {
    auto committed = world();
    auto pending = std::make_shared<World>(*committed);
    const auto new_concept = id(4), new_definition = id(109), new_instance = id(204);
    pending->concept_type(new_concept, "Pending");
    pending->extend(new_concept, person);
    pending->definition(new_definition, "new", core::PropertyType::string);
    pending->attach(new_concept, "new", new_definition);
    pending->add(new_instance, new_concept, true);
    pending->set(new_instance, "payload", integer(99));
    pending->set(new_instance, "new", Value::string("pending"));
    auto source = reader(pending);
    source.committed_model = committed;
    source.committed_identity = source.identity;
    source.identity = view(source.identity.database, true);
    auto base = engine::make_query_cursor(source, person, equals("payload", integer(99)), guard());
    const auto result = base.next();
    require(result && result->instance_uuid() == new_instance &&
                result->concept_uuid() == new_concept &&
                result->schema_availability() == core::SchemaAvailability::absent &&
                !result->metadata().concept_descriptor(new_concept),
            "pending-only actual concept was hidden or mislabeled");
    auto direct = engine::make_query_cursor(source, new_concept,
                                            equals("new", Value::string("pending")), guard());
    require(direct.next()->schema_availability() == core::SchemaAvailability::absent,
            "pending query target required a committed descriptor");
    auto all = engine::make_query_cursor(source, person, std::nullopt, guard());
    require(identities(collect(all)) ==
                std::vector{first_instance_id, derived, missing, new_instance},
            "pending creation was not last in captured listing order");
}

void captured_queries_and_retained_results_own_their_pins() {
    std::optional<core::QueryResult> retained;
    std::weak_ptr<const World> pinned;
    {
        auto source = reader(world());
        pinned = source.model;
        auto cursor =
            engine::make_query_cursor(source, person, equals("payload", integer(5)), guard());
        auto later = std::make_shared<World>(*source.model);
        later->set(first_instance_id, "payload", integer(6));
        later->set(derived, "payload", integer(5));
        later->set(person, "name", Value::string("LaterName"));
        source.model = later;
        source.identity = view(source.identity.database, false, true);
        retained = cursor.next();
        require(retained && retained->instance_uuid() == first_instance_id && !cursor.next(),
                "later publication retargeted captured matching");
    }
    require(!pinned.expired(), "retained result did not own captured reader pins");
    require(retained->metadata().concept_descriptor(person)->name == "Person",
            "retained schema descriptor changed with live state");
    require(retained->metadata().matching_view().version.layers().front().change ==
                core::ChangeNumber::first(),
            "retained query identity changed with a live handle");
    retained.reset();
    require(pinned.expired(), "query retained a storage pin after its last result/cursor died");
}

void guard_checks_cover_construction_iteration_and_retained_results() {
    auto source = reader(world());
    auto session = guard();
    session->open = false;
    refuses<core::StateError>(core::StateFault::closed_handle, [&] {
        static_cast<void>(engine::make_query_cursor(source, person, std::nullopt, session));
    });
    require(source.counts->enumerations == 0, "closed query enumerated instances");
    session->open = true;
    auto cursor = engine::make_query_cursor(source, person, std::nullopt, session);
    const auto retained = cursor.next();
    session->open = false;
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { static_cast<void>(cursor.next()); });
    refuses<core::StateError>(core::StateFault::closed_handle,
                              [&] { static_cast<void>(retained->instance_uuid()); });
    refuses<core::StateError>(core::StateFault::no_provider, [&] {
        static_cast<void>(engine::make_query_cursor(source, person, std::nullopt, {}));
    });
}

void view_and_metadata_inconsistencies_are_refused_before_results_escape() {
    auto source = reader(world());
    auto foreign_schema = reader(source.model);
    refuses<core::StateError>(core::StateFault::invalid_cursor, [&] {
        static_cast<void>(
            engine::make_query_cursor(source, foreign_schema, person, std::nullopt, guard()));
    });
    require(source.counts->enumerations == 0, "foreign schema view was accepted until scanning");
    auto pending_schema = source;
    pending_schema.identity = view(source.identity.database, true);
    refuses<core::StateError>(core::StateFault::invalid_cursor, [&] {
        static_cast<void>(
            engine::make_query_cursor(source, pending_schema, person, std::nullopt, guard()));
    });
    auto corrupt = std::make_shared<World>(*source.model);
    corrupt->set(manager, "extends", Key::text(person.text()), Value::reference(id(65500)));
    auto corrupt_source = reader(corrupt);
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        static_cast<void>(engine::make_query_cursor(corrupt_source, person, std::nullopt, guard()));
    });
    auto other = std::make_shared<World>(*source.model);
    other->add(id(300), organization, true);
    auto wrong_candidates = reader(other);
    wrong_candidates.forced_candidates = std::vector{id(300)};
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        static_cast<void>(
            engine::make_query_cursor(wrong_candidates, person, std::nullopt, guard()));
    });
}

void predicate_read_failure_is_not_masked_or_consumed() {
    auto source = reader(world());
    auto cursor = engine::make_query_cursor(source, person, equals("payload", integer(5)), guard());
    source.counts->fail_next_slot = true;
    bool failed = false;
    try {
        static_cast<void>(cursor.next());
    } catch (const ReaderFailure &) {
        failed = true;
    }
    require(failed, "raw reader error was hidden or translated");
    require(cursor.next()->instance_uuid() == first_instance_id && !cursor.next(),
            "reader failure consumed or duplicated a query candidate");
}

void ordered_cursor_keeps_derived_metadata_and_requires_complete_keys() {
    auto model = world();
    model->set(first_instance_id, "number", integer(3));
    model->set(derived, "number", Value::real(3.0));
    auto source = reader(model);
    const core::QueryOrder order{{"number", core::SortDirection::descending}};
    auto cursor = engine::make_query_cursor(source, source, person, std::nullopt, guard(), order);
    require(source.counts->ordinary_slots.empty(), "ordered cursor read keys before iteration");
    const auto results = collect(cursor);
    require(identities(results) == std::vector{first_instance_id, derived, missing},
            "numeric ties or missing-key placement changed");
    require(results[1].concept_uuid() == manager &&
                results[1].metadata().concept_descriptor(manager),
            "ordered cursor dropped derived class metadata");

    auto incomplete = engine::make_query_cursor(source, source, person, std::nullopt, guard(), order);
    source.counts->fail_next_slot = true;
    bool failed = false;
    try {
        static_cast<void>(incomplete.next());
    } catch (const ReaderFailure &) {
        failed = true;
    }
    require(failed, "ordered cursor returned a result with incomplete keys");
    refuses<core::StateError>(core::StateFault::invalid_cursor,
                              [&] { static_cast<void>(incomplete.next()); });
}
} // namespace

int main() {
    try {
        direct_shared_ast_handles_independent_any_entries_and_exact_keys();
        raw_absence_defaults_nulls_and_empty_boolean_nodes_keep_query_semantics();
        query_uses_exact_cross_numeric_comparison_without_narrowing();
        all_invalid_leaves_are_refused_before_candidates_are_enumerated();
        descriptors_are_complete_deduplicated_and_do_not_gather_instance_properties();
        matching_pending_and_committed_schema_views_remain_separate();
        pending_only_concept_is_reported_without_hiding_the_match();
        captured_queries_and_retained_results_own_their_pins();
        guard_checks_cover_construction_iteration_and_retained_results();
        view_and_metadata_inconsistencies_are_refused_before_results_escape();
        predicate_read_failure_is_not_masked_or_consumed();
        ordered_cursor_keeps_derived_metadata_and_requires_complete_keys();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
