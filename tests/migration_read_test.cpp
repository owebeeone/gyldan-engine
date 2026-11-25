#include <iostream>
#include <stdexcept>
#include <gyldan/engine/migration_read.h>
#include <gyldan/engine/storage.h>

namespace {
using namespace gyldan;
using namespace gyldan::engine::migration;
using Storage = engine::UnitStorage<generations::GenerationStore<>>;
using View = engine::ModelView<Storage>;
using Layout = engine::ModelLayout<Storage>;
using core::PropertyType;
using core::Required;
using namespace std::string_view_literals;

const auto runtime_text =
    R"({"cache_tag":"fixture","environment_digest":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","implementation":"cpython","modules":[],"python_version":"3.13.5","runner":"gyldan.python_migration.v1"})"sv;

Uuid fixture_id(int value) {
    const auto digits = std::to_string(value);
    return Uuid::parse("00000000-0000-4000-8000-" + std::string(12 - digits.size(), '0') + digits);
}

const auto root_id = fixture_id(1), overlay_id = fixture_id(2), database_id = fixture_id(3),
           subject_id = fixture_id(4), record_id = fixture_id(5), peer_id = fixture_id(6),
           attempt_id = fixture_id(7);
const auto first_transition = fixture_id(20), second_transition = fixture_id(21),
           third_transition = fixture_id(22);
const auto epoch_a = fixture_id(30), epoch_b = fixture_id(31), epoch_c = fixture_id(32),
           epoch_d = fixture_id(33);

Value number(std::int64_t value) {
    return Value::integer(core::NumericCodec::integer(value));
}

std::int64_t numeric(const std::optional<Value> &value) {
    return core::NumericCodec::to_external(value.value().as_integer());
}

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

PropertyDefinition prop(int definition, std::string_view name, PropertyType type,
                        std::optional<std::string> shape = {}) {
    return {fixture_id(definition), std::string(name), type, Required::optional, {}, {}, {},
            std::move(shape)};
}

struct World {
    Storage parent{std::make_shared<generations::GenerationStore<>>()};
    Storage child{std::make_shared<generations::GenerationStore<>>()};
    core::DatabaseIdentity identity = core::DatabaseIdentity::create();

    World() {
        auto writer = parent.begin();
        Layout::create(*writer, subject_id, core::builtins::concept_id);
        Layout::create(*writer, record_id, subject_id);
        Layout::create(*writer, peer_id, subject_id);
        Layout::write(*writer, {record_id, "duration", Key::none()}, number(125));
        Layout::write(*writer, {peer_id, "duration", Key::none()}, number(75));
        Layout::write(*writer, {record_id, "control", Key::none()}, Value::string("inherited"));
        Layout::write(*writer, {record_id, "parts", Key::text("legacy")}, Value::string("75"));
        (void)writer->commit();
        auto local = child.begin();
        Layout::write(*local, {record_id, "duration", Key::none()}, number(190));
        (void)local->commit();
    }

    View pinned(core::ChangeNumber ancestor = core::ChangeNumber::first()) const {
        return View({{overlay_id, core::ChangeNumber::first(), child.latest()},
                     {root_id, ancestor, parent.latest()}},
                    identity);
    }

    std::vector<DetachedStep> steps() const {
        const auto control = prop(40, "control", PropertyType::string);
        const auto duration = prop(41, "duration", PropertyType::number);
        const auto old_parts = prop(42, "parts", PropertyType::string, "map");
        const auto hours = prop(43, "hours", PropertyType::number);
        const auto minutes = prop(44, "minutes", PropertyType::number);
        const auto scratch = prop(45, "scratch", PropertyType::number);
        const auto summary = prop(46, "summary", PropertyType::string);
        const auto parts = prop(47, "parts", PropertyType::number, "map");
        const auto label = prop(48, "label", PropertyType::string);
        const auto snapshot = [&](Uuid schema, std::vector<PropertyDefinition> properties) {
            Graph graph{{subject_id, "Duration", {}, std::move(properties), {}}};
            const auto digest = encoding::digest(encoding::graph(graph));
            return MigrationSchemaSnapshot{schema, subject_id, pinned().version(), std::move(graph),
                                           digest};
        };
        const auto old = snapshot(epoch_a, {control, duration, old_parts});
        const auto split = snapshot(epoch_b, {control, hours, minutes, scratch});
        const auto formatted = snapshot(epoch_c, {control, minutes, summary, parts});
        const auto final = snapshot(epoch_d, {control, minutes, parts, label});
        const std::string source = "class Convert: pass\n";
        const core::PythonMigrationScript script{source, "Convert", std::string(runtime_text),
                                                 encoding::digest(source)};
        return {{first_transition,
                 old,
                 split,
                 script,
                 {},
                 {},
                 core::ValidatorRetention::retain_existing},
                {second_transition,
                 split,
                 formatted,
                 script,
                 {},
                 {},
                 core::ValidatorRetention::retain_existing},
                {third_transition,
                 formatted,
                 final,
                 script,
                 {},
                 {},
                 core::ValidatorRetention::retain_existing}};
    }
};

