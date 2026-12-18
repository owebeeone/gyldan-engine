// First-build query fallback: one captured reader, the Core/Query AST, and raw
// slot reads. Indexes may later change candidate selection without this API.
#pragma once

#include <algorithm>
#include <compare>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include <gyldan/base/error.h>
#include <gyldan/core/condition.h>
#include <gyldan/core/cursor.h>
#include <gyldan/core/query_order.h>
#include <gyldan/engine/schema.h>

namespace gyldan::engine {
namespace query_detail {

enum class OrderFamily { number, text, boolean, bytes };

inline std::optional<OrderFamily> order_family(core::PropertyType type) {
    switch (core::storage_type(type)) {
    case core::PropertyType::number:
    case core::PropertyType::bigint: return OrderFamily::number;
    case core::PropertyType::string: return OrderFamily::text;
    case core::PropertyType::boolean: return OrderFamily::boolean;
    case core::PropertyType::bytes:
        return OrderFamily::bytes;
    default: return std::nullopt;
    }
}

struct OrderType {
    OrderFamily family;
    bool list;

    bool operator==(const OrderType &) const = default;
};

struct OrderField {
    core::SortTerm term;
    OrderType type;
};

template <class Reader>
std::vector<OrderField> validate_order(const Reader &reader, core::Uuid concept_id,
                                       core::QueryOrder order) {
    const auto invalid = [] { return core::ValueError(core::ValueFault::invalid_query_order); };
    const auto field = [&](core::Uuid owner, const core::SortTerm &term) {
        const auto definition = schema::property_definition(reader, owner, term.property);
        if (!definition ||
            (definition->shape && *definition->shape != "scalar" && *definition->shape != "list")) {
            throw invalid();
        }
        const bool list = definition->shape == "list";
        auto type = definition->type;
        if (list) {
            try {
                type = schema::entry_type(*definition);
            } catch (const core::ValueError &) {
                throw invalid();
            }
        }
        const auto family = order_family(type);
        if (!family) {
            throw invalid();
        }
        return OrderType{*family, list};
    };
    std::vector<OrderField> fields;
    if (order.empty()) {
        return fields;
    }
    fields.reserve(order.size());
    for (auto &term : order) {
        if (term.property.empty() || term.property.find('\0') != std::string::npos ||
            (term.direction != core::SortDirection::ascending &&
             term.direction != core::SortDirection::descending) ||
            (term.missing != core::MissingPlacement::first &&
             term.missing != core::MissingPlacement::last)) {
            throw invalid();
        }
        const auto type = field(concept_id, term);
        fields.push_back({std::move(term), type});
    }
    for (const auto derived_concept : reader.instances_of(core::builtins::concept_id)) {
        if (derived_concept == concept_id ||
            reader.concept_of(derived_concept) != core::builtins::concept_id ||
            !schema::concept_is_a(reader, derived_concept, concept_id)) {
            continue;
        }
        for (const auto &item : fields) {
            if (field(derived_concept, item.term) != item.type) {
                throw invalid();
            }
        }
    }
    return fields;
}

template <class Reader>
void validate_condition(const Reader &reader, core::Uuid concept_id,
                        const std::optional<core::Condition> &condition) {
    // This touches only concept/definition objects, never candidate instances.
    schema::detail::require_concept(reader, concept_id);
    if (!condition) {
        return;
    }
    std::vector<const core::Condition *> pending{&*condition};
    while (!pending.empty()) {
        const auto &current = *pending.back();
        pending.pop_back();
        if (current.kind() != core::ConditionKind::leaf) {
            for (auto part = current.parts().rbegin(); part != current.parts().rend(); ++part) {
                pending.push_back(&*part);
            }
            continue;
        }
        const auto definition = schema::property_definition(reader, concept_id, current.property());
        if (!definition) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        const auto &test = current.test();
        if (test.kind() == core::TestKind::substring) {
            const auto look = current.look().kind();
            auto type = definition->type;
            if (look == core::LookKind::entry &&
                (definition->shape == "list" || definition->shape == "map")) {
                type = schema::entry_type(*definition);
            } else if (look != core::LookKind::single_value ||
                       (definition->shape && *definition->shape != "scalar")) {
                throw core::ValueError(core::ValueFault::invalid_condition);
            }
            if (type != core::PropertyType::unknown &&
                core::storage_type(type) != test.values().front().type()) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
            continue;
        }
        const auto check_value = [&](const core::Value &value) {
            if (definition->type != core::PropertyType::unknown &&
                core::storage_type(definition->type) != value.type()) {
                throw core::ValueError(core::ValueFault::wrong_value_kind);
            }
        };
        for (const auto &value : test.values()) {
            check_value(value);
        }
        if (test.kind() == core::TestKind::in_range) {
            if (definition->type == core::PropertyType::concept_instance) {
                throw core::ValueError(core::ValueFault::unordered_condition_range);
            }
            for (const auto *bound : {&test.lower(), &test.upper()}) {
                if (*bound) {
                    check_value((*bound)->value);
                    if (!core::QueryBinding::ordered((*bound)->value)) {
                        throw core::ValueError(core::ValueFault::unordered_condition_range);
                    }
                }
            }
        }
    }
}

template <class Reader> class InstanceReader {
  public:
    InstanceReader(const Reader &reader, core::Uuid instance)
        : reader_(reader), instance_(instance) {}

    const core::Value *single(std::string_view property) const {
        value_ = reader_.try_get(instance_, property, core::Key::none());
        return value_ ? &*value_ : nullptr;
    }

    const core::Value *entry(std::string_view property, const core::Key &key) const {
        value_ = reader_.try_get(instance_, property, key);
        return value_ ? &*value_ : nullptr;
    }

    template <class Predicate>
    bool any_entry(std::string_view property, const Predicate &predicate) const {
        for (const auto &key : reader_.keys(instance_, property)) {
            if (key.is_none()) {
                continue;
            }
            const auto value = reader_.try_get(instance_, property, key);
            if (value && predicate(*value)) {
                return true;
            }
        }
        return false;
    }

  private:
    const Reader &reader_;
    core::Uuid instance_;
    mutable std::optional<core::Value> value_;
};

template <class Reader> bool has_concept(const Reader &reader, core::Uuid id) {
    core::Uuid kind;
    try {
        kind = reader.concept_of(id);
    } catch (const core::KeyError &error) {
        if (error.reason() == core::KeyFault::unknown_instance ||
            error.reason() == core::KeyFault::unknown_concept) {
            return false;
        }
        throw;
    }
    if (kind != core::builtins::concept_id) {
        throw base::Damaged(base::Damage::invalid_value, "query concept identity");
    }
    return true;
}

template <class SchemaReader> class Descriptors {
  public:
    explicit Descriptors(const SchemaReader &schema) : schema_(schema) {}

    bool add(core::Uuid id) {
        if (!has_concept(schema_, id)) {
            return false;
        }
        if (!seen_.insert(id).second) {
            return true;
        }
        pending_.push_back(id);
        return true;
    }

    std::vector<core::ConceptDescriptor> finish() {
        // A queue rather than recursive expansion permits recursive reference
        // target types. Inheritance cycles are refused by schema/QueryMetadata.
        for (std::size_t i = 0; i != pending_.size(); ++i) {
            const auto id = pending_[i];
            const auto name = schema_.try_get(id, "name", core::Key::none());
            if (!name || !name->is_string() || name->as_string().empty()) {
                throw base::Damaged(base::Damage::invalid_value, "query concept name");
            }
            auto parents = schema::detail::parents(schema_, id);
            auto properties = schema::all_property_definitions(schema_, id);
            for (const auto parent : parents) {
                require_reached(parent);
            }
            for (const auto &property : properties) {
                if (property.target_concept) {
                    require_reached(*property.target_concept);
                }
            }
            std::optional<std::string> python_name;
            if (const auto value = schema_.try_get(id, "python_name", core::Key::none())) {
                if (!value->is_string()) {
                    throw base::Damaged(base::Damage::invalid_value, "concept Python name");
                }
                python_name = value->as_string();
            }
            result_.push_back({id, name->as_string(), std::move(parents), std::move(properties),
                               std::move(python_name)});
        }
        return std::move(result_);
    }

  private:
    void require_reached(core::Uuid id) {
        if (!add(id)) {
            throw base::Damaged(base::Damage::missing, "query schema reference");
        }
    }

    const SchemaReader &schema_;
    std::set<core::Uuid> seen_;
    std::vector<core::Uuid> pending_;
    std::vector<core::ConceptDescriptor> result_;
};

template <class Reader, class SchemaReader> struct Context {
    Reader matching;
    SchemaReader schema;
};

template <class Context> class PinnedGuard final : public core::ViewGuard {
  public:
    PinnedGuard(std::shared_ptr<const Context> context,
                std::shared_ptr<const core::ViewGuard> guard)
        : context_(std::move(context)), guard_(std::move(guard)) {}

    void check() const override {
        guard_->check();
    }

  private:
    // Results retain reader/storage ownership as well as the finite descriptors.
    std::shared_ptr<const Context> context_;
    std::shared_ptr<const core::ViewGuard> guard_;
};

struct Candidate {
    core::Uuid instance;
    core::Uuid concept_id;
    core::SchemaAvailability schema;
    bool migration_aware;
};

template <class Context> class Provider final : public core::CursorProvider {
  public:
    Provider(std::shared_ptr<const Context> context, std::optional<core::Condition> condition,
             std::vector<Candidate> candidates, std::shared_ptr<const core::QueryMetadata> metadata,
             std::vector<OrderField> order)
        : context_(std::move(context)), condition_(std::move(condition)),
          candidates_(std::move(candidates)), metadata_(std::move(metadata)),
          order_(std::move(order)) {}

    std::optional<core::QueryResult> next() override {
        metadata_->check();
        if (!order_.empty()) {
            if (!prepared_) {
                if (attempted_) {
                    throw core::StateError(core::StateFault::invalid_cursor);
                }
                attempted_ = true;
                prepare_ordered();
                prepared_ = true;
            }
            return next_ == candidates_.size() ? std::nullopt
                                                : std::optional(result(candidates_[next_++]));
        }
        while (next_ != candidates_.size()) {
            const auto &candidate = candidates_[next_];
            const bool matched = matches(candidate);
            // A reader failure leaves this candidate unconsumed.
            ++next_;
            if (matched) {
                return result(candidate);
            }
        }
        return std::nullopt;
    }

  private:
    bool matches(const Candidate &candidate) const {
        if constexpr (requires { context_->matching.materialize(candidate.instance); }) {
            context_->matching.materialize(candidate.instance);
        }
        return !condition_ ||
               core::evaluate_condition(*condition_,
                                        InstanceReader(context_->matching, candidate.instance));
    }

    core::QueryResult result(const Candidate &candidate) const {
        return {candidate.instance, candidate.concept_id, candidate.schema, metadata_,
                candidate.migration_aware};
    }

    using OrderValues = std::vector<core::Value>;
    using OrderValue = std::variant<std::monostate, core::Value, OrderValues>;

    struct Ranked {
        Candidate candidate;
        std::vector<OrderValue> values;
    };

    OrderValue order_value(core::Uuid instance, const OrderField &field) const {
        const auto &reader = context_->matching;
        const auto &property = field.term.property;
        const auto get = [&](const core::Key &key) {
            auto value = reader.try_get(instance, property, key);
            if (value && (value->is_null() || core::QueryBinding::is_nan(*value))) {
                value.reset();
            }
            if (value && order_family(value->type()) != field.type.family) {
                throw core::ValueError(core::ValueFault::invalid_query_order);
            }
            return value;
        };
        if (!field.type.list) {
            auto value = get(core::Key::none());
            return value ? OrderValue(std::move(*value)) : OrderValue{};
        }
        auto keys = reader.keys(instance, property);
        if (keys.empty()) {
            return {};
        }
        std::sort(keys.begin(), keys.end());
        OrderValues values;
        values.reserve(keys.size());
        for (const auto &key : keys) {
            if (key.kind() != core::KeyKind::integer ||
                key.as_integer().sign() == bigint::Sign::negative) {
                throw core::ValueError(core::ValueFault::invalid_query_order);
            }
            auto value = get(key);
            if (!value) {
                return {};
            }
            values.push_back(std::move(*value));
        }
        return OrderValue(std::move(values));
    }

    static std::partial_ordering compare_present(const OrderValue &left, const OrderValue &right) {
        if (const auto *scalar = std::get_if<core::Value>(&left)) {
            return core::QueryBinding::compare(*scalar, std::get<core::Value>(right));
        }
        const auto &a = std::get<OrderValues>(left);
        const auto &b = std::get<OrderValues>(right);
        return std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end(),
                                                      core::QueryBinding::compare);
    }

