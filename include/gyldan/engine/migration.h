// Read-only migration preparation and detached record assessment.
#pragma once

#include <algorithm>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/core/migration_encoding.h>
#include <gyldan/engine/migration_manifest.h>
#include <gyldan/engine/model_view.h>
#include <gyldan/engine/query.h>
#include <gyldan/engine/schema.h>

namespace gyldan::engine::migration {
namespace encoding = core::migration_encoding;
using core::ConceptDescriptor;
using core::Key;
using core::MigrationOutcome;
using core::MigrationSchemaSnapshot;
using core::PropertyDefinition;
using core::Uuid;
using core::Value;
using Graph = std::vector<ConceptDescriptor>;

inline constexpr std::size_t script_limit = 1024 * 1024;
inline constexpr std::size_t metadata_limit = 4 * 1024 * 1024;
inline constexpr auto migration_concept = Uuid::parse("a9f61e0a-8b79-5df8-b068-10a06b9f4aac");
inline constexpr auto migration_schema_concept =
    Uuid::parse("c786eb11-0858-5841-a29c-1b886245620e");
inline constexpr auto migration_binding_concept =
    Uuid::parse("f0d502b8-cd5b-544f-bd3b-eca20a7b9c19");
inline constexpr auto migration_applied_concept =
    Uuid::parse("80512920-38b5-59ad-b7de-6a6c4a087a14");

struct EndpointIdentity {};

[[noreturn]] inline void invalid() {
    throw core::ValueError(core::ValueFault::invalid_migration);
}

inline void check_size(std::string_view value, std::size_t limit) {
    if (value.size() > limit) {
        throw core::ValueError(core::ValueFault::value_too_large);
    }
}

inline const ConceptDescriptor *descriptor(const Graph &graph, Uuid concept_id) {
    const auto found = std::ranges::find(graph, concept_id, &ConceptDescriptor::concept_id);
    return found == graph.end() ? nullptr : &*found;
}

inline const PropertyDefinition *binding(const ConceptDescriptor *item, std::string_view name) {
    if (!item) {
        return nullptr;
    }
    const auto found = std::ranges::find(item->properties, name, &PropertyDefinition::name);
    return found == item->properties.end() ? nullptr : &*found;
}

inline bool copy_compatible(const PropertyDefinition *source, const PropertyDefinition *target) {
    return source && target && source->definition == target->definition &&
           source->name == target->name && source->type == target->type &&
           source->shape == target->shape && source->element_type == target->element_type &&
           source->value_type == target->value_type &&
           source->target_concept == target->target_concept;
}

// Support ordinary native bindings without shape metadata, which may have
// both a scalar slot and keyed entries. Explicit Python shapes are narrower.
inline bool permits_key(const PropertyDefinition &definition, const Key &key) {
    if (!definition.shape) {
        return true;
    }
    if (*definition.shape == "map") {
        return !key.is_none();
    }
    if (*definition.shape == "list") {
        return key.kind() == core::KeyKind::integer &&
               key.as_integer().sign() != bigint::Sign::negative;
    }
    return key.is_none();
}

inline core::PropertyType entry_type(const PropertyDefinition &definition) {
    if (definition.type != core::PropertyType::unknown || !definition.shape) {
        return definition.type;
    }
    const auto &type =
        *definition.shape == "list" ? definition.element_type : definition.value_type;
    return type ? core::parse_type(*type) : definition.type;
}

inline bool derives_from(const Graph &graph, Uuid actual, Uuid target) {
    std::set<Uuid> seen;
    std::vector<Uuid> pending{actual};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        if (!seen.insert(current).second) {
            continue;
        }
        if (current == target) {
            return true;
        }
        if (const auto *item = descriptor(graph, current)) {
            pending.insert(pending.end(), item->extends.begin(), item->extends.end());
        }
    }
    return false;
}

using InstanceOrigin = std::optional<std::pair<Uuid, Uuid>>;
using ObserveReference = std::function<void(Uuid, const InstanceOrigin &)>;

template <class View>
void validate_value(const View &view, const Graph &graph, const PropertyDefinition &definition,
                    const Key &key, const Value &value, const ObserveReference &observe = {}) {
    if (!permits_key(definition, key)) {
        throw core::ValueError(core::ValueFault::wrong_key_kind);
    }
    const auto type = key.is_none() ? definition.type : entry_type(definition);
    if (type != core::PropertyType::unknown && value.type() != type) {
        throw core::ValueError(core::ValueFault::wrong_value_kind);
    }
    if (value.is_reference() && !value.is_null_reference()) {
        const auto reference = *value.as_reference();
        const auto found = view.instance_origin(reference);
        if (observe) {
            observe(reference, found);
        }
        if (!found || (definition.target_concept &&
                       !derives_from(graph, found->first, *definition.target_concept))) {
            throw core::ValueError(core::ValueFault::wrong_reference_target);
        }
    }
    schema::detail::validate_definition_value(definition, value);
}

template <class View>
void validate_definition(const View &view, const Graph &graph,
                         const PropertyDefinition &definition) {
    core::require_property_name(definition.name);
    if (definition.shape && *definition.shape != "scalar" && *definition.shape != "reference" &&
        *definition.shape != "list" && *definition.shape != "map") {
        invalid();
    }
    if (definition.shape && ((*definition.shape == "reference" &&
                              definition.type != core::PropertyType::concept_instance) ||
                             (*definition.shape == "scalar" &&
                              definition.type == core::PropertyType::concept_instance))) {
        invalid();
    }
    if (definition.element_type) {
        (void)core::parse_type(*definition.element_type);
    }
    if (definition.value_type) {
        (void)core::parse_type(*definition.value_type);
    }
    if (definition.shape && (*definition.shape == "list" || *definition.shape == "map") &&
        entry_type(definition) == core::PropertyType::unknown) {
        invalid();
    }
    if (definition.target_concept &&
        (!descriptor(graph, *definition.target_concept) ||
         (definition.type != core::PropertyType::concept_instance &&
          entry_type(definition) != core::PropertyType::concept_instance))) {
        throw core::ValueError(core::ValueFault::wrong_reference_target);
    }
    if (definition.validator) {
        (void)schema::detail::prepare_validator(*definition.validator, definition.type);
    }
    if (definition.default_value) {
        if (definition.type == core::PropertyType::unknown) {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        validate_value(view, graph, definition, Key::none(), *definition.default_value);
    }
}

template <class View> void check_storage_payload(const View &view, const Value &value) {
    const auto &storage = view.layers().front().storage;
    if constexpr (requires { storage.payload_limit(); }) {
        // A model cell begins with its slot tag. Non-null reference cells
        // store an eight-byte intern ID in place of the logical UUID.
        const auto payload =
            value.is_reference()
                ? base::ByteCount::bytes(value.is_null_reference() ? 1 : 1 + sizeof(base::WireU64))
                : base::ByteCount::bytes(1 + ValueCodec<>::encode(value).size());
        if (payload > storage.payload_limit()) {
            throw ValueTooLarge(payload, storage.payload_limit());
        }
    }
}

template <class Reader>
Graph capture_graph(const Reader &reader, const std::vector<Uuid> &concepts) {
    query_detail::Descriptors<Reader> descriptors(reader);
    for (const auto id : concepts) {
        if (!descriptors.add(id)) {
            throw core::KeyError(core::KeyFault::unknown_concept);
        }
    }
    auto graph = descriptors.finish();
    std::ranges::sort(graph, {}, &ConceptDescriptor::concept_id);
    for (auto &item : graph) {
        std::ranges::sort(item.properties, {}, &PropertyDefinition::name);
    }
    return graph;
}

using SlotAddress = std::tuple<Uuid, std::string, Key>;
using Slots = std::map<SlotAddress, std::optional<Value>>;

struct SchemaEffects {
    std::set<Uuid> definitions;
    Slots slots;
    std::set<std::string> changed_names;
    std::set<Uuid> concepts;
};

// An ordinary schema delta over one layer of a pinned Version. In an overlay,
// slots resolved in closer layers (including tombstones) keep precedence.
template <class View> class CandidateSchema {
  public:
    CandidateSchema(const View &view, Uuid publisher, const SchemaEffects &effects)
        : view_(view), publisher_(publisher), effects_(effects) {}

    Uuid concept_of(Uuid record) const {
        if (effects_.definitions.contains(record)) {
            return core::builtins::property_id;
        }
        if (effects_.concepts.contains(record)) {
            return core::builtins::concept_id;
        }
        return view_.concept_of(record);
    }

    std::optional<Value> try_get(Uuid record, std::string_view property, const Key &key) const {
        const auto current = view_.resolve_slot(record, property, key);
        const auto changed = effects_.slots.find({record, std::string(property), key});
        if (changed == effects_.slots.end() || shadows(current.layer)) {
            return current.value;
        }
        return changed->second;
    }

    std::vector<Key> keys(Uuid record, std::string_view property) const {
        auto result = effects_.definitions.contains(record) || effects_.concepts.contains(record)
                          ? std::vector<Key>{}
                          : view_.keys(record, property);
        auto next = effects_.slots.lower_bound({record, std::string(property), Key::none()});
        while (next != effects_.slots.end()) {
            const auto &[instance, name, key] = next->first;
            if (instance != record || name != property) {
                break;
            }
            if (!key.is_none() && !shadows(view_.resolve_slot(record, property, key).layer)) {
                std::erase(result, key);
                if (next->second) {
                    result.push_back(key);
                }
            }
            ++next;
        }
        std::ranges::sort(result);
        return result;
    }

  private:
    bool shadows(std::optional<Uuid> origin) const {
        for (const auto &layer : view_.layers()) {
            if (layer.handle == publisher_) {
                return false;
            }
            if (origin == layer.handle) {
                return true;
            }
        }
        invalid();
    }

    const View &view_;
    Uuid publisher_;
    const SchemaEffects &effects_;
};

inline void normalize_ids(std::vector<Uuid> &ids) {
    std::ranges::sort(ids);
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
        invalid();
    }
}

