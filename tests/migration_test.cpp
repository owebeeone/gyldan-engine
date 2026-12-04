#include <algorithm>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <gyldan/engine/database.h>

namespace {
using namespace gyldan;

struct Factory {
    using Storage = engine::UnitStorage<generations::GenerationStore<>>;
    std::shared_ptr<unsigned> allocations;

    Storage make(core::Uuid) const {
        if (allocations) {
            ++*allocations;
        }
        return Storage(
            std::make_shared<generations::GenerationStore<>>(generations::SegmentSize::smallest()));
    }
};

using Database = engine::BasicDatabase<Factory>;
using core::Key;
using core::MigrationOutcome;
using core::PropertyType;
using core::Required;
using core::Uuid;
using core::Value;
using namespace std::string_view_literals;

const auto database_id = Uuid::parse("00000000-0000-4000-8000-000000000500");
constexpr auto runtime =
    R"({"cache_tag":"native-fixture","environment_digest":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","implementation":"cpython","modules":[],"python_version":"3.13.5","runner":"gyldan.python_migration.v1"})"sv;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Reason, class Function>
void refuses(Reason reason, Function &&function) {
    try {
        function();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong named refusal");
        return;
    }
    throw std::runtime_error("expected named refusal");
}

Value integer(int value) {
    return Value::integer(core::NumericCodec::integer(value));
}

struct World {
    Database database{database_id, {}};
    engine::CaptureJournal journal;
    base::CountingUuidSource definitions;
    std::unique_ptr<core::Storage> session = database.open(base::CountingUuidSource{}, journal);
    core::Handle root = session->get_handle("main");

    Uuid field(Uuid concept_id, std::string_view name, PropertyType type,
               std::optional<std::string> shape = {}) {
        std::vector<core::InitialProperty> values{
            {"property_type", Key::none(), Value::string(std::string(core::type_name(type)))},
            {"required", Key::none(), Value::boolean(false)}};
        if (shape) {
            values.push_back({"shape", Key::none(), Value::string(*shape)});
        }
        return root.create_property_definition(concept_id, name, values);
    }

    Uuid candidate_field() {
        auto id = definitions.next().bytes();
        id.front() = 1;
        return Uuid::from_bytes(id);
    }

    core::MigrationProposal change(Uuid concept_id, std::vector<core::PropertyDefinition> fields,
                                   std::optional<core::PythonMigrationScript> script = {}) {
        return {concept_id,
                "assessed_change",
                {{concept_id, root.concept_name(concept_id), {}, std::move(fields), {}}},
                std::move(script),
                {},
                {},
                {},
                core::ValidatorRetention::retain_existing};
    }
};

class SplitRunner final : public core::MigrationRunner {
  public:
    std::string runtime_manifest() const override {
        return std::string(runtime);
    }

    void invoke(const core::MigrationInvocation &invocation,
                const core::MigrationRecordReader &old_record,
                core::MigrationRecordTarget &new_record) override {
        ++calls;
        require(invocation.mode == core::MigrationMode::assessment && !invocation.transaction &&
                    invocation.handle == old_record.schema().anchor.layers().front().handle &&
                    invocation.record == old_record.record_id() &&
                    old_record.record_id() == new_record.record_id() &&
                    old_record.concept_id() == new_record.concept_id() &&
                    old_record.schema().digest != new_record.schema().digest &&
                    !old_record.try_get("hours", Key::none()),
                "runner did not receive exact detached source/target records");
        require(new_record.try_get("control", Key::none()) ==
                    old_record.try_get("control", Key::none()),
                "compatible field lost its baseline value");
        require(new_record.keys("parts").empty() &&
                    old_record.keys("parts") == std::vector{Key::text("old")},
                "rebound keyed field leaked old keys");
        const auto duration = old_record.try_get("duration", Key::none());
        if (!duration || !duration->is_integer()) {
            throw core::ValueError(core::ValueFault::migration_failed);
        }
        const auto minutes = core::NumericCodec::to_external(duration->as_integer());
        if (minutes < 0) {
            throw core::ValueError(core::ValueFault::migration_failed);
        }
        new_record.set("hours", Key::none(), integer(static_cast<int>(minutes / 60)));
        new_record.set("minutes", Key::none(), integer(static_cast<int>(minutes % 60)));
        new_record.set("parts", Key::text("new"), integer(12));
        expired = old_record.reference(invocation.record);
        if (during) {
            during();
        }
    }

    int calls = 0;
    std::function<void()> during;
    std::shared_ptr<const core::MigrationRecordReader> expired;
};

