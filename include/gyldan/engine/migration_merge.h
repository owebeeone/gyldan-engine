// Detached, direct-parent merge planning for migration-aware records.
#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <gyldan/engine/merge.h>
#include <gyldan/engine/migration_resolution.h>

namespace gyldan::engine::migration {
struct MigrationMergeEffects {
    MergePlan plan;
    std::vector<StoreDelta> stores;
    std::vector<std::pair<Uuid, core::MigrationRecordPatch>> receipts;
};

namespace merge_detail {
[[noreturn]] inline void missing_dependency() {
    throw core::ValueError(core::ValueFault::migration_dependency_missing);
}

[[noreturn]] inline void conflicting_path() {
    throw core::ValueError(core::ValueFault::migration_conflict);
}

template <class View> std::optional<Uuid> subject(const View &view, Uuid actual) {
    if (view.instance_origin(migration_concept) && view.instance_origin(actual)) {
        return migration_subject(view, actual);
    }
    return {};
}

template <class View>
std::vector<StoredTransition> authority(const View &view, std::optional<Uuid> concept_id) {
    if (!concept_id) {
        return {};
    }
    return visible_path(view, *concept_id,
                        [&](const auto &version) { return pinned_version(view, version); });
}

inline std::size_t common_prefix(const std::vector<StoredTransition> &from,
                                 const std::vector<StoredTransition> &to) {
    const auto mismatch =
        std::ranges::mismatch(from, to, {}, &StoredTransition::id, &StoredTransition::id);
    return static_cast<std::size_t>(mismatch.in1 - from.begin());
}

inline bool changes_value(const StoredTransition &step, const PropertyDefinition *definition) {
    return definition && step.script &&
           (step.output_definitions.empty() ||
            std::ranges::binary_search(step.output_definitions, definition->definition));
}

inline bool uses_value(const StoredTransition &step, const PropertyDefinition *definition) {
    return definition && step.script &&
           std::ranges::binary_search(step.input_definitions, definition->definition);
}

inline void append_writes(std::vector<MergeWrite> &writes,
                          const std::vector<core::MigrationSlotPatch> &converted) {
    for (const auto &effect : converted) {
        const auto found = std::ranges::find_if(writes, [&](const auto &already) {
            return merge::detail::same_slot(already.slot, effect.slot);
        });
        if (found != writes.end()) {
            if (found->value != effect.value) {
                conflicting_path();
            }
            if (effect.placement) {
                found->intent = effect.placement;
                found->transfer.reset();
            }
        } else {
            writes.push_back({effect.slot, effect.value, {}, {}, effect.placement});
        }
    }
}

template <class View>
View project_patch(const View &view, const core::MigrationRecordPatch &patch) {
    std::vector<SlotDelta> slots;
    slots.reserve(patch.slots.size());
    for (const auto &effect : patch.slots) {
        slots.push_back({effect.slot, effect.value});
    }
    return view.project_slots(slots);
}

inline void prune_unselected_creations(MergePlan &plan, std::vector<AppliedReceipt> &receipts,
                                       std::span<const core::PropertyRef> selection) {
    std::set<Uuid> created;
    std::map<Uuid, std::vector<Uuid>> dependencies;
    for (const auto &creation : plan.creates) {
        created.insert(creation.instance);
        dependencies[creation.instance].push_back(creation.concept_id);
    }
    std::set<Uuid> written;
    for (const auto &write : plan.writes) {
        written.insert(write.slot.instance);
        if (write.value && write.value->is_reference() && !write.value->is_null_reference()) {
            dependencies[write.slot.instance].push_back(*write.value->as_reference());
        }
    }
    std::vector<Uuid> pending;
    for (const auto &slot : selection) {
        if (written.contains(slot.instance)) {
            pending.push_back(slot.instance);
        }
    }
    std::set<Uuid> reached;
    for (std::size_t index = 0; index < pending.size(); ++index) {
        const auto instance = pending[index];
        if (reached.insert(instance).second) {
            for (const auto dependency : dependencies[instance]) {
                if (created.contains(dependency)) {
                    pending.push_back(dependency);
                }
            }
        }
    }
    const auto unused = [&](Uuid instance) {
        return created.contains(instance) && !reached.contains(instance);
    };
    std::erase_if(plan.creates, [&](const auto &creation) { return unused(creation.instance); });
    std::erase_if(plan.writes, [&](const auto &write) { return unused(write.slot.instance); });
    std::erase_if(receipts, [&](const auto &receipt) { return unused(receipt.record); });
}

template <class View>
std::vector<core::MigrationSlotPatch>
map_selection(const View &input, const View &receiving, Uuid record, Uuid actual,
              const ConceptDescriptor &input_definition, const Graph &target_graph,
              std::span<const StoredTransition> suffix,
              const std::vector<const MergeWrite *> &selected, Uuid database,
              std::string_view label, const std::shared_ptr<core::MigrationRunner> &runner,
              const View &physical, const StepSlots *projected_slots) {
    if (suffix.empty()) {
        missing_dependency();
    }
    std::vector<DetachedStep> steps;
    for (const auto &edge : suffix) {
        steps.push_back(receiving_step(edge, receiving));
        validate_snapshot_view(steps.back().source,
                               pinned_version(receiving, steps.back().source.anchor));
        validate_snapshot_view(steps.back().target,
                               pinned_version(receiving, steps.back().target.anchor));
    }
    const auto &old = steps.front().source;
    const auto *exact_input = descriptor(old.graph, actual);
    if (!exact_input) {
        missing_dependency();
    }
    if (!compatible_tail({input_definition}, old.graph, actual) &&
        !compatible_tail({*exact_input}, {input_definition}, actual)) {
        conflicting_path();
    }
    const auto exposes_unbound = [&](const ConceptDescriptor &schema,
                                     const ConceptDescriptor &other) {
        return std::ranges::any_of(schema.properties, [&](const auto &property) {
            return !binding(&other, property.name) && (input.try_get(record, property.name) ||
                                                       !input.keys(record, property.name).empty());
        });
    };
    if (exposes_unbound(*exact_input, input_definition) ||
        exposes_unbound(input_definition, *exact_input)) {
        conflicting_path();
    }

    std::set<Uuid> authorized;
    for (const auto &definition : input_definition.properties) {
        std::set<Key> keys;
        for (const auto *intent : selected) {
            if (intent->slot.property == definition.name &&
                permits_key(definition, intent->slot.key)) {
                keys.insert(intent->slot.key);
            }
        }
        if (keys.empty()) {
            continue;
        }
        const auto input_keys = input.keys(record, definition.name);
        if (input_keys.empty() && !keys.contains(Key::none()) &&
            std::ranges::none_of(keys, [&](const auto &key) {
                return input.resolve_slot(record, definition.name, key).layer.has_value();
            })) {
            // A selected stored tombstone can specify an empty collection.
            // A key with no source slot supplies no input.
            continue;
        }
        if (permits_key(definition, Key::none()) &&
            (definition.shape || input_keys.empty() || definition.default_value ||
             definition.required == core::Required::required ||
             input.resolve_slot(record, definition.name, Key::none()).layer) &&
            !keys.contains(Key::none())) {
            continue;
        }
        if (std::ranges::all_of(input_keys, [&](const auto &key) { return keys.contains(key); })) {
            authorized.insert(definition.definition);
        }
    }
    for (const auto &step : steps) {
        if (step.script && (step.input_definitions.empty() || step.output_definitions.empty())) {
            missing_dependency();
        }
        if (!std::ranges::all_of(step.input_definitions,
                                 [&](const auto id) { return authorized.contains(id); })) {
            missing_dependency();
        }
        const auto *before = descriptor(step.source.graph, actual);
        const auto *after = descriptor(step.target.graph, actual);
        if (!before || !after) {
            missing_dependency();
        }
        // Selection follows the binding. A later attachment of a retired ID
        // needs a declared output to become authorized again.
        std::erase_if(authorized, [&](const auto id) {
            const auto old_field =
                std::ranges::find(before->properties, id, &PropertyDefinition::definition);
            const auto new_field =
                std::ranges::find(after->properties, id, &PropertyDefinition::definition);
            return old_field == before->properties.end() || new_field == after->properties.end() ||
                   !copy_compatible(&*old_field, &*new_field);
        });
        if (step.script) {
            for (const auto id : step.output_definitions) {
                if (std::ranges::any_of(after->properties, [&](const auto &field) {
                        return field.definition == id;
                    })) {
                    authorized.insert(id);
                }
            }
        }
    }
    for (const auto *intent : selected) {
        const auto *definition = binding(&input_definition, intent->slot.property);
        const auto *target = binding(descriptor(target_graph, actual), intent->slot.property);
        if (!copy_compatible(definition, target) &&
            (!definition || !permits_key(*definition, intent->slot.key) ||
             !std::ranges::any_of(steps, [&](const auto &step) {
                 return std::ranges::binary_search(step.input_definitions, definition->definition);
             }))) {
            missing_dependency();
        }
    }

    const auto &target = steps.back().target;
    auto projected = MigrationSchemaSnapshot{
        target.id, target.subject_concept, input.version(), target_graph, {}};
    projected.digest = encoding::digest(encoding::graph(projected.graph));
    ConversionCapture<View> converter(
        physical, database, std::string(label), runner, core::MigrationMode::historical, {},
        [&](Uuid selected_record, std::optional<Uuid> epoch) -> DetachedPath<View> {
            if (selected_record != record || epoch) {
                missing_dependency();
            }
            return {physical, steps, projected, {}, {}, projected_slots ? *projected_slots : StepSlots{}};
        }, {}, "import");
    const auto &converted = converter.evaluate(record);
    if (!converted.patch) {
        missing_dependency();
    }
    return converted.patch->slots;
}
} // namespace merge_detail

template <class Storage, class Next>
MigrationMergeEffects
prepare_migration_merge(const ModelView<Storage> &source, const ModelView<Storage> &destination,
                        MergePlan raw, bool all, Uuid database, std::string_view source_label,
                        std::string_view destination_label,
                        const std::shared_ptr<core::MigrationRunner> &source_runner,
                        const std::shared_ptr<core::MigrationRunner> &destination_runner,
                        Next &&next_id, std::span<const core::PropertyRef> selection = {}) {
    using View = ModelView<Storage>;
    using namespace merge_detail;
    MigrationMergeEffects result;
    auto &plan = result.plan;
    auto receiving = destination;
    std::vector<SlotDelta> definitions;
    std::map<Uuid, std::vector<const MergeWrite *>> records;

    for (const auto &creation : raw.creates) {
        if (!is_vocabulary_record(creation.instance) && !is_metadata_concept(creation.concept_id)) {
            plan.creates.push_back(creation);
            receiving = receiving.project_instance({creation.instance, creation.concept_id});
            if (creation.concept_id != core::builtins::concept_id &&
                creation.concept_id != core::builtins::property_id) {
                records.try_emplace(creation.instance);
            }
        }
    }
    for (const auto &intent : raw.writes) {
        const auto &slot = intent.slot;
        const auto actual = source.concept_of(slot.instance);
        if (is_vocabulary_record(slot.instance) || is_metadata_concept(actual) ||
            (slot.instance == core::builtins::concept_id && slot.property == "properties" &&
             slot.key == Key::text(std::string(migration_head_property)))) {
            if (!all && std::ranges::any_of(selection, [&](const auto &selected) {
                    return merge::detail::same_slot(slot, selected);
                })) {
                throw core::StateError(core::StateFault::immutable_migration_metadata);
            }
            continue;
        }
        if (actual == core::builtins::concept_id || actual == core::builtins::property_id) {
            if (slot.property == migration_head_property && actual == core::builtins::concept_id) {
                if (intent.value !=
                    destination.resolve_slot(slot.instance, slot.property, slot.key).value) {
                    conflicting_path();
                }
                continue;
            }
            const auto prior = destination.resolve_slot(slot.instance, slot.property, slot.key);
            const auto previous = prior.value && intent.transfer
                ? std::optional(destination.map_placement(slot)) : std::nullopt;
            if (intent.value != prior.value || (intent.transfer && intent.transfer != previous)) {
                definitions.push_back({slot, intent.value});
                plan.writes.push_back(intent);
            }
        } else {
            records[slot.instance].push_back(&intent);
        }
    }
    receiving = receiving.project_slots(definitions);

    const auto original_graph = capture_graph(destination, destination.visible_concepts());
    const auto target_graph = capture_graph(receiving, receiving.visible_concepts());
    const auto child_graph = capture_graph(source, source.visible_concepts());
    if (!definitions.empty()) {
        for (const auto &item : target_graph) {
            const auto *before = descriptor(original_graph, item.concept_id);
            if (before && !metadata_detail::compatible_descriptor(*before, &item) &&
                (subject(receiving, item.concept_id) || subject(source, item.concept_id))) {
                conflicting_path();
            }
        }
    }

    ConversionCapture<View> child_conversion(
        source, database, std::string(source_label), source_runner, core::MigrationMode::historical,
        {},
        [&](Uuid id, std::optional<Uuid> epoch) { return resolve_stored_path(source, id, epoch); },
        {}, "import");
    ConversionCapture<View> parent_conversion(
        destination, database, std::string(destination_label), destination_runner,
        core::MigrationMode::historical, {}, [&](Uuid id, std::optional<Uuid> epoch) {
            return resolve_stored_path(destination, id, epoch);
        });

    const auto owner = destination.layers().front().handle;
    std::vector<AppliedReceipt> receipts;
    std::map<Uuid, core::MigrationRecordPatch> receipt_patches;
    std::vector<MergeWrite> selected_absences;
    selected_absences.reserve(selection.size());
    for (auto &[record, intents] : records) {
        const auto actual = source.concept_of(record);
        const auto from = authority(source, subject(source, actual));
        // The same merge can introduce the concept that determines the
        // receiving subject. Its approved path still comes from the parent.
        const auto to = authority(destination, subject(receiving, actual));
        const bool creating = !destination.instance_origin(record);
        if (from.empty() && to.empty()) {
            for (const auto *intent : intents) {
                const auto prior = destination.resolve_slot(record, intent->slot.property,
                                                            intent->slot.key);
                const auto binding = destination.collection_definition(record, intent->slot.property);
                if (intent->value != prior.value ||
                    (intent->transfer && binding && binding->shape == "map" &&
                     intent->transfer != destination.map_placement(intent->slot))) {
                    plan.writes.push_back(*intent);
                }
            }
            continue;
        }

        const bool explicitly_selected =
            !all && std::ranges::any_of(selection,
                                        [&](const auto &slot) { return slot.instance == record; });
        if (explicitly_selected) {
            std::erase_if(intents, [&](const auto *intent) {
                return std::ranges::none_of(selection, [&](const auto &slot) {
                    return merge::detail::same_slot(slot, intent->slot);
                });
            });
            for (const auto &slot : selection) {
                if (slot.instance == record &&
                    std::ranges::none_of(intents, [&](const auto *intent) {
                        return merge::detail::same_slot(slot, intent->slot);
                    })) {
                    // The ordinary collector elides absence on a newly copied
                    // owner. It can still be an explicit migration input.
                    selected_absences.push_back({slot, std::nullopt});
                    intents.push_back(&selected_absences.back());
                }
            }
        }
        const auto prefix = common_prefix(from, to);
        const auto source_tail = std::span(from).subspan(prefix);
        const auto target_tail = std::span(to).subspan(prefix);
        const auto *old = descriptor(child_graph, actual);
        const auto *target = descriptor(target_graph, actual);
        if (!old || !target) {
            missing_dependency();
        }

        const auto *mapping_definition = old;
        auto mapping_path = target_tail;
        std::optional<DetachedPath<View>> legacy;
        bool pending_source_conversion = false;
        if (all && !from.empty()) {
            auto pending = resolve_stored_path(source, record);
            pending_source_conversion = !pending.steps.empty();
            if (!pending.steps.empty()) {
                const auto *initial = descriptor(pending.steps.front().source.graph, actual);
                const bool selects_legacy_input =
                    std::ranges::any_of(intents, [&](const auto *write) {
                        const auto &slot = write->slot;
                        const auto *definition = binding(initial, slot.property);
                        const auto input =
                            pending.source.resolve_slot(record, slot.property, slot.key);
                        return definition && permits_key(*definition, slot.key) &&
                               input.layer == source.layers().front().handle &&
                               input.value == write->value &&
                               std::ranges::any_of(pending.steps, [&](const auto &step) {
                                   return std::ranges::binary_search(step.input_definitions,
                                                                     definition->definition);
                               });
                    });
                if (selects_legacy_input) {
                    const auto first = std::ranges::find(to, pending.steps.front().migration,
                                                         &StoredTransition::id);
                    if (!source_tail.empty() && !target_tail.empty()) {
                        conflicting_path();
                    }
                    if (!source_tail.empty() || first == to.end()) {
                        missing_dependency();
                    }
                    // An owned legacy input still belongs to this selection.
                    // Map it from the child's pinned source under receiving authority.
                    mapping_path =
                        std::span(to).subspan(static_cast<std::size_t>(first - to.begin()));
                    legacy = std::move(pending);
                    mapping_definition = descriptor(legacy->steps.front().source.graph, actual);
                }
            }
        }

        bool map = false;
        std::vector<const MergeWrite *> direct, mapping_intents;
        for (const auto *intent : intents) {
            const auto &slot = intent->slot;
            const auto *input_binding = binding(mapping_definition, slot.property);
            const bool maps_from_legacy = legacy && input_binding;
            const auto *old_binding =
                maps_from_legacy ? input_binding : binding(old, slot.property);
            const auto path = maps_from_legacy ? mapping_path : target_tail;
            const auto *target_binding = binding(target, slot.property);
            if (!old_binding) {
                if (target_binding || (!all && intent->value)) {
                    missing_dependency();
                }
                if (all &&
                    std::ranges::any_of(from,
                                        [&](const auto &edge) {
                                            const auto *previous =
                                                binding(descriptor(edge.source.graph, actual),
                                                        slot.property);
                                            return uses_value(edge, previous);
                                        }) &&
                    pending_source_conversion) {
                    // A retired slot that never obtained an approved
                    // interpretation cannot be dropped as a no-op.
                    missing_dependency();
                }
                continue; // An obsolete, unbound storage slot has no selected interpretation.
            }
            const auto changed_in = [&](const auto &path, const auto *definition) {
                return std::ranges::any_of(
                    path, [&](const auto &edge) { return changes_value(edge, definition); });
            };
            const bool forward_input =
                source_tail.empty() && std::ranges::any_of(path, [&](const auto &edge) {
                    return uses_value(edge, old_binding);
                });
            const bool compatible = copy_compatible(old_binding, target_binding) &&
                                    !changed_in(source_tail, old_binding) &&
                                    !changed_in(path, target_binding);
            if (!legacy || maps_from_legacy) {
                mapping_intents.push_back(intent);
            }
            if (compatible) {
                direct.push_back(intent);
            }
            if (!compatible || forward_input) {
                if (!source_tail.empty() && !path.empty()) {
                    conflicting_path();
                }
                if (!source_tail.empty() || path.empty() || (legacy && !maps_from_legacy)) {
                    missing_dependency();
                }
                map = true;
            }
        }
        auto child = source;
        const core::MigrationRecordPatch *child_patch = nullptr;
        if (!legacy && !from.empty() &&
            (map || std::ranges::any_of(direct, [&](const auto *intent) {
                 return std::ranges::any_of(from, [&](const auto &edge) {
                     return changes_value(edge, binding(old, intent->slot.property));
                 });
             }))) {
            const auto &conversion = child_conversion.evaluate(record);
            if (conversion.patch) {
                child_patch = &*conversion.patch;
                child = project_patch(source, *conversion.patch);
            }
        }

        std::vector<MergeWrite> selected;
        for (const auto *intent : direct) {
            const auto &slot = intent->slot;
            const auto &input =
                legacy && binding(mapping_definition, slot.property) ? legacy->source : child;
            auto value = input.try_get(record, slot.property, slot.key);
            std::optional<core::MigrationSlotPatch::PlacementIntent> placement;
            if (child_patch && &input == &child) {
                const auto effect = std::ranges::find_if(child_patch->slots, [&](const auto &item) {
                    return merge::detail::same_slot(item.slot, slot);
                });
                if (effect != child_patch->slots.end()) {
                    placement = effect->placement;
                }
            }
            selected.push_back({slot, value, value && !placement ? intent->transfer : std::nullopt,
                                {}, placement});
        }
        if (map) {
            const auto &input = legacy ? legacy->source : child;
            const auto *projection = !legacy && child_patch
                ? child_conversion.projected(record).projected.slots : nullptr;
            append_writes(selected,
                          map_selection(input, destination, record, actual, *mapping_definition,
                                        target_graph, mapping_path, mapping_intents, database,
                                        destination_label, destination_runner,
                                        legacy ? input : source, projection));
        }

        const DetachedConversion *local = nullptr;
        auto baseline = destination;
        if (!creating && !to.empty() && !selected.empty()) {
            const auto &converted = parent_conversion.evaluate(record);
            if (converted.patch) {
                local = &converted;
                baseline = project_patch(destination, *converted.patch);
            }
        }
        using Sequence = std::vector<MergeWrite *>;
        std::map<std::string, Sequence> placement_sequences;
        for (auto &intent : selected) {
            if (intent.intent && intent.value) {
                placement_sequences[intent.slot.property].push_back(&intent);
            }
        }
        const auto projected_intent = [&](const core::PropertyRef &slot) -> const core::MigrationSlotPatch::PlacementIntent * {
            if (local) {
                const auto found = std::ranges::find_if(local->patch->slots, [&](const auto &item) {
                    return merge::detail::same_slot(slot, item.slot);
                });
                if (found != local->patch->slots.end() && found->value && found->placement) {
                    return &*found->placement;
                }
            }
            return nullptr;
        };
        const auto durable_placement = [&](const core::PropertyRef &slot) -> std::optional<core::MapPlacement> {
            const auto raw = baseline.resolve_slot(slot.instance, slot.property, slot.key);
            const auto original = destination.resolve_slot(slot.instance, slot.property, slot.key);
            const auto binding = destination.collection_definition(slot.instance, slot.property);
            if (raw.value && original.value && binding && binding->shape == "map") {
                return destination.map_placement(slot);
            }
            return std::nullopt;
        };
        for (auto &[_, sequence] : placement_sequences) {
            std::ranges::sort(sequence, {}, [](const auto *item) { return item->intent->sequence; });
            std::optional<core::PlacementToken> last_durable;
            std::uint64_t last_provisional = 0;
            bool effective = false;
            for (const auto *intent : sequence) {
                if (const auto *projected = projected_intent(intent->slot)) {
                    effective |= projected->recipe != intent->intent->recipe || projected->sequence <= last_provisional;
                    last_provisional = projected->sequence;
                } else if (const auto durable = durable_placement(intent->slot)) {
                    effective |= last_provisional != 0 || durable->recipe != intent->intent->recipe ||
                                 (last_durable && *last_durable >= durable->token);
                    last_durable = durable->token;
                } else {
                    effective = true;
                }
            }
            if (!effective) {
                for (auto *item : sequence) {
                    item->intent.reset();
                }
            }
        }
        std::erase_if(selected, [&](const auto &intent) {
            const auto raw = baseline.resolve_slot(record, intent.slot.property, intent.slot.key);
            return intent.value == raw.value && !intent.intent &&
                   (!intent.transfer || (!projected_intent(intent.slot) && intent.transfer == durable_placement(intent.slot)));
        });
        if (!creating && selected.empty()) {
            continue;
        }

        if (local) {
            if (parent_conversion.batch(record).size() != 1) {
                missing_dependency();
            }
            auto patch = *local->patch;
            std::uint64_t imported_after = 0;
            for (const auto &effect : patch.slots) {
                if (effect.placement) {
                    imported_after = std::max(imported_after, effect.placement->sequence);
                }
            }
            for (auto &intent : selected) {
                if (intent.intent) {
                    intent.intent->sequence += imported_after;
                }
            }
            for (auto &effect : patch.slots) {
                const auto replacement = std::ranges::find_if(selected, [&](const auto &intent) {
                    return merge::detail::same_slot(effect.slot, intent.slot);
                });
                if (replacement != selected.end()) {
                    effect.value = replacement->value;
                    if (!replacement->value || replacement->intent || replacement->transfer) {
                        effect.placement = replacement->intent;
                    }
                }
            }
            append_writes(selected, patch.slots);
            receipts.push_back({{},
                                owner,
                                record,
                                actual,
                                ReceiptKind::converted,
                                patch.target_schema,
                                local->source_schema,
                                local->path,
                                local->source_version,
                                local->runtime_digest,
                                patch.reads,
                                patch.retained,
                                patch_digest(record, patch.slots)});
            receipt_patches.emplace(record, std::move(patch));
        } else if (creating && !to.empty()) {
            const auto target_epoch = receiving_step(to.back(), destination).target.id;
            receipts.push_back({{},
                                owner,
                                record,
                                actual,
                                ReceiptKind::created,
                                target_epoch,
                                {},
                                {},
                                {},
                                {},
                                {},
                                {},
                                patch_digest(record, {})});
        }
        for (auto &write : selected) {
            plan.writes.push_back(std::move(write));
        }
    }

    if (!all && !selection.empty()) {
        prune_unselected_creations(plan, receipts, selection);
    }
    auto selected_view = destination;
    for (const auto &creation : plan.creates) {
        selected_view = selected_view.project_instance({creation.instance, creation.concept_id});
    }
    std::vector<SlotDelta> values;
    for (const auto &write : plan.writes) {
        values.push_back({write.slot, write.value});
    }
    const auto prospective = selected_view.project_slots(values);
    for (const auto &write : plan.writes) {
        const auto &slot = write.slot;
        const auto actual = prospective.concept_of(slot.instance);
        if (subject(prospective, actual) || subject(source, actual)) {
            if (const auto *definition = binding(descriptor(target_graph, actual), slot.property)) {
                if (!permits_key(*definition, slot.key)) {
                    throw core::ValueError(core::ValueFault::wrong_key_kind);
                }
                if (write.value) {
                    validate_value(prospective, target_graph, *definition, slot.key, *write.value);
                } else if (slot.key.is_none() && definition->required == core::Required::required &&
                           !definition->default_value) {
                    throw core::ValueError(core::ValueFault::invalid_migration_result);
                }
            }
        }
    }
    for (auto &receipt : receipts) {
        if (receipt.kind == ReceiptKind::created) {
            for (const auto &definition :
                 descriptor(target_graph, receipt.concept_id)->properties) {
                if (permits_key(definition, Key::none()) &&
                    definition.required == core::Required::required && !definition.default_value &&
                    !prospective.try_get(receipt.record, definition.name)) {
                    throw core::ValueError(core::ValueFault::invalid_migration_result);
                }
            }
        }
        receipt.id = next_id();
        const auto patch = receipt_patches.find(receipt.record);
        result.receipts.emplace_back(receipt.id,
            patch != receipt_patches.end() ? std::move(patch->second) : core::MigrationRecordPatch{
                receipt.record, receipt.concept_id, receipt.target_schema, {}, {}, {}});
        auto metadata = receipt_batch(prospective, receipt);
        for (const auto &creation : metadata.instances) {
            plan.creates.push_back({creation.instance, creation.concept_id});
        }
        for (auto &slot : metadata.slots) {
            plan.writes.push_back({std::move(slot.slot), std::move(slot.value)});
        }
        for (auto &store : metadata.stores) {
            result.stores.push_back(std::move(store));
        }
    }
    std::ranges::sort(plan.writes, [](const auto &left, const auto &right) {
        return merge::detail::slot_less(left.slot, right.slot);
    });
    return result;
}
} // namespace gyldan::engine::migration
