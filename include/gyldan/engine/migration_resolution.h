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

template <class Storage>
DetachedStep receiving_step(const StoredTransition &step, const ModelView<Storage> &view) {
    const auto *binding = binding_in_ancestry(step, view.version());
    if (binding && binding->role == BindingRole::cow_retained) {
        throw core::ValueError(core::ValueFault::migration_conflict);
    }
    const auto &source = binding ? binding->source : step.source;
    const auto &target = binding ? binding->target : step.target;
    // Every layer below a saved ancestor binding must have been born with
    // that target already visible in its ordinary parent capture.
    for (const auto &layer : view.layers()) {
        if (layer.handle == target.anchor.layers().front().handle) {
            break;
        }
        const auto birth = UnitMetadata<Storage>::require(layer.storage).definition.creation_version;
        if (birth.empty() || !version_contains(core::Version(birth), target.anchor)) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
    }
    return {step.id, source, target, step.script,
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
    const auto step = receiving_step(transition, layer);
    if (step.source.anchor.layers().front().handle != layer.layers().front().handle) {
        // receiving_step proved that this layer was born in the target epoch.
        return false;
    }
    return affects_local_record(pinned_version(layer, step.source.anchor), actual, record, step);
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
            const auto step = receiving_step(stored[size - 1], layer);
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
    std::vector<DetachedStep> steps;
    std::optional<std::size_t> exact_end;
    for (const auto &step : stored) {
        steps.push_back(receiving_step(step, view));
        const auto &selected = steps.back();
        if (selected.source.id != step.source.id || selected.target.id != step.target.id) {
            validate_snapshot_view(selected.source, history(selected.source.anchor));
            validate_snapshot_view(selected.target, history(selected.target.anchor));
        }
        if (ending == selected.target.id || ending == step.target.id) {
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
    std::optional<View> earlier_target;
    if (exact_end && *exact_end < steps.size()) {
        earlier_end = receiving_source(view, requested ? *requested : steps[*exact_end].source);
        earlier_target =
            receiving_source(view, requested ? *requested : steps[*exact_end - 1].target);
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
        return {std::move(source), std::move(steps), std::move(requested),
                std::move(earlier_target)};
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