void detached_split_with_overlay_and_cancellation() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Duration");
    world.field(subject, "duration", PropertyType::number);
    world.field(subject, "control", PropertyType::string);
    world.field(subject, "parts", PropertyType::string, "map");
    const auto record = root.create_instance(subject, "");
    root.set(record, "duration", Key::none(), integer(95));
    root.set(record, "control", Key::none(), Value::string("keep"));
    root.set(record, "parts", Key::text("old"), Value::string("old representation"));
    root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    overlay.start_transaction();
    overlay.set(record, "duration", Key::none(), integer(-1));
    const auto subclass = overlay.create_instance(
        core::builtins::concept_id, "ChildDuration",
        {{"extends", Key::text(subject.text()), Value::reference(subject)}});
    const auto child_record = overlay.create_instance(subclass, "");
    overlay.set(child_record, "duration", Key::none(), integer(25));
    overlay.set(child_record, "parts", Key::text("old"), Value::string("child"));
    overlay.commit();
    auto cow = root.create_handle(core::HandleMode::cow);
    cow.start_transaction();
    cow.set(record, "duration", Key::none(), integer(96));

    auto runner = std::make_shared<SplitRunner>();
    root.set_migration_runner(runner);
    const Database untouched(world.definitions.next(), {});
    engine::CaptureJournal untouched_journal;
    const auto unopened = untouched.open(base::CountingUuidSource{}, untouched_journal);
    runner->during = [&] {
        refuses<core::StateError>(core::StateFault::migration_transaction_control,
                                  [&] { cow.set(record, "duration", Key::none(), integer(27)); });
        refuses<core::StateError>(core::StateFault::migration_transaction_control,
                                  [&] { cow.commit(); });
        refuses<core::StateError>(core::StateFault::migration_transaction_control,
                                  [&] { static_cast<void>(unopened->get_handle("main")); });
    };
    const auto fields = std::vector<core::PropertyDefinition>{
        *root.property_definition(subject, "control"),
        {world.candidate_field(), "hours", PropertyType::number, Required::required, {}, {}},
        {world.candidate_field(), "minutes", PropertyType::number, Required::required, {}, {}},
        {world.candidate_field(),
         "parts",
         PropertyType::number,
         Required::optional,
         {},
         {},
         {},
         "map"}};
    const std::string source = "class Split: pass\n";
    const auto prepared = root.prepare_schema_change(world.change(
        subject, fields,
        {{source, "Split", std::string(runtime), core::migration_encoding::digest(source)}}));
    const auto parent_version = root.version();
    const auto journal_size = world.journal.snapshot().size();
    std::vector<core::MigrationReportRow> rows;
    const auto assessment = root.check_migrations(prepared, [&](const auto &row) {
        refuses<core::StateError>(core::StateFault::migration_transaction_control,
                                  [&] { root.start_transaction(); });
        rows.push_back(row);
        return true;
    });
    require(assessment.complete() && !assessment.eligible() && assessment.blocking_count() == 1 &&
                assessment.runtime_digest() == core::migration_encoding::digest(runtime) &&
                prepared.versions().size() == 3 && runner->calls == 3 && rows.size() == 3,
            "detached scan lost overlay records or scanned a retained COW record");
    require(std::ranges::any_of(rows,
                                [&](const auto &row) {
                                    return row.handle == overlay.uuid() &&
                                           row.record == child_record &&
                                           row.actual_concept == subclass &&
                                           row.outcome == MigrationOutcome::passes_after_conversion;
                                }) &&
                std::ranges::any_of(rows,
                                    [&](const auto &row) {
                                        return row.handle == overlay.uuid() &&
                                               row.record == record &&
                                               row.outcome == MigrationOutcome::conversion_failed &&
                                               row.reason == "migration_failed";
                                    }),
            "scan did not run against the effective overlay record and subclass");
    require(root.version() == parent_version &&
                root.in_transaction() == core::InTransaction::none &&
                world.journal.snapshot().size() == journal_size &&
                root.get(record, "duration") == integer(95) &&
                !root.property_definition(subject, "hours") &&
                cow.get(record, "duration") == integer(96) && untouched_journal.snapshot().empty(),
            "detached preflight wrote schema, values, journal or another endpoint's transaction");
    refuses<core::StateError>(core::StateFault::migration_context_ended,
                              [&] { runner->expired->concept_id(); });
    const auto cancelled = root.check_migrations(prepared, [](const auto &) { return false; });
    std::uint64_t delivered = 0;
    for (const auto &[_, count] : cancelled.counts()) {
        delivered += count;
    }
    require(!cancelled.complete() && !cancelled.eligible() && delivered == 1,
            "cancellation did not count exactly the one delivered row");
    auto separately_opened = world.database.open(base::CountingUuidSource{}, world.journal);
    auto other_root = separately_opened->get_handle("main");
    refuses<core::StateError>(core::StateFault::migration_token_stale,
                              [&] { other_root.check_migrations(prepared); });
    cow.commit();
    require(cow.get(record, "duration") == integer(96), "guard lost an earlier legitimate edit");
}

void defaults_and_validator_retention() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Meter");
    world.field(subject, "reading", PropertyType::number);
    const auto record = root.create_instance(subject, "");
    root.set(record, "reading", Key::none(), integer(-5));
    root.commit();
    auto definition = *root.property_definition(subject, "reading");
    core::PropertyDefinition additional{world.candidate_field(), "unit",
                                        PropertyType::string,    Required::required,
                                        Value::string("metre"),  {}};
    auto compatible = world.change(subject, {definition, additional});
    const auto prepared = root.prepare_schema_change(compatible);
    const auto defaulted = root.check_migrations(prepared);
    require(defaulted.eligible() && defaulted.counts()[0].second == 1 &&
                !defaulted.runtime_digest() && !root.property_definition(subject, "unit"),
            "a valid default did not pass against the stored absence");

    additional.default_value.reset();
    const auto incomplete = root.check_migrations(
        root.prepare_schema_change(world.change(subject, {definition, additional})));
    require(incomplete.complete() && !incomplete.eligible() && incomplete.blocking_count() == 1,
            "required target scalar without a default passed");

    definition.validator =
        R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})";
    auto change = world.change(subject, {definition});
    const auto retained =
        root.check_migrations(root.prepare_schema_change(change), [&](const auto &row) {
            require(row.definition == definition.definition && row.record == record &&
                        row.key == Key::none() && row.reason == "validator_failed" &&
                        row.outcome == MigrationOutcome::repair_required && !row.blocks_publication,
                    "retained invalid value did not have a typed nonblocking report");
            return true;
        });
    require(retained.eligible() && retained.counts()[2].second == 1 &&
                root.get(record, "reading") == integer(-5),
            "default retention altered a committed invalid value");
    change.validator_policy = core::ValidatorRetention::require_repair;
    const auto blocking = root.check_migrations(root.prepare_schema_change(change));
    require(!blocking.eligible() && blocking.blocking_count() == 1 &&
                blocking.counts()[2].second == 1,
            "require_repair approved an invalid retained value");
}