    void prepare_ordered() {
        std::vector<Ranked> ranked;
        for (const auto &candidate : candidates_) {
            metadata_->check();
            if (!matches(candidate)) {
                continue;
            }
            Ranked row{candidate, {}};
            row.values.reserve(order_.size());
            for (const auto &field : order_) {
                row.values.push_back(order_value(candidate.instance, field));
            }
            ranked.push_back(std::move(row));
        }
        std::sort(ranked.begin(), ranked.end(), [&](const Ranked &a, const Ranked &b) {
            for (std::size_t index = 0; index != order_.size(); ++index) {
                const auto &left = a.values[index];
                const auto &right = b.values[index];
                const auto &term = order_[index].term;
                const bool left_missing = std::holds_alternative<std::monostate>(left);
                const bool right_missing = std::holds_alternative<std::monostate>(right);
                if (left_missing || right_missing) {
                    if (left_missing != right_missing) {
                        return left_missing == (term.missing == core::MissingPlacement::first);
                    }
                    continue;
                }
                const auto compared = compare_present(left, right);
                if (compared != 0) {
                    return term.direction == core::SortDirection::ascending ? compared < 0
                                                                            : compared > 0;
                }
            }
            return a.candidate.instance < b.candidate.instance;
        });
        candidates_.clear();
        for (auto &row : ranked) {
            candidates_.push_back(std::move(row.candidate));
        }
        metadata_->check();
    }