class ChainRunner final : public core::MigrationRunner {
  public:
    std::string runtime_manifest() const override {
        require(core::in_migration_callback(), "runtime manifest ran outside callback guard");
        ++manifest_calls;
        return manifest;
    }

    void invoke(const core::MigrationInvocation &invocation,
                const core::MigrationRecordReader &old_record,
                core::MigrationRecordTarget &new_record) override {
        ++calls[{invocation.record, invocation.migration}];
        require(
            invocation.handle == overlay_id && invocation.record == old_record.record_id() &&
                invocation.record == new_record.record_id() &&
                invocation.actual_concept == subject_id && invocation.mode == mode &&
                invocation.transaction ==
                    (mode == core::MigrationMode::live ? std::optional(attempt_id) : std::nullopt),
            "converter lost its exact capture or caller attempt");
        require(!expected_source || invocation.source_capture == expected_source,
                "invocation reported the receiving pin as the source");
        const auto key = Key::none();
        if (invocation.migration == first_transition) {
            const auto duration = numeric(old_record.try_get("duration", key));
            if (invocation.record == record_id) {
                if (missing_reference) {
                    (void)old_record.reference(fixture_id(99));
                }
                require(duration == 190 &&
                            numeric(old_record.reference(peer_id)->try_get("duration", key)) == 75,
                        "source record or reference ignored its effective old view");
                if (cycle) {
                    (void)new_record.reference(record_id);
                }
                require(numeric(new_record.reference(peer_id)->try_get("minutes", key)) == 15,
                        "target reference did not resolve the same detached target epoch");
            }
            new_record.set("hours", key, number(duration / 60));
            new_record.set("minutes", key, number(duration % 60));
            new_record.set("scratch", key, number(60));
        } else if (invocation.migration == second_transition) {
            require(!old_record.try_get("duration", key) && !old_record.try_get("parts", key),
                    "earlier storage name escaped its obsolete binding");
            const auto hours = numeric(old_record.try_get("hours", key));
            const auto minutes = numeric(old_record.try_get("minutes", key));
            if (invocation.record == record_id) {
                require(hours == 3 && minutes == 10 &&
                            numeric(old_record.reference(peer_id)->try_get("hours", key)) == 1,
                        "second step did not see the detached first result and its references");
                require(new_record.keys("parts").empty(), "rebound map exposed the old key");
                new_record.set("parts", Key::text("fresh"), number(42));
            }
            new_record.set("summary", key,
                           Value::string(std::to_string(hours) + ":" + std::to_string(minutes)));
        } else {
            if (fail_last && invocation.record == record_id) {
                throw core::ValueError(core::ValueFault::migration_failed);
            }
            new_record.set("label", key, old_record.try_get("summary", key).value());
        }
    }

    core::MigrationMode mode = core::MigrationMode::live;
    bool fail_last = false;
    bool cycle = false;
    bool missing_reference = false;
    std::optional<core::ViewIdentity> expected_source;
    mutable int manifest_calls = 0;
    std::string manifest{runtime_text};
    std::map<std::pair<Uuid, Uuid>, int> calls;
};

ConversionCapture<View> chain(const World &world, const std::shared_ptr<ChainRunner> &runner,
                              std::optional<View> source = {}, std::optional<View> receiving = {}) {
    const auto captured = source.value_or(world.pinned());
    return ConversionCapture<View>(
        receiving.value_or(captured), database_id, "main.1", runner, runner->mode,
        runner->mode == core::MigrationMode::live ? std::optional(attempt_id) : std::nullopt,
        [captured, steps = world.steps()](Uuid, std::optional<Uuid> target) {
            auto end = steps.end();
            if (target) {
                const auto found = std::ranges::find_if(
                    steps, [&](const auto &step) { return step.target.id == *target; });
                if (found == steps.end()) {
                    throw core::ValueError(core::ValueFault::migration_conflict);
                }
                end = found + 1;
            }
            return DetachedPath<View>{captured, {steps.begin(), end}, {}};
        });
}