void empty_overlay_fallback_is_a_structural_conflict() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Instrument");
    const auto record = root.create_instance(subject, "");
    root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    overlay.start_transaction();
    overlay.create_property_definition(subject, "sample",
                                       {{"property_type", Key::none(), Value::string("string")},
                                        {"required", Key::none(), Value::boolean(false)}});
    overlay.create_property_definition(subject, "samples",
                                       {{"property_type", Key::none(), Value::string("string")},
                                        {"required", Key::none(), Value::boolean(false)},
                                        {"shape", Key::none(), Value::string("map")}});
    overlay.commit();
    const auto proposal = world.change(
        subject,
        {{world.candidate_field(), "sample", PropertyType::number, Required::optional, {}, {}},
         {world.candidate_field(),
          "samples",
          PropertyType::number,
          Required::optional,
          {},
          {},
          {},
          "map"}});
    const auto frozen = overlay.fixed();
    const auto assessment =
        root.check_migrations(root.prepare_schema_change(proposal), [&](const auto &row) {
            if (row.handle == overlay.uuid()) {
                require(row.actual_concept == subject && row.blocks_publication &&
                            row.reason == "migration_conflict" && !row.record &&
                            (row.property == "sample" || row.property == "samples"),
                        "overlay fallback refusal was not structural");
            }
            return true;
        });
    require(assessment.complete() && !assessment.eligible() && assessment.blocking_count() == 2 &&
                !frozen.try_get(record, "sample") && frozen.keys(record, "samples").empty() &&
                !root.property_definition(subject, "sample"),
            "empty incompatible live fallback passed or mutated a capture");
}

void multi_live_parent_birth_describes_both_conflicting_bindings() {
    const auto allocations = std::make_shared<unsigned>(0);
    Database database(database_id, Factory{allocations});
    engine::CaptureJournal journal;
    auto storage = database.open(base::CountingUuidSource{}, journal);
    auto root = storage->get_handle("main");
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Instrument");
    root.commit();
    auto text = root.create_handle(core::HandleMode::cow);
    auto numeric = root.create_handle(core::HandleMode::cow);
    const auto define = [&](core::Handle &handle, std::string type, std::string shape) {
        handle.start_transaction();
        const auto definition = handle.create_property_definition(
            subject, "sample", {{"property_type", Key::none(), Value::string(std::move(type))},
                                {"required", Key::none(), Value::boolean(false)},
                                {"shape", Key::none(), Value::string(std::move(shape))}});
        handle.commit();
        return definition;
    };
    const auto text_definition = define(text, "string", "map");
    const auto numeric_definition = define(numeric, "number", "list");
    const auto root_before = root.version(), text_before = text.version(),
               numeric_before = numeric.version();
    const auto recorded = journal.snapshot().size();
    const auto allocated = *allocations;
    bool refused = false;
    try {
        text.create_handle({{text, core::HandleMode::overlay},
                            {numeric, core::HandleMode::overlay}});
    } catch (const engine::StructuralConflictError &error) {
        refused = true;
        const auto &finding = error.finding();
        const auto text_description =
            engine::migration::describe_fallback_binding(*text.property_definition(subject, "sample"));
        const auto numeric_description = engine::migration::describe_fallback_binding(
            *numeric.property_definition(subject, "sample"));
        const std::string diagnostic = error.what();
        require(error.reason() == core::ValueFault::migration_conflict &&
                    finding.concept_id == subject && finding.property == "sample" &&
                    finding.receiver_definition == text_definition &&
                    finding.ancestor_definition == numeric_definition &&
                    finding.receiver_description == text_description &&
                    finding.ancestor_description == numeric_description &&
                    finding.path == std::vector<Uuid>{finding.receiver, numeric.uuid()} &&
                    diagnostic.find(engine::capture::path_text(finding.path)) != std::string::npos &&
                    diagnostic.find(text_description) != std::string::npos &&
                    diagnostic.find(numeric_description) != std::string::npos &&
                    diagnostic.find("type=string, shape=map") != std::string::npos &&
                    diagnostic.find("type=number, shape=list") != std::string::npos,
                "multi-parent birth omitted the conflict path or binding representations");
    }
    require(refused && root.version() == root_before && text.version() == text_before &&
                numeric.version() == numeric_before && text.children().empty() &&
                numeric.children().empty() && journal.snapshot().size() == recorded &&
                *allocations == allocated,
            "diagnosed birth refusal changed versions, allocation, or child publication");
}

