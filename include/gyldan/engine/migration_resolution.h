// Resolve committed migration authority and causal input from an immutable view.
#pragma once

#include <gyldan/engine/migration_metadata.h>
#include <gyldan/engine/migration_read.h>
#include <gyldan/engine/unit_metadata.h>

namespace gyldan::engine::migration {
template <class Storage>
ModelView<Storage> pinned_version(const ModelView<Storage> &frontier,
                                 const core::Version &version) {
    if (!version_contains(frontier.version(), version)) {
        throw core::ValueError(core::ValueFault::migration_dependency_missing);
    }
    using Layer = typename ModelView<Storage>::Layer;
    std::vector<Layer> layers;
    const auto offset = frontier.layers().size() - version.layers().size();
    for (const auto &needed : version.layers()) {
        auto storage = frontier.layers()[offset + layers.size()].storage;
        for (;;) {
            const auto metadata = UnitMetadata<Storage>::require(storage);
            if (metadata.definition.id != needed.handle || metadata.change < needed.change) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            if (metadata.change == needed.change) {
                layers.push_back({needed.handle, needed.change, std::move(storage)});
                break;
            }
            auto previous = storage.previous();
            if (!previous) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            storage = std::move(*previous);
        }
    }
    return ModelView<Storage>(std::move(layers), frontier.database_identity());
}

template <class View> std::optional<Uuid> migration_subject(const View &view, Uuid actual) {
    if (actual == core::builtins::concept_id || actual == core::builtins::property_id ||
        is_metadata_concept(actual)) {
        return {};
    }
    std::optional<Uuid> selected;
    std::set<Uuid> seen;
    const auto visit = [&](const auto &self, Uuid current) -> void {
        if (!seen.insert(current).second) {
            return;
        }
        if (migration_head(view, current)) {
            if (selected) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            selected = current;
        }
        for (const auto parent : schema::detail::parents(view, current)) {
            self(self, parent);
        }
    };
    visit(visit, actual);
    return selected;
}

inline DetachedStep receiving_step(const StoredTransition &step, Uuid receiving) {
    const auto *binding = binding_for(step, receiving);
    if (binding && binding->role == BindingRole::cow_retained) {
        throw core::ValueError(core::ValueFault::migration_conflict);
    }
    return {step.id, binding ? binding->source : step.source,
            binding ? binding->target : step.target, step.script,
            step.input_definitions, step.output_definitions, step.validator_policy};
}

template <class Storage>
ModelView<Storage> receiving_source(const ModelView<Storage> &frontier,
                                    const MigrationSchemaSnapshot &source) {
    auto historical = pinned_version(frontier, source.anchor);
    if (historical.layers().size() == frontier.layers().size()) {
        return historical;
    }
    const auto boundary =
        frontier.layers().end() - static_cast<std::ptrdiff_t>(historical.layers().size());
    std::vector<typename ModelView<Storage>::Layer> layers(frontier.layers().begin(), boundary);
    layers.insert(layers.end(), historical.layers().begin(), historical.layers().end());
    return ModelView<Storage>(std::move(layers), frontier.database_identity(), frontier.pending());
}

template <class View>
bool affects_local_record(const View &view, Uuid actual, Uuid record,
                          const DetachedStep &step) {
    const auto has_local = [&](const MigrationSchemaSnapshot &snapshot,
                               const std::vector<Uuid> &selected) {
        const auto *definition = descriptor(snapshot.graph, actual);
        return definition && std::ranges::any_of(definition->properties, [&](const auto &p) {
            return (selected.empty() || std::ranges::binary_search(selected, p.definition)) &&
                   view.has_own_slots(record, p.name);
        });
    };
    return has_local(step.source, step.input_definitions) ||
           has_local(step.target, step.output_definitions);
}

template <class Storage>
bool has_local_source(const ModelView<Storage> &layer, Uuid actual, Uuid record,
                      const StoredTransition &transition) {
    const auto &receiver = layer.layers().front();
    const auto step = receiving_step(transition, receiver.handle);
    if (const auto *binding = binding_for(transition, receiver.handle)) {
        return affects_local_record(pinned_version(layer, binding->source_version), actual,
                                    record, step);
    }
    const auto birth = UnitMetadata<Storage>::require(receiver.storage).definition.creation_version;
    // A layer born in the target epoch cannot have an old local assignment.
    // For an older layer, current slots alone cannot prove their schema epoch.
    if (birth.empty() || !version_contains(core::Version(birth), transition.target.anchor)) {
        if (affects_local_record(layer, actual, record, step)) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
    }
    return false;
}

template <class Storage>
std::size_t applied_prefix(const ModelView<Storage> &view, Uuid actual, Uuid record,
                           Uuid owner, const std::vector<StoredTransition> &stored,
                           std::size_t limit) {
    using View = ModelView<Storage>;
    std::size_t first = 0;
    auto inheritable = limit;
    for (auto at = view.layers().begin(); at != view.layers().end(); ++at) {
        const auto layer =
            at == view.layers().begin()
                ? view
                : View(std::vector<typename View::Layer>(at, view.layers().end()),
                       view.database_identity());
        const auto frontier = layer.version();
        while (inheritable > first &&
               !version_contains(frontier, stored[inheritable - 1].target.anchor)) {
            --inheritable;
        }
        for (auto size = inheritable; size > first; --size) {
            const auto step = receiving_step(stored[size - 1], at->handle);
            if (local_receipt(layer, record, step.target.id)) {
                first = size;
                break;
            }
        }
        if (at->handle == owner || first == inheritable) {
            break;
        }
        // A receipt farther up can only prove the prefix for which each
        // intervening layer had no relevant local state at its own cutover.
        for (auto index = first; index < inheritable; ++index) {
            if (has_local_source(layer, actual, record, stored[index])) {
                inheritable = index;
                break;
            }
        }
        if (first == inheritable) {
            break;
        }
    }
    return first;
}

template <class Storage>
DetachedPath<ModelView<Storage>> resolve_stored_path(const ModelView<Storage> &view,
                                                     Uuid record,
                                                     std::optional<Uuid> ending = {}) {
    using View = ModelView<Storage>;
    const auto origin = view.instance_origin(record);
    if (!origin) {
        throw core::KeyError(core::KeyFault::unknown_instance);
    }
    const auto [actual, owner] = *origin;
    const auto subject = migration_subject(view, actual);
    if (!subject) {
        return {view, {}, {}};
    }
    const auto history = [&](const core::Version &version) { return pinned_version(view, version); };
    const auto stored = visible_path(view, *subject, history);
    const auto receiver = view.layers().front().handle;
    std::vector<DetachedStep> steps;
    std::optional<std::size_t> exact_end;
    for (const auto &step : stored) {
        steps.push_back(receiving_step(step, receiver));
        if (binding_for(step, receiver)) {
            validate_snapshot_view(steps.back().source, history(steps.back().source.anchor));
            validate_snapshot_view(steps.back().target, history(steps.back().target.anchor));
        }
        if (ending == steps.back().target.id || ending == step.target.id) {
            exact_end = steps.size();
        }
    }
    if (steps.empty()) {
        throw core::ValueError(core::ValueFault::migration_dependency_missing);
    }
    std::optional<MigrationSchemaSnapshot> requested;
    if (ending && !exact_end) {
        requested = read_schema(view, *ending);
        const auto compatible = [&](const MigrationSchemaSnapshot &candidate) {
            const auto *definition = descriptor(candidate.graph, actual);
            return definition && compatible_tail({*definition}, requested->graph);
        };
        for (std::size_t size = steps.size(); size != 0; --size) {
            const auto &target = steps[size - 1].target;
            if (version_contains(requested->anchor, target.anchor) && compatible(target)) {
                exact_end = size;
                break;
            }
        }
        if (!exact_end) {
            if (!version_contains(steps.front().source.anchor, requested->anchor) ||
                !compatible(steps.front().source)) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            return {receiving_source(view, *requested), {}, {}};
        }
    }
    std::optional<View> earlier_end;
    if (exact_end && *exact_end < steps.size()) {
        earlier_end = receiving_source(view, requested ? *requested : steps[*exact_end].source);
        steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(*exact_end), steps.end());
    }

    auto first = applied_prefix(view, actual, record, owner, stored, steps.size());
    if (first == steps.size()) {
        return {earlier_end.value_or(view), {}, {}};
    }
    auto source = receiving_source(view, steps[first].source);
    while (!source.instance_origin(record)) {
        if (++first == steps.size()) {
            return {view, {}, {}};
        }
        source = receiving_source(view, steps[first].source);
    }
    steps.erase(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(first));
    if (ending) {
        return {std::move(source), std::move(steps), std::move(requested)};
    }
    auto graph = capture_graph(view, view.visible_concepts());
    if (!compatible_tail(steps.back().target.graph, graph, actual)) {
        throw core::StateError(core::StateFault::schema_changed);
    }
    auto effective = MigrationSchemaSnapshot{steps.back().target.id, *subject, view.version(),
                                             std::move(graph), {}};
    effective.digest = encoding::digest(encoding::graph(effective.graph));
    return {std::move(source), std::move(steps), std::move(effective)};
}
} // namespace gyldan::engine::migration