template <class View>
SchemaEffects schema_effects(const View &source, const Graph &graph,
                             const ConceptDescriptor &target) {
    const auto *old = descriptor(graph, target.concept_id);
    if (!old || old->name != target.name || old->python_name != target.python_name ||
        old->extends != target.extends) {
        invalid();
    }
    const auto own = schema::own_property_definitions(source, target.concept_id);
    const auto owns = [&](const PropertyDefinition &property) {
        return std::ranges::any_of(own, [&](const auto &item) {
            return item.definition == property.definition && item.name == property.name;
        });
    };
    SchemaEffects effects;
    const auto set = [&](Uuid record, std::string_view property, const Key &key,
                         std::optional<Value> value) {
        if (source.resolve_slot(record, property, key).value != value) {
            effects.slots.insert_or_assign({record, std::string(property), key}, std::move(value));
        }
    };
    for (const auto &property : old->properties) {
        if (!binding(&target, property.name)) {
            if (!owns(property)) {
                invalid();
            }
            effects.changed_names.insert(property.name);
            set(target.concept_id, "properties", Key::text(property.name), std::nullopt);
        }
    }
    std::set<Uuid> bindings;
    std::set<std::string> names;
    for (const auto &property : target.properties) {
        if (property.definition.is_nil() || !bindings.insert(property.definition).second ||
            !names.insert(property.name).second) {
            invalid();
        }
        auto *previous = binding(old, property.name);
        if (previous && *previous == property) {
            continue;
        }
        if (previous && !owns(*previous)) {
            invalid();
        }
        if (previous && previous->definition == property.definition &&
            !copy_compatible(previous, &property)) {
            invalid();
        }
        effects.changed_names.insert(property.name);
        schema::detail::validate_slot_name(source, property.name);
        const auto existing = source.instance_origin(property.definition);
        if (existing && (!previous || previous->definition != property.definition)) {
            invalid();
        }
        const auto text = [&](std::string_view name, const std::optional<std::string> &value) {
            set(property.definition, name, Key::none(),
                value ? std::optional(Value::string(*value)) : std::nullopt);
        };
        const auto reference = [&](std::string_view name, std::optional<Uuid> value) {
            set(property.definition, name, Key::none(),
                value ? std::optional(Value::reference(*value)) : std::nullopt);
        };
        if (!existing) {
            effects.definitions.insert(property.definition);
            text("name", property.name);
        }
        text("property_type", std::string(core::type_name(property.type)));
        set(property.definition, "required", Key::none(),
            Value::boolean(property.required == core::Required::required));
        set(property.definition, "default", Key::none(), property.default_value);
        text("python_name", property.python_name);
        text("shape", property.shape);
        text("element_type", property.element_type);
        text("value_type", property.value_type);
        text("validator", property.validator);
        reference("target_concept", property.target_concept);
        set(target.concept_id, "properties", Key::text(property.name),
            Value::reference(property.definition));
    }
    return effects;
}

template <class View> struct PinnedView {
    encoding::TopologyEntry topology;
    std::string label;
    View view;
    bool affected;
    bool scan;
    std::optional<MigrationSchemaSnapshot> source;
    std::optional<MigrationSchemaSnapshot> target;
    std::vector<core::MigrationReportRow> issues;
};

template <class View> class Prepared final : public core::PreparedMigration::State {
  public:
    explicit Prepared(core::DatabaseIdentity identity) : database_identity(std::move(identity)) {}

    const core::MigrationProposal &proposal() const override {
        return normalized;
    }

    const core::MigrationDigest &proposal_digest() const override {
        return proposal_hash;
    }

    const core::MigrationDigest &topology_digest() const override {
        return topology_hash;
    }

    const core::MigrationVersions &versions() const override {
        return pins;
    }

    Uuid database;
    core::DatabaseIdentity database_identity;
    Uuid publisher;
    Uuid migration;
    std::shared_ptr<const EndpointIdentity> endpoint;
    std::shared_ptr<core::MigrationRunner> runner;
    std::optional<ValidatedManifest> script_manifest;
    core::MigrationProposal normalized;
    core::MigrationDigest proposal_hash;
    core::MigrationDigest topology_hash;
    core::MigrationVersions pins;
    SchemaEffects effects;
    std::vector<PinnedView<View>> views;
};

inline core::MigrationCounts counts() {
    return {{MigrationOutcome::passes_unchanged, 0},
            {MigrationOutcome::passes_after_conversion, 0},
            {MigrationOutcome::repair_required, 0},
            {MigrationOutcome::conversion_failed, 0},
            {MigrationOutcome::unreadable, 0}};
}

template <class View> class Assessment final : public core::MigrationAssessment::State {
  public:
    const core::MigrationDigest &proposal_digest() const override {
        return prepared->proposal_digest();
    }

    const core::MigrationDigest &topology_digest() const override {
        return prepared->topology_digest();
    }

    const std::optional<core::MigrationDigest> &runtime_digest() const override {
        return runtime;
    }

    const core::MigrationDigest &read_set_digest() const override {
        return read_hash;
    }

    const core::MigrationVersions &versions() const override {
        return prepared->versions();
    }

    const core::MigrationCounts &counts() const override {
        return results;
    }

    bool complete() const override {
        return finished;
    }

    bool eligible() const override {
        return finished && blocking == 0;
    }

    std::uint64_t blocking_count() const override {
        return blocking;
    }

    std::shared_ptr<const Prepared<View>> prepared;
    std::optional<core::MigrationDigest> runtime;
    std::string runtime_manifest;
    core::MigrationDigest read_hash;
    core::MigrationDigest assessment_hash;
    core::MigrationCounts results = migration::counts();
    std::uint64_t blocking = 0;
    bool finished = true;
    std::vector<core::MigrationReadEvidence> reads;
    std::vector<std::pair<Uuid, core::MigrationDigest>> scans;
};

template <class View>
core::MigrationReportRow
report_row(const Prepared<View> &prepared, const PinnedView<View> &view, MigrationOutcome outcome,
           std::string_view reason, bool blocks, std::optional<Uuid> record = {},
           std::optional<Uuid> actual = {}, const PropertyDefinition *property = nullptr,
           std::optional<Key> key = {}) {
    return {prepared.database,
            view.topology.handle,
            view.label,
            view.topology.version,
            record,
            actual,
            property ? std::optional(property->definition) : std::nullopt,
            property ? property->name : std::string{},
            std::move(key),
            prepared.migration,
            prepared.migration,
            outcome,
            std::string(reason),
            blocks};
}

template <class View>
void check_structural_fallback(Prepared<View> &prepared, PinnedView<View> &child) {
    if (child.topology.mode != "overlay") {
        return;
    }
    std::set<std::pair<Uuid, std::string>> reported;
    for (const auto &layer : child.view.layers() | std::views::drop(1)) {
        const auto found = std::ranges::find_if(
            prepared.views, [&](const auto &pin) { return pin.topology.handle == layer.handle; });
        if (found == prepared.views.end() || !found->target) {
            continue;
        }
        for (const auto &before : child.source->graph) {
            if (!derives_from(child.source->graph, before.concept_id,
                              prepared.normalized.subject_concept)) {
                continue;
            }
            const auto *ancestor = descriptor(found->target->graph, before.concept_id);
            const auto *previous = descriptor(found->source->graph, before.concept_id);
            if (!ancestor) {
                // A child-only subclass receives ordinary writes to its
                // shared record IDs only at ancestors that know that class.
                continue;
            }
            const auto *after = descriptor(child.target->graph, before.concept_id);
            for (const auto &name : prepared.effects.changed_names) {
                const auto *old_local = binding(&before, name);
                const auto *new_local = binding(after, name);
                const auto *old_parent = binding(previous, name);
                const auto *new_parent = binding(ancestor, name);
                if (new_parent && new_local && !copy_compatible(new_local, new_parent) &&
                    (!old_parent || !old_local || copy_compatible(old_local, old_parent)) &&
                    reported.emplace(before.concept_id, name).second) {
                    child.issues.push_back(
                        report_row(prepared, child, MigrationOutcome::repair_required,
                                   "migration_conflict", true, {}, before.concept_id, new_local));
                }
            }
        }
        if (found->topology.mode == "cow") {
            break;
        }
    }
}

