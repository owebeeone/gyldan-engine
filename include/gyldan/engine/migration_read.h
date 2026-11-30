// Conversion of a pinned effective record through an ordered stored path.
#pragma once

#include <exception>
#include <gyldan/engine/migration.h>

namespace gyldan::engine::migration {
template <class View> struct DetachedPath {
    View source;
    std::vector<DetachedStep> steps;
    std::optional<MigrationSchemaSnapshot> effective_target;
    std::optional<View> target_capture{};
    std::map<Uuid, View> step_target_captures{};
    StepSlots projected_source{};
};

struct DetachedConversion {
    std::optional<core::MigrationRecordPatch> patch;
    std::optional<Uuid> source_schema;
    std::vector<Uuid> path;
    core::Version source_version;
    std::optional<core::MigrationDigest> runtime_digest;
    std::vector<Uuid> dependencies;
    core::MigrationMode mode;
    bool prior_attachment = false;
    std::string runtime_manifest{};

    bool requires_attachment() const noexcept {
        return patch.has_value() && mode == core::MigrationMode::live;
    }
};

template <class View>
std::vector<SlotDelta> promote_patch_slots(const View &receiver, const core::MigrationRecordPatch &patch) {
    struct Move {
        std::size_t index;
        const core::MigrationSlotPatch::PlacementIntent *intent;
    };
    std::vector<SlotDelta> result;
    std::map<typename View::Collection, std::vector<Move>> moves;
    result.reserve(patch.slots.size());
    for (const auto &effect : patch.slots) {
        result.push_back({effect.slot, effect.value});
        if (effect.value && effect.placement) {
            moves[{effect.slot.instance, effect.slot.property}].push_back({result.size() - 1, &*effect.placement});
        }
    }
    for (auto &[address, sequence] : moves) {
        std::ranges::sort(sequence, {}, [](const auto &move) { return move.intent->sequence; });
        const auto &[record, name] = address;
        const auto binding = receiver.collection_definition(record, name);
        auto rank = receiver.high_water(record, name);
        const auto origin = receiver.layers().front().handle;
        if (receiver.pending() && receiver.activation_binding(receiver.committed(), record, name)) {
            std::set<Key> anchors;
            for (const auto &key : receiver.keys(record, name)) {
                anchors.insert(key);
            }
            for (const auto &effect : patch.slots) {
                if (effect.slot.property == name && !effect.slot.key.is_none()) {
                    if (!effect.value || effect.placement) {
                        anchors.erase(effect.slot.key);
                    } else {
                        anchors.insert(effect.slot.key);
                    }
                }
            }
            if (anchors.size() > std::numeric_limits<std::uint64_t>::max() - rank) {
                throw core::StateError(core::StateFault::number_exhausted);
            }
            rank += anchors.size();
        }
        std::optional<core::PlacementToken> last;
        bool fresh_suffix = false;
        for (const auto &move : sequence) {
            auto &slot = result[move.index];
            const auto raw = receiver.resolve_slot(record, name, slot.slot.key);
            if (!fresh_suffix && binding && binding->shape == "map" && raw.value && raw.placement) {
                const auto prior = receiver.map_placement(slot.slot);
                if (prior.recipe == move.intent->recipe && (!last || *last < prior.token)) {
                    last = prior.token;
                    slot.placement = raw.placement;
                    continue;
                }
            }
            fresh_suffix = true;
            if (rank == std::numeric_limits<std::uint64_t>::max()) {
                throw core::StateError(core::StateFault::number_exhausted);
            }
            const core::PlacementToken token{++rank, origin};
            slot.placement = core::KeyedPlacement{token, core::MapPlacement{token, move.intent->recipe}};
        }
    }
    return result;
}

inline void require_success(const TrialResult &result) {
    const auto found =
        std::ranges::find_if(result.issues, &core::MigrationReportRow::blocks_publication);
    if (found == result.issues.end()) {
        return;
    }
    if (found->reason == "migration_runner_unavailable") {
        throw core::StateError(core::StateFault::migration_runner_unavailable);
    }
    if (found->reason == "migration_runtime_mismatch") {
        throw core::StateError(core::StateFault::migration_runtime_mismatch);
    }
    if (found->reason == "migration_dependency_changed") {
        throw core::StateError(core::StateFault::migration_dependency_changed);
    }
    if (found->reason == "migration_cycle") {
        throw core::ValueError(core::ValueFault::migration_cycle);
    }
    if (found->reason == "migration_conflict") {
        throw core::ValueError(core::ValueFault::migration_conflict);
    }
    if (found->reason == "migration_dependency_missing") {
        throw core::ValueError(core::ValueFault::migration_dependency_missing);
    }
    const auto fault = found->reason == "migration_failed"
                           ? core::ValueFault::migration_failed
                           : core::ValueFault::invalid_migration_result;
    throw core::MigrationFailure(fault,
                                 {found->migration.value(), found->handle, found->record,
                                  result.blocking_phase, found->property, found->key,
                                  found->reason},
                                 result.blocking_cause);
}

template <class View> class ConversionCapture {
  public:
    // For a requested snapshot outside the record's own path, return the
    // compatible own path prefix and the exact requested effective target.
    // A record already valid at that snapshot needs only its pinned source.
    using ResolvePath = std::function<DetachedPath<View>(Uuid, std::optional<Uuid>)>;

    struct AcceptedProjection {
        View source;
        View target;
        StepSlots slots;
    };

    using ResolveAccepted =
        std::function<std::optional<AcceptedProjection>(Uuid, std::optional<Uuid>)>;

    struct CompletedPrefix {
        const DetachedConversion *conversion;
        const View *source;
        const StepSlots *slots;
    };

    ConversionCapture(View capture, Uuid database, std::string label,
                      std::shared_ptr<core::MigrationRunner> runner, core::MigrationMode mode,
                      std::optional<Uuid> owner_attempt, ResolvePath resolve_path,
                      ResolveAccepted resolve_accepted = {}, std::string_view placement_role = "local")
        : capture_(std::move(capture)), identity_(capture_.view_identity()), database_(database),
          label_(std::move(label)), runner_(std::move(runner)), mode_(mode),
          attempt_(owner_attempt), resolve_path_(std::move(resolve_path)),
          resolve_accepted_(std::move(resolve_accepted)), placement_role_(placement_role) {
        if ((mode_ == core::MigrationMode::live) != attempt_.has_value()) {
            throw core::StateError(core::StateFault::no_transaction);
        }
        if (attempt_ && identity_.transaction_uuid && attempt_ != identity_.transaction_uuid) {
            throw core::StateError(core::StateFault::migration_capture_changed);
        }
    }

    const DetachedConversion &evaluate(Uuid record, std::optional<Uuid> target = {}) {
        return materialize(record, target).conversion;
    }

    PriorAssessmentInput<View> projected(Uuid record, std::optional<Uuid> target = {}) {
        const auto &evaluated = materialize(record, target);
        return {{&evaluated.target_view(), &evaluated.slots},
                evaluated.conversion.patch ? std::span<const core::MigrationReadEvidence>(
                                                 evaluated.conversion.patch->reads)
                                           : std::span<const core::MigrationReadEvidence>{},
                evaluated.conversion.runtime_digest,
                evaluated.conversion.runtime_manifest};
    }

    // An accepted projection belongs to this exact selector. Its values
    // retain their producing step but must never enter a new attachment.
    void seed_accepted(Uuid record, std::optional<Uuid> target_epoch, View source, View target,
                       StepSlots slots) {
        require_backing(source);
        require_backing(target);
        if (source.concept_of(record) != target.concept_of(record)) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        if (std::ranges::any_of(
                slots, [&](const auto &item) { return std::get<0>(item.first) != record; })) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        const Selector selector{record, target_epoch};
        if (completed_.contains(selector) || accepted_.contains(selector) ||
            failed_.contains(selector) ||
            std::ranges::any_of(active_, [&](const auto &step) { return step.first == record; })) {
            throw core::StateError(core::StateFault::migration_capture_changed);
        }
        const auto version = source.version();
        accepted_.emplace(selector, Memo{{{}, {}, {}, version, {}, {}, mode_, true},
                                         std::move(source),
                                         std::move(target),
                                         std::move(slots),
                                         {}});
    }

    // Only proper prefixes of the completed latest conversion can be accepted
    // with its final attachment. This inspection never resolves another path.
    std::vector<CompletedPrefix> completed_prefixes(Uuid record) const {
        const auto completed = completed_.find({record, {}});
        if (completed == completed_.end() || !completed->second.conversion.patch) {
            return {};
        }
        const auto &final = completed->second;
        const auto source_identity = final.source.view_identity();
        std::vector<CompletedPrefix> result;
        auto next = prefixes_.lower_bound({record, Uuid{}});
        for (; next != prefixes_.end() && next->first.first == record; ++next) {
            const auto &prefix = next->second;
            const auto &path = prefix.conversion.path;
            if (prefix.conversion.patch && path.size() < final.conversion.path.size() &&
                prefix.source.view_identity() == source_identity &&
                std::ranges::equal(path, final.conversion.path | std::views::take(path.size()))) {
                result.push_back({&prefix.conversion, &prefix.source, &prefix.slots});
            }
        }
        std::ranges::sort(result, {},
                          [](const auto &prefix) { return prefix.conversion->path.size(); });
        return result;
    }

    // Complete newly converted dependencies to the current receiving epoch.
    // Previously attached projections remain evidence without re-evaluation.
    std::vector<const DetachedConversion *> batch(Uuid record) {
        std::vector<const DetachedConversion *> result;
        std::set<Uuid> seen;
        const auto collect = [&](const auto &self, Uuid current) -> void {
            if (!seen.insert(current).second) {
                return;
            }
            const auto &evaluated = materialize(current, {});
            for (const auto dependency : evaluated.attachment_dependencies) {
                self(self, dependency);
            }
            if (evaluated.conversion.patch) {
                result.push_back(&evaluated.conversion);
            }
        };
        collect(collect, record);
        return result;
    }

  private:
    using Selector = std::pair<Uuid, std::optional<Uuid>>;
    using StepSelector = std::pair<Uuid, Uuid>;
    static constexpr std::size_t path_limit = 64;

    struct Memo {
        DetachedConversion conversion;
        View source;
        std::optional<View> target;
        StepSlots slots;
        std::vector<Uuid> attachment_dependencies;
        std::optional<core::ViewIdentity> step_target_identity{};

        const View &target_view() const {
            return target ? *target : source;
        }
    };

    struct ActiveStep {
        std::set<StepSelector> &active;
        StepSelector selector;

        ~ActiveStep() {
            active.erase(selector);
        }
    };

    static void retain_bindings(StepSlots &slots, const ConceptDescriptor *source,
                                const ConceptDescriptor *target) {
        std::erase_if(slots, [&](const auto &item) {
            const auto *selected = binding(target, std::get<1>(item.first));
            return !selected || selected->definition != item.second.definition ||
                   !copy_compatible(binding(source, std::get<1>(item.first)), selected);
        });
    }

    static void require_graph(const MigrationSchemaSnapshot &snapshot) {
        if (encoding::digest(encoding::graph(snapshot.graph)) != snapshot.digest) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
    }

    static void require_compatible_tail(const View &data, Uuid record, Uuid actual,
                                        const MigrationSchemaSnapshot &predecessor,
                                        const MigrationSchemaSnapshot &successor) {
        if (predecessor.digest == successor.digest) {
            return;
        }
        const auto *before = descriptor(predecessor.graph, actual);
        const auto *after = descriptor(successor.graph, actual);
        if (!before || !after || before->name != after->name ||
            before->python_name != after->python_name || before->extends != after->extends) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        for (const auto &property : before->properties) {
            const auto *following = binding(after, property.name);
            if (!following || *following != property) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
        }
        for (const auto &property : after->properties) {
            if (binding(before, property.name)) {
                continue;
            }
            if ((property.required == core::Required::required && !property.default_value) ||
                data.resolve_slot(record, property.name, Key::none()).value ||
                !data.keys(record, property.name).empty()) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            validate_definition(data, successor.graph, property);
        }
    }

    Memo invoke_step(Uuid record, Uuid actual, const DetachedPath<View> &path,
                     const DetachedStep &step, const View &step_target, const Memo &prior,
                     const StepSlots &carried_source) {
        const StepSelector selector{record, step.target.id};
        if (!active_.insert(selector).second) {
            throw core::ValueError(core::ValueFault::migration_cycle);
        }
        const ActiveStep active{active_, selector};
        auto result = prior;
        const auto chain_end = std::ranges::find(path.steps, step.migration, &DetachedStep::migration);
        if (chain_end == path.steps.end()) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        const TrialContext<View> context{path.source,
                                         step_target,
                                         identity_,
                                         database_,
                                         label_,
                                         step.migration,
                                         step.source,
                                         step.target,
                                         step.script,
                                         nullptr,
                                         step.input_definitions,
                                         step.output_definitions,
                                         step.validator_policy,
                                         runner_,
                                         mode_,
                                         attempt_,
                                         true,
                                         std::span(path.steps.begin(), chain_end + 1),
                                         placement_role_};
        const auto reach = [&](Uuid dependency, Uuid epoch, bool target) -> ProjectedRecord<View> {
            const auto &converted = materialize(dependency, epoch);
            const auto remember = [&](std::vector<Uuid> &dependencies) {
                if (std::ranges::find(dependencies, dependency) == dependencies.end()) {
                    dependencies.push_back(dependency);
                }
            };
            if (converted.conversion.patch || converted.conversion.prior_attachment) {
                remember(result.conversion.dependencies);
            }
            if (converted.conversion.patch) {
                remember(result.attachment_dependencies);
            }
            return {target ? &converted.target_view() : &converted.source, &converted.slots};
        };
        const typename Trial<View>::ResolveRecord resolve_target = [&](Uuid dependency) {
            return reach(dependency, step.target.id, true);
        };
        typename Trial<View>::ResolveRecord resolve_source;
        if (prior.conversion.patch) {
            resolve_source = [&](Uuid dependency) {
                if (!derives_from(step.source.graph, path.source.concept_of(dependency),
                                  step.source.subject_concept)) {
                    static const StepSlots empty;
                    return ProjectedRecord<View>{&path.source, &empty};
                }
                return reach(dependency, prior.conversion.patch->target_schema, false);
            };
        }
        auto previous = carried_source;
        for (const auto &[address, slot] : prior.slots) {
            previous.insert_or_assign(address, slot);
        }
        auto evaluated = evaluate_step(context, record, previous, resolve_target, resolve_source);
        require_success(evaluated);
        retain_bindings(result.slots, descriptor(step.source.graph, actual),
                        descriptor(step.target.graph, actual));
        for (auto &[address, slot] : evaluated.writes) {
            result.slots.insert_or_assign(address, std::move(slot));
        }
        auto &out = result.conversion;
        if (!out.patch) {
            out.patch.emplace(
                core::MigrationRecordPatch{record, actual, step.target.id, {}, {}, {}});
            out.source_schema = step.source.id;
        }
        out.patch->target_schema = step.target.id;
        if (const auto *target = descriptor(step.target.graph, actual)) {
            for (const auto &property : target->properties) {
                if (property.shape == "map" && ((step.script && (step.output_definitions.empty() ||
                    std::ranges::binary_search(step.output_definitions, property.definition))) ||
                    std::ranges::any_of(result.slots, [&](const auto &item) {
                        return item.second.definition == property.definition;
                    }))) {
                    out.patch->map_outputs.emplace(property.definition, property.name);
                }
            }
        }
        std::move(evaluated.reads.begin(), evaluated.reads.end(),
                  std::back_inserter(out.patch->reads));
        // Later verification replaces earlier retained status. A repaired
        // or removed slot cannot remain a final receipt exemption.
        out.patch->retained = std::move(evaluated.retained);
        out.path.push_back(step.migration);
        if (evaluated.runtime) {
            if (out.runtime_digest && *out.runtime_digest != *evaluated.runtime) {
                throw core::StateError(core::StateFault::migration_dependency_changed);
            }
            out.runtime_digest = evaluated.runtime;
            out.runtime_manifest = step.script->runtime_manifest;
        }
        out.patch->slots.clear();
        for (const auto &[address, slot] : result.slots) {
            const auto &[instance, name, key] = address;
            out.patch->slots.push_back({slot.definition,
                                        {instance, name, key},
                                        slot.value,
                                        identity_.version.layers().front().handle,
                                        slot.placement});
        }
        return result;
    }

    void require_backing(const View &view) const {
        if (view.database_identity() != identity_.database ||
            view.version().layers().front().handle != identity_.version.layers().front().handle) {
            throw core::StateError(core::StateFault::migration_capture_changed);
        }
    }

    Memo evaluate_path(Uuid record, std::optional<Uuid> target, const DetachedPath<View> &path) {
        require_backing(path.source);
        const auto source_version = path.source.version();
        Memo result{{{}, {}, {}, source_version, {}, {}, mode_}, path.source, {}, {}, {}};
        if (path.effective_target) {
            if (target && path.effective_target->id != *target) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            require_graph(*path.effective_target);
        }
        if (path.steps.empty()) {
            return result;
        }
        const auto &target_view = path.target_capture ? *path.target_capture : capture_;
        require_backing(target_view);
        const auto actual = path.source.concept_of(record);
        if (target_view.concept_of(record) != actual) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        if (path.steps.size() > path_limit) {
            throw core::ValueError(core::ValueFault::invalid_migration);
        }
        if (target && path.steps.back().target.id != *target && !path.effective_target) {
            throw core::ValueError(core::ValueFault::migration_conflict);
        }
        std::set<Uuid> unique_steps, epochs;
        epochs.insert(path.steps.front().source.id);
        const MigrationSchemaSnapshot *previous = nullptr;
        auto carried_source = path.projected_source;
        for (const auto &step : path.steps) {
            if (!unique_steps.insert(step.migration).second ||
                !epochs.insert(step.target.id).second) {
                throw core::ValueError(core::ValueFault::migration_cycle);
            }
            require_graph(step.source);
            require_graph(step.target);
            if (step.source.subject_concept != step.target.subject_concept ||
                !derives_from(step.source.graph, actual, step.source.subject_concept) ||
                !derives_from(step.target.graph, actual, step.target.subject_concept)) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            if (previous) {
                require_compatible_tail(path.source, record, actual, *previous, step.source);
            }
            previous = &step.target;
        }
        if (path.effective_target) {
            require_compatible_tail(path.source, record, actual, *previous, *path.effective_target);
        }
        for (const auto &step : path.steps) {
            const auto captured = path.step_target_captures.find(step.target.id);
            const auto &step_target =
                captured == path.step_target_captures.end() ? capture_ : captured->second;
            require_backing(step_target);
            const auto target_identity = step_target.view_identity();
            const StepSelector prefix{record, step.target.id};
            if (const auto known = prefixes_.find(prefix); known != prefixes_.end()) {
                if (known->second.conversion.path.size() != result.conversion.path.size() + 1 ||
                    known->second.conversion.path.back() != step.migration ||
                    !std::ranges::equal(result.conversion.path,
                                        known->second.conversion.path |
                                            std::views::take(result.conversion.path.size())) ||
                    known->second.source.view_identity() != path.source.view_identity() ||
                    known->second.step_target_identity != target_identity) {
                    throw core::ValueError(core::ValueFault::migration_conflict);
                }
                result = known->second;
            } else {
                result = invoke_step(record, actual, path, step, step_target, result, carried_source);
                result.step_target_identity = target_identity;
                prefixes_.emplace(prefix, result);
            }
            retain_bindings(carried_source, descriptor(step.source.graph, actual),
                            descriptor(step.target.graph, actual));
            for (const auto &[address, _] : result.slots) {
                carried_source.erase(address);
            }
        }
        result.target = target_view;
        return result;
    }

    const Memo &materialize(Uuid record, std::optional<Uuid> target) {
        const Selector selector{record, target};
        if (const auto known = accepted_.find(selector); known != accepted_.end()) {
            return known->second;
        }
        if (const auto known = completed_.find(selector); known != completed_.end()) {
            return known->second;
        }
        if (const auto failed = failed_.find(selector); failed != failed_.end()) {
            std::rethrow_exception(failed->second);
        }
        try {
            if (resolve_accepted_) {
                if (auto accepted = resolve_accepted_(record, target)) {
                    seed_accepted(record, target, std::move(accepted->source),
                                  std::move(accepted->target), std::move(accepted->slots));
                    return accepted_.at(selector);
                }
            }
            const auto path = resolve_path_(record, target);
            auto result = evaluate_path(record, target, path);
            return completed_.try_emplace(selector, std::move(result)).first->second;
        } catch (...) {
            failed_.insert_or_assign(selector, std::current_exception());
            throw;
        }
    }

    View capture_;
    core::ViewIdentity identity_;
    Uuid database_;
    std::string label_;
    std::shared_ptr<core::MigrationRunner> runner_;
    core::MigrationMode mode_;
    std::optional<Uuid> attempt_;
    ResolvePath resolve_path_;
    ResolveAccepted resolve_accepted_;
    std::string_view placement_role_;
    std::set<StepSelector> active_;
    std::map<Selector, Memo> accepted_;
    std::map<Selector, Memo> completed_;
    std::map<StepSelector, Memo> prefixes_;
    std::map<Selector, std::exception_ptr> failed_;
};
} // namespace gyldan::engine::migration