    std::shared_ptr<const Context> context_;
    std::optional<core::Condition> condition_;
    std::vector<Candidate> candidates_;
    std::shared_ptr<const core::QueryMetadata> metadata_;
    std::vector<OrderField> order_;
    bool attempted_ = false;
    bool prepared_ = false;
    std::size_t next_ = 0;
};
} // namespace query_detail

// Readers are already captured owning/pinned values; no method consults a live
// current transaction. Both supply concept_of, try_get, keys (schema.h's reader
// protocol), and view_identity() -> core::ViewIdentity. Matching additionally
// supplies instances_of(concept) -> an ordered vector<Uuid>, covering derived
// concepts and pending creations. Its order is the provider's creation/listing
// order; deduplication here preserves the first occurrence. The schema reader
// is the permitted committed class-schema view, even if matching sees pending
// values/schema. No default is substituted for an absent raw slot.
//
// Every condition leaf is validated against matching schema BEFORE candidate
// enumeration or instance identity/value reads. Actual derived concepts and a
// complete, deduplicated committed descriptor graph are captured before the
// cursor escapes. Descriptor properties include inherited definitions. Schema
// reference targets use IDs and a finite graph, never referenced object values.
// A pending-only actual concept remains a match with schema explicitly absent.
// Predicate evaluation is lazy, direct over the shared AST, and only reads slots
// selected by the condition. Results retain pins through their metadata guard.
template <class Reader, class SchemaReader>
core::InstanceCursor make_query_cursor(Reader reader, SchemaReader schema_reader,
                                       core::Uuid concept_id,
                                       std::optional<core::Condition> condition,
                                       std::shared_ptr<const core::ViewGuard> guard,
                                       core::QueryOrder order = {}) {
    if (!guard) {
        throw core::StateError(core::StateFault::no_provider);
    }
    guard->check();
    using Context = query_detail::Context<Reader, SchemaReader>;
    auto context =
        std::make_shared<const Context>(Context{std::move(reader), std::move(schema_reader)});
    core::with_query_errors(
        [&] { query_detail::validate_condition(context->matching, concept_id, condition); });
    auto fields = query_detail::validate_order(context->matching, concept_id, std::move(order));
    const auto matching_view = context->matching.view_identity();
    const auto schema_view = context->schema.view_identity();
    if (matching_view.database != schema_view.database || schema_view.pending_revision) {
        throw core::StateError(core::StateFault::invalid_cursor);
    }
    query_detail::Descriptors descriptors(context->schema);
    static_cast<void>(descriptors.add(concept_id));
    std::set<core::Uuid> seen;
    std::map<core::Uuid, core::SchemaAvailability> classes;
    std::vector<query_detail::Candidate> candidates;
    for (const auto instance : context->matching.instances_of(concept_id)) {
        if (!seen.insert(instance).second) {
            continue;
        }
        const auto actual = context->matching.concept_of(instance);
        auto found = classes.find(actual);
        if (found == classes.end()) {
            if (!schema::concept_is_a(context->matching, actual, concept_id)) {
                throw base::Damaged(base::Damage::inconsistent, "query candidate concept");
            }
            const auto availability = descriptors.add(actual) ? core::SchemaAvailability::available
                                                              : core::SchemaAvailability::absent;
            found = classes.emplace(actual, availability).first;
        }
        const auto migration_aware = [&] {
            if constexpr (requires { context->matching.migration_aware(actual); }) {
                return context->matching.migration_aware(actual);
            } else {
                return false;
            }
        }();
        candidates.push_back({instance, actual, found->second, migration_aware});
    }
    auto metadata_guard =
        std::make_shared<const query_detail::PinnedGuard<Context>>(context, std::move(guard));
    auto metadata = std::make_shared<const core::QueryMetadata>(
        matching_view, schema_view, descriptors.finish(), std::move(metadata_guard));
    return core::InstanceCursor(std::make_unique<query_detail::Provider<Context>>(
        std::move(context), std::move(condition), std::move(candidates), std::move(metadata),
        std::move(fields)));
}