void composes_exact_steps_and_completes_one_dependency_batch() {
    const World world;
    const auto runner = std::make_shared<ChainRunner>();
    auto reader = chain(world, runner);
    const auto &converted = reader.evaluate(record_id);
    require(converted.requires_attachment() &&
                converted.path ==
                    std::vector{first_transition, second_transition, third_transition} &&
                converted.source_schema == epoch_a && converted.patch->target_schema == epoch_d &&
                converted.patch->actual_concept == subject_id &&
                converted.source_version == world.pinned().version() &&
                converted.dependencies == std::vector{peer_id} &&
                converted.runtime_digest == encoding::digest(runtime_text),
            "final patch lost exact path, runtime or dependency");
    require(converted.patch->slots.size() == 4, "intermediate or inherited data entered the patch");
    std::map<SlotAddress, std::optional<Value>> actual;
    for (const auto &slot : converted.patch->slots) {
        require(slot.output_owner == overlay_id, "conversion wrote into an ancestor's layer");
        actual.emplace(SlotAddress{slot.slot.instance, slot.slot.property, slot.slot.key},
                       slot.value);
    }
    require(actual.at({record_id, "label", Key::none()}) == Value::string("3:10") &&
                actual.at({record_id, "minutes", Key::none()}) == number(10) &&
                actual.at({record_id, "parts", Key::text("fresh")}) == number(42) &&
                !actual.at({record_id, "parts", Key::text("legacy")}),
            "final values or obsolete physical key mask were lost");
    const auto produced = encoding::digest(encoding::read(
        "slot", array({encoding::definition(prop(43, "hours", PropertyType::number)),
                       encoding::value(number(3)),
                       array({encoding::quoted("step"), encoded_uuid(first_transition)})})));
    require(std::ranges::any_of(converted.patch->reads,
                                [&](const auto &read) {
                                    return read.side == "source" &&
                                           read.step == second_transition &&
                                           read.property == "hours" && read.record == record_id &&
                                           read.digest == produced;
                                }),
            "source observation lost its producing detached step");
    const auto batch = reader.batch(record_id);
    require(
        batch.size() == 2 && batch.front()->patch->record == peer_id &&
            batch.front()->path ==
                std::vector{first_transition, second_transition, third_transition} &&
            batch.back() == &converted && runner->calls.size() == 6 &&
            std::ranges::all_of(runner->calls, [](const auto &entry) { return entry.second == 1; }),
        "dependency batch lost a complete path or re-ran a cached prefix");
    require(world.pinned().try_get(record_id, "duration") == number(190) &&
                world.pinned().keys(record_id, "parts") == std::vector{Key::text("legacy")},
            "evaluator wrote through its captured input");
}

void invocation_uses_old_overlay_layers_and_receiving_evidence() {
    World world;
    const auto source = world.pinned();
    const auto runner = std::make_shared<ChainRunner>();
    runner->expected_source = source.view_identity();
    auto parent_update = world.parent.begin();
    Layout::write(*parent_update, {peer_id, "duration", Key::none()}, number(135));
    (void)parent_update->commit();
    const auto receiving = world.pinned(core::ChangeNumber::first().next());
    auto reader = chain(world, runner, source, receiving);
    const auto &converted = reader.evaluate(record_id);
    require(converted.source_version == source.version() &&
                source.version() != receiving.version() &&
                std::ranges::all_of(converted.patch->reads,
                                    [&](const auto &read) {
                                        return read.handle == overlay_id &&
                                               read.version == receiving.version();
                                    }),
            "detached source ancestry replaced receiving evidence identity");
}

void known_path_runtime_attests_without_execution() {
    const World world;
    const auto runner = std::make_shared<ChainRunner>();
    auto steps = world.steps();
    require(attest_path_runtime(runner, steps) == encoding::digest(runtime_text) &&
                runner->manifest_calls == 1 && runner->calls.empty() &&
                !core::in_migration_callback(),
            "known steps did not share one guarded dry attestation");
    const auto require_refusal = [&](core::StateFault fault) {
        try {
            (void)attest_path_runtime(runner, steps);
            throw std::runtime_error("invalid runtime was attested");
        } catch (const core::StateError &error) {
            require(error.reason() == fault && runner->calls.empty() &&
                        !core::in_migration_callback(),
                    "dry attestation lost its fault or callback isolation");
        }
    };
    const auto environment = std::string(64, 'a');
    runner->manifest.replace(runner->manifest.find(environment), environment.size(), 64, 'b');
    require_refusal(core::StateFault::migration_dependency_changed);
    runner->manifest = "{}";
    require_refusal(core::StateFault::migration_runtime_mismatch);
    for (auto &step : steps) {
        step.script.reset();
    }
    require(!attest_path_runtime(runner, steps) && runner->manifest_calls == 3,
            "scriptless path invoked the runtime hook");
}

void historical_and_failed_batches_remain_detached() {
    const World world;
    const auto runner = std::make_shared<ChainRunner>();
    runner->mode = core::MigrationMode::historical;
    const auto current = world.pinned();
    ConversionCapture<View> up_to_date(
        current, database_id, "main.1", {}, runner->mode, {},
        [current](Uuid, std::optional<Uuid>) { return DetachedPath<View>{current, {}, {}}; });
    require(!up_to_date.evaluate(record_id).patch && up_to_date.batch(record_id).empty(),
            "a current record asked for detached conversion");
    auto historical = chain(world, runner);
    const auto &transient = historical.evaluate(record_id);
    require(transient.patch && !transient.requires_attachment(),
            "historical evaluation asked for attachment");

    runner->fail_last = true;
    auto failed = chain(world, runner);
    for (int retry = 0; retry != 2; ++retry) {
        try {
            (void)failed.batch(record_id);
            throw std::runtime_error("late failure returned a partial attachment");
        } catch (const core::ValueError &error) {
            require(error.reason() == core::ValueFault::migration_failed, "wrong late refusal");
        }
    }
    require(runner->calls.at({record_id, third_transition}) == 2 &&
                !world.pinned().try_get(record_id, "label"),
            "failed path re-executed or modified its capture");

    runner->cycle = true;
    auto cyclic = chain(world, runner);
    try {
        (void)cyclic.batch(record_id);
        throw std::runtime_error("same-record target dependency produced a cyclic batch");
    } catch (const core::ValueError &error) {
        require(error.reason() == core::ValueFault::migration_cycle, "wrong cyclic path refusal");
    }

    runner->missing_reference = true;
    auto missing = chain(world, runner);
    try {
        (void)missing.evaluate(record_id);
        throw std::runtime_error("missing converter reference produced a detached patch");
    } catch (const core::ValueError &error) {
        require(error.reason() == core::ValueFault::migration_failed,
                "a callback lookup failure could be mistaken for an absent ordinary value");
    }
}

