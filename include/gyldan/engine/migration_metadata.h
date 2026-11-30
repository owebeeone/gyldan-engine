// Ordinary model records for the migration vocabulary, transitions and receipts.
#pragma once

#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/engine/migration.h>
#include <gyldan/json/json.h>

namespace gyldan::engine::migration {
inline constexpr auto migration_head_definition =
    Uuid::parse("cf749cb5-f5da-5fc5-9e5f-9b7ea76141cb");
inline constexpr std::string_view migration_head_property = "migration_head";
inline constexpr std::string_view applied_store_property = "migration_applied";
inline constexpr std::size_t max_conversion_steps = 64;

struct MetadataBatch {
    std::vector<InstanceDelta> instances;
    std::vector<SlotDelta> slots;
    std::vector<StoreDelta> stores;

    void put(Uuid record, std::string_view property, Value value, Key key = Key::none()) {
        slots.push_back({{record, std::string(property), std::move(key)}, std::move(value)});
    }
};

enum class BindingRole { publisher, overlay, cow_retained };

struct StoredBinding {
    Uuid id;
    Uuid handle;
    MigrationSchemaSnapshot source;
    MigrationSchemaSnapshot target;
    core::Version source_version;
    BindingRole role;
    bool closed;
    core::MigrationDigest topology_digest;
    core::MigrationDigest scan_digest;
};

struct StoredTransition {
    Uuid id;
    Uuid concept_id;
    std::string name;
    MigrationSchemaSnapshot source;
    MigrationSchemaSnapshot target;
    std::optional<core::PythonMigrationScript> script;
    std::vector<Uuid> depends_on;
    std::vector<Uuid> input_definitions;
    std::vector<Uuid> output_definitions;
    core::ValidatorRetention validator_policy;
    std::vector<StoredBinding> bindings;
    core::MigrationDigest assessment_digest;
};

enum class ReceiptKind { converted, created };

struct AppliedReceipt {
    Uuid id;
    Uuid owner;
    Uuid record;
    Uuid concept_id;
    ReceiptKind kind;
    Uuid target_schema;
    std::optional<Uuid> source_schema;
    std::vector<Uuid> path;
    std::optional<core::Version> source_version;
    std::optional<core::MigrationDigest> runtime_digest;
    std::vector<core::MigrationReadEvidence> read_set;
    std::vector<core::MigrationReadEvidence> retained;
    core::MigrationDigest writes_digest;
};

inline bool is_metadata_concept(Uuid id) noexcept {
    return id == migration_concept || id == migration_schema_concept ||
           id == migration_binding_concept || id == migration_applied_concept;
}

namespace metadata_detail {
using core::MigrationDigest;
using core::MigrationReadEvidence;
using core::PropertyType;
using core::Version;
using namespace std::string_view_literals;

constexpr std::string_view transition_format = "gyldan.migration.v1";
constexpr std::string_view schema_format = "gyldan.migration_schema.v1";
constexpr std::string_view binding_format = "gyldan.migration_binding.v1";
constexpr std::string_view receipt_format = "gyldan.migration_applied.v1";

struct VocabularyConcept {
    Uuid id;
    std::string_view name;
};

inline constexpr std::array vocabulary_concepts{
    VocabularyConcept{migration_concept, "Migration"},
    VocabularyConcept{migration_schema_concept, "MigrationSchema"},
    VocabularyConcept{migration_binding_concept, "MigrationBinding"},
    VocabularyConcept{migration_applied_concept, "MigrationApplied"}};

struct VocabularyField {
    Uuid id;
    Uuid owner;
    std::string_view name;
    PropertyType type;
    std::optional<Uuid> target;
    bool required;
    bool keyed;
};

constexpr VocabularyField field(std::string_view id, Uuid owner, std::string_view name,
                                bool required = true) {
    return {Uuid::parse(id), owner, name, PropertyType::string, std::nullopt, required, false};
}

constexpr VocabularyField reference(std::string_view id, Uuid owner, std::string_view name,
                                    Uuid target, bool required = true, bool keyed = false) {
    return {Uuid::parse(id), owner, name, PropertyType::concept_instance, target, required, keyed};
}

// UUIDv5(Core namespace, "migration.v1/property/<owner>.<field>").
inline constexpr std::array vocabulary_fields{
    field("5bcc467e-dde1-5ebb-a6dd-1c6cf8c6f3ab", migration_concept, "format"),
    field("8bed0cb2-054c-53c0-b934-4a41dd44bf82", migration_concept, "name"),
    reference("2422c55b-ccba-5e94-a9d9-17a4d9726356", migration_concept, "concept",
              core::builtins::concept_id),
    reference("12d6edf6-f6e0-5ae9-adb0-7c1a718ab436", migration_concept, "source_schema",
              migration_schema_concept),
    reference("db264599-8df8-512a-9f6d-c9a35ebfa83d", migration_concept, "target_schema",
              migration_schema_concept),
    field("721ce325-ba3c-5848-8edb-d15e33979468", migration_concept, "kind"),
    field("558d3519-8cd8-558a-9030-005aac7fb22e", migration_concept, "python_source", false),
    field("0ac0b272-e897-5ca8-a2b0-8511d3799beb", migration_concept, "python_class", false),
    field("b420d008-ccd4-55eb-8c25-cfa791677564", migration_concept, "source_digest", false),
    field("fd62b890-dac1-5fd6-bd88-d66b91c9189b", migration_concept, "runtime_manifest", false),
    reference("1466e5db-1df5-50b2-8c0b-3200114c06a1", migration_concept, "depends_on",
              migration_concept, false, true),
    field("c8f443f3-7c79-58b1-af05-017cf830781e", migration_concept, "input_definitions"),
    field("b720c68b-8da7-5585-b381-c962f830e5e6", migration_concept, "output_definitions"),
    field("cb30b1a8-bed9-5892-bc1d-7214bc2070e3", migration_concept, "validator_policy"),
    reference("ae337983-360a-5122-b00b-b73fbf032e23", migration_concept, "bindings",
              migration_binding_concept, false, true),
    field("a7b8b979-f2ac-5244-9513-b9d72b873c2a", migration_concept, "assessment_digest"),
    field("3d90160b-a977-5507-bb29-097d989b9154", migration_schema_concept, "format"),
    reference("bb83b120-5d0e-55df-b8e7-f6675e1f1851", migration_schema_concept, "concept",
              core::builtins::concept_id),
    field("5c71f863-fabe-5b2b-95f2-4da1ac2378a5", migration_schema_concept, "view"),
    field("86fe31df-c200-538c-b5e1-f4d63932b899", migration_schema_concept, "graph"),
    field("0add42fa-e067-52f8-bbdb-dcbed2b29f06", migration_schema_concept, "digest"),
    field("83a354ee-9dc7-5a15-9c5e-4d71c964768f", migration_binding_concept, "format"),
    reference("e3525124-5306-5173-96e5-59001852af1a", migration_binding_concept, "migration",
              migration_concept),
    field("6c7f02e8-9731-53e2-ae75-903626b49212", migration_binding_concept, "handle_uuid"),
    reference("1aaf29f3-3bc1-50dc-9490-738f1c2bb8e0", migration_binding_concept, "source_schema",
              migration_schema_concept),
    reference("7bdd75ec-0bd6-548a-8cba-cac3bef584ae", migration_binding_concept, "target_schema",
              migration_schema_concept),
    field("03db3b87-5c65-5643-a460-62babad72d8b", migration_binding_concept, "source_version"),
    field("f07f980c-ca4e-54be-a0f8-a5cb9c97d516", migration_binding_concept, "role"),
    VocabularyField{Uuid::parse("e561c2ef-ba1f-5707-bc4a-4bd9bb068abb"), migration_binding_concept,
                    "closed", PropertyType::boolean, std::nullopt, true, false},
    field("d28deb2e-632c-509b-a414-78d82311be40", migration_binding_concept, "topology_digest"),
    field("5346fc6f-6ec7-599b-ae71-b355b6cb2525", migration_binding_concept, "scan_digest"),
    field("8a8b5904-faf8-5304-9228-3fee07aae874", migration_applied_concept, "format"),
    field("40a538de-9c1e-5bbc-9af3-cac9e7dea6a0", migration_applied_concept, "owner_uuid"),
    field("eeb51d3c-62a7-5659-a842-8823f75a03f7", migration_applied_concept, "record_uuid"),
    reference("dfd306a1-506e-5fe2-88af-bda59c61225f", migration_applied_concept, "concept",
              core::builtins::concept_id),
    field("644e279b-120a-54e8-a4e7-261172a4b7bc", migration_applied_concept, "kind"),
    reference("93a61c5b-0d9f-5efb-a315-a7385f54131f", migration_applied_concept, "target_schema",
              migration_schema_concept),
    reference("afcd532f-e0c2-5348-b929-9ba4b69c7f71", migration_applied_concept, "source_schema",
              migration_schema_concept, false),
    field("a1ac2377-6c76-5ec2-94f1-9f134d32dbe8", migration_applied_concept, "path"),
    field("81a2d9c3-5879-5813-aad6-7ec6489f01dc", migration_applied_concept, "source_version",
          false),
    field("838feb64-b7e0-5132-8353-24a82760516c", migration_applied_concept, "runtime_digest",
          false),
    field("f34513b0-2bce-5085-9f50-d6dcbb359690", migration_applied_concept, "read_set"),
    field("b1ea43a4-0554-5bc8-9501-88246ea2941c", migration_applied_concept, "retained"),
    field("7ec02432-66dd-51db-bf01-cf4ced49c1c4", migration_applied_concept, "writes_digest"),
    VocabularyField{migration_head_definition, core::builtins::concept_id, migration_head_property,
                    PropertyType::concept_instance, migration_concept, false, false}};

inline Value text(std::string_view value) {
    return Value::string(std::string(value));
}

[[noreturn]] inline void vocabulary_conflict() {
    throw core::ValueError(core::ValueFault::migration_vocabulary_conflict);
}

[[noreturn]] inline void missing_dependency() {
    throw core::ValueError(core::ValueFault::migration_dependency_missing);
}

[[noreturn]] inline void path_conflict() {
    throw core::ValueError(core::ValueFault::migration_conflict);
}

inline MetadataBatch vocabulary_rows() {
    MetadataBatch batch;
    for (const auto &item : vocabulary_concepts) {
        batch.instances.push_back({item.id, core::builtins::concept_id});
        batch.put(item.id, "name", text(item.name));
    }
    for (const auto &item : vocabulary_fields) {
        batch.instances.push_back({item.id, core::builtins::property_id});
        batch.put(item.id, "name", text(item.name));
        batch.put(item.id, "property_type", text(core::type_name(item.type)));
        batch.put(item.id, "required", Value::boolean(item.required));
        batch.put(item.id, "shape",
                  text(item.keyed    ? "map"
                       : item.target ? "reference"
                                     : "scalar"));
        if (item.target) {
            batch.put(item.id, "target_concept", Value::reference(*item.target));
        }
        if (item.owner == migration_concept && item.name == "name") {
            batch.put(item.id, "validator", text(core::builtins::name_validator));
        }
        batch.put(item.owner, "properties", Value::reference(item.id),
                  Key::text(std::string(item.name)));
    }
    return batch;
}

template <class View> void check_payloads(const View &view, const MetadataBatch &batch) {
    for (const auto &write : batch.slots) {
        check_storage_payload(view, *write.value);
    }
}

template <class View> void require_kind(const View &view, Uuid record, Uuid concept_id) {
    const auto origin = view.instance_origin(record);
    if (!origin) {
        missing_dependency();
    }
    if (origin->first != concept_id) {
        invalid();
    }
}

inline Uuid uuid(std::string_view text) {
    try {
        const auto id = Uuid::parse(text);
        if (id.is_nil() || id.text() != text) {
            invalid();
        }
        return id;
    } catch (const base::InvalidArgument &) {
        invalid();
    }
}

inline Uuid ref(const Value &value) {
    if (!value.is_reference() || value.is_null_reference() || value.as_reference()->is_nil()) {
        invalid();
    }
    return *value.as_reference();
}

inline unsigned nibble(char byte) {
    if (byte >= '0' && byte <= '9') {
        return static_cast<unsigned>(byte - '0');
    }
    if (byte >= 'a' && byte <= 'f') {
        return static_cast<unsigned>(byte - 'a') + 10;
    }
    invalid();
}

inline MigrationDigest digest(std::string_view text) {
    if (!manifest_digest_text(text)) {
        invalid();
    }
    MigrationDigest result;
    for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = static_cast<std::uint8_t>(nibble(text[i * 2]) * 16 + nibble(text[i * 2 + 1]));
    }
    return result;
}

template <class Integer> Integer decimal(std::string_view text) {
    Integer result{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
    if (error != std::errc{} || end != text.data() + text.size() ||
        std::to_string(result) != text) {
        invalid();
    }
    return result;
}

inline double real(std::string_view text) {
    if (text.size() != 16) {
        invalid();
    }
    std::uint64_t bits{};
    for (const char byte : text) {
        bits = (bits << 4) | nibble(byte);
    }
    return std::bit_cast<double>(bits);
}

inline core::BigInt bigint_value(std::string_view text) {
    try {
        return core::BigInt::parse(text);
    } catch (const bigint::InvalidDecimal &) {
        invalid();
    }
}

inline json::Value member(json::Object object, std::string_view name) {
    if (const auto found = object.find(name)) {
        return *found;
    }
    invalid();
}

inline std::optional<std::string> optional_text(json::Value item) {
    return item.kind() == json::Kind::null ? std::nullopt
                                           : std::optional(std::string(item.as_string()));
}

inline std::optional<Uuid> optional_uuid(json::Value item) {
    return item.kind() == json::Kind::null ? std::nullopt : std::optional(uuid(item.as_string()));
}

inline json::Value tagged_payload(json::Array row) {
    if (row.size() != json::ElementCount::elements(2)) {
        invalid();
    }
    return *++row.begin();
}

inline Key decode_key(json::Value item) {
    const auto row = item.as_array();
    if (row.begin() == row.end()) {
        invalid();
    }
    const auto tag = (*row.begin()).as_string();
    if (tag == "none" && row.size() == json::ElementCount::elements(1)) {
        return Key::none();
    }
    const auto payload = tagged_payload(row);
    if (tag == "boolean") {
        return Key::flag(payload.as_bool());
    }
    if (tag == "integer") {
        return Key::integer(bigint_value(payload.as_string()));
    }
    if (tag == "float") {
        return Key::real(real(payload.as_string()));
    }
    if (tag == "text") {
        return Key::text(std::string(payload.as_string()));
    }
    invalid();
}

inline Value decode_value(json::Value item) {
    const auto row = item.as_array();
    if (row.begin() == row.end()) {
        invalid();
    }
    const auto tag = (*row.begin()).as_string();
    if (tag == "null" && row.size() == json::ElementCount::elements(1)) {
        return Value::null();
    }
    const auto payload = tagged_payload(row);
    if (tag == "text") {
        return text(payload.as_string());
    }
    if (tag == "integer") {
        return Value::integer(
            core::NumericCodec::integer(decimal<std::int64_t>(payload.as_string())));
    }
    if (tag == "real") {
        return Value::real(real(payload.as_string()));
    }
    if (tag == "bigint") {
        return Value::bigint(bigint_value(payload.as_string()));
    }
    if (tag == "boolean") {
        return Value::boolean(payload.as_bool());
    }
    if (tag == "reference") {
        const auto id = optional_uuid(payload);
        return id ? Value::reference(*id) : Value::null_reference();
    }
    invalid();
}

inline std::vector<Uuid> decode_ids(json::Value item) {
    std::vector<Uuid> ids;
    std::set<Uuid> seen;
    for (const auto value : item.as_array()) {
        const auto id = uuid(value.as_string());
        if (!seen.insert(id).second) {
            invalid();
        }
        ids.push_back(id);
    }
    return ids;
}

inline Version decode_version(json::Value item) {
    std::vector<core::LayerChange> result;
    for (const auto value : item.as_array()) {
        const auto pair = value.as_array();
        if (pair.size() != json::ElementCount::elements(2)) {
            invalid();
        }
        auto entry = pair.begin();
        const auto handle = uuid((*entry).as_string());
        const auto change = decimal<std::uint64_t>((*++entry).as_string());
        result.push_back({handle, core::ChangeNumberCodec::from_external(change)});
    }
    return Version(std::move(result));
}

inline PropertyDefinition decode_definition(json::Value item) {
    const auto object = item.as_object();
    const auto value = member(object, "default_value");
    const auto name = member(object, "name").as_string();
    core::require_property_name(name);
    return {uuid(member(object, "definition").as_string()),
            std::string(name),
            core::parse_type(member(object, "type").as_string()),
            member(object, "required").as_bool() ? core::Required::required
                                                 : core::Required::optional,
            value.kind() == json::Kind::null ? std::nullopt : std::optional(decode_value(value)),
            optional_uuid(member(object, "target_concept")),
            optional_text(member(object, "python_name")),
            optional_text(member(object, "shape")),
            optional_text(member(object, "element_type")),
            optional_text(member(object, "value_type")),
            optional_text(member(object, "validator"))};
}

inline Graph decode_graph(json::Value item) {
    Graph result;
    for (const auto value : item.as_array()) {
        const auto object = value.as_object();
        std::vector<PropertyDefinition> properties;
        for (const auto &property : member(object, "properties").as_array()) {
            properties.push_back(decode_definition(property));
        }
        result.push_back({uuid(member(object, "concept_id").as_string()),
                          std::string(member(object, "name").as_string()),
                          decode_ids(member(object, "extends")), std::move(properties),
                          optional_text(member(object, "python_name"))});
    }
    return result;
}

inline std::vector<MigrationReadEvidence> decode_evidence(json::Value item) {
    std::vector<MigrationReadEvidence> result;
    for (const auto value : item.as_array()) {
        const auto object = value.as_object();
        auto &row = result.emplace_back(MigrationReadEvidence{
            uuid(member(object, "handle").as_string()), decode_version(member(object, "version")),
            uuid(member(object, "record").as_string()), optional_uuid(member(object, "definition")),
            std::string(member(object, "property").as_string()), decode_key(member(object, "key")),
            std::string(member(object, "kind").as_string()),
            uuid(member(object, "step").as_string()),
            std::string(member(object, "side").as_string()),
            digest(member(object, "digest").as_string())});
        const bool record_read = row.kind == "schema" || row.kind == "existence";
        if (row.handle != row.version.layers().front().handle ||
            (row.side != "source" && row.side != "target") ||
            (!record_read && row.kind != "slot" && row.kind != "keys" && row.kind != "ordered_keys") ||
            (record_read && (!row.property.empty() || row.definition)) ||
            (!record_read && row.property.empty()) || (row.kind != "slot" && !row.key.is_none())) {
            invalid();
        }
    }
    return result;
}

inline std::string evidence_bytes(const std::vector<MigrationReadEvidence> &rows) {
    constexpr std::string_view prefix = R"(["gyldan.migration.read_set.v1",)";
    auto bytes = encoding::read_set(rows);
    return bytes.substr(prefix.size(), bytes.size() - prefix.size() - 1);
}

template <class Decode, class Encode>
auto canonical(std::string_view bytes, Decode decode, Encode encode) {
    check_size(bytes, metadata_limit);
    try {
        const auto document =
            json::Document::parse(bytes, {.max_depth = json::NestingDepth::levels(8)});
        const auto result = decode(document.root());
        if (encode(result) != bytes) {
            invalid();
        }
        return result;
    } catch (const json::KindMismatch &) {
        invalid();
    } catch (const json::ParseError &) {
        invalid();
    }
}

inline Version version(std::string_view bytes) {
    return canonical(bytes, decode_version, encoding::version);
}

inline Graph graph(std::string_view bytes) {
    return canonical(bytes, decode_graph, encoding::graph);
}

inline std::vector<Uuid> id_set(std::string_view bytes) {
    return canonical(bytes, decode_ids, encoding::detail::id_set);
}

inline std::vector<Uuid> ordered_ids(std::string_view bytes) {
    return canonical(bytes, decode_ids, encoding::detail::ordered_ids);
}

inline std::vector<MigrationReadEvidence> evidence(std::string_view bytes) {
    return canonical(bytes, decode_evidence, evidence_bytes);
}
} // namespace metadata_detail

inline bool is_vocabulary_record(Uuid id) noexcept {
    return is_metadata_concept(id) ||
           std::ranges::any_of(metadata_detail::vocabulary_fields,
                               [&](const auto &item) { return item.id == id; });
}

template <class View> MetadataBatch vocabulary_batch(const View &view) {
    using namespace metadata_detail;
    auto batch = vocabulary_rows();
    const bool existing = std::ranges::any_of(batch.instances, [&](const auto &item) {
        return view.instance_origin(item.instance).has_value();
    });
    const auto head = view.resolve_slot(core::builtins::concept_id, "properties",
                                        Key::text(std::string(migration_head_property)));
    if (!existing && !head.layer) {
        for (const auto id : view.visible_concepts()) {
            const auto name = view.try_get(id, "name");
            if (name && name->is_string() &&
                std::ranges::any_of(vocabulary_concepts, [&](const auto &item) {
                    return item.name == name->as_string();
                })) {
                vocabulary_conflict();
            }
        }
        check_payloads(view, batch);
        return batch;
    }

    for (const auto &item : batch.instances) {
        const auto origin = view.instance_origin(item.instance);
        if (!origin || origin->first != item.concept_id) {
            vocabulary_conflict();
        }
    }
    for (const auto &item : batch.slots) {
        if (view.try_get(item.slot.instance, item.slot.property, item.slot.key) != item.value) {
            vocabulary_conflict();
        }
    }
    for (const auto &item : vocabulary_concepts) {
        const auto expected =
            std::ranges::count(vocabulary_fields, item.id, &VocabularyField::owner);
        if (!std::cmp_equal(view.keys(item.id, "properties").size(), expected) ||
            !view.keys(item.id, "extends").empty() || view.try_get(item.id, "python_name") ||
            view.try_get(item.id, "properties") || view.try_get(item.id, "extends")) {
            vocabulary_conflict();
        }
    }
    for (const auto &item : vocabulary_fields) {
        for (const auto name : {"default", "python_name", "element_type", "value_type"}) {
            if (view.try_get(item.id, name)) {
                vocabulary_conflict();
            }
        }
        if ((!item.target && view.try_get(item.id, "target_concept")) ||
            ((item.owner != migration_concept || item.name != "name") &&
             view.try_get(item.id, "validator"))) {
            vocabulary_conflict();
        }
    }
    return {};
}

// Use raw ordinary reads, including captured pending state. This must never
// invoke the migration-aware record resolver recursively.
template <class View> std::optional<Uuid> migration_head(const View &view, Uuid subject) {
    const auto head = view.try_get(subject, migration_head_property);
    return head ? std::optional(metadata_detail::ref(*head)) : std::nullopt;
}

namespace metadata_detail {
template <class View> class Record {
  public:
    Record(const View &view, Uuid id, Uuid concept_id, std::string_view format)
        : view_(view), id_(id) {
        require_kind(view_, id_, concept_id);
        for (const auto &field : vocabulary_fields) {
            if (field.owner != concept_id) {
                continue;
            }
            const auto value = read(field.name);
            if ((!value && field.required) ||
                (value && (field.keyed || value->type() != field.type)) ||
                (!field.keyed && !view_.keys(id_, field.name).empty())) {
                invalid();
            }
        }
        if (string("format") != format) {
            invalid();
        }
    }

    std::optional<Value> read(std::string_view name) const {
        return view_.try_get(id_, name);
    }

    Value required(std::string_view name) const {
        if (const auto value = read(name)) {
            return *value;
        }
        invalid();
    }

    std::string string(std::string_view name) const {
        const auto value = required(name);
        const auto &content = value.as_string();
        check_size(content, metadata_limit);
        return content;
    }

    Uuid reference(std::string_view name) const {
        return ref(required(name));
    }

    std::vector<std::pair<Uuid, Uuid>> references(std::string_view name) const {
        std::vector<std::pair<Uuid, Uuid>> result;
        for (const auto &key : view_.keys(id_, name)) {
            if (key.kind() != core::KeyKind::text) {
                invalid();
            }
            const auto value = view_.try_get(id_, name, key);
            if (!value) {
                invalid();
            }
            result.emplace_back(uuid(key.as_text()), ref(*value));
        }
        return result;
    }

  private:
    const View &view_;
    Uuid id_;
};

inline std::string_view role_name(BindingRole role) {
    switch (role) {
    case BindingRole::publisher:
        return "publisher";
    case BindingRole::overlay:
        return "overlay";
    case BindingRole::cow_retained:
        return "cow_retained";
    }
    invalid();
}

inline BindingRole binding_role(std::string_view value) {
    for (const auto role :
         {BindingRole::publisher, BindingRole::overlay, BindingRole::cow_retained}) {
        if (role_name(role) == value) {
            return role;
        }
    }
    invalid();
}

inline std::string_view policy_name(core::ValidatorRetention policy) {
    switch (policy) {
    case core::ValidatorRetention::retain_existing:
        return "retain_existing";
    case core::ValidatorRetention::require_repair:
        return "require_repair";
    }
    invalid();
}

inline core::ValidatorRetention retention_policy(std::string_view value) {
    for (const auto policy :
         {core::ValidatorRetention::retain_existing, core::ValidatorRetention::require_repair}) {
        if (policy_name(policy) == value) {
            return policy;
        }
    }
    invalid();
}

inline void validate_snapshot(const MigrationSchemaSnapshot &item) {
    if (item.id.is_nil() || !descriptor(item.graph, item.subject_concept)) {
        invalid();
    }

    struct Edges {
        std::size_t parents = 0;
        std::vector<Uuid> children;
    };

    std::map<Uuid, Edges> ancestry;
    for (const auto &concept_item : item.graph) {
        if (!ancestry.try_emplace(concept_item.concept_id).second) {
            invalid();
        }
    }
    for (const auto &concept_item : item.graph) {
        std::set<Uuid> parents;
        for (const auto id : concept_item.extends) {
            const auto found = ancestry.find(id);
            if (found == ancestry.end() || !parents.insert(id).second) {
                invalid();
            }
            found->second.children.push_back(concept_item.concept_id);
        }
        ancestry.at(concept_item.concept_id).parents = parents.size();
        for (const auto &property : concept_item.properties) {
            if (property.target_concept && !ancestry.contains(*property.target_concept)) {
                invalid();
            }
        }
    }
    std::vector<Uuid> ready;
    for (const auto &[id, edges] : ancestry) {
        if (edges.parents == 0) {
            ready.push_back(id);
        }
    }
    for (std::size_t i = 0; i < ready.size(); ++i) {
        for (const auto child : ancestry.at(ready[i]).children) {
            if (--ancestry.at(child).parents == 0) {
                ready.push_back(child);
            }
        }
    }
    if (ready.size() != ancestry.size()) {
        invalid();
    }
    const auto bytes = encoding::graph(item.graph);
    check_size(bytes, metadata_limit);
    if (encoding::digest(bytes) != item.digest) {
        invalid();
    }
}

inline bool same_snapshot(const MigrationSchemaSnapshot &a, const MigrationSchemaSnapshot &b) {
    return a.id == b.id && a.subject_concept == b.subject_concept && a.anchor == b.anchor &&
           a.digest == b.digest;
}

inline bool advances_layer(const Version &before, const Version &after, Uuid publisher) {
    const auto &old_layers = before.layers();
    const auto &new_layers = after.layers();
    if (old_layers.size() != new_layers.size()) {
        return false;
    }
    bool found_publisher = false;
    for (std::size_t i = 0; i < old_layers.size(); ++i) {
        const auto &old_layer = old_layers[i];
        const auto &new_layer = new_layers[i];
        if (old_layer.handle != new_layer.handle) {
            return false;
        }
        if (old_layer.handle == publisher) {
            found_publisher = true;
            if (new_layer.change <= old_layer.change ||
                core::ChangeNumberCodec::to_external(new_layer.change) -
                        core::ChangeNumberCodec::to_external(old_layer.change) !=
                    1) {
                return false;
            }
        } else if (old_layer.change != new_layer.change) {
            return false;
        }
    }
    return found_publisher;
}

inline bool exact_suffix(const Version &descendant, const Version &ancestor) {
    const auto &layers = descendant.layers();
    const auto &suffix = ancestor.layers();
    return layers.size() >= suffix.size() &&
           std::ranges::equal(
               std::ranges::subrange(layers.end() - static_cast<std::ptrdiff_t>(suffix.size()),
                                     layers.end()),
               suffix);
}

inline void validate_binding(const StoredTransition &step, const StoredBinding &item) {
    const auto publisher = step.source.anchor.layers().front().handle;
    if (item.id.is_nil() || item.source.subject_concept != step.concept_id ||
        item.target.subject_concept != step.concept_id ||
        item.source.anchor != item.source_version ||
        item.source_version.layers().front().handle != item.handle) {
        invalid();
    }
    switch (item.role) {
    case BindingRole::publisher:
        if (item.handle != publisher || !same_snapshot(item.source, step.source) ||
            !same_snapshot(item.target, step.target)) {
            invalid();
        }
        break;
    case BindingRole::overlay:
        if (item.handle == publisher ||
            !advances_layer(item.source.anchor, item.target.anchor, publisher) ||
            !exact_suffix(item.source.anchor, step.source.anchor) ||
            !exact_suffix(item.target.anchor, step.target.anchor)) {
            invalid();
        }
        break;
    case BindingRole::cow_retained:
        if (item.handle == publisher || item.source.digest != item.target.digest ||
            item.source.anchor != item.target.anchor) {
            invalid();
        }
        break;
    }
}

template <class View> void validate_transition(const View &view, const StoredTransition &step) {
    if (step.id.is_nil() || step.source.subject_concept != step.concept_id ||
        step.target.subject_concept != step.concept_id || step.source.id == step.target.id ||
        !advances_layer(step.source.anchor, step.target.anchor,
                        step.source.anchor.layers().front().handle)) {
        invalid();
    }
    schema::detail::validate_slot_name(view, step.name);
    if (step.script) {
        const auto &script = *step.script;
        check_size(script.source, script_limit);
        check_size(script.runtime_manifest, metadata_limit);
        encoding::detail::require_utf8(script.source);
        schema::detail::validate_slot_name(view, script.class_name);
        if (script.source.empty() || script.source_digest != encoding::digest(script.source)) {
            invalid();
        }
        (void)validate_manifest(script.runtime_manifest);
    }
    std::set<Uuid> dependencies;
    for (const auto id : step.depends_on) {
        if (id == step.id) {
            throw core::ValueError(core::ValueFault::migration_cycle);
        }
        if (!dependencies.insert(id).second) {
            invalid();
        }
        require_kind(view, id, migration_concept);
    }
    const auto validate_ids = [](const Graph &graph, const std::vector<Uuid> &ids) {
        for (const auto id : ids) {
            if (std::ranges::none_of(graph, [&](const auto &concept_item) {
                    return std::ranges::find(concept_item.properties, id,
                                             &PropertyDefinition::definition) !=
                           concept_item.properties.end();
                })) {
                missing_dependency();
            }
        }
    };
    validate_ids(step.source.graph, step.input_definitions);
    validate_ids(step.target.graph, step.output_definitions);
    std::set<Uuid> handles;
    std::set<Uuid> binding_records;
    for (const auto &item : step.bindings) {
        if (!handles.insert(item.handle).second || !binding_records.insert(item.id).second) {
            invalid();
        }
        validate_binding(step, item);
    }
}
} // namespace metadata_detail

template <class View> MigrationSchemaSnapshot read_schema(const View &view, Uuid id) {
    using namespace metadata_detail;
    const Record stored(view, id, migration_schema_concept, schema_format);
    const auto subject = stored.reference("concept");
    require_kind(view, subject, core::builtins::concept_id);
    MigrationSchemaSnapshot result{id, subject, version(stored.string("view")),
                                   graph(stored.string("graph")), digest(stored.string("digest"))};
    validate_snapshot(result);
    return result;
}

template <class View> StoredTransition read_transition(const View &view, Uuid id) {
    using namespace metadata_detail;
    const Record stored(view, id, migration_concept, transition_format);
    StoredTransition step{id,
                          stored.reference("concept"),
                          stored.string("name"),
                          read_schema(view, stored.reference("source_schema")),
                          read_schema(view, stored.reference("target_schema")),
                          std::nullopt,
                          {},
                          id_set(stored.string("input_definitions")),
                          id_set(stored.string("output_definitions")),
                          retention_policy(stored.string("validator_policy")),
                          {},
                          digest(stored.string("assessment_digest"))};
    const auto kind = stored.string("kind");
    if (kind == "python") {
        step.script.emplace(core::PythonMigrationScript{
            stored.string("python_source"), stored.string("python_class"),
            stored.string("runtime_manifest"), digest(stored.string("source_digest"))});
    } else if (kind != "identity" || stored.read("python_source") || stored.read("python_class") ||
               stored.read("source_digest") || stored.read("runtime_manifest")) {
        invalid();
    }
    for (const auto &[key, dependency] : stored.references("depends_on")) {
        if (key != dependency) {
            invalid();
        }
        step.depends_on.push_back(dependency);
    }
    for (const auto &[handle, binding] : stored.references("bindings")) {
        const Record item(view, binding, migration_binding_concept, binding_format);
        if (item.reference("migration") != id || uuid(item.string("handle_uuid")) != handle) {
            invalid();
        }
        step.bindings.push_back(
            {binding, handle, read_schema(view, item.reference("source_schema")),
             read_schema(view, item.reference("target_schema")),
             version(item.string("source_version")), binding_role(item.string("role")),
             item.required("closed").as_boolean(), digest(item.string("topology_digest")),
             digest(item.string("scan_digest"))});
    }
    validate_transition(view, step);
    const auto origin = view.instance_origin(id);
    if (origin->second != step.target.anchor.layers().front().handle) {
        invalid();
    }
    return step;
}

inline const StoredBinding *binding_for(const StoredTransition &step, Uuid handle) {
    const auto found = std::ranges::find(step.bindings, handle, &StoredBinding::handle);
    return found == step.bindings.end() ? nullptr : &*found;
}

inline const StoredBinding *binding_in_ancestry(const StoredTransition &step,
                                                const core::Version &view) {
    for (const auto &layer : view.layers()) {
        if (const auto *binding = binding_for(step, layer.handle)) {
            return binding;
        }
    }
    return nullptr;
}

namespace metadata_detail {
inline bool compatible_descriptor(const ConceptDescriptor &before, const ConceptDescriptor *after) {
    if (!after || before.name != after->name || before.python_name != after->python_name ||
        before.extends != after->extends) {
        return false;
    }
    for (const auto &property : before.properties) {
        const auto *next = binding(after, property.name);
        if (!next || *next != property) {
            return false;
        }
    }
    return std::ranges::all_of(after->properties, [&](const auto &property) {
        return binding(&before, property.name) || property.required != core::Required::required ||
               property.default_value.has_value();
    });
}
} // namespace metadata_detail

// This is the structural half of the compatible-tail proof. Publication must
// also prove that ordinary storage would expose no pre-existing slot for a
// fresh binding. Here that proof follows from the stored committed authority.
inline bool compatible_tail(const Graph &before, const Graph &after,
                            std::optional<Uuid> subject = std::nullopt) {
    return (!subject || descriptor(before, *subject)) &&
           std::ranges::all_of(before, [&](const auto &item) {
               return (subject && !derives_from(before, item.concept_id, *subject)) ||
                      metadata_detail::compatible_descriptor(item,
                                                             descriptor(after, item.concept_id));
           });
}

inline bool version_contains(const core::Version &capture, const core::Version &required) {
    const auto &layers = capture.layers();
    const auto &ancestry = required.layers();
    if (layers.size() < ancestry.size()) {
        return false;
    }
    const auto offset = layers.size() - ancestry.size();
    for (std::size_t index = 0; index < ancestry.size(); ++index) {
        const auto &visible = layers[index + offset];
        const auto &needed = ancestry[index];
        if (visible.handle != needed.handle || visible.change < needed.change) {
            return false;
        }
    }
    return true;
}

template <class View>
void validate_snapshot_view(const MigrationSchemaSnapshot &snapshot, const View &pinned) {
    using namespace metadata_detail;
    if (pinned.version() != snapshot.anchor) {
        missing_dependency();
    }
    std::vector<Uuid> ids;
    ids.reserve(snapshot.graph.size());
    for (const auto &item : snapshot.graph) {
        if (!pinned.instance_origin(item.concept_id)) {
            missing_dependency();
        }
        ids.push_back(item.concept_id);
    }
    if (encoding::digest(encoding::graph(capture_graph(pinned, ids))) != snapshot.digest) {
        path_conflict();
    }
}

// A predecessor is the subject's actual head at the next edge's captured
// source. Current parent history outside that Version cannot participate.
template <class View, class ViewAt>
std::vector<StoredTransition> visible_path(const View &view, Uuid subject, ViewAt &&view_at) {
    using namespace metadata_detail;
    auto head = migration_head(view, subject);
    std::set<Uuid> seen;
    std::vector<StoredTransition> result;
    while (head) {
        if (!seen.insert(*head).second) {
            throw core::ValueError(core::ValueFault::migration_cycle);
        }
        auto step = read_transition(view, *head);
        if (step.concept_id != subject ||
            (!result.empty() &&
             !compatible_tail(step.target.graph, result.back().source.graph, subject))) {
            path_conflict();
        }
        if (!version_contains(view.version(), step.target.anchor)) {
            missing_dependency();
        }
        const auto target = std::invoke(view_at, step.target.anchor);
        validate_snapshot_view(step.target, target);
        if (migration_head(target, subject) != step.id) {
            path_conflict();
        }
        require_kind(target, step.id, migration_concept);
        const auto source = std::invoke(view_at, step.source.anchor);
        validate_snapshot_view(step.source, source);
        head = migration_head(source, subject);
        if (head) {
            require_kind(source, *head, migration_concept);
        }
        if (source.instance_origin(step.id)) {
            throw core::ValueError(core::ValueFault::migration_cycle);
        }
        for (const auto dependency : step.depends_on) {
            require_kind(source, dependency, migration_concept);
        }
        result.push_back(std::move(step));
    }
    std::ranges::reverse(result);
    return result;
}

namespace metadata_detail {
template <class View>
void add_schema(MetadataBatch &batch, const View &view, const MigrationSchemaSnapshot &snapshot,
                std::map<Uuid, MigrationSchemaSnapshot> &added) {
    validate_snapshot(snapshot);
    if (const auto found = added.find(snapshot.id); found != added.end()) {
        if (!same_snapshot(found->second, snapshot)) {
            invalid();
        }
        return;
    }
    if (view.instance_origin(snapshot.id)) {
        if (!same_snapshot(read_schema(view, snapshot.id), snapshot)) {
            invalid();
        }
        return;
    }
    added.emplace(snapshot.id, snapshot);
    batch.instances.push_back({snapshot.id, migration_schema_concept});
    batch.put(snapshot.id, "format", text(schema_format));
    batch.put(snapshot.id, "concept", Value::reference(snapshot.subject_concept));
    batch.put(snapshot.id, "view", text(encoding::version(snapshot.anchor)));
    batch.put(snapshot.id, "graph", text(encoding::graph(snapshot.graph)));
    batch.put(snapshot.id, "digest", text(encoding::hex(snapshot.digest)));
}

template <class View> void check_new_records(const View &view, const MetadataBatch &batch) {
    std::set<Uuid> ids;
    for (const auto &item : batch.instances) {
        if (item.instance.is_nil() || view.instance_origin(item.instance) ||
            !ids.insert(item.instance).second) {
            invalid();
        }
    }
    check_payloads(view, batch);
    for (const auto &item : batch.stores) {
        check_storage_payload(view, item.value);
    }
}
} // namespace metadata_detail

// Encode immutable metadata as ordinary writes. The caller owns the separate
// authority, schema, and atomic transaction checks for attaching these rows.
template <class View>
MetadataBatch transition_batch(const View &view, const StoredTransition &step) {
    using namespace metadata_detail;
    require_kind(view, step.concept_id, core::builtins::concept_id);
    validate_transition(view, step);
    MetadataBatch batch;
    std::map<Uuid, MigrationSchemaSnapshot> added;
    add_schema(batch, view, step.source, added);
    add_schema(batch, view, step.target, added);
    batch.instances.push_back({step.id, migration_concept});
    batch.put(step.id, "format", text(transition_format));
    batch.put(step.id, "name", text(step.name));
    batch.put(step.id, "concept", Value::reference(step.concept_id));
    batch.put(step.id, "source_schema", Value::reference(step.source.id));
    batch.put(step.id, "target_schema", Value::reference(step.target.id));
    batch.put(step.id, "kind", text(step.script ? "python" : "identity"));
    if (step.script) {
        batch.put(step.id, "python_source", text(step.script->source));
        batch.put(step.id, "python_class", text(step.script->class_name));
        batch.put(step.id, "source_digest", text(encoding::hex(step.script->source_digest)));
        batch.put(step.id, "runtime_manifest", text(step.script->runtime_manifest));
    }
    for (const auto id : step.depends_on) {
        batch.put(step.id, "depends_on", Value::reference(id), Key::text(id.text()));
    }
    batch.put(step.id, "input_definitions", text(encoding::detail::id_set(step.input_definitions)));
    batch.put(step.id, "output_definitions",
              text(encoding::detail::id_set(step.output_definitions)));
    batch.put(step.id, "validator_policy", text(policy_name(step.validator_policy)));
    batch.put(step.id, "assessment_digest", text(encoding::hex(step.assessment_digest)));
    for (const auto &item : step.bindings) {
        add_schema(batch, view, item.source, added);
        add_schema(batch, view, item.target, added);
        batch.instances.push_back({item.id, migration_binding_concept});
        batch.put(item.id, "format", text(binding_format));
        batch.put(item.id, "migration", Value::reference(step.id));
        batch.put(item.id, "handle_uuid", text(item.handle.text()));
        batch.put(item.id, "source_schema", Value::reference(item.source.id));
        batch.put(item.id, "target_schema", Value::reference(item.target.id));
        batch.put(item.id, "source_version", text(encoding::version(item.source_version)));
        batch.put(item.id, "role", text(role_name(item.role)));
        batch.put(item.id, "closed", Value::boolean(item.closed));
        batch.put(item.id, "topology_digest", text(encoding::hex(item.topology_digest)));
        batch.put(item.id, "scan_digest", text(encoding::hex(item.scan_digest)));
        batch.put(step.id, "bindings", Value::reference(item.id), Key::text(item.handle.text()));
    }
    batch.put(step.concept_id, migration_head_property, Value::reference(step.id));
    check_new_records(view, batch);
    return batch;
}

inline Key receipt_key(Uuid record, Uuid target_schema) {
    return Key::text(record.text() + "/" + target_schema.text());
}

inline core::MigrationDigest patch_digest(Uuid record,
                                          std::vector<core::MigrationSlotPatch> slots) {
    using encoding::detail::array;
    const auto order = [](const auto &item) {
        return std::tie(item.slot.instance, item.definition, item.slot.property, item.slot.key,
                        item.output_owner);
    };
    std::ranges::sort(slots, {}, order);
    std::vector<std::string> rows;
    rows.reserve(slots.size());
    std::set<std::tuple<Uuid, Uuid, Key>> addresses;
    for (const auto &item : slots) {
        if (item.slot.instance != record || record.is_nil() || item.definition.is_nil() ||
            item.output_owner.is_nil() || item.slot.property.empty() ||
            !addresses.emplace(item.output_owner, item.definition, item.slot.key).second) {
            invalid();
        }
        rows.push_back(
            array({encoding::quoted(record.text()), encoding::quoted(item.definition.text()),
                   encoding::quoted(item.slot.property), encoding::key(item.slot.key),
                   item.value ? encoding::value(*item.value) : "null",
                   encoding::quoted(item.output_owner.text())}));
    }
    return encoding::digest(array(rows));
}

inline std::string encode_map_position(const core::MapPlacement &position) {
    return encoding::detail::array({encoding::quoted("durable"), encoding::quoted(position.token.origin.text()),
        encoding::quoted(std::to_string(position.token.rank))});
}

inline core::MigrationDigest empty_ordered_patch_digest() {
    return encoding::digest(encoding::detail::array({
        encoding::quoted("gyldan.migration.ordered_patch.v1"), "[]", "[]"}));
}

template <class View>
core::MigrationDigest ordered_patch_digest(const View &view, core::MigrationRecordPatch patch) {
    using encoding::detail::array;
    std::ranges::sort(patch.slots, {}, [](const auto &item) {
        return std::tie(item.slot.instance, item.definition, item.slot.property, item.slot.key,
                        item.output_owner);
    });
    std::vector<std::string> rows, witnesses;
    for (const auto &effect : patch.slots) {
        const auto &slot = effect.slot;
        const auto raw = view.resolve_slot(slot.instance, slot.property, slot.key);
        const auto binding = view.collection_definition(slot.instance, slot.property);
        const auto position = !slot.key.is_none() && raw.value && binding &&
                              binding->shape == "map" && binding->definition == effect.definition
            ? std::optional(view.map_placement(slot)) : std::nullopt;
        rows.push_back(array({encoding::quoted(slot.instance.text()), encoding::quoted(effect.definition.text()),
            encoding::quoted(slot.property), encoding::key(slot.key), raw.value ? encoding::value(*raw.value) : "null",
            encoding::quoted(effect.output_owner.text()), position ? encode_map_position(*position) : "null",
            position && position->recipe ? encoding::quoted(encoding::hex(*position->recipe)) : "null"}));
    }
    for (const auto &[definition, name] : patch.map_outputs) {
        const auto binding = view.collection_definition(patch.record, name);
        std::string traversal = "null";
        if (binding && binding->shape == "map" && binding->definition == definition) {
            std::vector<std::string> entries;
            for (const auto &key : view.ordered_map_keys(patch.record, name)) {
                const auto raw = view.resolve_slot(patch.record, name, key);
                if (!raw.layer) {
                    invalid();
                }
                entries.push_back(array({encoding::key(key),
                    array({encoding::quoted("layer"), encoding::quoted(raw.layer->text())}),
                    encode_map_position(view.map_placement({patch.record, name, key}))}));
            }
            traversal = array(entries);
        }
        witnesses.push_back(array({encoding::quoted(patch.record.text()), encoding::quoted(definition.text()),
                                   encoding::quoted(name), std::move(traversal)}));
    }
    return encoding::digest(array({encoding::quoted("gyldan.migration.ordered_patch.v1"), array(rows), array(witnesses)}));
}

namespace metadata_detail {
template <class View> void validate_receipt(const View &view, const AppliedReceipt &item) {
    const auto capture = view.version();
    if (item.id.is_nil() || item.owner.is_nil() || item.record.is_nil() ||
        item.owner != capture.layers().front().handle) {
        invalid();
    }
    require_kind(view, item.record, item.concept_id);
    const auto target = read_schema(view, item.target_schema);
    if (item.kind == ReceiptKind::created) {
        if (item.source_schema || item.source_version || item.runtime_digest ||
            !item.path.empty() || !item.read_set.empty() || !item.retained.empty() ||
            !schema::concept_is_a(view, item.concept_id, target.subject_concept)) {
            invalid();
        }
        return;
    }
    if (!derives_from(target.graph, item.concept_id, target.subject_concept) ||
        !item.source_schema || !item.source_version ||
        item.source_version->layers().front().handle != item.owner || item.path.empty() ||
        item.path.size() > max_conversion_steps ||
        !version_contains(capture, *item.source_version)) {
        invalid();
    }
    auto previous = read_schema(view, *item.source_schema);
    bool first = true;
    bool python = false;
    std::set<Uuid> seen;
    for (const auto id : item.path) {
        if (!seen.insert(id).second) {
            invalid();
        }
        const auto step = read_transition(view, id);
        const auto *selected = binding_in_ancestry(step, capture);
        const auto &next_source = selected ? selected->source : step.source;
        const auto &next_target = selected ? selected->target : step.target;
        if ((selected && selected->role == BindingRole::cow_retained) ||
            !derives_from(next_source.graph, item.concept_id, step.concept_id) ||
            !derives_from(next_target.graph, item.concept_id, step.concept_id) ||
            (first ? !same_snapshot(previous, next_source)
                   : !compatible_tail(previous.graph, next_source.graph, item.concept_id))) {
            invalid();
        }
        if (step.script) {
            python = true;
            if (item.runtime_digest != encoding::digest(step.script->runtime_manifest)) {
                invalid();
            }
        }
        first = false;
        previous = next_target;
    }
    const auto valid_read = [&](const auto &row) {
        return row.handle == item.owner && seen.contains(row.step) &&
               version_contains(capture, row.version);
    };
    if (!same_snapshot(previous, target) || python != item.runtime_digest.has_value() ||
        !std::ranges::all_of(item.read_set, valid_read) ||
        !std::ranges::all_of(item.retained, valid_read)) {
        invalid();
    }
}
} // namespace metadata_detail

template <class View> AppliedReceipt read_receipt(const View &view, Uuid id) {
    using namespace metadata_detail;
    const Record stored(view, id, migration_applied_concept, receipt_format);
    const auto kind = stored.string("kind");
    if (kind != "converted" && kind != "created") {
        invalid();
    }
    const auto source = stored.read("source_schema");
    const auto source_version = stored.read("source_version");
    const auto runtime_attestation = stored.read("runtime_digest");
    AppliedReceipt item{
        id,
        uuid(stored.string("owner_uuid")),
        uuid(stored.string("record_uuid")),
        stored.reference("concept"),
        kind == "converted" ? ReceiptKind::converted : ReceiptKind::created,
        stored.reference("target_schema"),
        source ? std::optional(ref(*source)) : std::nullopt,
        ordered_ids(stored.string("path")),
        source_version ? std::optional(version(source_version->as_string())) : std::nullopt,
        runtime_attestation ? std::optional(digest(runtime_attestation->as_string()))
                            : std::nullopt,
        evidence(stored.string("read_set")),
        evidence(stored.string("retained")),
        digest(stored.string("writes_digest"))};
    validate_receipt(view, item);
    if (view.instance_origin(id)->second != item.owner) {
        invalid();
    }
    return item;
}

template <class View>
std::optional<AppliedReceipt> local_receipt(const View &view, Uuid record, Uuid target_schema) {
    const auto value =
        view.try_get_store(applied_store_property, receipt_key(record, target_schema));
    if (!value) {
        return std::nullopt;
    }
    auto item = read_receipt(view, metadata_detail::ref(*value));
    if (item.record != record || item.target_schema != target_schema) {
        invalid();
    }
    return item;
}

template <class View> MetadataBatch receipt_batch(const View &view, const AppliedReceipt &item) {
    using namespace metadata_detail;
    validate_receipt(view, item);
    const auto key = receipt_key(item.record, item.target_schema);
    if (view.try_get_store(applied_store_property, key)) {
        invalid();
    }
    const auto reads = evidence_bytes(item.read_set);
    const auto retained = evidence_bytes(item.retained);
    (void)evidence(reads);
    (void)evidence(retained);
    MetadataBatch batch;
    batch.instances.push_back({item.id, migration_applied_concept});
    batch.put(item.id, "format", text(receipt_format));
    batch.put(item.id, "owner_uuid", text(item.owner.text()));
    batch.put(item.id, "record_uuid", text(item.record.text()));
    batch.put(item.id, "concept", Value::reference(item.concept_id));
    batch.put(item.id, "kind", text(item.kind == ReceiptKind::converted ? "converted" : "created"));
    batch.put(item.id, "target_schema", Value::reference(item.target_schema));
    if (item.source_schema) {
        batch.put(item.id, "source_schema", Value::reference(*item.source_schema));
    }
    if (item.source_version) {
        batch.put(item.id, "source_version", text(encoding::version(*item.source_version)));
    }
    if (item.runtime_digest) {
        batch.put(item.id, "runtime_digest", text(encoding::hex(*item.runtime_digest)));
    }
    batch.put(item.id, "path", text(encoding::detail::ordered_ids(item.path)));
    batch.put(item.id, "read_set", text(reads));
    batch.put(item.id, "retained", text(retained));
    batch.put(item.id, "writes_digest", text(encoding::hex(item.writes_digest)));
    batch.stores.push_back({std::string(applied_store_property), key, Value::reference(item.id)});
    check_new_records(view, batch);
    return batch;
}
} // namespace gyldan::engine::migration