template <class View, class Next>
void build(Prepared<View> &result, core::MigrationProposal proposal, Next &&next) {
    normalize_ids(proposal.depends_on);
    normalize_ids(proposal.input_definitions);
    normalize_ids(proposal.output_definitions);
    const auto owner = std::ranges::find_if(
        result.views, [&](const auto &item) { return item.topology.handle == result.publisher; });
    const auto &origin = owner->view;
    schema::detail::validate_slot_name(origin, proposal.name);
    if (proposal.subject_concept == core::builtins::concept_id ||
        proposal.subject_concept == core::builtins::property_id ||
        proposal.subject_concept == migration_concept ||
        proposal.subject_concept == migration_schema_concept ||
        proposal.subject_concept == migration_binding_concept ||
        proposal.subject_concept == migration_applied_concept) {
        invalid();
    }
    if (proposal.script) {
        const auto &script = *proposal.script;
        check_size(script.source, script_limit);
        check_size(script.runtime_manifest, metadata_limit);
        schema::detail::validate_slot_name(origin, script.class_name);
        if (script.source.empty() || script.runtime_manifest.empty() ||
            encoding::digest(script.source) != script.source_digest) {
            invalid();
        }
        result.script_manifest = validate_manifest(script.runtime_manifest);
        check_storage_payload(origin, Value::string(script.source));
        check_storage_payload(origin, Value::string(script.runtime_manifest));
    }
    for (const auto dependency : proposal.depends_on) {
        const auto found = origin.instance_origin(dependency);
        if (!found || found->first != migration_concept) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
    }
    const auto *requested = descriptor(proposal.target_graph, proposal.subject_concept);
    if (!requested) {
        invalid();
    }
    const auto source = capture_graph(origin, origin.visible_concepts());
    result.effects = schema_effects(origin, source, *requested);
    const auto *prior_subject = descriptor(source, requested->concept_id);
    for (const auto &property : requested->properties) {
        const auto *previous = binding(prior_subject, property.name);
        if (!previous || *previous != property) {
            validate_definition(origin, source, property);
        }
    }
    for (const auto &[_, value] : result.effects.slots) {
        if (value) {
            check_storage_payload(origin, *value);
        }
    }
    result.migration = next();
    result.normalized = std::move(proposal);

    // Build every pinned layer from the same prospective ordinary schema delta.
    // Report child-specific graph conflicts without changing the publishing view.
    std::vector<encoding::TopologyEntry> topology;
    for (auto &item : result.views) {
        topology.push_back(item.topology);
        result.pins.emplace_back(item.topology.handle, item.topology.version);
        auto concepts = item.view.visible_concepts();
        auto old_graph = capture_graph(item.view, concepts);
        if (!item.affected && !descriptor(old_graph, result.normalized.subject_concept)) {
            item.scan = false;
        }
        const auto old_bytes = encoding::graph(old_graph);
        check_size(old_bytes, metadata_limit);
        if (item.scan) {
            check_storage_payload(origin, Value::string(old_bytes));
        }
        item.source = MigrationSchemaSnapshot{next(), result.normalized.subject_concept,
                                              item.topology.version, std::move(old_graph),
                                              encoding::digest(old_bytes)};
        if (!item.affected) {
            item.target = item.source;
            continue;
        }
        try {
            for (const auto definition : result.effects.definitions) {
                if (item.view.instance_origin(definition)) {
                    throw core::ValueError(core::ValueFault::migration_conflict);
                }
            }
            CandidateSchema candidate(item.view, result.publisher, result.effects);
            schema::validate_schema(candidate, concepts,
                                    schema::ConceptNames::inherited_duplicates);
            auto graph = capture_graph(candidate, concepts);
            for (const auto &actual : graph) {
                const auto *before = descriptor(item.source->graph, actual.concept_id);
                if (!derives_from(graph, actual.concept_id, result.normalized.subject_concept) &&
                    (!before || encoding::graph({actual}) != encoding::graph({*before}))) {
                    throw core::ValueError(core::ValueFault::migration_conflict);
                }
                for (const auto &property : actual.properties) {
                    const auto *previous = binding(before, property.name);
                    if (!previous || *previous != property) {
                        validate_definition(item.view, graph, property);
                    }
                }
            }
            const auto bytes = encoding::graph(graph);
            check_size(bytes, metadata_limit);
            check_storage_payload(origin, Value::string(bytes));
            item.target = MigrationSchemaSnapshot{next(), result.normalized.subject_concept,
                                                  item.topology.version, std::move(graph),
                                                  encoding::digest(bytes)};
        } catch (const core::ValueError &) {
            if (item.topology.handle == result.publisher) {
                throw;
            }
            item.issues.push_back(report_row(result, item, MigrationOutcome::repair_required,
                                             "migration_conflict", true, {},
                                             result.normalized.subject_concept));
        }
    }
    const auto &effective = owner->target->graph;
    std::set<Uuid> supplied;
    for (const auto &item : result.normalized.target_graph) {
        const auto *match = descriptor(effective, item.concept_id);
        if (!supplied.insert(item.concept_id).second || !match ||
            encoding::graph({*match}) != encoding::graph({item})) {
            invalid();
        }
    }
    const auto validate_ids = [](const Graph &graph, const std::vector<Uuid> &ids) {
        for (const auto id : ids) {
            if (std::ranges::none_of(graph, [id](const auto &item) {
                    return std::ranges::find(item.properties, id,
                                             &PropertyDefinition::definition) !=
                           item.properties.end();
                })) {
                invalid();
            }
        }
    };
    validate_ids(owner->source->graph, result.normalized.input_definitions);
    validate_ids(effective, result.normalized.output_definitions);
    std::ranges::sort(result.normalized.target_graph, {}, &ConceptDescriptor::concept_id);
    for (auto &item : result.normalized.target_graph) {
        std::ranges::sort(item.properties, {}, &PropertyDefinition::name);
    }
    result.proposal_hash = encoding::digest(encoding::proposal(result.normalized));
    result.topology_hash = encoding::digest(encoding::topology(std::move(topology)));
    for (auto &item : result.views) {
        if (item.affected && item.target) {
            check_structural_fallback(result, item);
        }
    }
}

inline std::string array(const std::vector<std::string> &entries) {
    std::string bytes = "[";
    for (const auto &entry : entries) {
        if (bytes.size() > 1) {
            bytes += ',';
        }
        bytes += entry;
    }
    bytes += ']';
    return bytes;
}

inline std::string encoded_uuid(std::optional<Uuid> id) {
    return id ? encoding::quoted(id->text()) : "null";
}

struct Observation {
    std::optional<Value> value;
    std::string origin = "null";
};

struct DetachedStep {
    Uuid migration;
    MigrationSchemaSnapshot source;
    MigrationSchemaSnapshot target;
    std::optional<core::PythonMigrationScript> script;
    std::vector<Uuid> input_definitions;
    std::vector<Uuid> output_definitions;
    core::ValidatorRetention validator_policy;
};

struct StepSlot {
    std::optional<Value> value;
    Uuid definition;
    Uuid step;
    std::optional<core::MigrationSlotPatch::PlacementIntent> placement = std::nullopt;
};

using StepSlots = std::map<SlotAddress, StepSlot>;

template <class View> struct ProjectedRecord {
    const View *physical;
    const StepSlots *slots;
};

template <class View> struct PriorAssessmentInput {
    ProjectedRecord<View> projected;
    std::span<const core::MigrationReadEvidence> reads;
    std::optional<core::MigrationDigest> runtime;
    std::string_view runtime_manifest{};
};

template <class View> using PriorAssessmentReader = std::function<PriorAssessmentInput<View>(Uuid)>;

template <class View>
using PriorAssessmentFactory = std::function<PriorAssessmentReader<View>(const PinnedView<View> &)>;

template <class View> struct TrialContext {
    const View &data;
    const View &receiving;
    core::ViewIdentity capture;
    Uuid database;
    std::string_view label;
    Uuid migration;
    const MigrationSchemaSnapshot &source;
    const MigrationSchemaSnapshot &target;
    const std::optional<core::PythonMigrationScript> &script;
    const ValidatedManifest *manifest;
    const std::vector<Uuid> &input_definitions;
    const std::vector<Uuid> &output_definitions;
    core::ValidatorRetention validator_policy;
    const std::shared_ptr<core::MigrationRunner> &runner;
    core::MigrationMode mode;
    std::optional<Uuid> attempt;
    bool resolve_independent_targets = false;
    std::span<const DetachedStep> placement_path = {};
    std::string_view placement_role = "local";
};

inline std::string layer_origin(std::optional<Uuid> id) {
    return id ? array({encoding::quoted("layer"), encoded_uuid(id)}) : "null";
}