const auto peer_concept = fixture_id(51), peer_transition = fixture_id(52),
           peer_before = fixture_id(53), peer_after = fixture_id(54),
           config_concept = fixture_id(60), config_record = fixture_id(61),
           future_record = fixture_id(62);

struct IndependentWorld {
    Storage storage{std::make_shared<generations::GenerationStore<>>()};
    core::DatabaseIdentity identity = core::DatabaseIdentity::create();

    IndependentWorld() {
        auto writer = storage.begin();
        Layout::create(*writer, subject_id, core::builtins::concept_id);
        Layout::create(*writer, peer_concept, core::builtins::concept_id);
        Layout::create(*writer, config_concept, core::builtins::concept_id);
        Layout::create(*writer, record_id, subject_id);
        Layout::create(*writer, peer_id, peer_concept);
        Layout::create(*writer, config_record, config_concept);
        Layout::write(*writer, {peer_id, "legacy_score", Key::none()}, number(8));
        Layout::write(*writer, {peer_id, "title", Key::none()}, Value::string("before"));
        Layout::write(*writer, {peer_id, "tags", Key::text("old")}, Value::string("old"));
        Layout::write(*writer, {peer_id, "tags", Key::text("mask")}, Value::string("masked"));
        Layout::write(*writer, {config_record, "title", Key::none()}, Value::string("before"));
        (void)writer->commit();
    }

    View pinned(core::ChangeNumber change = core::ChangeNumber::first()) const {
        return View({{root_id, change, storage.latest()}}, identity);
    }

    DetachedStep step(Uuid migration, Uuid subject, Uuid from, Uuid to, Graph old_graph,
                      Graph new_graph) const {
        const auto version = pinned().version();
        const auto snapshot = [&](Uuid epoch, Graph graph) {
            const auto digest = encoding::digest(encoding::graph(graph));
            return MigrationSchemaSnapshot{epoch, subject, version, std::move(graph), digest};
        };
        const std::string source = "class Convert: pass\n";
        return {migration,
                snapshot(from, std::move(old_graph)),
                snapshot(to, std::move(new_graph)),
                core::PythonMigrationScript{source, "Convert", std::string(runtime_text),
                                            encoding::digest(source)},
                {},
                {},
                core::ValidatorRetention::retain_existing};
    }

    DetachedStep peer_step() const {
        const ConceptDescriptor owner{subject_id, "Owner", {}, {}, {}};
        const auto title = prop(58, "title", PropertyType::string);
        const auto tags = prop(59, "tags", PropertyType::string, "map");
        const ConceptDescriptor configuration{
            config_concept, "Config", {}, {prop(64, "title", PropertyType::string)}, {}};
        ConceptDescriptor old_peer{peer_concept,
                                   "Peer",
                                   {},
                                   {prop(55, "legacy_score", PropertyType::number), title, tags},
                                   {}};
        ConceptDescriptor new_peer{
            peer_concept, "Peer", {}, {prop(56, "score", PropertyType::number), title, tags}, {}};
        return step(peer_transition, peer_concept, peer_before, peer_after,
                    {owner, old_peer, configuration}, {owner, new_peer, configuration});
    }

    DetachedStep owner_step() const {
        auto before = peer_step().target.graph;
        auto after = before;
        auto total = prop(57, "total", PropertyType::number);
        total.required = Required::required;
        total.validator =
            R"({"op":"ge","left":{"kind":"$self"},"right":{"kind":"literal","type":"integer","data":"0"}})";
        after.front().properties.push_back(std::move(total));
        return step(first_transition, subject_id, epoch_a, epoch_b, std::move(before),
                    std::move(after));
    }
};

class IndependentRunner final : public core::MigrationRunner {
  public:
    enum class OwnerFault { none, missing, assignment, refused };

    std::string runtime_manifest() const override {
        return std::string(runtime_text);
    }