void a_publishing_overlay_checks_its_live_ancestors() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Meter");
    world.field(subject, "reading", PropertyType::number);
    root.create_instance(subject, "");
    root.commit();
    auto parent_overlay = root.create_handle(core::HandleMode::overlay);
    auto child_overlay = parent_overlay.create_handle(core::HandleMode::overlay);
    auto cow = parent_overlay.create_handle(core::HandleMode::cow);
    const auto proposal = world.change(
        subject,
        {{world.candidate_field(), "reading", PropertyType::string, Required::optional, {}, {}}});
    const auto inherited = child_overlay.check_migrations(
        child_overlay.prepare_schema_change(proposal), [&](const auto &row) {
            require(row.handle == child_overlay.uuid() && row.property == "reading" &&
                        row.reason == "migration_conflict",
                    "publishing overlay did not name its own incompatible binding");
            return true;
        });
    require(!inherited.eligible() && inherited.blocking_count() == 1,
            "publishing overlay missed a live transitive fallback or counted it twice");
    const auto fixed_base = cow.check_migrations(cow.prepare_schema_change(proposal));
    require(fixed_base.eligible(),
            "a possible future parent write escaped the copy-on-write birth capture");
}

class DependentRunner final : public core::MigrationRunner {
  public:
    std::string runtime_manifest() const override {
        return std::string(runtime);
    }

    void invoke(const core::MigrationInvocation &invocation,
                const core::MigrationRecordReader &old_record,
                core::MigrationRecordTarget &new_record) override {
        invoked.push_back(invocation.record);
        const auto related = old_record.try_get("related", Key::none());
        if (!related) {
            new_record.set("minutes", Key::none(), integer(5));
            return;
        }
        const auto id = *related->as_reference();
        const auto source = old_record.reference(id);
        require(source->try_get("seconds", Key::none()) == integer(321) &&
                    !source->try_get("minutes", Key::none()),
                "source reference acquired a converted target");
        const auto target = new_record.reference(id);
        require(!dynamic_cast<const core::MigrationRecordTarget *>(target.get()) &&
                    target->try_get("minutes", Key::none()) == integer(5),
                "target reference did not expose its detached dependency result");
        new_record.set("minutes", Key::none(), *target->try_get("minutes", Key::none()));
    }

    std::vector<Uuid> invoked;
};

void trial_references_share_one_detached_dependency_result() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Duration");
    world.field(subject, "related", PropertyType::concept_instance);
    world.field(subject, "seconds", PropertyType::number);
    const auto first = root.create_instance(subject, "");
    const auto target = root.create_instance(subject, "");
    for (const auto record : {first, target}) {
        root.set(record, "seconds", Key::none(), integer(321));
    }
    root.set(first, "related", Key::none(), Value::reference(target));
    root.commit();
    auto runner = std::make_shared<DependentRunner>();
    root.set_migration_runner(runner);
    auto fields = root.all_property_definitions(subject);
    fields.push_back(
        {world.candidate_field(), "minutes", PropertyType::number, Required::required, {}, {}});
    const std::string source = "class Dependent: pass\n";
    auto proposal = world.change(
        subject, std::move(fields),
        {{source, "Dependent", std::string(runtime), core::migration_encoding::digest(source)}});
    const auto compatible = root.check_migrations(root.prepare_schema_change(proposal));
    require(compatible.eligible() && compatible.counts()[1].second == 2 &&
                runner->invoked == std::vector{first, target},
            "target reference was not evaluated once in the same pinned trial");
    root.start_transaction();
    root.set(target, "related", Key::none(), Value::reference(first));
    root.commit();
    const auto cycle =
        root.check_migrations(root.prepare_schema_change(proposal), [](const auto &row) {
            require(row.outcome == MigrationOutcome::conversion_failed &&
                        row.reason == "migration_cycle",
                    "cyclic detached reference did not produce the named failure");
            return true;
        });
    require(cycle.complete() && !cycle.eligible() && cycle.blocking_count() == 2 &&
                root.in_transaction() == core::InTransaction::none && runner->invoked.size() == 4,
            "target reference cycle escaped detached assessment");

    proposal.script->runtime_manifest += '\n';
    refuses<core::ValueError>(core::ValueFault::invalid_migration,
                              [&] { root.prepare_schema_change(proposal); });
}

void preflight_requires_its_live_publisher_to_be_idle() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Sample");
    world.field(subject, "value", PropertyType::number);
    const auto record = root.create_instance(subject, "");
    root.set(record, "value", Key::none(), integer(-5));
    root.commit();
    auto overlay = root.create_handle(core::HandleMode::overlay);
    auto fixed = overlay.fixed();
    auto property = *overlay.property_definition(subject, "value");
    property.validator =
        R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})";
    auto proposal = world.change(subject, {property});
    proposal.validator_policy = core::ValidatorRetention::require_repair;
    const auto prepared = overlay.prepare_schema_change(proposal);
    const auto captured = overlay.version();
    overlay.start_transaction();
    root.start_transaction();
    root.set(record, "value", Key::none(), integer(5));
    root.commit();
    refuses<core::StateError>(core::StateFault::transaction_open,
                              [&] { overlay.prepare_schema_change(proposal); });
    refuses<core::StateError>(core::StateFault::transaction_open,
                              [&] { overlay.check_migrations(prepared); });
    require(!fixed.check_migrations(fixed.prepare_schema_change(proposal)).eligible(),
            "an independent fixed endpoint did not assess its older captured value");
    overlay.rollback();
    const auto old_scan = overlay.check_migrations(prepared, [&](const auto &row) {
        require(row.version == captured && row.record == record && row.reason == "validator_failed",
                "an idle prepared scan retargeted to a later parent commit");
        return true;
    });
    require(old_scan.complete() && !old_scan.eligible() &&
                overlay.check_migrations(overlay.prepare_schema_change(proposal)).eligible(),
            "scan pin or live idle boundary was lost across parent advance");
}

