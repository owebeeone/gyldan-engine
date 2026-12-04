// Pure publication certificates and journal batch construction.
#pragma once

#include <gyldan/engine/migration_metadata.h>

namespace gyldan::engine::migration {

template <class View, class Effective> SchemaEffects pending_schema_effects(const View &view, Effective effective) {
    SchemaEffects effects;
    if (const auto &pending = view.pending()) {
        for (const auto &created : pending->creation_order()) {
            if (created.concept_id == core::builtins::property_id) {
                effects.definitions.insert(created.instance);
            } else if (created.concept_id == core::builtins::concept_id) {
                effects.concepts.insert(created.instance);
            }
        }
        pending->slots.for_each([&](const SlotDelta &write) {
            const auto kind = view.concept_of(write.slot.instance);
            if ((kind == core::builtins::concept_id || kind == core::builtins::property_id) && effective(write)) {
                effects.slots.emplace(
                    SlotAddress{write.slot.instance, write.slot.property, write.slot.key},
                    write.value);
            }
        });
    }
    return effects;
}

template <class View> SchemaEffects pending_schema_effects(const View &view) {
    return pending_schema_effects(view, [](const auto &){ return true; });
}

namespace publication_detail {
[[noreturn]] inline void stale() {
    throw core::StateError(core::StateFault::migration_token_stale);
}

template <class View> const PinnedView<View> &publisher_pin(const Prepared<View> &prepared) {
    const auto owner = std::ranges::find_if(
        prepared.views, [&](const auto &pin) { return pin.topology.handle == prepared.publisher; });
    if (owner == prepared.views.end() || !owner->affected || !owner->scan || !owner->source ||
        !owner->target) {
        stale();
    }
    return *owner;
}

template <class View>
const PinnedView<View> &bound_assessment(const Prepared<View> &prepared,
                                         const Assessment<View> &assessment, const View &pending) {
    const auto &owner = publisher_pin(prepared);
    if (assessment.prepared.get() != &prepared || !assessment.eligible() ||
        pending.database_identity() != prepared.database_identity ||
        pending.version() != owner.topology.version) {
        stale();
    }
    return owner;
}

template <class View> std::vector<Uuid> record_set(const View &view, Uuid subject) {
    auto records = view.instances_of(subject);
    std::ranges::sort(records);
    records.erase(std::unique(records.begin(), records.end()), records.end());
    return records;
}

template <class View>
bool shadows_publisher(const View &view, std::optional<Uuid> layer, Uuid publisher) {
    for (const auto &entry : view.layers()) {
        if (entry.handle == publisher) {
            return false;
        }
        if (entry.handle == layer) {
            return true;
        }
    }
    stale();
}

template <class View>
bool changed_observation(const View &view, const PendingDelta &pending, Uuid publisher,
                         const core::MigrationReadEvidence &read) {
    if (read.kind == "existence" || read.kind == "schema") {
        const auto before = view.instance_origin(read.record);
        const auto created =
            pending.instances.find(model_detail::pending_instance_key(read.record));
        return created &&
               !shadows_publisher(view, before ? std::optional(before->second) : std::nullopt,
                                  publisher) &&
               before != std::pair{created->concept_id, publisher};
    }
    if (read.kind == "slot") {
        const auto changed = pending.slots.find(
            model_detail::pending_slot_key({read.record, read.property, read.key}));
        if (!changed) {
            return false;
        }
        const auto before = view.resolve_slot(read.record, read.property, read.key);
        return !shadows_publisher(view, before.layer, publisher) &&
               (before.value != changed->value || before.layer != publisher);
    }
    if (read.kind == "keys" || read.kind == "ordered_keys") {
        if (read.detached_ordered_binding) {
            return false;
        }
        bool changed = false;
        const auto prefix = model_detail::pending_slot_prefix(read.record, read.property);
        pending.slots.for_prefix(prefix, [&](const SlotDelta &write) {
            if (changed || write.slot.key.is_none() ||
                std::ranges::find(read.private_ordered_keys, write.slot.key) != read.private_ordered_keys.end()) {
                return;
            }
            const auto before = view.resolve_slot(read.record, read.property, write.slot.key);
            changed = !shadows_publisher(view, before.layer, publisher) &&
                      (before.value.has_value() != write.value.has_value() ||
                       (before.value && (before.layer != publisher ||
                        (read.kind == "ordered_keys" && before.placement != write.placement))));
        });
        return changed;
    }
    stale();
}

template <class Reader>
void require_graph(const MigrationSchemaSnapshot &snapshot, const Reader &actual,
                   const std::vector<Uuid> &concepts) {
    try {
        if (encoding::digest(encoding::graph(capture_graph(actual, concepts))) == snapshot.digest) {
            return;
        }
    } catch (const core::KeyError &) {
        stale();
    } catch (const core::ValueError &) {
        stale();
    }
    stale();
}

inline core::Version publication_anchor(const core::Version &source, Uuid publisher,
                                        core::ChangeNumber change) {
    for (const auto index : capture::live_nodes(source)) {
        const auto layer = source.layer(index);
        if (layer.handle == publisher && layer.change.next() == change) {
            return capture::replace_live(source, capture::at_change(source.subview(index), change));
        }
    }
    stale();
}
} // namespace publication_detail

template <class View>
bool receiving_head_conflict(const Prepared<View> &prepared, const PinnedView<View> &pin) {
    if (!pin.affected || !pin.target) {
        return false;
    }
    const auto subject = prepared.normalized.subject_concept;
    const auto head = pin.view.resolve_slot(subject, migration_head_property, Key::none());
    if (publication_detail::shadows_publisher(pin.view, head.layer, prepared.publisher)) {
        return true;
    }
    const auto &graph = pin.target->graph;
    // The live reader requires one migration subject per actual concept.
    // The proposed head must not leave an actual concept with two paths.
    return std::ranges::any_of(graph, [&](const auto &other) {
        if (other.concept_id == subject || !migration_head(pin.view, other.concept_id)) {
            return false;
        }
        return std::ranges::any_of(graph, [&](const auto &actual) {
            return derives_from(graph, actual.concept_id, subject) &&
                   derives_from(graph, actual.concept_id, other.concept_id);
        });
    });
}

template <class View> void check_receiving_heads(Prepared<View> &prepared) {
    for (auto &pin : prepared.views) {
        if (receiving_head_conflict(prepared, pin)) {
            pin.issues.push_back(report_row(prepared, pin, MigrationOutcome::repair_required,
                                            "migration_conflict", true, {},
                                            prepared.normalized.subject_concept));
        }
    }
}

// The actor has already checked the live authorities and committed pins. Compare
// the caller's pending effects without executing the assessed script again.
template <class View>
void require_publication_source(const Prepared<View> &prepared, const Assessment<View> &assessment,
                                const View &pending) {
    using namespace publication_detail;
    const auto &owner = bound_assessment(prepared, assessment, pending);
    require_graph(*owner.source, pending, pending.visible_concepts());
    const auto subject = prepared.normalized.subject_concept;
    if (record_set(pending, subject) != record_set(owner.view, subject)) {
        stale();
    }
    for (const auto definition : prepared.effects.definitions) {
        if (pending.instance_origin(definition)) {
            stale();
        }
    }

    const auto pending_effects = pending_schema_effects(pending);
    auto prospective = pending_effects;
    prospective.definitions.insert(prepared.effects.definitions.begin(),
                                   prepared.effects.definitions.end());
    for (const auto &[address, value] : prepared.effects.slots) {
        // Not insert_or_assign: with a const optional value, Clang 18 against
        // libstdc++ 15 rejects it as a self-dependent constraint.
        prospective.slots[address] = value;
    }
    std::map<Uuid, const PinnedView<View> *> affected;
    for (const auto &pin : prepared.views) {
        if (!pin.affected) {
            continue;
        }
        if (!pin.source || !pin.target || receiving_head_conflict(prepared, pin)) {
            stale();
        }
        affected.emplace(pin.topology.handle, &pin);
        const auto concepts = pin.view.visible_concepts();
        if (pin.topology.handle != prepared.publisher) {
            require_graph(*pin.source,
                          CandidateSchema(pin.view, prepared.publisher, pending_effects), concepts);
        }
        require_graph(*pin.target, CandidateSchema(pin.view, prepared.publisher, prospective),
                      concepts);
    }
    if (!pending.pending()) {
        return;
    }
    for (const auto &read : assessment.reads) {
        const auto pin = affected.find(read.handle);
        if (pin == affected.end() || read.version != pin->second->topology.version ||
            changed_observation(pin->second->view, *pending.pending(), prepared.publisher, read)) {
            stale();
        }
    }
}

template <class View, class Next>
MetadataBatch publication_batch(const Prepared<View> &prepared, const Assessment<View> &assessment,
                                const View &pending, core::ChangeNumber next_change,
                                Next &&next_id) {
    using namespace publication_detail;
    const auto &owner = bound_assessment(prepared, assessment, pending);
    const auto &proposal = prepared.normalized;
    auto target = *owner.target;
    target.anchor = publication_anchor(target.anchor, prepared.publisher, next_change);
    StoredTransition step{prepared.migration,
                          proposal.subject_concept,
                          proposal.name,
                          *owner.source,
                          std::move(target),
                          proposal.script,
                          proposal.depends_on,
                          proposal.input_definitions,
                          proposal.output_definitions,
                          proposal.validator_policy,
                          {},
                          assessment.assessment_hash};
    for (const auto &pin : prepared.views) {
        if (!pin.scan) {
            continue;
        }
        const auto scan = std::ranges::find_if(assessment.scans, [&](const auto &entry) {
            return entry.first == pin.topology.handle;
        });
        if (scan == assessment.scans.end() || !pin.source || !pin.target) {
            stale();
        }
        auto binding_target = *pin.target;
        auto role = BindingRole::cow_retained;
        if (pin.affected) {
            role = pin.topology.handle == prepared.publisher ? BindingRole::publisher
                                                             : BindingRole::overlay;
            binding_target.anchor =
                publication_anchor(binding_target.anchor, prepared.publisher, next_change);
        }
        step.bindings.push_back({next_id(), pin.topology.handle, *pin.source,
                                 std::move(binding_target), pin.topology.version, role,
                                 pin.topology.closed, prepared.topology_hash, scan->second});
    }

    auto batch = transition_batch(pending, step);
    for (const auto definition : prepared.effects.definitions) {
        if (pending.instance_origin(definition) ||
            std::ranges::find(batch.instances, definition, &InstanceDelta::instance) !=
                batch.instances.end()) {
            stale();
        }
        batch.instances.push_back({definition, core::builtins::property_id});
    }
    for (const auto &[address, value] : prepared.effects.slots) {
        const auto &[record, property, key] = address;
        batch.slots.push_back({{record, property, key}, value});
    }
    return batch;
}

template <class View>
void require_publication_target(const Prepared<View> &prepared, const View &actual) {
    using namespace publication_detail;
    if (actual.database_identity() != prepared.database_identity ||
        actual.layers().front().handle != prepared.publisher) {
        stale();
    }
    require_graph(*publisher_pin(prepared).target, actual, actual.visible_concepts());
    const auto effects = pending_schema_effects(actual);
    for (const auto &pin : prepared.views) {
        if (pin.affected && pin.topology.handle != prepared.publisher) {
            require_graph(*pin.target, CandidateSchema(pin.view, prepared.publisher, effects),
                          pin.view.visible_concepts());
        }
    }
}

template <class View>
bool proves_compatible_additions(const View &before, const View &values, const Graph &target,
                                 const ConceptDescriptor &old) {
    const auto *next = descriptor(target, old.concept_id);
    if (!metadata_detail::compatible_descriptor(old, next)) {
        return false;
    }
    for (const auto &property : next->properties) {
        if (binding(&old, property.name)) {
            continue;
        }
        validate_definition(values, target, property);
        if (std::ranges::any_of(before.instances_of(old.concept_id), [&](Uuid record) {
                return before.concept_of(record) == old.concept_id &&
                       before.has_slots(record, property.name);
            })) {
            return false;
        }
    }
    return true;
}

template <class View> bool proves_compatible_tail(const View &before, const View &after) {
    const auto old_graph = capture_graph(before, before.visible_concepts());
    const auto new_graph = capture_graph(after, after.visible_concepts());
    return std::ranges::all_of(old_graph, [&](const auto &old) {
        return proves_compatible_additions(before, after, new_graph, old);
    });
}

inline std::string describe_fallback_binding(const PropertyDefinition &property) {
    auto result = property.definition.text();
    result += " (type=";
    result += core::type_name(property.type);
    result += ", shape=" + property.shape.value_or("unspecified");
    if (property.element_type) {
        result += ", element_type=" + *property.element_type;
    }
    if (property.value_type) {
        result += ", value_type=" + *property.value_type;
    }
    if (property.target_concept) {
        result += ", target_concept=" + property.target_concept->text();
    }
    return result + ')';
}

enum class DirectSchemaCheck { protected_tail, live_fallback };

template <class Reader>
Graph capture_fallback_bindings(const Reader &reader, const std::vector<Uuid> &concepts) {
    Graph result;
    for (const auto actual : concepts) {
        ConceptDescriptor item{actual, {}, {}, {}, {}};
        for (const auto owner : schema::detail::ancestry(reader, actual, schema::detail::Purpose::reading)) {
            auto definitions = schema::own_property_definitions(reader, owner);
            item.properties.insert(item.properties.end(), definitions.begin(), definitions.end());
        }
        result.push_back(std::move(item));
    }
    return result;
}

// A new or changed binding can introduce unsafe fallback even when a closer
// overlay already has a different binding and its own graph does not change.
template <class View>
bool require_direct_tail(Uuid publisher, const View &pending,
                         const std::vector<PinnedView<View>> &pins, const SchemaEffects &effects,
                         DirectSchemaCheck check) {
    struct Graphs {
        Graph before;
        Graph after;
        std::set<Uuid> heads;
    };

    const auto check_live_fallback = check == DirectSchemaCheck::live_fallback;
    bool invalid_candidate_schema = false;
    std::map<Uuid, Graphs> by_unit;
    for (const auto &pin : pins) {
        const auto &view = pin.view;
        const auto ids = view.visible_concepts();
        auto &graphs = by_unit[pin.topology.handle];
        graphs.before = capture_graph(view, ids);
        if (!check_live_fallback) {
            for (const auto id : ids) {
                if (migration_head(view, id)) {
                    graphs.heads.insert(id);
                }
            }
        }
        if (pin.affected) {
            auto target_ids = ids;
            target_ids.insert(target_ids.end(), effects.concepts.begin(), effects.concepts.end());
            const CandidateSchema candidate(view,publisher,effects);
            try {
                graphs.after = capture_graph(candidate, target_ids);
            } catch (const base::Damaged &error) {
                // The pinned graph above was valid. A contradictory combination
                // introduced by the proposed edit is a refused schema change.
                if (error.reason() != base::Damage::inconsistent) {
                    throw;
                }
                if (!check_live_fallback) { throw core::ValueError(core::ValueFault::migration_conflict); }
                invalid_candidate_schema = true;
                try {
                    graphs.after = capture_fallback_bindings(candidate,target_ids);
                } catch (const base::Damaged &unresolved) {
                    if (unresolved.reason() != base::Damage::inconsistent) { throw; }
                    throw core::ValueError(core::ValueFault::migration_conflict);
                }
            }
        } else {
            graphs.after = graphs.before;
        }
    }
    bool needs_authority = false;
    for (const auto &pin : pins) {
        if (!pin.affected) {
            continue;
        }
        const auto &graphs = by_unit.at(pin.topology.handle);
        std::set<Uuid> protected_tails;
        for (const auto actual : effects.concepts) {
            const auto prospective_heads =
                std::ranges::count_if(graphs.heads, [&](const auto head) {
                    return derives_from(graphs.after, actual, head);
                });
            if (prospective_heads > 1) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            needs_authority = needs_authority || prospective_heads != 0;
        }
        for (const auto &old : graphs.before) {
            bool previously_protected = false;
            std::size_t prospective_heads = 0;
            bool changed_heads = false;
            for (const auto head : graphs.heads) {
                const bool source_has_head = derives_from(graphs.before, old.concept_id, head);
                const bool target_has_head = derives_from(graphs.after, old.concept_id, head);
                previously_protected = previously_protected || source_has_head;
                prospective_heads += target_has_head;
                changed_heads = changed_heads || source_has_head != target_has_head;
            }
            if (prospective_heads > 1) {
                throw core::ValueError(core::ValueFault::migration_conflict);
            }
            if (!previously_protected && prospective_heads == 0) {
                continue;
            }
            // Ordinary inheritance cannot move old records into another
            // migration path. For an empty concept pin the views that proved
            // it empty, then allow ordinary creation under the new schema.
            if (changed_heads &&
                std::ranges::any_of(pin.view.instances_of(old.concept_id), [&](Uuid record) {
                    return pin.view.concept_of(record) == old.concept_id;
                })) {
                throw core::StateError(core::StateFault::schema_changed);
            }
            const auto &values = pin.topology.handle == publisher ? pending : pin.view;
            if (previously_protected && !changed_heads &&
                !proves_compatible_additions(pin.view, values, graphs.after, old)) {
                throw core::StateError(core::StateFault::schema_changed);
            }
            const auto *next = descriptor(graphs.after, old.concept_id);
            needs_authority = needs_authority || changed_heads ||
                              next->properties.size() != old.properties.size();
            protected_tails.insert(old.concept_id);
        }
        const auto &version = pin.topology.version;

        for (const auto index : capture::live_nodes(version)) {
            if (index == version.graph().nodes.size() - 1) {
                continue;
            }
            const auto ancestor_id = version.layer(index).handle;

            const auto &ancestor = by_unit.at(ancestor_id);
            for (const auto &next : graphs.after) {
                const auto protected_tail = protected_tails.contains(next.concept_id);
                if (!check_live_fallback && !protected_tail) {
                    continue;
                }
                const auto *old = descriptor(graphs.before, next.concept_id);
                const auto *parent_before = descriptor(ancestor.before, next.concept_id);
                const auto *parent_after = descriptor(ancestor.after, next.concept_id);
                if (!parent_before && !parent_after) {
                    continue;
                }
                for (const auto &property : next.properties) {
                    // An intermediate receiver may inherit the same conflicting pair.
                    // Attribute the disagreement to the ancestor contributing the
                    // other binding, not whichever inherited row happens to come first.
                    if (invalid_candidate_schema && parent_after && std::ranges::any_of(parent_after->properties,
                        [&](const auto &inherited){ return inherited.name == property.name &&
                                                          copy_compatible(&property,&inherited); })) {
                        continue;
                    }
                    const auto *new_parent = binding(parent_after, property.name);
                    const auto *old_parent = binding(parent_before, property.name);
                    const auto *old_local = binding(old, property.name);
                    const auto copies_parent = copy_compatible(&property, new_parent);
                    if (new_parent && !copies_parent &&
                        (!old_parent || !old_local || !copy_compatible(old_local, &property) ||
                         !copy_compatible(old_parent, new_parent))) {
                        auto path = capture::live_path(version, index);
                        const auto ancestor_view = version.subview(index);
                        for (const auto candidate : capture::live_nodes(ancestor_view)) {
                            if (ancestor_view.layer(candidate).handle == publisher) {
                                const auto tail = capture::live_path(ancestor_view, candidate);
                                path.insert(path.end(), tail.begin() + 1, tail.end());
                                break;
                            }
                        }
                        throw core::ValueError(core::ValueFault::migration_conflict,
                                               "migration_conflict: live path " +
                                                   capture::path_text(path) + " for concept " +
                                                   next.concept_id.text() + " property " +
                                                   property.name + ". Receiver definition " +
                                                   describe_fallback_binding(property) +
                                                   " differs from ancestor definition " +
                                                   describe_fallback_binding(*new_parent));
                    }
                    if (protected_tail) {
                        needs_authority =
                            needs_authority ||
                            (old_parent && (!new_parent || *old_parent != *new_parent)) ||
                            (new_parent && !old_parent);
                    }
                    // A compatible change inherited together leaves the ordinary
                    // writer independent. A changed local binding whose parent
                    // still has no binding must fence concurrent ancestor edits.
                    if (check_live_fallback && !copies_parent) {
                        needs_authority =
                            needs_authority || !copy_compatible(old_local, &property) ||
                            (old_parent != new_parent && !copy_compatible(old_parent, new_parent));
                    }
                }
            }
        }
    }
    if (invalid_candidate_schema) { throw core::ValueError(core::ValueFault::migration_conflict); }
    return needs_authority;
}
} // namespace gyldan::engine::migration