    void invoke(const core::MigrationInvocation &invocation,
                const core::MigrationRecordReader &old_record,
                core::MigrationRecordTarget &new_record) override {
        const auto key = Key::none();
        if (invocation.record == peer_id) {
            ++peer_calls;
            require(invocation.target_schema.id == peer_after, "peer lost its own exact epoch");
            new_record.set(
                "score", key,
                number(numeric(old_record.try_get("legacy_score", key)) + external_offset));
            new_record.remove("tags", Key::text("mask"));
        } else {
            ++owner_calls;
            require(invocation.target_schema.id == epoch_b, "owner lost its exact epoch");
            require(!expected_source || invocation.source_capture == expected_source,
                    "root invocation reported the receiving version as the source");
            switch (owner_fault) {
            case OwnerFault::missing: {
                return;
            }
            case OwnerFault::assignment: {
                new_record.set("total", key, number(-1));
                throw std::runtime_error("invalid converter assignment succeeded");
            }
            case OwnerFault::refused: {
                throw core::ValueError(core::ValueFault::invalid_migration);
            }
            case OwnerFault::none: {
                break;
            }
            }
            const auto peer = new_record.reference(peer_id);
            if (observe_references) {
                observe_references(old_record, new_record, *peer);
            }
            new_record.set("total", key, number(numeric(peer->try_get("score", key)) * 2));
        }
    }

    int external_offset = 3;
    int owner_calls = 0;
    int peer_calls = 0;
    OwnerFault owner_fault = OwnerFault::none;
    std::optional<core::ViewIdentity> expected_source;
    std::function<void(const core::MigrationRecordReader &, const core::MigrationRecordReader &,
                       const core::MigrationRecordReader &)>
        observe_references;
};

void independent_reference_uses_exact_target_and_reuses_accepted_projection() {
    const IndependentWorld world;
    const auto runner = std::make_shared<IndependentRunner>();
    const auto physical = world.pinned();
    const auto owner_step = world.owner_step();
    const auto peer_step = world.peer_step();
    int independent_requests = 0;
    using Capture = ConversionCapture<View>;
    const auto make_capture = [&](bool approve_cross_subject, Capture::ResolveAccepted reuse = {}) {
        return ConversionCapture<View>(
            physical, database_id, "main.1", runner, core::MigrationMode::live, attempt_id,
            [&, approve_cross_subject](Uuid record, std::optional<Uuid> target) {
                if (record == peer_id) {
                    std::optional<MigrationSchemaSnapshot> effective_target;
                    if (target) {
                        require(target == epoch_b, "peer did not receive owner's exact request");
                        ++independent_requests;
                        if (approve_cross_subject) {
                            effective_target = owner_step.target;
                        }
                    }
                    return DetachedPath<View>{physical, {peer_step}, effective_target};
                }
                return DetachedPath<View>{physical, {owner_step}, {}};
            },
            std::move(reuse));
    };

    auto evaluated = make_capture(true);
    const auto batch = evaluated.batch(record_id);
    require(batch.size() == 2 && batch.front()->patch->record == peer_id &&
                batch.front()->patch->target_schema == peer_after &&
                batch.front()->path == std::vector{peer_transition} &&
                batch.back()->patch->record == record_id &&
                batch.back()->patch->target_schema == epoch_b &&
                batch.back()->patch->slots.at(0).value == number(22) && runner->owner_calls == 1 &&
                runner->peer_calls == 1 && independent_requests == 1,
            "independent conversion lost an exact epoch, failed to attach, or executed twice");

    auto refused = make_capture(false);
    try {
        (void)refused.batch(record_id);
        throw std::runtime_error("unapproved cross-subject target returned a batch");
    } catch (const core::ValueError &error) {
        require(error.reason() == core::ValueFault::migration_conflict,
                "unapproved cross-subject target lost its refusal reason");
    }
    require(runner->peer_calls == 1, "unapproved target ran the peer converter");

    const auto accepted = evaluated.projected(peer_id, epoch_b).projected;
    auto reused = make_capture(true);
    reused.seed_accepted(peer_id, epoch_b, physical, *accepted.physical, *accepted.slots);
    runner->external_offset = 10;
    const auto reused_batch = reused.batch(record_id);
    require(reused_batch.size() == 1 && reused_batch.front()->patch->record == record_id &&
                reused_batch.front()->patch->slots.at(0).value == number(22) &&
                reused_batch.front()->dependencies == std::vector{peer_id} &&
                reused.evaluate(peer_id, epoch_b).prior_attachment &&
                !reused.evaluate(peer_id, epoch_b).requires_attachment() &&
                runner->owner_calls == 3 && runner->peer_calls == 1 && independent_requests == 2 &&
                !physical.try_get(record_id, "total") && !physical.try_get(peer_id, "score"),
            "reuse reran, attached or changed the already accepted peer projection");

    int accepted_requests = 0;
    auto reused_lazily = make_capture(
        true,
        [&](Uuid record, std::optional<Uuid> target) -> std::optional<Capture::AcceptedProjection> {
            if (record != peer_id) {
                return {};
            }
            require(target == epoch_b, "accepted projection lookup lost the requesting epoch");
            ++accepted_requests;
            return Capture::AcceptedProjection{physical, *accepted.physical, *accepted.slots};
        });
    const auto lazy_batch = reused_lazily.batch(record_id);
    require(lazy_batch.size() == 1 && lazy_batch.front()->patch->slots.at(0).value == number(22) &&
                lazy_batch.front()->dependencies == std::vector{peer_id} &&
                runner->peer_calls == 1 && accepted_requests == 1 && independent_requests == 2,
            "lazy accepted projection missed the exact selector or ran the peer converter");
}