class ImmediateValidatorRunner final : public core::MigrationRunner {
  public:
    enum class Response { propagate, correct, fail_with_same_reason, fail_separately };

    std::string runtime_manifest() const override {
        return std::string(runtime);
    }

    void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &,
                core::MigrationRecordTarget &target) override {
        if (response != Response::propagate) {
            refuses<core::ValueError>(core::ValueFault::validator_failed,
                                      [&] { target.set("value", Key::none(), integer(-2)); });
            require(target.try_get("value", Key::none()) == integer(-5),
                    "a rejected assignment modified the detached target");
        } else {
            target.set("value", Key::none(), integer(-5));
            throw std::runtime_error("same legacy-invalid assignment was accepted");
        }
        if (response == Response::fail_separately) {
            throw core::ValueError(core::ValueFault::migration_failed);
        }
        if (response == Response::fail_with_same_reason) {
            throw core::ValueError(core::ValueFault::validator_failed);
        }
        target.set("value", Key::none(), integer(2));
    }

    Response response = Response::propagate;
};

void rejected_assignments_are_named_and_do_not_enter_the_target() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Sample");
    const auto definition = world.field(subject, "value", PropertyType::number);
    const auto record = root.create_instance(subject, "");
    root.set(record, "value", Key::none(), integer(-5));
    root.commit();
    auto property = *root.property_definition(subject, "value");
    property.validator =
        R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})";
    const std::string source = "class Correct: pass\n";
    auto proposal = world.change(
        subject, {property},
        {{source, "Correct", std::string(runtime), core::migration_encoding::digest(source)}});
    auto runner = std::make_shared<ImmediateValidatorRunner>();
    root.set_migration_runner(runner);
    for (const auto policy :
         {core::ValidatorRetention::retain_existing, core::ValidatorRetention::require_repair}) {
        proposal.validator_policy = policy;
        const auto prepared = root.prepare_schema_change(proposal);
        runner->response = ImmediateValidatorRunner::Response::propagate;
        const auto refused = root.check_migrations(prepared, [&](const auto &row) {
            require(row.outcome == MigrationOutcome::conversion_failed && row.blocks_publication &&
                        row.record == record && row.definition == definition &&
                        row.property == "value" && row.key == Key::none() &&
                        row.reason == "validator_failed",
                    "the rejected assignment lost its property, key, or validator reason");
            return true;
        });
        require(refused.complete() && !refused.eligible() && refused.blocking_count() == 1,
                "an uncaught invalid same-value assignment passed");
        runner->response = ImmediateValidatorRunner::Response::correct;
        require(root.check_migrations(prepared).eligible(),
                "a caught assignment refusal prevented a valid replacement");
        for (const auto &[response, reason] :
             {std::pair{ImmediateValidatorRunner::Response::fail_separately, "migration_failed"},
              std::pair{ImmediateValidatorRunner::Response::fail_with_same_reason,
                        "validator_failed"}}) {
            runner->response = response;
            const auto unrelated = root.check_migrations(prepared, [&](const auto &row) {
                require(row.outcome == MigrationOutcome::conversion_failed &&
                            row.blocks_publication && row.reason == reason &&
                            row.property.empty() && !row.definition && !row.key,
                        "an unrelated converter failure was blamed on a caught assignment");
                return true;
            });
            require(unrelated.complete() && !unrelated.eligible() &&
                        unrelated.blocking_count() == 1,
                    "an unrelated converter error after a caught assignment was lost");
        }
    }
    require(root.get(record, "value") == integer(-5) &&
                root.in_transaction() == core::InTransaction::none,
            "trial assignment touched the live engine");
}

class ReboundEvidenceRunner final : public core::MigrationRunner {
  public:
    std::string runtime_manifest() const override {
        return std::string(runtime);
    }

    void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &source,
                core::MigrationRecordTarget &target) override {
        require(source.keys("parts") == std::vector{Key::flag(false), Key::text("a")} &&
                    target.keys("parts").empty(),
                "trial did not separate old keys from the rebound binding");
        target.set("parts", Key::text("new"), integer(9));
        require(target.try_get("parts", Key::text("new")) == integer(9),
                "detached target assignment was not observable");
    }
};

void frozen_record_converts_to_live_secondary_schema() {
    class Milliseconds final : public core::MigrationRunner {
      public:
        std::string runtime_manifest() const override {
            return std::string(runtime);
        }

        void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &source,
                    core::MigrationRecordTarget &target) override {
            const auto seconds = source.try_get("duration_seconds", Key::none());
            require(seconds && *seconds == integer(2), "converter lost frozen source record");
            target.set("duration_ms", Key::none(), integer(2000));
        }
    };

    World world;
    auto &root = world.root;
    root.start_transaction();
    root.install_migrations();
    const auto subject = root.create_instance(core::builtins::concept_id, "Reading");
    world.field(subject, "duration_seconds", PropertyType::number);
    root.commit();
    auto frozen = root.create_handle(core::HandleMode::cow);
    frozen.start_transaction();
    const auto record =
        frozen.create_instance(subject, "", {{"duration_seconds", Key::none(), integer(2)}});
    frozen.commit();
    auto runner = std::make_shared<Milliseconds>();
    root.set_migration_runner(runner);
    auto receiver =
        root.create_handle({{root, core::HandleMode::overlay}, {frozen, core::HandleMode::cow}});
    receiver.set_migration_runner(runner);
    auto earlier = receiver.fixed();
    const std::string script = "class Milliseconds:\n    pass\n";
    const auto proposal =
        root.prepare_schema_change(world.change(subject,
                                                {{world.candidate_field(),
                                                  "duration_ms",
                                                  PropertyType::number,
                                                  Required::optional,
                                                  {},
                                                  {}}},
                                                {{script, "Milliseconds", std::string(runtime),
                                                  core::migration_encoding::digest(script)}}));
    const auto approved = root.check_migrations(proposal);
    require(approved.eligible(),
            "mixed provenance migration preflight did not approve the frozen source");
    root.start_transaction();
    root.stage_schema_change(root.transaction_info()->attempt, proposal, approved);
    root.commit();
    auto after = receiver.fixed();
    core::detail::ReadCapture::materialize(after, record);
    require(after.get(record, "duration_ms") == integer(2000) &&
                earlier.get(record, "duration_seconds") == integer(2) &&
                frozen.get(record, "duration_seconds") == integer(2),
            "mixed migration read lost the frozen or converted representation");
}

