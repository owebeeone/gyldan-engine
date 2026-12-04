// Resolve committed migration authority and causal input from an immutable view.
#pragma once

#include <gyldan/engine/migration_metadata.h>
#include <gyldan/engine/migration_read.h>
#include <gyldan/engine/unit_metadata.h>

namespace gyldan::engine::migration {
template <class Storage>
const ModelView<Storage> &migration_authority(const ModelView<Storage> &view) {
    return view.staged_schema() ? *view.staged_schema() : view;
}

template <class Storage>
ModelView<Storage> pinned_version(const ModelView<Storage> &frontier,
                                 const core::Version &version, bool detached = false) {
    if (frontier.staged_schema() && frontier.staged_schema()->version() == version) {
        return *frontier.staged_schema();
    }
    if (!detached && !version_contains(frontier.version(), version)) {
        throw core::ValueError(core::ValueFault::migration_dependency_missing);
    }
    using Layer = typename ModelView<Storage>::Layer;
    std::vector<Layer> layers;
    for (const auto index : capture::precedence(version)) {
        const auto needed = version.layer(index);
        const auto visible = std::ranges::find_if(frontier.layers(), [&](const auto &layer) {
            return layer.handle == needed.handle && layer.change >= needed.change;
        });
        if (visible == frontier.layers().end()) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
        auto storage = visible->storage;
        for (;;) {
            const auto metadata = UnitMetadata<Storage>::require(storage);
            if (metadata.definition.id != needed.handle || metadata.change < needed.change) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            if (metadata.change == needed.change) {
                layers.push_back({needed.handle,
                                  needed.change,
                                  std::move(storage),
                                  {},
                                  capture::Subview(version, index)});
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
    // A receiver without its own stored binding must have been born with
    // this exact inherited target already visible. Sibling branches need not
    // contain the target and frozen origins legitimately retain an old epoch.
    const auto &root = view.layers().front();
    if (root.handle != target.anchor.layers().front().handle) {
        const auto birth = UnitMetadata<Storage>::require(root.storage).definition.birth();
        if (!version_contains(birth, target.anchor)) {
            throw core::ValueError(core::ValueFault::migration_dependency_missing);
        }
    }
    return {step.id, source, target, step.script,
            step.input_definitions, step.output_definitions, step.validator_policy};
}

template <class Storage>
ModelView<Storage> detached_epoch(const ModelView<Storage> &frontier, const core::Version &anchor,
                                  bool target) {
    const auto version = frontier.version();
    const auto handle = anchor.layers().front().handle;
    for (const auto index : capture::live_nodes(version)) {
        if (version.layer(index).handle == handle) {
            if (!capture::at_least(version.subview(index),anchor)) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            return pinned_version(frontier,capture::replace_live(version,anchor,target));
        }
    }
    std::optional<std::size_t> occurrence;
    for (const auto index : capture::precedence(version)) {
        if (version.layer(index).handle != handle || !capture::at_least(version.subview(index),anchor)) {
            continue;
        }
        if (occurrence) { throw core::ValueError(core::ValueFault::migration_conflict); }
        occurrence = index;
    }
    if (!occurrence) { throw core::ValueError(core::ValueFault::migration_dependency_missing); }
    return pinned_version(frontier,capture::replace_occurrence(version,*occurrence,anchor,target),true);
}

template <class Storage>
ModelView<Storage> receiving_source(const ModelView<Storage> &frontier, const MigrationSchemaSnapshot &source) {
    return detached_epoch(frontier,source.anchor,false);
}

template <class Storage>
ModelView<Storage> receiving_target(const ModelView<Storage> &frontier, const MigrationSchemaSnapshot &target) {
    return detached_epoch(frontier,target.anchor,true);
}

template <class Storage>
std::optional<ModelView<Storage>>
historical_target(const ModelView<Storage> &view, const MigrationSchemaSnapshot &requested) {
    const auto head = migration_head(view, requested.subject_concept);
    if (!head) {
        throw core::ValueError(core::ValueFault::migration_dependency_missing);
    }
    const auto step = read_transition(view, *head);
    const auto receiving = receiving_step(step, view);
    if (receiving.target.id == requested.id || step.target.id == requested.id) {
        return std::nullopt;
    }
    return receiving_target(view, requested);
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
bool observes_local_source(const ModelView<Storage> &receiving,
                           const ModelView<Storage> &ancestor,
                           const AppliedReceipt &receipt,
                           const std::vector<StoredTransition> &stored) {
    using View = ModelView<Storage>;
    struct Cutover {
        View view;
        Graph local;
        Graph inherited;
    };
    std::map<Uuid, std::optional<Cutover>> cutovers;
    const auto receiver = receiving.layers().front().handle;
    for (const auto &row : receipt.read_set) {
        if (row.side != "source") {
            continue;
        }
        auto [position, new_step] = cutovers.try_emplace(row.step);
        auto &cutover = position->second;
        if (new_step) {
            const auto edge = std::ranges::find(stored, row.step, &StoredTransition::id);
            if (edge == stored.end()) {
                throw core::ValueError(core::ValueFault::migration_dependency_missing);
            }
            auto local = receiving_step(*edge, receiving);
            if (local.source.anchor.layers().front().handle == receiver) {
                auto parent = receiving_step(*edge, ancestor);
                cutover.emplace(Cutover{pinned_version(receiving, local.source.anchor),
                                         std::move(local.source.graph),
                                         std::move(parent.source.graph)});
            }
        }
        if (!cutover) {
            continue;
        }
        if (row.kind == "slot" &&
            cutover->view.resolve_slot(row.record, row.property, row.key).layer == receiver) {
            return true;
        }
        if (row.kind == "keys" && cutover->view.has_own_slots(row.record, row.property)) {
            return true;
        }
        if (row.kind == "existence" || row.kind == "schema") {
            const auto origin = cutover->view.instance_origin(row.record);
            if (origin && origin->second == receiver) {
                return true;
            }
            if (origin && row.kind == "schema") {
                const auto *local = descriptor(cutover->local, origin->first);
                const auto *parent = descriptor(cutover->inherited, origin->first);
                if (!local || !parent || encoding::graph({*local}) != encoding::graph({*parent})) {
                    return true;
                }
            }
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
    std::vector<View> intervening;
    const auto capture = view.version();
    // Receipts on a sibling branch cannot attest the origin record's representation.
    std::vector<bool> reaches_owner(capture.graph().nodes.size());
    for (std::size_t i = 0; i < reaches_owner.size(); ++i) {
        reaches_owner[i] =
            capture.layer(i).handle == owner ||
            std::ranges::any_of(capture.graph().nodes[i].links, [&](const auto &edge) {
                return reaches_owner[static_cast<std::size_t>(edge.target)];
            });
    }
    const auto ordered = capture::precedence(capture);
    for (std::size_t position = 0; position < ordered.size(); ++position) {
        const auto index = ordered[position];
        if (!reaches_owner[index]) {
            continue;
        }
        const auto layer = view.scope_view(position);
        const auto frontier = migration_authority(layer).version();
        while (inheritable > first &&
               !version_contains(frontier, stored[inheritable - 1].target.anchor)) {
            --inheritable;
        }
        for (auto size = inheritable; size > first; --size) {
            const auto step = receiving_step(stored[size - 1], layer);
            const auto receipt = local_receipt(layer, record, step.target.id);
            if (receipt && std::ranges::none_of(intervening, [&](const auto &receiver) {
                    return observes_local_source(receiver, layer, *receipt, stored);
                })) {
                first = size;
                break;
            }
        }
        if (capture.layer(index).handle == owner || first == inheritable) {
            break;
        }
        // A receipt farther up can only prove the prefix for which each
        // intervening layer had no relevant local state at its own cutover.
        for (auto step = first; step < inheritable; ++step) {
            if (has_local_source(layer, actual, record, stored[step])) {
                inheritable = step;
                break;
            }
        }
        if (first == inheritable) {
            break;
        }
        intervening.push_back(layer);
    }
    return first;
}

template <class Storage>
DetachedPath<ModelView<Storage>> resolve_stored_path(const ModelView<Storage> &view,
                                                     Uuid record,
                                                     std::optional<Uuid> ending = {}) {
    using View = ModelView<Storage>;
    const auto ending_schema = ending ? std::optional(read_schema(view, *ending)) : std::nullopt;
    auto target_capture = ending_schema ? historical_target(view, *ending_schema) : std::nullopt;
    const auto selected_view = [&]() -> const View & {
        return target_capture ? *target_capture : view;
    };
    const auto origin = selected_view().instance_origin(record);
    if (!origin) {
        if (ending) {
            return {selected_view(), {}, {}};
        }
        throw core::KeyError(core::KeyFault::unknown_instance);
    }
    const auto [actual, owner] = *origin;
    const auto &authority = migration_authority(view);
    const auto subject =
        migration_subject(authority.instance_origin(actual) ? authority : view, actual);
    if (!subject) {
        return {selected_view(), {}, {}};
    }
    const auto history = [&](const core::Version &version) { return pinned_version(view, version); };
    const auto stored = visible_path(authority, *subject, history);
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
        requested = ending_schema;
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
            return {target_capture ? *target_capture : receiving_target(view, *requested), {}, {}};
        }
    }
    if (exact_end && *exact_end < steps.size()) {
        if (!target_capture) {
            target_capture =
                receiving_target(view, requested ? *requested : steps[*exact_end - 1].target);
        }
        steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(*exact_end), steps.end());
    }

    if (!selected_view().instance_origin(record)) {
        return {selected_view(), {}, {}};
    }
    auto first = applied_prefix(selected_view(), actual, record, owner, stored, steps.size());
    std::optional<View> source;
    for (; first != steps.size(); ++first) {
        const auto &step = steps[first];
        if (std::ranges::none_of(step.target.anchor.layers(),
                                 [&](const auto &layer) { return layer.handle == owner; })) {
            const auto origin_layer = std::ranges::find(selected_view().layers(), owner, &View::Layer::handle);
            const auto authored = UnitMetadata<Storage>::require(origin_layer->storage);
            if (version_contains(authored.definition.birth(),step.target.anchor)) {
                continue;
            }
        }
        auto candidate = receiving_source(selected_view(), step.source);
        if (candidate.instance_origin(record)) {
            source = std::move(candidate);
            break;
        }
    }
    if (!source) {
        return {selected_view(), {}, {}};
    }
    steps.erase(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(first));
    std::map<Uuid, View> step_target_captures;
    for (auto step = steps.begin(); step != steps.end(); ++step) {
        if (std::next(step) != steps.end() || target_capture) {
            step_target_captures.emplace(step->target.id, receiving_target(view, step->target));
        }
    }
    if (ending) {
        return {std::move(*source), std::move(steps), std::move(requested),
                std::move(target_capture), std::move(step_target_captures)};
    }
    auto graph = capture_graph(authority, authority.visible_concepts());
    if (!compatible_tail(steps.back().target.graph, graph, actual)) {
        throw core::StateError(core::StateFault::schema_changed);
    }
    auto effective = MigrationSchemaSnapshot{steps.back().target.id, *subject, view.version(),
                                             std::move(graph), {}};
    effective.digest = encoding::digest(encoding::graph(effective.graph));
    return {std::move(*source),
            std::move(steps),
            std::move(effective),
            {},
            std::move(step_target_captures)};
}
} // namespace gyldan::engine::migration