void target_references_and_prior_floor_use_the_requested_physical_backing() {
    IndependentWorld world;
    const auto source = world.pinned();
    const auto intermediate_change = core::ChangeNumber::first().next();
    const auto set_target = [&](const std::string &title, const std::string &erase,
                                const std::string &add, bool create_future) {
        auto writer = world.storage.begin();
        Layout::write(*writer, {peer_id, "title", Key::none()}, Value::string(title));
        Layout::write(*writer, {peer_id, "tags", Key::text(erase)}, std::nullopt);
        Layout::write(*writer, {peer_id, "tags", Key::text(add)}, Value::string(add));
        Layout::write(*writer, {config_record, "title", Key::none()}, Value::string(title));
        if (create_future) {
            Layout::create(*writer, future_record, config_concept);
        }
        (void)writer->commit();
    };
    set_target("intermediate", "old", "between", false);
    const auto intermediate = world.pinned(intermediate_change);
    set_target("terminal", "between", "latest", true);
    const auto receiving = world.pinned(intermediate_change.next());
    const auto owner_step = world.owner_step();
    const auto peer_step = world.peer_step();
    auto peer_tail = world.step(second_transition, peer_concept, peer_after, epoch_c,
                                peer_step.target.graph, peer_step.target.graph);
    peer_tail.script.reset();
    const auto runner = std::make_shared<IndependentRunner>();

    const auto expect_reference = [&](const std::string &title, const std::string &tag,
                                      bool future_visible) {
        runner->observe_references = [title, tag,
                                      future_visible](const core::MigrationRecordReader &old_record,
                                                      const core::MigrationRecordReader &new_record,
                                                      const core::MigrationRecordReader &new_peer) {
            const auto old_peer = old_record.reference(peer_id);
            const auto key = Key::text(tag);
            require(old_peer->try_get("title", Key::none()) == Value::string("before") &&
                        old_peer->try_get("tags", Key::text("old")) == Value::string("old") &&
                        new_peer.try_get("title", Key::none()) == Value::string(title) &&
                        new_peer.keys("tags") == std::vector{key} &&
                        new_peer.try_get("tags", key) == Value::string(tag) &&
                        !new_peer.try_get("tags", Key::text("mask")),
                    "target reference exposed source backing or ignored a projected tombstone");
            const auto old_config = old_record.reference(config_record);
            const auto new_config = new_record.reference(config_record);
            require(old_config->try_get("title", Key::none()) == Value::string("before") &&
                        new_config->concept_id() == config_concept &&
                        new_config->properties().size() == 1 &&
                        new_config->try_get("title", Key::none()) == Value::string(title),
                    "ordinary target reference saw the wrong exact target capture");
            if (future_visible) {
                require(new_record.reference(future_record)->record_id() == future_record,
                        "terminal reference lost a visible record");
                return;
            }
            try {
                (void)new_record.reference(future_record);
                throw std::runtime_error("earlier target exposed a later record");
            } catch (const core::ValueError &error) {
                require(error.reason() == core::ValueFault::migration_dependency_missing,
                        "earlier target absence lost its named refusal");
            }
        };
    };
    const auto capture = [&](std::optional<View> earlier_target) {
        return ConversionCapture<View>(
            receiving, database_id, "main", runner, core::MigrationMode::live, attempt_id,
            [&, earlier_target](Uuid record, std::optional<Uuid> target) {
                if (record == record_id) {
                    return DetachedPath<View>{source, {owner_step}, {}};
                }
                if (record == config_record || record == future_record) {
                    return DetachedPath<View>{earlier_target.value_or(receiving), {}, {}};
                }
                if (!target && earlier_target) {
                    return DetachedPath<View>{source, {peer_step, peer_tail}, {}};
                }
                const auto exact =
                    target == epoch_b ? std::optional(owner_step.target) : std::nullopt;
                return DetachedPath<View>{source, {peer_step}, exact, earlier_target};
            });
    };

    expect_reference("terminal", "latest", true);
    auto fresh = capture({});
    const auto fresh_batch = fresh.batch(record_id);
    const auto projected = fresh.projected(peer_id, epoch_b).projected;
    const auto &tombstone = projected.slots->at({peer_id, "tags", Key::text("mask")});
    require(fresh_batch.size() == 2 && projected.physical->version() == receiving.version() &&
                !tombstone.value && tombstone.step == peer_transition,
            "target floor lost current physical backing or detached tombstone provenance");

    auto accepted = capture({});
    accepted.seed_accepted(peer_id, epoch_b, source, *projected.physical, *projected.slots);
    const auto accepted_batch = accepted.batch(record_id);
    require(accepted_batch.size() == 1 && runner->peer_calls == 1,
            "accepted target fallback reran or attached the prior conversion");

    expect_reference("intermediate", "between", false);
    auto chained = capture(intermediate);
    require(chained.evaluate(peer_id).path == std::vector{peer_transition, second_transition},
            "terminal chain did not memoize the earlier detached prefix");
    const auto earlier = chained.projected(peer_id, peer_after).projected;
    const auto chain_batch = chained.batch(record_id);
    const auto missing_proof = encoding::digest(encoding::read("existence", "[null,null]"));
    require(earlier.physical->version() == intermediate.version() && chain_batch.size() == 2 &&
                runner->peer_calls == 2 &&
                source.try_get(peer_id, "title") == Value::string("before") &&
                std::ranges::any_of(chain_batch.back()->patch->reads,
                                    [&](const auto &read) {
                                        return read.side == "target" &&
                                               read.record == future_record &&
                                               read.kind == "existence" &&
                                               read.digest == missing_proof;
                                    }),
            "memoized prefix shadowed the exact earlier target or changed history");

    const auto prefixes = chained.completed_prefixes(peer_id);
    require(prefixes.size() == 1 &&
                prefixes.front().conversion->path == std::vector{peer_transition} &&
                prefixes.front().source->view_identity() == source.view_identity() &&
                prefixes.front().conversion->patch->target_schema == peer_after &&
                !prefixes.front().conversion->patch->reads.empty() &&
                prefixes.front().slots->at({peer_id, "score", Key::none()}).step == peer_transition,
            "completed prefix lost path, causal identity, producer or read evidence");

    runner->external_offset = 10;
    auto reuse_earlier = capture(intermediate);
    reuse_earlier.seed_accepted(peer_id, epoch_b, *prefixes.front().source, intermediate,
                                *prefixes.front().slots);
    const auto reused_batch = reuse_earlier.batch(record_id);
    require(
        reused_batch.size() == 1 && reused_batch.front()->patch->slots.at(0).value == number(22) &&
            reused_batch.front()->dependencies == std::vector{peer_id} && runner->peer_calls == 2,
        "accepted earlier projection invoked its producer again or was attached");
}

