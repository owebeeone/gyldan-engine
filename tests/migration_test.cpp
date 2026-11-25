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

    Storage make(core::Uuid) const {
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
    enum class Response { propagate, correct, fail_separately };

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
        runner->response = ImmediateValidatorRunner::Response::fail_separately;
        const auto unrelated = root.check_migrations(prepared, [&](const auto &row) {
            require(row.outcome == MigrationOutcome::conversion_failed && row.blocks_publication &&
                        row.reason == "migration_failed" && row.property.empty() && !row.key,
                    "an unrelated converter failure was blamed on a caught assignment");
            return true;
        });
        require(!unrelated.eligible() && unrelated.blocking_count() == 1,
                "an unrelated converter error after a caught assignment was lost");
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
                        "cc54a2d9ca725e8d462b770b0b42b58b2f6face73b259c6d10bbd10406bb9352",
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
                        "64331fdbe92b55c6957aaad66fde1453f48f0ad9cb7ee3af948c7638a3733c35" &&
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
            "b7ac3a5d696fdc9075b5e9168630d8959881c89646dc4cb9fe8f7cabe7b7392d",
            "310f60907993eb01e5cd3203f86cef734e79fdc84467d566ba0ca7156f465488"});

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
                       "5bb9b58bfbd9a6c24d7c632a35e0edd075f6c9471b388497ab5f24f4eb99afe9",
                       "283fd69d73d7d8343ea13ba50e35d2416d72bd34ba6062007d1443daaaa19dc0"});
}
} // namespace

int main() {
    try {
        detached_split_with_overlay_and_cancellation();
        defaults_and_validator_retention();
        empty_overlay_fallback_is_a_structural_conflict();
        a_publishing_overlay_checks_its_live_ancestors();
        trial_references_share_one_detached_dependency_result();
        preflight_requires_its_live_publisher_to_be_idle();
        rejected_assignments_are_named_and_do_not_enter_the_target();
        actual_evidence_for_scalar_and_keyed_copy();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