void actual_evidence_for_scalar_and_keyed_copy() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Sample");
    world.field(subject, "value", PropertyType::number);
    world.field(subject, "parts", PropertyType::string, "map");
    const auto record = root.create_instance(subject, "");
    root.set(record, "value", Key::none(), integer(7));
    root.set(record, "parts", Key::text("a"), Value::string("entry"));
    root.set(record, "parts", Key::flag(false), Value::string("false"));
    root.commit();
    const auto cow = root.create_handle(core::HandleMode::cow);
    auto properties = root.all_property_definitions(subject);
    properties.push_back({Uuid::parse("00000000-0000-4000-8000-000000000100"),
                          "group_name",
                          PropertyType::string,
                          Required::required,
                          Value::string("A"),
                          {}});

    struct ExpectedEvidence {
        Uuid step;
        std::vector<Key> target_keys;
        std::string_view proposal;
        std::string_view read_set;
        std::string_view assessment;
    };

    const auto verify = [&](const core::MigrationAssessment &assessment,
                            const ExpectedEvidence &expected) {
        const auto implementation =
            std::dynamic_pointer_cast<const engine::migration::Assessment<Database::View>>(
                assessment.state());
        require(assessment.eligible() && implementation && implementation->scans.size() == 2 &&
                    implementation->scans.front().first == cow.uuid() &&
                    implementation->scans.back().first == root.uuid() &&
                    core::migration_encoding::hex(implementation->scans.front().second) ==
                        "9995c0aaf926e2406bfe28f647f538a8d5ca2511f3f32a9b1e1b3fbdcf286b5d",
                "real scan evidence omitted the retained COW binding");
        using Selector = std::tuple<std::string, std::string, std::string, Key>;
        std::set<Selector> observed, required;
        for (const auto &row : implementation->reads) {
            require(row.handle == root.uuid() && row.record == record &&
                        row.step == expected.step && row.version == root.version(),
                    "real observation did not use the expected pinned coordinate");
            observed.emplace(row.side, row.kind, row.property, row.key);
        }
        for (const auto side : {"source", "target"}) {
            for (const auto kind : {"schema", "existence"}) {
                required.emplace(side, kind, "", Key::none());
            }
            for (const auto property : {"group_name", "parts", "value"}) {
                required.emplace(side, "keys", property, Key::none());
                required.emplace(side, "slot", property, Key::none());
            }
        }
        for (const auto &key : {Key::flag(false), Key::text("a")}) {
            required.emplace("source", "slot", "parts", key);
        }
        for (const auto &key : expected.target_keys) {
            required.emplace("target", "slot", "parts", key);
        }
        require(observed == required, "actual trial did not observe both sides and full key sets");
        require(core::migration_encoding::hex(assessment.proposal_digest()) == expected.proposal &&
                    core::migration_encoding::hex(assessment.topology_digest()) ==
                        "141946b98d39ba9d715a96634cf4a3c12893d806b21ac40c7ed546d6643aa07b" &&
                    core::migration_encoding::hex(assessment.read_set_digest()) ==
                        expected.read_set &&
                    core::migration_encoding::hex(implementation->assessment_hash) ==
                        expected.assessment,
                "canonical evidence from the real assessment changed across providers");
    };
    verify(root.check_migrations(root.prepare_schema_change(world.change(subject, properties))),
           {Uuid::parse("00000000-0000-4000-8000-000000000009"),
            {Key::flag(false), Key::text("a")},
            "46c960124e359d1a5f9e3af62622b3442613906b4a27b2022bd7a6f6fa51c5e3",
            "2717ed4ad24f55ef1775f2c40d96064cd5fb655dce8583289922f6b8444acca4",
            "79d9614def8128633f9f7b4ad69f8eaac92dacbf11f4c7cf7f1e486cdd15a62d"});

    root.set_migration_runner(std::make_shared<ReboundEvidenceRunner>());
    auto changed_value = *root.property_definition(subject, "value");
    changed_value.validator =
        R"({"left":{"kind":"$self"},"op":"gt","right":{"data":"7","kind":"literal","type":"integer"}})";
    std::vector<core::PropertyDefinition> rebound{
        changed_value,
        properties.back(),
        {Uuid::parse("00000000-0000-4000-8000-000000000101"),
         "parts",
         PropertyType::number,
         Required::optional,
         {},
         {},
         {},
         "map"}};
    const std::string source = "class Rebind:\n    pass\n";
    const auto rebind = root.prepare_schema_change(world.change(
        subject, std::move(rebound),
        {{source, "Rebind", std::string(runtime), core::migration_encoding::digest(source)}}));
    const auto converted = root.check_migrations(rebind, [&](const auto &row) {
        require(row.outcome == MigrationOutcome::repair_required && !row.blocks_publication &&
                    row.record == record && row.reason == "validator_failed" &&
                    row.property == "value",
                "rebound observation did not retain the unchanged invalid value");
        return true;
    });
    verify(converted, {Uuid::parse("00000000-0000-4000-8000-00000000000d"),
                       {Key::text("new")},
                       "13f6c1856fff0cd9c09d0ffc624ec57a60760b3ae9f3d1edb2f0a7fe471b0af3",
                       "94111a5f42c8861ceda3c17df3c096fd696ff7dadae25a549b0d63b32035b034",
                       "33f14168dee73075b4ecec095c688275cb78197148c242d5841d35eec11ddcb9"});
}