void reference_assignment_validates_in_the_step_target() {
    class AssignReference final : public core::MigrationRunner {
      public:
        std::string runtime_manifest() const override {
            return std::string(runtime_text);
        }

        void invoke(const core::MigrationInvocation &, const core::MigrationRecordReader &,
                    core::MigrationRecordTarget &output) override {
            output.set("total", Key::none(), number(1));
            output.set("related", Key::none(), Value::reference(future_record));
        }
    };

    IndependentWorld world;
    const auto early = world.pinned();
    auto later = world.storage.begin();
    Layout::create(*later, future_record, config_concept);
    (void)later->commit();
    const auto current = world.pinned(core::ChangeNumber::first().next());
    auto first = world.owner_step();
    auto related = prop(65, "related", PropertyType::concept_instance);
    related.target_concept = config_concept;
    first.target.graph.front().properties.push_back(std::move(related));
    first.target.digest = encoding::digest(encoding::graph(first.target.graph));
    auto tail = world.step(second_transition, subject_id, epoch_b, epoch_c, first.target.graph,
                           first.target.graph);
    tail.script.reset();

    const auto make_capture = [&](DetachedPath<View> plan) {
        return ConversionCapture<View>(
            current, database_id, "main", std::make_shared<AssignReference>(),
            core::MigrationMode::live, attempt_id,
            [plan = std::move(plan)](Uuid, std::optional<Uuid>) { return plan; });
    };
    auto historical_step = make_capture({early, {first, tail}, {}, {}, {{epoch_b, early}}});
    try {
        (void)historical_step.batch(record_id);
        throw std::runtime_error("earlier assignment validated a later-born reference");
    } catch (const core::MigrationFailure &error) {
        const auto &detail = error.detail();
        require(error.reason() == core::ValueFault::wrong_reference_target &&
                    detail.migration == first_transition && detail.property == "related" &&
                    detail.phase == core::MigrationFailurePhase::execute &&
                    detail.reason == "invisible_reference",
                "earlier assignment lost its reference visibility refusal");
    }

    auto terminal_step = make_capture({early, {first}, {}});
    const auto &assigned = terminal_step.evaluate(record_id);
    require(assigned.requires_attachment() &&
                std::ranges::any_of(assigned.patch->slots,
                                    [](const auto &slot) {
                                        return slot.slot.property == "related" &&
                                               slot.value == Value::reference(future_record);
                                    }),
            "terminal assignment refused a visible target");
}