// Identities only: the instances make_query_cursor would return, in the same
// order and after the same condition validation, without capturing the
// descriptor graph or reading each candidate's concept. Graph selections
// (gyldan/core/graph.h) need nothing more.
template <class Reader>
std::vector<core::Uuid> matching_instances(const Reader &reader, core::Uuid concept_id,
                                           const std::optional<core::Condition> &condition,
                                           const std::shared_ptr<const core::ViewGuard> &guard) {
    if (!guard) {
        throw core::StateError(core::StateFault::no_provider);
    }
    guard->check();
    core::with_query_errors(
        [&] { query_detail::validate_condition(reader, concept_id, condition); });
    std::set<core::Uuid> seen;
    std::vector<core::Uuid> found;
    for (const auto instance : reader.instances_of(concept_id)) {
        if (!seen.insert(instance).second) {
            continue;
        }
        if constexpr (requires { reader.materialize(instance); }) {
            reader.materialize(instance);
        }
        if (!condition ||
            core::evaluate_condition(*condition, query_detail::InstanceReader(reader, instance))) {
            found.push_back(instance);
        }
    }
    return found;
}

template <class Reader>
core::InstanceCursor make_query_cursor(Reader reader, core::Uuid concept_id,
                                       std::optional<core::Condition> condition,
                                       std::shared_ptr<const core::ViewGuard> guard) {
    auto schema_reader = reader.schema_reader();
    return make_query_cursor(std::move(reader), std::move(schema_reader), concept_id,
                             std::move(condition), std::move(guard));
}
} // namespace gyldan::engine