class ReferenceEvidenceRunner final : public core::MigrationRunner {
  public:
    enum class Observation { acquire, identity, schema };

    ReferenceEvidenceRunner(Uuid peer, Uuid peer_concept)
        : peer_(peer), peer_concept_(peer_concept) {}

    std::string runtime_manifest() const override {
        return std::string(runtime);
    }

    void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &source,
                core::MigrationRecordTarget &target) override {
        for (const auto *owner :
             {&source, static_cast<const core::MigrationRecordReader *>(&target)}) {
            const auto linked = owner->reference(peer_);
            if (observation == Observation::identity) {
                require(linked->record_id() == peer_ && linked->concept_id() == peer_concept_,
                        "reference navigation lost its captured identity");
            } else if (observation == Observation::schema) {
                require(!linked->schema().graph.empty(),
                        "reference navigation lost its captured graph");
            }
        }
    }

    Observation observation = Observation::acquire;

  private:
    Uuid peer_;
    Uuid peer_concept_;
};

void reference_navigation_attests_only_observed_metadata() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Subject");
    const auto value = world.field(subject, "value", PropertyType::number);
    const auto record = root.create_instance(subject, "");
    root.set(record, "value", Key::none(), integer(7));
    const auto peer_concept = root.create_instance(core::builtins::concept_id, "Peer");
    const auto peer = root.create_instance(peer_concept, "");
    root.commit();
    require(subject == Uuid::parse("00000000-0000-4000-8000-000000000003") &&
                value == Uuid::parse("00000000-0000-4000-8000-000000000004") &&
                record == Uuid::parse("00000000-0000-4000-8000-000000000005") &&
                peer_concept == Uuid::parse("00000000-0000-4000-8000-000000000006") &&
                peer == Uuid::parse("00000000-0000-4000-8000-000000000007"),
            "native reference fixture no longer matches Reference coordinates");

    auto runner = std::make_shared<ReferenceEvidenceRunner>(peer, peer_concept);
    root.set_migration_runner(runner);
    auto properties = root.all_property_definitions(subject);
    properties.push_back({Uuid::parse("00000000-0000-4000-8000-000000000100"),
                          "group_name",
                          PropertyType::string,
                          Required::required,
                          Value::string("A"),
                          {}});
    const std::string source = "class Trial:\n    pass\n";
    const auto prepared = root.prepare_schema_change(world.change(
        subject, std::move(properties),
        {{source, "Trial", std::string(runtime), core::migration_encoding::digest(source)}}));
    using Observation = ReferenceEvidenceRunner::Observation;
    const auto check = [&](Observation observation, std::string_view read_hash,
                           std::string_view scan_hash, std::string_view assessment_hash) {
        runner->observation = observation;
        const auto assessed = root.check_migrations(prepared, [&](const auto &row) {
            require(row.record == record &&
                        row.outcome == MigrationOutcome::passes_after_conversion,
                    "an unrelated reference was incorrectly scanned as an affected record");
            return true;
        });
        auto selected =
            std::dynamic_pointer_cast<const engine::migration::Assessment<Database::View>>(
                assessed.state());
        require(assessed.eligible() && selected && selected->scans.size() == 1 &&
                    selected->scans.front().first == root.uuid() &&
                    selected->prepared->migration ==
                        Uuid::parse("00000000-0000-4000-8000-000000000008") &&
                    core::migration_encoding::hex(assessed.proposal_digest()) ==
                        "bda9d52f1c8382a6fc25ac99ab1daf749aa6856c2c17f1708d6599440328b908" &&
                    core::migration_encoding::hex(assessed.topology_digest()) ==
                        "f1bad388d3b0b436ba74a3b1eab56e9e0ca982cac1f8436f23753b66b018ff9f" &&
                    core::migration_encoding::hex(assessed.read_set_digest()) == read_hash &&
                    core::migration_encoding::hex(selected->scans.front().second) == scan_hash &&
                    core::migration_encoding::hex(selected->assessment_hash) == assessment_hash,
                "native reference evidence differs from matched Reference assessment");
        return selected;
    };
    constexpr auto acquire_hash =
        "6e7b28391ec64ddca201ad1ba722dd59210c444c61f6f5eff98308f74f4d091f";
    constexpr auto acquire_scan =
        "22a673ea9d59b084154d2c017260ac5a8697ebc8b1170a7f833fdc8353d95d70";
    constexpr auto acquire_assessment =
        "7bddd84932e8e13b60036c7c51f890d79f3e9a9a5f58b21c9f506edd28e38c0c";
    const auto acquired =
        check(Observation::acquire, acquire_hash, acquire_scan, acquire_assessment);
    const auto identified =
        check(Observation::identity, acquire_hash, acquire_scan, acquire_assessment);
    const auto described = check(
        Observation::schema, "ca4b2115ebf065ed529afe3ab5f8c560d496f7817aca49051f5546f3e7ce1c27",
        "4933e31c3fef510aaaac2e170a7f2847e66b69b2fabf5d9819beef786e7a86b1",
        "a51bc466ffd059d6d55a4bfdd98f7562b63a667343445ef729e0f2e1c59b1287");
    namespace encoding = core::migration_encoding;
    const auto baseline = encoding::read_set(acquired->reads);
    require(baseline == encoding::read_set(identified->reads),
            "observing the record/concept identity changed existence evidence");
    std::set<std::pair<std::string, std::string>> baseline_peer;
    for (const auto &read : acquired->reads) {
        if (read.record == peer) {
            baseline_peer.emplace(read.side, read.kind);
        }
    }
    require(baseline_peer == std::set<std::pair<std::string, std::string>>{{"source", "existence"},
                                                                           {"target", "existence"}},
            "acquiring references implicitly observed peer schema");
    auto filtered = described->reads;
    const auto removed = std::erase_if(filtered, [&](const auto &read) {
        if (read.record != peer || read.kind != "schema") {
            return false;
        }
        const auto digest =
            read.side == "source"
                ? "74358985a7b4cba54ce4ff4f3ef22d9c5c0a8fe96bf6000c97a03b011e25c0bd"
                : "9b851ef6d2f20d349c07c05714070d7535a3b65889e64f8a4acd3f8ef8b03ba2";
        require(!read.definition && read.property.empty() && read.key.is_none() &&
                    encoding::hex(read.digest) == digest,
                "explicit peer schema row did not describe its captured binding");
        return true;
    });
    require(removed == 2 && encoding::read_set(filtered) == baseline,
            "explicit peer schema reads changed other observations");
}