void kernel_preserves_structured_failure_and_named_refusal() {
    IndependentWorld world;
    const auto source = world.pinned();
    const auto step = world.owner_step();
    auto root_update = world.storage.begin();
    Layout::write(*root_update, {peer_id, "legacy_score", Key::none()}, number(20));
    (void)root_update->commit();
    const auto receiving = world.pinned(core::ChangeNumber::first().next());
    const auto runner = std::make_shared<IndependentRunner>();
    runner->expected_source = source.view_identity();
    const auto make_capture = [&] {
        return ConversionCapture<View>(
            receiving, database_id, "main", runner, core::MigrationMode::live, attempt_id,
            [&](Uuid, std::optional<Uuid>) { return DetachedPath<View>{source, {step}, {}}; });
    };
    const auto require_failure = [&](IndependentRunner::OwnerFault behavior, core::ValueFault fault,
                                     core::MigrationFailurePhase phase, std::string_view reason) {
        runner->owner_fault = behavior;
        auto conversion_capture = make_capture();
        try {
            (void)conversion_capture.batch(record_id);
            throw std::runtime_error("invalid target returned an attachment batch");
        } catch (const core::MigrationFailure &error) {
            const auto &detail = error.detail();
            require(error.reason() == fault && detail.migration == first_transition &&
                        detail.handle == root_id && detail.record == record_id &&
                        detail.phase == phase && detail.property == "total" &&
                        detail.key == Key::none() && detail.reason == reason,
                    "structured failure lost its migration, endpoint, phase, slot or reason");
            return error.cause();
        }
    };
    require(!require_failure(IndependentRunner::OwnerFault::missing,
                             core::ValueFault::invalid_migration_result,
                             core::MigrationFailurePhase::validate, "required_property_missing"),
            "missing required property fabricated an original cause");
    const auto cause = require_failure(IndependentRunner::OwnerFault::assignment,
                                       core::ValueFault::validator_failed,
                                       core::MigrationFailurePhase::execute, "validator_failed");
    require(cause != nullptr, "validator assignment discarded its original cause");
    try {
        std::rethrow_exception(cause);
    } catch (const core::MigrationAssignmentError &error) {
        require(error.slot().instance == record_id && error.slot().property == "total",
                "validator assignment changed the original cause");
    }
    runner->owner_fault = IndependentRunner::OwnerFault::refused;
    auto refused = make_capture();
    try {
        (void)refused.batch(record_id);
        throw std::runtime_error("named refusal returned an attachment batch");
    } catch (const core::MigrationFailure &) {
        throw std::runtime_error("named refusal was translated into a structured generic failure");
    } catch (const core::ValueError &error) {
        require(error.reason() == core::ValueFault::invalid_migration,
                "named refusal was changed to a different ValueFault");
    }
    require(!receiving.try_get(record_id, "total") && runner->owner_calls == 3 &&
                runner->peer_calls == 0,
            "failed evaluation changed physical data or attached a dependency");
}

void assessment_uses_a_prior_lazy_projection_without_a_writer() {
    const World world;
    auto runner = std::make_shared<ChainRunner>();
    runner->mode = core::MigrationMode::assessment;
    const auto captured = world.pinned();
    const auto steps = world.steps();
    const auto &proposed = steps.at(1);
    auto prepared = std::make_shared<Prepared<View>>(world.identity);
    prepared->publisher = overlay_id;
    prepared->database = database_id;
    prepared->migration = second_transition;
    prepared->runner = runner;
    prepared->normalized = {subject_id,
                            "format_duration",
                            proposed.target.graph,
                            proposed.script,
                            {},
                            {},
                            {},
                            core::ValidatorRetention::retain_existing};
    prepared->script_manifest = validate_manifest(proposed.script->runtime_manifest);
    prepared->proposal_hash = encoding::digest(encoding::proposal(prepared->normalized));
    prepared->views.push_back({{overlay_id, root_id, "overlay", false, captured.version()},
                               "main.1",
                               captured,
                               true,
                               true,
                               proposed.source,
                               proposed.target,
                               {}});
    prepared->pins.emplace_back(overlay_id, captured.version());
    prepared->topology_hash =
        encoding::digest(encoding::topology({prepared->views.front().topology}));
    const auto prior = std::make_shared<ConversionCapture<View>>(chain(world, runner));
    const PriorAssessmentFactory<View> make_prior = [&](const PinnedView<View> &) {
        return [prior](Uuid instance) { return prior->projected(instance, epoch_b); };
    };
    const auto assessed = assess<View>(std::move(prepared), {}, make_prior);
    const auto state = std::dynamic_pointer_cast<const Assessment<View>>(assessed.state());
    require(
        assessed.eligible() && assessed.counts().at(1).second == 2 && runner->calls.size() == 4 &&
            std::ranges::all_of(runner->calls, [](const auto &entry) { return entry.second == 1; }),
        "assessment did not reuse the prior detached prefix for both instances");
    require(state && std::ranges::any_of(state->reads,
                                         [](const auto &read) {
                                             return read.step == first_transition &&
                                                    read.property == "duration";
                                         }),
            "assessment did not retain prior source evidence");
    require(captured.try_get(record_id, "duration") == number(190) &&
                !captured.try_get(record_id, "hours") &&
                world.pinned().version() == captured.version(),
            "assessment staged a prior conversion");
}
} // namespace

int main() {
    try {
        composes_exact_steps_and_completes_one_dependency_batch();
        invocation_uses_old_overlay_layers_and_receiving_evidence();
        known_path_runtime_attests_without_execution();
        historical_and_failed_batches_remain_detached();
        independent_reference_uses_exact_target_and_reuses_accepted_projection();
        target_references_and_prior_floor_use_the_requested_physical_backing();
        reference_assignment_validates_in_the_step_target();
        kernel_preserves_structured_failure_and_named_refusal();
        assessment_uses_a_prior_lazy_projection_without_a_writer();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