// The detached record evaluator never calls a live endpoint. The only
// differences on the target side are exact binding projection and its patch.
template <class View> class Trial {
  public:
    using ResolveRecord = std::function<ProjectedRecord<View>(Uuid)>;

    Trial(const TrialContext<View> &context, Uuid record, const StepSlots &prior,
          const ResolveRecord &resolve_target, const ResolveRecord &resolve_source)
        : context_(context), record_(record), prior_(prior), resolve_target_(resolve_target),
          resolve_source_(resolve_source) {}

    void check_active() const {
        if (!active) {
            throw core::StateError(core::StateFault::migration_context_ended);
        }
    }

    Uuid actual(Uuid record, bool target = false) const {
        return reference_view(record, target).concept_of(record);
    }

    const MigrationSchemaSnapshot &snapshot(bool target) const {
        return target ? context_.target : context_.source;
    }

    const PropertyDefinition *property(Uuid record, bool target, std::string_view name) const {
        const auto visible = reference_view(record, target).instance_origin(record);
        return visible ? binding(descriptor(snapshot(target).graph, visible->first), name)
                       : nullptr;
    }

    const ConceptDescriptor &schema_read(Uuid record, bool target) {
        const auto id = actual(record, target);
        const auto &schema = snapshot(target);
        const auto *item = descriptor(schema.graph, id);
        if (!item) {
            throw core::StateError(core::StateFault::schema_changed);
        }
        evidence(record, target, nullptr, {}, Key::none(), "schema",
                 array({encoded_uuid(id), encoding::quoted(encoding::hex(schema.digest))}));
        return *item;
    }

    void require_reference(Uuid record, bool target) {
        const auto found = reference_view(record, target).instance_origin(record);
        record_existence(record, target, found);
        if (!found) {
            if (target && context_.resolve_independent_targets &&
                referenced_targets.contains(record)) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            throw core::KeyError(core::KeyFault::unknown_instance);
        }
    }

    void follow_reference(Uuid record, bool target) {
        if (target && context_.resolve_independent_targets) {
            if (!referenced_targets.contains(record)) {
                referenced_targets.emplace(record, resolve_target_(record));
            }
            require_reference(record, true);
            return;
        }
        require_reference(record, target);
        if (target && !referenced_targets.contains(record) &&
            derives_from(snapshot(true).graph, actual(record, true),
                         context_.target.subject_concept)) {
            referenced_targets.emplace(record, resolve_target_(record));
        } else if (!target && record != record_ && resolve_source_ &&
                   !referenced_sources.contains(record)) {
            referenced_sources.emplace(record, resolve_source_(record));
        }
    }

    void require_declared_input(Uuid record, bool target, std::string_view name,
                                const Key *key = nullptr) const {
        const auto *definition = property(record, false, name);
        const auto &declared = context_.input_definitions;
        if (!definition || declared.empty() ||
            std::ranges::binary_search(declared, definition->definition)) {
            return;
        }
        if (!target ||
            (copy_compatible(definition, property(record, true, name)) &&
             (!key || !target_writes(record).contains({record, std::string(name), *key})))) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
    }

    Observation raw(Uuid record, bool target, std::string_view name, const Key &key) const {
        const auto *definition = property(record, target, name);
        if (!definition) {
            return {};
        }
        if (target) {
            if (const auto found = referenced_targets.find(record);
                found != referenced_targets.end()) {
                return projected(found->second, record, name, key, definition);
            }
            if (record != record_) {
                const auto slot = context_.receiving.resolve_slot(record, name, key);
                return {slot.value, layer_origin(slot.layer)};
            }
            const auto &outputs = target_writes(record);
            const auto changed = outputs.find({record, std::string(name), key});
            if (changed != outputs.end()) {
                return step_observation(changed->second);
            }
            if (!copy_compatible(property(record, false, name), definition)) {
                const auto physical = context_.data.resolve_slot(record, name, key);
                if (!physical.value && physical.layer) {
                    return {std::nullopt, layer_origin(physical.layer)};
                }
                return {};
            }
        }
        return input(record, name, key, definition);
    }

    std::optional<Value> read(Uuid record, bool target, std::string_view name, const Key &key) {
        core::require_property_name(name);
        const auto *definition = property(record, target, name);
        const auto slot = raw(record, target, name, key);
        evidence(record, target, definition, name, key, "slot",
                 array({definition ? encoding::definition(*definition) : "null",
                        slot.value ? encoding::value(*slot.value) : "null", slot.origin}));
        return slot.value;
    }

    std::set<Key> visible_keys(Uuid record, bool target, std::string_view name) const {
        core::require_property_name(name);
        const auto *definition = property(record, target, name);
        std::set<Key> candidates;
        if (definition && (!target || record != record_ ||
                           copy_compatible(property(record, false, name), definition))) {
            if (const auto found = referenced_targets.find(record);
                target && found != referenced_targets.end()) {
                candidates = projected_keys(found->second, record, name);
            } else if (target && record != record_) {
                const auto physical = context_.receiving.keys(record, name);
                candidates.insert(physical.begin(), physical.end());
            } else {
                candidates = input_keys(record, name);
            }
        }
        if (target) {
            append_output_keys(target_writes(record), candidates, record, name);
        }
        std::erase_if(candidates, [&](const auto &key) { return !raw(record, target, name, key).value; });
        return candidates;
    }

    std::vector<Key> keys(Uuid record, bool target, std::string_view name) {
        const auto *definition = property(record, target, name);
        std::vector<Key> result;
        std::vector<std::string> entries;
        for (const auto &key : visible_keys(record, target, name)) {
            const auto slot = raw(record, target, name, key);
            result.push_back(key);
            entries.push_back(array({encoding::key(key), slot.origin}));
        }
        evidence(record, target, definition, name, Key::none(), "keys",
                 array({definition ? encoding::definition(*definition) : "null", array(entries)}));
        return result;
    }

    std::vector<Key> ordered_keys(Uuid record, bool target, std::string_view name) {
        const auto *definition = property(record, target, name);
        if (!definition || definition->shape != "map") {
            throw core::ValueError(core::ValueFault::wrong_value_kind);
        }
        struct Entry {
            Key key;
            std::optional<core::MigrationSlotPatch::PlacementIntent> intent;
            std::optional<core::MapPlacement> placement;
        };
        std::vector<Entry> entries;
        std::vector<std::string> trace, payload;
        for (const auto &key : visible_keys(record, target, name)) {
            const auto projected = position_source(record, target);
            const auto address = SlotAddress{record, std::string(name), key};
            auto intent = placement_intent(record, target, address);
            auto position = intent ? std::nullopt
                                   : std::optional(projected.physical->map_placement({record, std::string(name), key}));
            entries.push_back({key, std::move(intent), std::move(position)});
        }
        std::ranges::sort(entries, [](const Entry &a, const Entry &b) {
            if (a.intent && b.intent) {
                return a.intent->sequence < b.intent->sequence;
            }
            if (a.placement && b.placement) {
                return a.placement->token < b.placement->token;
            }
            return a.placement.has_value();
        });
        for (const auto &entry : entries) {
            const auto new_intent = entry.intent && !entry.intent->recipe;
            trace.push_back(array({encoding::key(entry.key),
                encoding::quoted(new_intent ? entry.intent->directive : "retain"),
                new_intent ? encoding::quoted(std::to_string(entry.intent->ordinal)) : "null"}));
        }
        const auto prefix = encoding::digest(array({encoding::quoted("gyldan.map.placement_trace_prefix.v1"),
            encoded_uuid(context_.migration), encoding::quoted(target ? "target" : "source"),
            encoded_uuid(context_.capture.version.layers().front().handle), encoded_uuid(record),
            encoded_uuid(definition->definition), encoding::quoted(name), array(trace)}));
        std::vector<Key> result;
        std::uint64_t index = 0;
        for (const auto &entry : entries) {
            ++index;
            const auto position = entry.placement ? array({encoding::quoted("durable"),
                encoded_uuid(entry.placement->token.origin), encoding::quoted(std::to_string(entry.placement->token.rank))})
                : array({encoding::quoted("provisional"), encoding::quoted(encoding::hex(entry.intent->recipe.value_or(prefix))),
                         encoding::quoted(std::to_string(entry.intent->recipe ? entry.intent->member : index))});
            payload.push_back(array({encoding::key(entry.key), raw(record, target, name, entry.key).origin, position}));
            result.push_back(entry.key);
        }
        evidence(record, target, definition, name, Key::none(), "ordered_keys",
                 array({encoding::definition(*definition), array(payload)}));
        auto &observation = reads.back();
        observation.detached_ordered_binding = target && record == record_ &&
            !copy_compatible(property(record, false, name), definition);
        const auto private_effects = [&](const StepSlots &steps) {
            for (const auto &[address, slot] : steps) {
                const auto &[owner, property, key] = address;
                if (owner == record && property == name && !key.is_none() &&
                    slot.definition == definition->definition && (!slot.value || slot.placement)) {
                    observation.private_ordered_keys.push_back(key);
                }
            }
        };
        private_effects(*position_source(record, target).slots);
        if (target && record == record_) {
            private_effects(writes);
        }
        return result;
    }

    bool allows_output(const PropertyDefinition &definition) const {
        const auto &declared = context_.output_definitions;
        return declared.empty() || std::ranges::binary_search(declared, definition.definition);
    }

    void finish_placements() {
        using Members = std::vector<std::pair<const SlotAddress *, StepSlot *>>;
        std::map<std::string, Members> groups;
        for (auto &[address, slot] : writes) {
            if (slot.placement && slot.placement->step == context_.migration) {
                groups[std::get<1>(address)].emplace_back(&address, &slot);
            }
        }
        if (groups.empty()) {
            return;
        }
        std::vector<std::string> chain;
        const auto describe = [&](Uuid id, const auto &source, const auto &target, const auto &script) {
            chain.push_back(array({encoded_uuid(id), encoded_uuid(source.id), encoded_uuid(target.id),
                encoding::quoted(encoding::hex(source.digest)), encoding::quoted(encoding::hex(target.digest)),
                script ? encoding::quoted(encoding::hex(encoding::digest(script->runtime_manifest))) : "null",
                script ? encoding::quoted(encoding::hex(script->source_digest)) : "null"}));
        };
        if (context_.placement_path.empty()) {
            describe(context_.migration, context_.source, context_.target, context_.script);
        } else {
            for (const auto &step : context_.placement_path) {
                describe(step.migration, step.source, step.target, step.script);
            }
        }
        const auto steps = array(chain);
        for (auto &[name, members] : groups) {
            std::ranges::sort(members, {}, [](const auto &member) { return member.second->placement->sequence; });
            std::vector<std::string> input;
            for (const auto &[address, slot] : members) {
                input.push_back(array({encoding::key(std::get<2>(*address)), encoding::quoted(slot->placement->directive)}));
            }
            const auto mode = replacements.contains(name) ? "replacement" : "edits";
            const auto group = encoding::digest(array({encoding::quoted("gyldan.map.placement_group.v1"),
                                                       encoding::quoted(mode), array(input)}));
            std::uint64_t index = 0;
            for (const auto &[address, slot] : members) {
                auto &intent = *slot->placement;
                intent.member = ++index;
                intent.recipe = encoding::digest(array({encoding::quoted("gyldan.map.placement_recipe.v2"),
                    encoded_uuid(context_.database), encoding::quoted(context_.placement_role),
                    encoded_uuid(context_.data.layers().front().handle), encoded_uuid(record_), steps,
                    encoded_uuid(slot->definition), encoding::quoted(name), encoding::quoted(encoding::hex(group)),
                    encoding::key(std::get<2>(*address)), encoding::quoted(std::to_string(index - 1))}));
            }
        }
    }

    void assign(std::string_view name, const Key &key, std::optional<Value> value,
                bool replacement = false) {
        const auto *definition = property(record_, true, name);
        try {
            if (!definition || !allows_output(*definition) || (replacement && definition->shape != "map")) {
                throw core::ValueError(core::ValueFault::invalid_migration_result);
            }
            if (!permits_key(*definition, key)) {
                throw core::ValueError(core::ValueFault::wrong_key_kind);
            }
            if (value) {
                check_storage_payload(context_.data, *value);
                validate_observed_value(*definition, key, *value);
            }
        } catch (const core::ValueError &error) {
            throw core::MigrationAssignmentError(error, {record_, std::string(name), key},
                                                 definition ? std::optional(definition->definition)
                                                            : std::nullopt,
                                                 assignment_reason(error.reason(), value));
        }
        const auto address = SlotAddress{record_, std::string(name), key};
        auto placement = value && definition->shape == "map"
                             ? placement_intent(record_, true, address) : std::nullopt;
        if (value && definition->shape == "map" &&
            (replacement || !raw(record_, true, name, key).value)) {
            if (replacement) {
                replacements.insert(std::string(name));
            }
            if (ordinal_ == 0) {
                for (const auto &[_, slot] : prior_) {
                    if (slot.placement) {
                        sequence_ = std::max(sequence_, slot.placement->sequence);
                    }
                }
            }
            const auto local = writes.find(address);
            const auto directive = replacement ? "member" :
                                   local != writes.end() && !local->second.value ? "move" : "insert";
            placement = core::MigrationSlotPatch::PlacementIntent{
                context_.migration, directive, ++ordinal_, ++sequence_};
        }
        writes.insert_or_assign(address, StepSlot{std::move(value), definition->definition,
                                                  context_.migration, std::move(placement)});
    }

    std::string assignment_reason(core::ValueFault fault, const std::optional<Value> &value) const {
        switch (fault) {
        case core::ValueFault::wrong_reference_target: {
            return value && value->is_reference() && !value->is_null_reference() &&
                           !context_.receiving.instance_origin(*value->as_reference())
                       ? "invisible_reference"
                       : "reference_target_mismatch";
        }
        case core::ValueFault::validator_failed: {
            return "validator_failed";
        }
        case core::ValueFault::wrong_value_kind: {
            return "property_type_mismatch";
        }
        case core::ValueFault::wrong_key_kind: {
            return "wrong_key_kind";
        }
        case core::ValueFault::value_too_large: {
            return "value_too_large";
        }
        default: {
            return "invalid_migration_result";
        }
        }
    }

    void validate_observed_value(const PropertyDefinition &definition, const Key &key,
                                 const Value &value) {
        validate_value(context_.receiving, snapshot(true).graph, definition, key, value,
                       [&](Uuid reference, const InstanceOrigin &found) {
                           record_existence(reference, true, found);
                           if (found && definition.target_concept) {
                               (void)schema_read(reference, true);
                           }
                       });
    }

    // Observe the compatible source baseline and every raw slot used to
    // determine which values a rebound target has to mask.
    void observe_source() {
        const auto &target = schema_read(record_, true);
        for (const auto &definition : target.properties) {
            if (copy_compatible(property(record_, false, definition.name), &definition)) {
                const auto stored = keys(record_, false, definition.name);
                (void)read(record_, false, definition.name, Key::none());
                for (const auto &key : stored) {
                    (void)read(record_, false, definition.name, key);
                }
                continue;
            }
            auto stored = input_keys(record_, definition.name);
            const auto *old = property(record_, false, definition.name);
            const auto encoded_definition = old ? encoding::definition(*old) : "null";
            std::vector<std::string> entries;
            for (const auto &key : stored) {
                const auto observed = input(record_, definition.name, key, old);
                if (observed.value) {
                    entries.push_back(array({encoding::key(key), observed.origin}));
                }
            }
            evidence(record_, false, old, definition.name, Key::none(), "keys",
                     array({encoded_definition, array(entries)}));
            stored.insert(Key::none());
            for (const auto &key : stored) {
                // Projection also reads slot names that no longer have a
                // source binding. Certify the raw value and layer explicitly.
                const auto observed = input(record_, definition.name, key, old);
                evidence(record_, false, old, definition.name, key, "slot",
                         array({encoded_definition,
                                observed.value ? encoding::value(*observed.value) : "null",
                                observed.origin}));
                // Only a physical old slot can appear at final attachment.
                // Discarded intermediate assignments need no persisted mask.
                if (context_.data.resolve_slot(record_, definition.name, key).value) {
                    obsolete[definition.name].push_back(key);
                }
            }
        }
    }

    // Preserve explicit writes, then mask any old physical slot excluded by
    // the rebound target. Unbound names have ordinary raw historical reads.
    std::vector<core::MigrationReportRow> project(bool ran_python) {
        std::vector<core::MigrationReportRow> issues;
        const auto id = actual(record_);
        for (const auto &[name, keys] : obsolete) {
            const auto *definition = property(record_, true, name);
            for (const auto &key : keys) {
                const auto field = SlotAddress{record_, name, key};
                if (writes.contains(field)) {
                    continue;
                }
                if (!ran_python || !allows_output(*definition)) {
                    issues.push_back(row(ran_python ? MigrationOutcome::conversion_failed
                                                    : MigrationOutcome::repair_required,
                                         ran_python ? "invalid_migration_result"
                                                    : "migration_conversion_required",
                                         true, record_, id, definition, key));
                    continue;
                }
                writes.emplace(field,
                               StepSlot{std::nullopt, definition->definition, context_.migration});
            }
        }
        return issues;
    }

    std::vector<core::MigrationReportRow> validate(std::exception_ptr &first_blocking_cause) {
        std::vector<core::MigrationReportRow> issues;
        bool blocked = false;
        const auto id = actual(record_);
        const auto &target = schema_read(record_, true);
        for (const auto &definition : target.properties) {
            auto slots = keys(record_, true, definition.name);
            slots.insert(slots.begin(), Key::none());
            for (const auto &key : slots) {
                auto value = read(record_, true, definition.name, key);
                const auto stored = value.has_value();
                const auto address = SlotAddress{record_, definition.name, key};
                const auto previous = prior_.find(address);
                const auto assigned = writes.contains(address) ||
                                      (previous != prior_.end() &&
                                       previous->second.definition == definition.definition);
                if (!value) {
                    if (key.is_none() && permits_key(definition, key)) {
                        value = definition.default_value;
                    }
                    if (!value && key.is_none() && permits_key(definition, key) &&
                        definition.required == core::Required::required) {
                        issues.push_back(row(assigned ? MigrationOutcome::conversion_failed
                                                      : MigrationOutcome::repair_required,
                                             "required_property_missing", true, record_, id,
                                             &definition, key));
                        blocked = true;
                    }
                    if (!value) {
                        continue;
                    }
                }
                try {
                    validate_observed_value(definition, key, *value);
                } catch (const core::ValueError &error) {
                    const auto retained =
                        stored && !assigned &&
                        error.reason() == core::ValueFault::validator_failed &&
                        context_.validator_policy == core::ValidatorRetention::retain_existing;
                    if (retained) {
                        (void)read(record_, false, definition.name, key);
                        retained_rows.push_back(reads.back());
                    } else if (!blocked) {
                        first_blocking_cause = std::current_exception();
                        blocked = true;
                    }
                    issues.push_back(row(assigned ? MigrationOutcome::conversion_failed
                                                  : MigrationOutcome::repair_required,
                                         assignment_reason(error.reason(), value), !retained,
                                         record_, id, &definition, key));
                }
            }
        }
        return issues;
    }

    bool active = false;
    StepSlots writes;
    std::set<std::string> replacements;
    std::vector<core::MigrationReadEvidence> reads;
    std::vector<core::MigrationReadEvidence> retained_rows;

    core::MigrationReportRow row(MigrationOutcome outcome, std::string_view reason, bool blocks,
                                 Uuid record, std::optional<Uuid> actual = {},
                                 const PropertyDefinition *definition = nullptr,
                                 std::optional<Key> key = {}) const {
        return {context_.database,
                context_.capture.version.layers().front().handle,
                std::string(context_.label),
                context_.capture.version,
                record,
                actual,
                definition ? std::optional(definition->definition) : std::nullopt,
                definition ? definition->name : std::string{},
                std::move(key),
                context_.migration,
                context_.migration,
                outcome,
                std::string(reason),
                blocks};
    }

  private:
    const View &reference_view(Uuid record, bool target) const {
        if (target && context_.resolve_independent_targets) {
            if (const auto selected = referenced_targets.find(record);
                selected != referenced_targets.end()) {
                return *selected->second.physical;
            }
        }
        return target ? context_.receiving : context_.data;
    }

    static Observation step_observation(const StepSlot &slot) {
        return {slot.value, array({encoding::quoted("step"), encoded_uuid(slot.step)})};
    }

    static Observation projected(ProjectedRecord<View> view, Uuid record, std::string_view name,
                                 const Key &key, const PropertyDefinition *definition) {
        if (const auto found = view.slots->find({record, std::string(name), key});
            definition && found != view.slots->end() &&
            found->second.definition == definition->definition) {
            return step_observation(found->second);
        }
        const auto slot = view.physical->resolve_slot(record, name, key);
        return {slot.value, layer_origin(slot.layer)};
    }

    ProjectedRecord<View> source(Uuid record) const {
        if (const auto found = referenced_sources.find(record); found != referenced_sources.end()) {
            return found->second;
        }
        return {&context_.data, &prior_};
    }

    ProjectedRecord<View> position_source(Uuid record, bool target) const {
        if (target && record != record_) {
            if (const auto found = referenced_targets.find(record); found != referenced_targets.end()) {
                return found->second;
            }
            return {&context_.receiving, &target_writes(record)};
        }
        return source(record);
    }

    std::optional<core::MigrationSlotPatch::PlacementIntent>
    placement_intent(Uuid record, bool target, const SlotAddress &address) const {
        const auto &[_, name, key] = address;
        if (target && record == record_) {
            if (const auto found = writes.find(address); found != writes.end()) {
                return found->second.placement;
            }
            if (!copy_compatible(property(record, false, name), property(record, true, name))) {
                return std::nullopt;
            }
        }
        const auto projected = position_source(record, target);
        if (const auto found = projected.slots->find(address); found != projected.slots->end()) {
            return found->second.placement;
        }
        return std::nullopt;
    }

    Observation input(Uuid record, std::string_view name, const Key &key,
                      const PropertyDefinition *definition) const {
        return projected(source(record), record, name, key, definition);
    }

    static void append_output_keys(const StepSlots &writes, std::set<Key> &result, Uuid record,
                                   std::string_view name) {
        auto next = writes.lower_bound({record, std::string(name), Key::none()});
        for (; next != writes.end(); ++next) {
            const auto &[owner, property, key] = next->first;
            if (owner != record || property != name) {
                break;
            }
            if (!key.is_none()) {
                result.insert(key);
            }
        }
    }

    static std::set<Key> projected_keys(ProjectedRecord<View> view, Uuid record,
                                        std::string_view name) {
        const auto existing = view.physical->keys(record, name);
        std::set<Key> result(existing.begin(), existing.end());
        append_output_keys(*view.slots, result, record, name);
        return result;
    }

    std::set<Key> input_keys(Uuid record, std::string_view name) const {
        return projected_keys(source(record), record, name);
    }

    void record_existence(Uuid record, bool target, const InstanceOrigin &found) {
        evidence(record, target, nullptr, {}, Key::none(), "existence",
                 found ? array({encoded_uuid(found->first), layer_origin(found->second)})
                       : "[null,null]");
    }

    const StepSlots &target_writes(Uuid record) const {
        if (record == record_) {
            return writes;
        }
        const auto found = referenced_targets.find(record);
        if (found != referenced_targets.end()) {
            return *found->second.slots;
        }
        static const StepSlots empty;
        return empty;
    }

    void evidence(Uuid record, bool target, const PropertyDefinition *definition,
                  std::string_view name, const Key &key, std::string_view kind,
                  const std::string &payload) {
        reads.push_back({context_.capture.version.layers().front().handle, context_.capture.version,
                         record, definition ? std::optional(definition->definition) : std::nullopt,
                         std::string(name), key, std::string(kind), context_.migration,
                         target ? "target" : "source",
                         encoding::digest(encoding::read(kind, payload))});
    }

    const TrialContext<View> &context_;
    Uuid record_;
    const StepSlots &prior_;
    const ResolveRecord &resolve_target_;
    const ResolveRecord &resolve_source_;
    std::map<Uuid, ProjectedRecord<View>> referenced_targets;
    std::map<Uuid, ProjectedRecord<View>> referenced_sources;
    std::uint64_t ordinal_ = 0;
    std::uint64_t sequence_ = 0;
    std::map<std::string, std::vector<Key>, std::less<>> obsolete;
};