class MutableManifestRunner final : public core::MigrationRunner {
  public:
    std::string runtime_manifest() const override {
        return manifest;
    }

    void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &,
                core::MigrationRecordTarget &) override {
        ++calls;
    }

    std::string manifest{runtime};
    int calls = 0;
};

void malformed_and_changed_runtime_manifests_refuse_before_invoke() {
    World world;
    auto &root = world.root;
    root.start_transaction();
    const auto subject = root.create_instance(core::builtins::concept_id, "Sample");
    root.create_instance(subject, "");
    root.commit();
    auto runner = std::make_shared<MutableManifestRunner>();
    root.set_migration_runner(runner);
    const std::string source = "class Trial:\n    pass\n";
    const auto prepared = root.prepare_schema_change(world.change(
        subject, {},
        {{source, "Trial", std::string(runtime), core::migration_encoding::digest(source)}}));
    const auto unchanged = root.check_migrations(prepared);
    require(unchanged.eligible() && runner->calls == 1 &&
                unchanged.runtime_digest() == core::migration_encoding::digest(runtime),
            "unchanged canonical runtime did not invoke the converter");
    const auto replace = [](std::string_view original, std::string_view updated) {
        std::string manifest(runtime);
        manifest.replace(manifest.find(original), original.size(), updated);
        return manifest;
    };
    const auto wrong_environment = replace(std::string(64, 'a'), std::string(64, 'b'));
    const auto wrong_modules = replace("\"modules\":[]", "\"modules\":[[\"dependency\",\"" +
                                                             std::string(64, 'a') + "\"]]");
    const auto wrong_implementation = replace("\"cpython\"", "\"other\"");
    const auto wrong_python = replace("\"3.13.5\"", "\"3.13.6\"");
    const auto wrong_cache = replace("\"native-fixture\"", "\"other\"");
    const auto wrong_runner = replace("gyldan.python_migration.v1", "other");
    for (const auto &[manifest, reason] :
         {std::pair{wrong_environment, "migration_dependency_changed"},
          std::pair{wrong_modules, "migration_dependency_changed"},
          std::pair{wrong_implementation, "migration_runtime_mismatch"},
          std::pair{wrong_python, "migration_runtime_mismatch"},
          std::pair{wrong_cache, "migration_runtime_mismatch"},
          std::pair{wrong_runner, "migration_runtime_mismatch"},
          std::pair{std::string(runtime) + '\n', "migration_runtime_mismatch"},
          std::pair{std::string("{"), "migration_runtime_mismatch"}}) {
        runner->manifest = manifest;
        const auto refused = root.check_migrations(prepared, [&](const auto &row) {
            require(row.outcome == MigrationOutcome::unreadable && row.blocks_publication &&
                        row.reason == reason,
                    "runtime evidence did not give the expected refusal");
            return true;
        });
        require(!refused.complete() && !refused.eligible() && !refused.runtime_digest() &&
                    refused.blocking_count() == 1 && runner->calls == 1,
                "invalid runtime identity still invoked the converter");
    }
}
} // namespace

int main() {
    try {
        detached_split_with_overlay_and_cancellation();
        defaults_and_validator_retention();
        empty_overlay_fallback_is_a_structural_conflict();
        multi_live_parent_birth_describes_both_conflicting_bindings();
        a_publishing_overlay_checks_its_live_ancestors();
        trial_references_share_one_detached_dependency_result();
        preflight_requires_its_live_publisher_to_be_idle();
        rejected_assignments_are_named_and_do_not_enter_the_target();
        actual_evidence_for_scalar_and_keyed_copy();
        reference_navigation_attests_only_observed_metadata();
        malformed_and_changed_runtime_manifests_refuse_before_invoke();
        frozen_record_converts_to_live_secondary_schema();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