template <class View, class Base = core::MigrationRecordReader> class TrialReader : public Base {
  public:
    TrialReader(std::shared_ptr<Trial<View>> trial, Uuid record, bool target)
        : trial_(std::move(trial)), record_(record), target_(target) {}

    Uuid record_id() const override {
        trial_->check_active();
        trial_->require_reference(record_, target_);
        return record_;
    }

    Uuid concept_id() const override {
        trial_->check_active();
        trial_->require_reference(record_, target_);
        return trial_->actual(record_, target_);
    }

    const MigrationSchemaSnapshot &schema() const override {
        trial_->check_active();
        (void)trial_->schema_read(record_, target_);
        return trial_->snapshot(target_);
    }

    std::vector<PropertyDefinition> properties() const override {
        trial_->check_active();
        return trial_->schema_read(record_, target_).properties;
    }

    std::optional<Value> try_get(std::string_view name, const Key &key) const override {
        trial_->check_active();
        trial_->require_declared_input(record_, target_, name, &key);
        return trial_->read(record_, target_, name, key);
    }

    std::vector<Key> keys(std::string_view name) const override {
        trial_->check_active();
        trial_->require_declared_input(record_, target_, name);
        return trial_->keys(record_, target_, name);
    }

    std::vector<Key> ordered_map_keys(std::string_view name) const override {
        trial_->check_active();
        trial_->require_declared_input(record_, target_, name);
        return trial_->ordered_keys(record_, target_, name);
    }

    std::shared_ptr<const core::MigrationRecordReader> reference(Uuid target) const override {
        trial_->check_active();
        trial_->follow_reference(target, target_);
        return std::make_shared<const TrialReader<View>>(trial_, target, target_);
    }

  protected:
    std::shared_ptr<Trial<View>> trial_;

  private:
    Uuid record_;
    bool target_;
};

template <class View>
class TrialTarget final : public TrialReader<View, core::MigrationRecordTarget> {
  public:
    TrialTarget(std::shared_ptr<Trial<View>> trial, Uuid record)
        : TrialReader<View, core::MigrationRecordTarget>(std::move(trial), record, true) {}

    void set(std::string_view name, const Key &key, const Value &value) override {
        this->trial_->check_active();
        this->trial_->assign(name, key, value);
    }

    void remove(std::string_view name, const Key &key) override {
        this->trial_->check_active();
        this->trial_->assign(name, key, std::nullopt);
    }

    void set_map_replacement_member(std::string_view name, const Key &key, const Value &value) override {
        this->trial_->check_active();
        this->trial_->assign(name, key, value, true);
    }
};

inline std::string_view callback_reason(core::StateFault reason) {
    switch (reason) {
    case core::StateFault::migration_runner_unavailable: {
        return "migration_runner_unavailable";
    }
    case core::StateFault::migration_runtime_mismatch: {
        return "migration_runtime_mismatch";
    }
    case core::StateFault::migration_dependency_changed: {
        return "migration_dependency_changed";
    }
    case core::StateFault::migration_transaction_control: {
        return "migration_transaction_control";
    }
    default: {
        return "migration_failed";
    }
    }
}

inline std::string_view callback_reason(core::ValueFault reason) {
    switch (reason) {
    case core::ValueFault::invalid_migration_result: {
        return "invalid_migration_result";
    }
    case core::ValueFault::migration_dependency_missing: {
        return "migration_dependency_missing";
    }
    case core::ValueFault::value_too_large: {
        return "value_too_large";
    }
    case core::ValueFault::migration_cycle: {
        return "migration_cycle";
    }
    case core::ValueFault::migration_conflict: {
        return "migration_conflict";
    }
    case core::ValueFault::validator_failed: {
        return "validator_failed";
    }
    case core::ValueFault::wrong_key_kind: {
        return "wrong_key_kind";
    }
    case core::ValueFault::wrong_reference_target: {
        return "wrong_reference_target";
    }
    case core::ValueFault::wrong_value_kind: {
        return "wrong_value_kind";
    }
    default: {
        return "migration_failed";
    }
    }
}

inline core::MigrationDigest attest_runtime(const ValidatedManifest &prepared,
                                            std::string_view expected, std::string_view supplied) {
    if (expected == supplied) {
        return prepared.digest;
    }
    try {
        check_size(supplied, metadata_limit);
        if (validate_manifest(supplied).runtime == prepared.runtime) {
            throw core::StateError(core::StateFault::migration_dependency_changed);
        }
    } catch (const core::ValueError &) {
        // A malformed or oversized manifest attests no usable identity.
        throw core::StateError(core::StateFault::migration_runtime_mismatch);
    }
    throw core::StateError(core::StateFault::migration_runtime_mismatch);
}

inline std::optional<core::MigrationDigest>
attest_path_runtime(const std::shared_ptr<core::MigrationRunner> &runner,
                    std::span<const DetachedStep> steps) {
    const core::MigrationCallbackScope callback;
    std::optional<std::string> supplied;
    std::optional<core::MigrationDigest> attestation;
    for (const auto &step : steps) {
        if (!step.script) {
            continue;
        }
        if (!runner) {
            throw core::StateError(core::StateFault::migration_runner_unavailable);
        }
        const auto &expected = step.script->runtime_manifest;
        const auto saved = validate_manifest(expected);
        if (!supplied) {
            supplied = runner->runtime_manifest();
        }
        attestation = attest_runtime(saved, expected, *supplied);
    }
    return attestation;
}

struct TrialResult {
    std::vector<core::MigrationReportRow> issues;
    StepSlots writes;
    std::vector<core::MigrationReadEvidence> reads;
    std::vector<core::MigrationReadEvidence> retained;
    std::optional<core::MigrationDigest> runtime;
    core::MigrationFailurePhase blocking_phase = core::MigrationFailurePhase::validate;
    std::exception_ptr blocking_cause;
};

template <class View>
TrialResult evaluate_step(const TrialContext<View> &context, Uuid record, const StepSlots &prior,
                          const typename Trial<View>::ResolveRecord &resolve_target,
                          const typename Trial<View>::ResolveRecord &resolve_source = {}) {
    const auto trial =
        std::make_shared<Trial<View>>(context, record, prior, resolve_target, resolve_source);
    std::vector<core::MigrationReportRow> issues;
    std::optional<core::MigrationDigest> runner_attestation;
    std::optional<Uuid> actual;
    const auto &script = context.script;
    using Phase = core::MigrationFailurePhase;
    auto phase = Phase::copy;
    std::optional<Phase> first_blocking_phase;
    std::exception_ptr first_blocking_cause;
    const auto failure = [&](core::ValueFault fault, std::string_view reason,
                             std::string property = {}, std::optional<Key> key = {},
                             std::exception_ptr cause = std::current_exception()) {
        return core::MigrationFailure(
            fault,
            {context.migration, context.capture.version.layers().front().handle, record, phase,
             std::move(property), std::move(key), std::string(reason)},
            std::move(cause));
    };
    try {
        actual = context.data.concept_of(record);
        (void)trial->schema_read(record, false);
        (void)trial->schema_read(record, true);
        trial->require_reference(record, false);
        trial->require_reference(record, true);
        trial->observe_source();
        if (script) {
            phase = Phase::load;
            if (!context.runner) {
                throw core::StateError(core::StateFault::migration_runner_unavailable);
            }
            const core::MigrationCallbackScope callback;
            const auto supplied = context.runner->runtime_manifest();
            if (context.manifest) {
                runner_attestation =
                    attest_runtime(*context.manifest, script->runtime_manifest, supplied);
            } else {
                const auto saved = validate_manifest(script->runtime_manifest);
                runner_attestation = attest_runtime(saved, script->runtime_manifest, supplied);
            }

            struct Active {
                Trial<View> &trial;

                explicit Active(Trial<View> &value) : trial(value) {
                    trial.active = true;
                }

                ~Active() {
                    trial.active = false;
                }
            };

            const Active active(*trial);
            TrialReader<View> old_record(trial, record, false);
            TrialTarget<View> new_record(trial, record);
            phase = Phase::execute;
            context.runner->invoke({context.migration, context.database,
                                    context.capture.version.layers().front().handle, record,
                                    *actual, context.data.view_identity(), context.source,
                                    context.target, *script, context.mode, context.attempt},
                                   old_record, new_record);
        }
        phase = Phase::copy;
        issues = trial->project(script.has_value());
        if (std::ranges::any_of(issues, &core::MigrationReportRow::blocks_publication)) {
            first_blocking_phase = phase;
        }
        phase = Phase::validate;
        std::exception_ptr validation_cause;
        auto invalid = trial->validate(validation_cause);
        if (!first_blocking_phase) {
            first_blocking_cause = std::move(validation_cause);
        }
        std::move(invalid.begin(), invalid.end(), std::back_inserter(issues));
    } catch (const core::MigrationAssignmentError &error) {
        const auto &slot = error.slot();
        if (context.mode != core::MigrationMode::assessment) {
            throw failure(error.reason(), error.report_reason(), slot.property, slot.key,
                          error.cause() ? error.cause() : std::current_exception());
        }
        auto row = trial->row(MigrationOutcome::conversion_failed, error.report_reason(), true,
                              slot.instance, actual, nullptr, slot.key);
        row.definition = error.definition();
        row.property = slot.property;
        issues.push_back(std::move(row));
    } catch (const core::MigrationFailure &error) {
        if (context.mode != core::MigrationMode::assessment) {
            throw;
        }
        const auto &detail = error.detail();
        auto row = trial->row(MigrationOutcome::conversion_failed, detail.reason, true,
                              detail.record.value_or(record), actual, nullptr, detail.key);
        row.property = detail.property;
        row.migration = detail.migration;
        row.step = detail.migration;
        issues.push_back(std::move(row));
        first_blocking_phase = detail.phase;
        first_blocking_cause = error.cause();
    } catch (const core::ValueError &error) {
        if (context.mode != core::MigrationMode::assessment) {
            switch (error.reason()) {
            case core::ValueFault::invalid_migration:
            case core::ValueFault::migration_cycle:
            case core::ValueFault::migration_conflict:
            case core::ValueFault::migration_dependency_missing:
            case core::ValueFault::migration_vocabulary_conflict: {
                throw;
            }
            default: {
                throw failure(error.reason(), callback_reason(error.reason()));
            }
            }
        }
        issues.push_back(trial->row(MigrationOutcome::conversion_failed,
                                    callback_reason(error.reason()), true, record, actual));
    } catch (const core::KeyError &) {
        if (context.mode != core::MigrationMode::assessment) {
            // A callback's failed lookup is a conversion failure. Outer
            // graph readers may legitimately treat a missing ordinary key
            // as an absent value, which must not hide this failure.
            throw failure(core::ValueFault::migration_failed, "migration_failed");
        }
        issues.push_back(trial->row(MigrationOutcome::conversion_failed, "migration_failed", true,
                                    record, actual));
    } catch (const core::StateError &error) {
        if (context.mode != core::MigrationMode::assessment) {
            throw;
        }
        const auto unreadable = error.reason() != core::StateFault::migration_transaction_control;
        issues.push_back(trial->row(unreadable ? MigrationOutcome::unreadable
                                               : MigrationOutcome::conversion_failed,
                                    callback_reason(error.reason()), true, record, actual));
    } catch (const base::Damaged &) {
        if (context.mode != core::MigrationMode::assessment) {
            throw;
        }
        issues.push_back(trial->row(MigrationOutcome::unreadable, "migration_scan_incomplete", true,
                                    record, actual));
    }
    if (issues.empty()) {
        issues.push_back(trial->row(
            script ? MigrationOutcome::passes_after_conversion : MigrationOutcome::passes_unchanged,
            script ? "passes_after_conversion" : "passes_unchanged", false, record, actual));
    }
    if (std::ranges::any_of(issues, &core::MigrationReportRow::blocks_publication)) {
        trial->writes.clear();
    } else {
        trial->finish_placements();
    }
    return {std::move(issues),
            std::move(trial->writes),
            std::move(trial->reads),
            std::move(trial->retained_rows),
            runner_attestation,
            first_blocking_phase.value_or(phase),
            std::move(first_blocking_cause)};
}

template <class View> class TrialScan {
  public:
    TrialScan(Assessment<View> &assessment, const PinnedView<View> &pin,
              std::vector<core::MigrationReadEvidence> &reads,
              PriorAssessmentReader<View> prior = {})
        : assessment_(assessment), pin_(pin), reads_(reads), prior_(std::move(prior)),
          context_{pin.view,
                   pin.view,
                   pin.view.view_identity(),
                   assessment.prepared->database,
                   pin.label,
                   assessment.prepared->migration,
                   *pin.source,
                   *pin.target,
                   assessment.prepared->normalized.script,
                   assessment.prepared->script_manifest ? &*assessment.prepared->script_manifest
                                                        : nullptr,
                   assessment.prepared->normalized.input_definitions,
                   assessment.prepared->normalized.output_definitions,
                   assessment.prepared->normalized.validator_policy,
                   assessment.prepared->runner,
                   core::MigrationMode::assessment,
                   std::nullopt} {}

    const TrialResult &evaluate(Uuid record) {
        if (const auto cached = completed_.find(record); cached != completed_.end()) {
            return cached->second;
        }
        if (!active_.insert(record).second) {
            throw core::ValueError(core::ValueFault::migration_cycle);
        }

        struct Active {
            std::set<Uuid> &records;
            Uuid selected;

            ~Active() {
                records.erase(selected);
            }
        };

        const Active active{active_, record};
        TrialResult result;
        try {
            const auto old = read_prior(record);
            auto context = with_data(*old.physical);
            result = evaluate_step(context, record, *old.slots, resolve_target_, resolve_source_);
            if (result.runtime) {
                remember_runtime(*result.runtime, context.script->runtime_manifest);
            }
            if (std::ranges::none_of(result.issues,
                                     &core::MigrationReportRow::blocks_publication)) {
                const auto *actual =
                    descriptor(context.target.graph, context.data.concept_of(record));
                for (const auto &[address, slot] : *old.slots) {
                    const auto *surviving = binding(actual, std::get<1>(address));
                    if (surviving && surviving->definition == slot.definition) {
                        result.writes.try_emplace(address, slot);
                    }
                }
            }
        } catch (const core::StateError &error) {
            result.issues.push_back(report_row(
                *assessment_.prepared, pin_, MigrationOutcome::unreadable,
                callback_reason(error.reason()), true, record, pin_.view.concept_of(record)));
        } catch (const core::ValueError &error) {
            result.issues.push_back(report_row(
                *assessment_.prepared, pin_, MigrationOutcome::conversion_failed,
                callback_reason(error.reason()), true, record, pin_.view.concept_of(record)));
        }
        std::move(result.reads.begin(), result.reads.end(), std::back_inserter(reads_));
        return completed_.emplace(record, std::move(result)).first->second;
    }

  private:
    void remember_runtime(const core::MigrationDigest &digest, std::string_view manifest) {
        if (assessment_.runtime) {
            if (assessment_.runtime != digest) {
                throw core::StateError(core::StateFault::migration_dependency_changed);
            }
            return;
        }
        assessment_.runtime = digest;
        assessment_.runtime_manifest = manifest;
    }

    TrialContext<View> with_data(const View &data) const {
        return {data,
                context_.receiving,
                context_.capture,
                context_.database,
                context_.label,
                context_.migration,
                context_.source,
                context_.target,
                context_.script,
                context_.manifest,
                context_.input_definitions,
                context_.output_definitions,
                context_.validator_policy,
                context_.runner,
                context_.mode,
                context_.attempt,
                context_.resolve_independent_targets};
    }

    ProjectedRecord<View> read_prior(Uuid record) {
        if (!prior_) {
            static const StepSlots empty;
            return {&context_.data, &empty};
        }
        const auto selected = prior_(record);
        if (prior_reads_.insert(record).second) {
            reads_.insert(reads_.end(), selected.reads.begin(), selected.reads.end());
        }
        if (selected.runtime) {
            remember_runtime(*selected.runtime, selected.runtime_manifest);
        }
        return selected.projected;
    }

    ProjectedRecord<View> target(Uuid record) {
        const auto &result = evaluate(record);
        for (const auto &row : result.issues) {
            if (row.blocks_publication) {
                throw core::ValueError(row.reason == "migration_cycle"
                                           ? core::ValueFault::migration_cycle
                                           : core::ValueFault::migration_failed);
            }
        }
        return {read_prior(record).physical, &result.writes};
    }

    Assessment<View> &assessment_;
    const PinnedView<View> &pin_;
    std::vector<core::MigrationReadEvidence> &reads_;
    PriorAssessmentReader<View> prior_;
    std::set<Uuid> prior_reads_;
    TrialContext<View> context_;
    std::set<Uuid> active_;
    std::map<Uuid, TrialResult> completed_;
    typename Trial<View>::ResolveRecord resolve_target_ = [this](Uuid record) {
        return target(record);
    };
    typename Trial<View>::ResolveRecord resolve_source_ = [this](Uuid record) {
        return read_prior(record);
    };
};

template <class View>
core::MigrationAssessment assess(std::shared_ptr<const Prepared<View>> prepared,
                                 const core::MigrationReportSink &sink,
                                 const PriorAssessmentFactory<View> &make_prior = {}) {
    auto result = std::make_shared<Assessment<View>>();
    result->prepared = std::move(prepared);
    bool stop = false;
    for (const auto &pin : result->prepared->views) {
        if (!pin.scan) {
            continue;
        }
        auto summary = counts();
        const auto prior_blocks = result->blocking;
        std::vector<core::MigrationReadEvidence> reads;
        const auto deliver = [&](const core::MigrationReportRow &row) {
            const auto index = static_cast<std::size_t>(row.outcome);
            ++result->results.at(index).second;
            ++summary.at(index).second;
            if (row.blocks_publication) {
                ++result->blocking;
            }
            if (row.outcome == MigrationOutcome::unreadable) {
                result->finished = false;
            }
            if (sink) {
                const core::MigrationCallbackScope callback;
                if (!sink(row)) {
                    result->finished = false;
                    stop = true;
                }
            }
        };
        for (const auto &row : pin.issues) {
            deliver(row);
            if (stop) {
                break;
            }
        }
        if (!stop && pin.affected && pin.target && pin.issues.empty()) {
            const auto subject = result->prepared->normalized.subject_concept;
            std::vector<Uuid> instances;
            bool unreadable = false;
            try {
                instances = pin.view.instances_of(subject);
            } catch (const base::Damaged &) {
                unreadable = true;
            } catch (const core::KeyError &) {
                unreadable = true;
            } catch (const core::StateError &) {
                unreadable = true;
            }
            if (unreadable) {
                deliver(report_row(*result->prepared, pin, MigrationOutcome::unreadable,
                                   "migration_scan_incomplete", true));
            }
            std::ranges::sort(instances);
            instances.erase(std::unique(instances.begin(), instances.end()), instances.end());
            TrialScan trials(*result, pin, reads,
                             make_prior ? make_prior(pin) : PriorAssessmentReader<View>{});
            for (const auto record : instances) {
                for (const auto &row : trials.evaluate(record).issues) {
                    deliver(row);
                    if (stop) {
                        break;
                    }
                }
                if (stop) {
                    break;
                }
            }
        }
        const auto digest = encoding::digest(encoding::read_set(reads));
        std::move(reads.begin(), reads.end(), std::back_inserter(result->reads));
        if (pin.target) {
            result->scans.emplace_back(
                pin.topology.handle,
                encoding::digest(encoding::scan(pin.topology.handle, pin.topology.version,
                                                pin.source->digest, pin.target->digest, digest,
                                                summary, result->blocking - prior_blocks)));
        }
        if (stop) {
            break;
        }
    }
    result->read_hash = encoding::digest(encoding::read_set(result->reads));
    result->assessment_hash = encoding::digest(encoding::assessment(
        result->proposal_digest(), result->topology_digest(), result->runtime, result->read_hash,
        result->scans, result->results, result->blocking, result->finished, result->eligible()));
    return core::MigrationAssessment(std::move(result));
}
} // namespace gyldan::engine::migration
