#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/engine/unit_metadata.h>

namespace {
using namespace gyldan;
using Base = generations::GenerationStore<>;
using Storage = engine::UnitStorage<Base>;
using Layout = engine::ModelLayout<Storage>;
using Metadata = engine::UnitMetadata<Storage>;
using core::Uuid;
using core::Key;
using core::ChangeNumber;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Error, class Reason, class Operation>
void refuses(Reason reason, Operation &&operation) {
    try {
        operation();
    } catch (const Error &error) {
        require(error.reason() == reason, "wrong unit metadata refusal");
        return;
    }
    throw std::runtime_error("expected unit metadata refusal");
}

Uuid id(std::uint16_t value) {
    Uuid::Bytes bytes{};
    for (std::size_t i = 0; i != bytes.size(); ++i) {
        bytes[i] = static_cast<std::uint8_t>(31 + i * 7);
    }
    bytes[14] = static_cast<std::uint8_t>(value >> 8);
    bytes[15] = static_cast<std::uint8_t>(value);
    return Uuid::from_bytes(bytes);
}

ChangeNumber number(unsigned value) {
    return core::NumericCodec::from_external<ChangeNumber>(value);
}

struct Unit {
    std::shared_ptr<Base> base = std::make_shared<Base>(generations::SegmentSize::smallest());
    Storage storage{base};
};

engine::UnitDescriptor root_descriptor() {
    return {id(1),
            {id(1),
             std::nullopt,
             core::HandleMode::overlay,
             std::string("root\0binary-label-content", 25),
             {}},
            number(0),
            {},
            false,
            engine::ChildOrdinal::first()};
}

base::Bytes subkey(std::uint64_t kind, std::uint64_t position) {
    key_encoding::KeyWriter writer;
    engine::model_detail::number(writer, 8);
    engine::model_detail::number(writer, kind);
    engine::model_detail::number(writer, position);
    return writer.take();
}

base::Bytes raw(const Storage::View &view, const base::Bytes &key) {
    const auto found = view.get(engine::model_detail::storage_bytes(key));
    require(found.has_value(), "missing fixture row");
    const auto bytes = engine::model_detail::model_bytes(*found);
    return {bytes.begin(), bytes.end()};
}

void put(Storage::Writer &writer, const base::Bytes &key, base::ByteView bytes) {
    writer.put(engine::model_detail::storage_bytes(key),
               engine::model_detail::storage_bytes(bytes));
}

bool same_history(const engine::UnitHistoryMetadata &a, const engine::UnitHistoryMetadata &b) {
    if (a.creations != b.creations || a.touched.size() != b.touched.size()) {
        return false;
    }
    for (std::size_t i = 0; i != a.touched.size(); ++i) {
        const auto &left = a.touched[i];
        const auto &right = b.touched[i];
        if (left.instance != right.instance || left.property != right.property ||
            left.key != right.key) {
            return false;
        }
    }
    return true;
}

void indexed_unit_metadata_round_trips_with_previous_roots_and_opaque_publication_links() {
    Unit unit;
    const auto initial = root_descriptor();
    auto first = unit.storage.begin();
    Metadata::write(*first, initial);
    const auto before = first->commit();
    auto changed = initial;
    changed.change = number(1);
    changed.next_child = changed.next_child.next();
    const engine::UnitChildrenMetadata children{{id(2)}};
    const engine::UnitHistoryMetadata history{
        {id(200)}, {{id(200), std::string("n\0ame", 5), Key::text(std::string("k\0ey", 4))}}};
    base::Bytes native_position(64);
    for (std::size_t i = 0; i != native_position.size(); ++i) {
        native_position[i] = static_cast<std::uint8_t>(255 - i);
    }
    auto update = unit.storage.begin();
    Metadata::write(*update, changed, history, children);
    Layout::publication(*update, id(900), native_position);
    const auto published = update->commit();
    require(Metadata::require(published) == changed &&
                same_history(Metadata::history_metadata(published), history),
            "unit descriptor/history selectors did not survive real indexed storage");
    require(Metadata::children_metadata(published).children == children.children,
            "committed child order was not persisted");
    require(Layout::publication(published)->attempt == id(900) &&
                Layout::publication(published)->prior == native_position,
            "unit metadata changed unrelated opaque publication coordinates");
    require(Metadata::require(before) == initial &&
                Metadata::history_metadata(before).creations.empty(),
            "successor modified a held metadata root");
    const auto previous = published.previous();
    require(previous && Metadata::require(*previous) == initial && !previous->previous(),
            "persisted previous-root chain lost the descriptor");
    Storage reopened(unit.base);
    require(Metadata::require(reopened.latest()) == changed,
            "descriptor reopen depended on a process cache or journal replay");
    const auto bytes = raw(published, Metadata::key());
    require(bytes.size() == 114 &&
                Metadata::format(published) == engine::UnitMetadataVersion::packed_history,
            "core descriptor lost its fixed versioned layout");
    const auto identity = initial.definition.id.bytes();
    require(std::search(bytes.begin(), bytes.end(), identity.begin(), identity.end()) ==
                bytes.end(),
            "descriptor duplicated a raw UUID instead of its pool ID");
    const auto label = base::view_of(initial.definition.label);
    require(std::search(bytes.begin(), bytes.end(), label.begin(), label.end()) == bytes.end(),
            "descriptor duplicated raw label bytes");
    const auto local = *Layout::find_uuid(published, initial.database_uuid);
    require(engine::model_detail::word(base::ByteView(bytes).subspan(2, 8)) ==
                    engine::InternIdCodec::to_external(local) &&
                engine::model_detail::word(base::ByteView(bytes).subspan(10, 8)) ==
                    engine::InternIdCodec::to_external(local),
            "equal logical/unit UUIDs did not share their canonical pool ID");

    auto last = unit.storage.begin();
    auto latest = changed;
    latest.change = number(2);
    latest.closed = true;
    Metadata::write(*last, latest, {}, children);
    const auto final = last->commit();
    require(Metadata::history_metadata(final).touched.empty() &&
                Metadata::history_metadata(final).creations.empty(),
            "stale metadata rows escaped beyond authoritative current counts");
    require(same_history(Metadata::history_metadata(*final.previous()), history),
            "previous checkpoint selectors were overwritten");
}

void child_definition_preserves_full_birth_and_current_ancestry_and_empty_text() {
    Unit unit;
    const engine::UnitDescriptor descriptor{
        id(10),
        {id(13), id(12), core::HandleMode::cow, {}, {{id(12), number(5)}, {id(11), number(1)}}},
        number(7),
        {{id(12), number(9)}, {id(11), number(3)}},
        false,
        engine::ChildOrdinal::first()};
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor);
    const auto view = writer->commit();
    require(Metadata::require(view) == descriptor,
            "child mode/empty text/birth ancestry/current base did not round-trip");
    const auto label = *Layout::find_name(view, "");
    require(Layout::name(view, label).empty(),
            "empty unit text was confused with an absent pool entry");
    auto slot_writer = unit.storage.begin();
    refuses<core::ValueError>(core::ValueFault::empty_property_name,
                              [&] { static_cast<void>(Layout::intern_name(*slot_writer, "")); });
    slot_writer->abort();
}

struct CountingRead {
    Storage::View view;
    unsigned rows = 0;

    auto get(Storage::KeyView key) {
        ++rows;
        return view.get(key);
    }

    auto find_intern(Storage::KeyView key) {
        return view.find_intern(key);
    }

    auto interned(engine::InternId identity) {
        return view.interned(identity);
    }
};

void selector_lists_are_indexed_and_loaded_only_by_explicit_history_or_children_access() {
    Unit unit;
    auto descriptor = root_descriptor();
    engine::UnitHistoryMetadata history;
    engine::UnitChildrenMetadata children;
    std::size_t equivalent_monolithic_size = 0;
    for (unsigned i = 0; i != 8; ++i) {
        history.creations.push_back(id(static_cast<std::uint16_t>(1000 + i)));
        const auto key = std::string(12288, 'k') + std::to_string(i);
        history.touched.push_back({id(200), "payload", Key::text(key)});
        children.children.push_back(id(static_cast<std::uint16_t>(3000 + i)));
        equivalent_monolithic_size += 32 + key.size();
    }
    descriptor.next_child = engine::ChildOrdinalCodec::from_external(children.children.size() + 1);
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor, history, children);
    const auto view = writer->commit();
    require(equivalent_monolithic_size >
                base::NumberAccess::raw(generations::SegmentSize::smallest().bytes()),
            "fixture does not exceed one segment as a monolithic cell");
    CountingRead core_read{view};
    require(Metadata::require(core_read) == descriptor && core_read.rows == 1,
            "ordinary metadata read scanned transaction selectors or children");
    require(same_history(Metadata::history_metadata(view), history),
            "indexed large transaction metadata was truncated");
    require(Metadata::children_metadata(view).children == children.children,
            "indexed ordered child registry was truncated");
    require(raw(view, Metadata::key()).size() == 114,
            "main descriptor contains unbounded list payloads");
}

void malformed_metadata_has_named_damage_and_lazy_rows_are_validated_when_reached() {
    Unit unit;
    const auto descriptor = root_descriptor();
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor, {{id(200)}, {{id(200), "property", Key::none()}}});
    const auto valid = writer->commit();
    const auto original = raw(valid, Metadata::key());
    const auto corrupt_main = [&](base::Bytes bytes, base::Damage reason) {
        auto corrupt = unit.storage.begin();
        put(*corrupt, Metadata::key(), bytes);
        const auto bad = corrupt->commit();
        refuses<base::Damaged>(reason, [&] { static_cast<void>(Metadata::require(bad)); });
        require(Metadata::require(valid) == descriptor,
                "damaged successor invalidated a held metadata root");
    };
    auto bytes = original;
    bytes.pop_back();
    corrupt_main(bytes, base::Damage::cut_short);
    bytes = original;
    bytes.push_back(0);
    corrupt_main(bytes, base::Damage::trailing_bytes);
    bytes = original;
    bytes[0] = 2;
    corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original;
    bytes[1] = 2;
    corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original;
    std::fill(bytes.begin() + 42, bytes.begin() + 50, 0);
    corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original;
    std::copy(bytes.begin() + 10, bytes.begin() + 18, bytes.begin() + 18);
    corrupt_main(bytes, base::Damage::inconsistent);
    bytes = original;
    std::copy(bytes.begin() + 10, bytes.begin() + 18, bytes.begin() + 26);
    corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original;
    std::fill(bytes.begin() + 10, bytes.begin() + 18, 255);
    corrupt_main(bytes, base::Damage::missing);
    bytes = original;
    bytes[89] = 1;
    corrupt_main(bytes, base::Damage::inconsistent);
    bytes = original;
    bytes[97] = 4;
    corrupt_main(bytes, base::Damage::unknown_kind);

    auto corrupt = unit.storage.begin();
    put(*corrupt, Metadata::key(), original);
    const auto touched_key = subkey(9, 0);
    auto touched = raw(valid, touched_key);
    touched[16] = 255;
    put(*corrupt, touched_key, touched);
    const auto bad_touch = corrupt->commit();
    require(Metadata::require(bad_touch) == descriptor,
            "core-only read eagerly reached unrelated history selectors");
    refuses<base::Damaged>(base::Damage::unknown_kind,
                           [&] { static_cast<void>(Metadata::history_metadata(bad_touch)); });

    const auto creation_key = subkey(8, 0);
    const auto valid_creations = raw(valid, creation_key);
    const auto valid_touches = raw(valid, touched_key);
    const auto corrupt_history = [&](base::ByteView creation_block, base::ByteView touch_block,
                                     base::Damage reason) {
        auto candidate = unit.storage.begin();
        put(*candidate, creation_key, creation_block);
        put(*candidate, touched_key, touch_block);
        const auto damaged = candidate->commit();
        require(Metadata::require(damaged) == descriptor,
                "descriptor read eagerly decoded history blocks");
        refuses<base::Damaged>(reason,
                               [&] { static_cast<void>(Metadata::history_metadata(damaged)); });
    };
    auto creations = valid_creations;
    creations.pop_back();
    corrupt_history(creations, valid_touches, base::Damage::cut_short);
    corrupt_history({}, valid_touches, base::Damage::cut_short);
    creations = valid_creations;
    creations.push_back(0);
    corrupt_history(creations, valid_touches, base::Damage::trailing_bytes);
    touched = valid_touches;
    touched.pop_back();
    corrupt_history(valid_creations, touched, base::Damage::cut_short);

    auto wrong_count = unit.storage.begin();
    put(*wrong_count, creation_key, valid_creations);
    put(*wrong_count, touched_key, valid_touches);
    bytes = original;
    bytes[81] = 2; // Two touches declared, with one selector in the only block.
    put(*wrong_count, Metadata::key(), bytes);
    const auto wrong_touch_count = wrong_count->commit();
    refuses<base::Damaged>(base::Damage::inconsistent, [&] {
        static_cast<void>(Metadata::history_metadata(wrong_touch_count));
    });

    auto missing_block = unit.storage.begin();
    bytes[113] = 2;
    put(*missing_block, Metadata::key(), bytes);
    const auto missing_touch_block = missing_block->commit();
    refuses<base::Damaged>(base::Damage::missing, [&] {
        static_cast<void>(Metadata::history_metadata(missing_touch_block));
    });

    auto registered = descriptor;
    registered.next_child = registered.next_child.next();
    auto child_writer = unit.storage.begin();
    Metadata::write(*child_writer, registered, {}, {{id(2)}});
    child_writer->erase(engine::model_detail::storage_bytes(subkey(5, 0)));
    const auto missing_child = child_writer->commit();
    require(Metadata::require(missing_child) == registered,
            "core read scanned the committed children list");
    refuses<base::Damaged>(base::Damage::missing,
                           [&] { static_cast<void>(Metadata::children_metadata(missing_child)); });
}

void structural_refusals_and_private_candidate_abort_preserve_the_published_root() {
    Unit unit;
    auto empty = unit.storage.latest();
    require(!Metadata::read(empty), "empty storage fabricated a unit descriptor");
    refuses<base::Damaged>(base::Damage::missing,
                           [&] { static_cast<void>(Metadata::require(empty)); });
    const auto original = root_descriptor();
    auto writer = unit.storage.begin();
    Metadata::write(*writer, original);
    const auto published = writer->commit();
    auto candidate = unit.storage.begin();
    auto self = original;
    self.definition.parent = self.definition.id;
    self.definition.creation_version = {{self.definition.id, number(0)}};
    self.base = self.definition.creation_version;
    refuses<base::Damaged>(base::Damage::inconsistent, [&] { Metadata::write(*candidate, self); });
    refuses<base::Damaged>(base::Damage::not_canonical, [&] {
        Metadata::write(*candidate, original, {{id(200), id(200)}, {}});
    });
    auto next = original;
    next.next_child = next.next_child.next();
    refuses<base::Damaged>(base::Damage::inconsistent, [&] { Metadata::write(*candidate, next); });
    next = original;
    next.closed = true;
    Metadata::write(*candidate, next);
    require(Metadata::require(unit.storage.latest()) == original,
            "private metadata write was visible before publication");
    candidate->abort();
    require(Metadata::require(unit.storage.latest()) == original &&
                Metadata::require(published) == original,
            "aborted metadata candidate changed a published descriptor");
    refuses<core::StateError>(core::StateFault::number_exhausted, [&] {
        static_cast<void>(
            engine::ChildOrdinalCodec::from_external(std::numeric_limits<std::uint64_t>::max())
                .next());
    });
}

void normal_publication_preserves_child_rows_without_decoding_or_rewriting_them() {
    Unit unit;
    auto descriptor = root_descriptor();
    descriptor.next_child = descriptor.next_child.next();
    auto first = unit.storage.begin();
    Metadata::write(*first, descriptor, {}, {{id(2)}});
    const auto before = first->commit();
    const auto child_key = subkey(5, 0);
    const auto prior_cell = before.get(engine::model_detail::storage_bytes(child_key));
    auto writer = unit.storage.begin();
    descriptor.change = number(1);
    Metadata::write_preserving_children(*writer, descriptor, {{id(200)}, {}});
    const auto after = writer->commit();
    const auto retained_cell = after.get(engine::model_detail::storage_bytes(child_key));
    require(prior_cell && retained_cell && prior_cell->data() == retained_cell->data() &&
                Metadata::children_metadata(after).children == std::vector{id(2)},
            "normal publication copied or replaced committed child rows");
    auto corrupt = unit.storage.begin();
    corrupt->erase(engine::model_detail::storage_bytes(child_key));
    const auto missing = corrupt->commit();
    auto preserve = unit.storage.begin();
    descriptor.change = number(2);
    Metadata::write_preserving_children(*preserve, descriptor);
    const auto published = preserve->commit();
    require(Metadata::require(published) == descriptor,
            "preservation scanned missing child entries rather than fixed count/ordinal fields");
    refuses<base::Damaged>(base::Damage::missing,
                           [&] { static_cast<void>(Metadata::children_metadata(published)); });
    require(Metadata::require(missing).change == number(1),
            "preserved metadata changed a previous root");
    Unit fresh;
    auto empty_writer = fresh.storage.begin();
    const auto initial = root_descriptor();
    Metadata::write_preserving_children(*empty_writer, initial);
    const auto initial_view = empty_writer->commit();
    require(Metadata::require(initial_view) == initial &&
                Metadata::children_metadata(initial_view).children.empty(),
            "new root could not preserve its named empty registry");
}

engine::UnitDefinition adoption_definition(const engine::UnitDescriptor &parent, Uuid child,
                                           std::uint64_t ordinal,
                                           core::HandleMode mode = core::HandleMode::overlay) {
    std::vector<core::LayerChange> birth{{parent.definition.id, parent.change}};
    birth.insert(birth.end(), parent.base.begin(), parent.base.end());
    return {child, parent.definition.id, mode,
            parent.definition.label + "." + std::to_string(ordinal), std::move(birth)};
}

base::Bytes definition_key(const Storage::View &view, Uuid child) {
    const auto pooled = Layout::find_uuid(view, child);
    require(pooled.has_value(), "missing child definition fixture pool ID");
    return subkey(6, engine::InternIdCodec::to_external(*pooled));
}

base::Bytes birth_key(const Storage::View &view, Uuid child, std::uint64_t position = 0) {
    const auto pooled = Layout::find_uuid(view, child);
    require(pooled.has_value(), "missing child birth fixture pool ID");
    key_encoding::KeyWriter writer;
    engine::model_detail::number(writer, 8);
    engine::model_detail::number(writer, 7);
    engine::model_detail::number(writer, engine::InternIdCodec::to_external(*pooled));
    engine::model_detail::number(writer, position);
    return writer.take();
}

void replace_word(base::Bytes &bytes, std::size_t offset, std::uint64_t value) {
    base::Bytes encoded;
    engine::model_detail::append_word(encoded, value);
    std::copy(encoded.begin(), encoded.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
}

void row_wise_history_survives_a_packed_successor_and_reopen() {
    Unit unit;
    auto descriptor = root_descriptor();
    descriptor.change = number(1);
    const auto first = id(200), second = id(201);
    const std::string property = "payload";
    const engine::UnitHistoryMetadata original{
        {first, second}, {{second, property, Key::none()}, {first, property, Key::flag(true)}}};
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor);
    auto header = engine::model_detail::model_bytes(
        *writer->get(engine::model_detail::storage_bytes(Metadata::key())));
    const auto versioned_header = header.first(98);
    base::Bytes row_wise_header(versioned_header.begin(), versioned_header.end());
    replace_word(row_wise_header, 66, original.creations.size());
    replace_word(row_wise_header, 74, original.touched.size());
    replace_word(row_wise_header, 90, 2);
    put(*writer, Metadata::key(), row_wise_header);
    std::uint64_t position = 0;
    for (const auto creation : original.creations) {
        base::Bytes cell;
        engine::model_detail::append_word(
            cell, engine::InternIdCodec::to_external(Layout::intern_uuid(*writer, creation)));
        put(*writer, subkey(3, position++), cell);
    }
    position = 0;
    for (const auto &slot : original.touched) {
        base::Bytes cell;
        engine::model_detail::append_word(
            cell, engine::InternIdCodec::to_external(Layout::intern_uuid(*writer, slot.instance)));
        engine::model_detail::append_word(
            cell, engine::InternIdCodec::to_external(Layout::intern_name(*writer, slot.property)));
        key_encoding::KeyWriter key;
        engine::KeyCodec<>::append(key, slot.key);
        base::append(cell, key.bytes());
        put(*writer, subkey(4, position++), cell);
    }
    const auto row_wise = writer->commit();
    require(Metadata::format(row_wise) == engine::UnitMetadataVersion::child_definitions &&
                same_history(Metadata::history_metadata(row_wise), original),
            "row-wise descriptor did not decode its own history");

    const engine::UnitHistoryMetadata successor{{id(202)}, {{first, property, Key::none()}}};
    auto packed = unit.storage.begin();
    descriptor.change = number(2);
    Metadata::write_preserving_children(*packed, descriptor, successor);
    const auto published = packed->commit();
    require(Metadata::format(published) == engine::UnitMetadataVersion::packed_history &&
                raw(published, subkey(4, 0)) == raw(row_wise, subkey(4, 0)),
            "packed publication aliased the legacy history keys");
    Storage reopened(unit.base);
    const auto latest = reopened.latest();
    const auto retained = latest.previous();
    require(same_history(Metadata::history_metadata(latest), successor) && retained &&
                Metadata::format(*retained) == engine::UnitMetadataVersion::child_definitions &&
                same_history(Metadata::history_metadata(*retained), original),
            "mixed-format history changed order or retained rows after reopen");
}

void packed_history_keeps_block_and_native_payload_boundaries() {
    Unit unit;
    const auto descriptor = root_descriptor();
    engine::UnitHistoryMetadata history;
    for (std::uint16_t i = 0; i != 513; ++i) {
        history.creations.push_back(id(static_cast<std::uint16_t>(1000 + i)));
    }
    key_encoding::KeyWriter empty_key;
    engine::KeyCodec<>::append(empty_key, Key::text(""));
    const auto framing = 16 + empty_key.bytes().size();
    const auto max_payload =
        static_cast<std::size_t>(base::NumberAccess::raw(unit.storage.payload_limit()));
    require(max_payload > 4097, "fixture needs an oversized singleton");
    for (const auto length : {std::size_t{4096}, std::size_t{4097}, max_payload}) {
        history.touched.push_back(
            {id(200), "payload", Key::text(std::string(length - framing, 'k'))});
    }
    history.touched.push_back({id(200), "payload", Key::none()});
    history.touched.push_back({id(200), "payload", Key::flag(false)});
    history.touched.push_back({id(200), "payload", Key::text(std::string("k\0ey", 4))});
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor, history);
    const auto view = writer->commit();
    require(raw(view, subkey(8, 0)).size() == 4096 && raw(view, subkey(8, 1)).size() == 8,
            "creation IDs do not pack tightly to the block boundary");
    require(raw(view, subkey(9, 0)).size() == 4096 && raw(view, subkey(9, 1)).size() == 4097 &&
                raw(view, subkey(9, 2)).size() == max_payload,
            "selector packing added framing or crossed an oversized entry");
    CountingRead reader{view};
    require(same_history(Metadata::history_metadata(reader), history) && reader.rows == 7,
            "history did not hydrate all six blocks in original order");

    auto oversized = raw(view, subkey(9, 1));
    base::append(oversized, raw(view, subkey(9, 3)));
    auto candidate = unit.storage.begin();
    put(*candidate, subkey(9, 1), oversized);
    const auto damaged = candidate->commit();
    refuses<base::Damaged>(base::Damage::trailing_bytes,
                           [&] { static_cast<void>(Metadata::history_metadata(damaged)); });
}

void a_damaged_history_count_does_not_reach_a_stale_packed_block() {
    Unit unit;
    auto descriptor = root_descriptor();
    const engine::UnitHistoryMetadata before{
        {},
        {{id(200), "payload", Key::text(std::string(4096, 'a'))},
         {id(200), "payload", Key::text(std::string(4096, 'b'))}}};
    auto initial = unit.storage.begin();
    Metadata::write(*initial, descriptor, before);
    const auto original = initial->commit();

    descriptor.change = number(1);
    const engine::UnitHistoryMetadata after{{}, {{id(200), "payload", Key::none()}}};
    auto shorter = unit.storage.begin();
    Metadata::write_preserving_children(*shorter, descriptor, after);
    const auto published = shorter->commit();
    const auto stale = subkey(9, 1);
    require(raw(published, stale) == raw(original, stale) &&
                same_history(Metadata::history_metadata(published), after),
            "fixture lost the predecessor's trailing block or exposed it in its successor");

    auto corrupt = unit.storage.begin();
    auto header = raw(published, Metadata::key());
    replace_word(header, 74, 2);
    put(*corrupt, Metadata::key(), header);
    const auto damaged = corrupt->commit();
    require(Metadata::require(damaged) == descriptor,
            "descriptor read hydrated a damaged history count");
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { static_cast<void>(Metadata::history_metadata(damaged)); });
}

void committed_child_definitions_are_lazy_transactional_and_survive_rewrites() {
    Unit unit;
    auto parent = root_descriptor();
    parent.change = number(3);
    auto initialise = unit.storage.begin();
    Metadata::write(*initialise, parent);
    const auto initial = initialise->commit();
    const auto first_definition = adoption_definition(parent, id(2), 1);
    parent.next_child = parent.next_child.next();
    auto first = unit.storage.begin();
    Metadata::write_adopting_child(*first, parent, first_definition);
    const auto first_view = first->commit();
    require(!Metadata::child_definition(initial, id(2)) &&
                Metadata::child_definition(first_view, id(2)) == first_definition,
            "child definition escaped its parent publication or did not persist");
    const auto second_definition = adoption_definition(parent, id(3), 2, core::HandleMode::cow);
    parent.next_child = parent.next_child.next();
    auto second = unit.storage.begin();
    Metadata::write_adopting_child(*second, parent, second_definition);
    const auto published = second->commit();
    CountingRead selected{published};
    require(Metadata::child_definition(selected, id(2)) == first_definition && selected.rows == 4,
            "lazy child lookup hydrated unrelated child IDs/definitions");
    CountingRead absent{published};
    require(!Metadata::child_definition(absent, id(99)) && absent.rows == 1,
            "absent child lookup scanned the registry");
    Storage reopened(unit.base);
    require(Metadata::child_definition(reopened.latest(), id(3)) == second_definition,
            "reopen needed child-file or process-cache definition state");
    const auto key = definition_key(published, id(2));
    const auto original_cell = published.get(engine::model_detail::storage_bytes(key));
    auto rewrite = unit.storage.begin();
    parent.change = number(4);
    Metadata::write_preserving_children(*rewrite, parent);
    const auto after = rewrite->commit();
    const auto retained_cell = after.get(engine::model_detail::storage_bytes(key));
    require(original_cell && retained_cell && original_cell->data() == retained_cell->data() &&
                Metadata::child_definition(after, id(2)) == first_definition,
            "ordinary metadata rewrite copied or lost a committed definition");
    auto complete = unit.storage.begin();
    Metadata::write(*complete, parent, {}, {{id(2), id(3)}});
    const auto full = complete->commit();
    require(Metadata::child_definition(full, id(2)) == first_definition &&
                Metadata::child_definition(full, id(3)) == second_definition,
            "explicit registry rewrite discarded stable child definitions");
    auto candidate = unit.storage.begin();
    auto tentative = parent;
    tentative.next_child = tentative.next_child.next();
    const auto third_definition = adoption_definition(parent, id(4), 3);
    Metadata::write_adopting_child(*candidate, tentative, third_definition);
    require(Metadata::child_definition(*candidate, id(4)) == third_definition &&
                !Metadata::child_definition(unit.storage.latest(), id(4)),
            "staged definition was not private to the parent transaction");
    candidate->abort();
    require(!Metadata::child_definition(unit.storage.latest(), id(4)) &&
                Metadata::require(unit.storage.latest()) == parent,
            "abandoning an adoption published its definition or consumed its ordinal");
    auto damaged_sibling = unit.storage.begin();
    put(*damaged_sibling, birth_key(full, id(3)), base::Bytes{1});
    const auto damaged = damaged_sibling->commit();
    require(Metadata::child_definition(damaged, id(2)) == first_definition,
            "unrelated child birth damage broke selected lazy lookup");
    refuses<base::Damaged>(base::Damage::cut_short,
                           [&] { static_cast<void>(Metadata::child_definition(damaged, id(3))); });
}

void legacy_metadata_is_readable_without_inventing_child_definition_authority() {
    Unit unit;
    auto parent = root_descriptor();
    parent.change = number(2);
    parent.next_child = parent.next_child.next();
    auto writer = unit.storage.begin();
    Metadata::write(*writer, parent, {}, {{id(2)}});
    const auto current = writer->commit();
    auto original_bytes = raw(current, Metadata::key());
    original_bytes.resize(90);
    auto legacy_writer = unit.storage.begin();
    put(*legacy_writer, Metadata::key(), original_bytes);
    const auto legacy = legacy_writer->commit();
    require(Metadata::format(legacy) == engine::UnitMetadataVersion::legacy &&
                Metadata::require(legacy) == parent &&
                Metadata::children_metadata(legacy).children == std::vector{id(2)} &&
                !Metadata::child_definition(legacy, id(2)),
            "legacy ID-only metadata became unreadable or fabricated birth authority");
    auto preserve = unit.storage.begin();
    parent.change = number(3);
    const engine::UnitHistoryMetadata history{{id(200), id(201)}, {}};
    Metadata::write_preserving_children(*preserve, parent, history);
    const auto kept = preserve->commit();
    require(Metadata::format(kept) == engine::UnitMetadataVersion::legacy &&
                raw(kept, Metadata::key()).size() == 90 &&
                !Metadata::child_definition(kept, id(2)) &&
                same_history(Metadata::history_metadata(kept), history),
            "ordinary legacy rewrite silently invented a definition format");
    const auto fresh = adoption_definition(parent, id(3), 2, core::HandleMode::cow);
    parent.next_child = parent.next_child.next();
    auto append = unit.storage.begin();
    Metadata::write_adopting_child(*append, parent, fresh);
    const auto upgraded = append->commit();
    require(Metadata::format(upgraded) == engine::UnitMetadataVersion::packed_history &&
                Metadata::children_metadata(upgraded).children == std::vector{id(2), id(3)} &&
                !Metadata::child_definition(upgraded, id(2)) &&
                Metadata::child_definition(upgraded, id(3)) == fresh,
            "v1 append fabricated an old proof or lost the new committed definition");
}

void child_definition_ordinal_owner_and_birth_damage_are_refused() {
    Unit unit;
    auto parent = root_descriptor();
    parent.change = number(3);
    auto initial = unit.storage.begin();
    Metadata::write(*initial, parent);
    initial->commit();
    const auto definition = adoption_definition(parent, id(2), 1);
    parent.next_child = parent.next_child.next();
    auto writer = unit.storage.begin();
    Metadata::write_adopting_child(*writer, parent, definition);
    const auto valid = writer->commit();
    const auto key = definition_key(valid, id(2));
    const auto original = raw(valid, key);
    const auto corrupt_header = [&](base::Bytes bytes, base::Damage damage) {
        auto candidate = unit.storage.begin();
        put(*candidate, key, bytes);
        const auto corrupt = candidate->commit();
        require(Metadata::require(corrupt) == parent,
                "descriptor read eagerly decoded child definitions");
        refuses<base::Damaged>(
            damage, [&] { static_cast<void>(Metadata::child_definition(corrupt, id(2))); });
    };
    auto bytes = original;
    bytes.pop_back();
    corrupt_header(bytes, base::Damage::cut_short);
    bytes = original;
    bytes.push_back(0);
    corrupt_header(bytes, base::Damage::trailing_bytes);
    bytes = original;
    replace_word(bytes, 0, 0);
    corrupt_header(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(bytes, 0, 2);
    corrupt_header(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(
        bytes, 8,
        engine::InternIdCodec::to_external(*Layout::find_uuid(valid, parent.definition.id)));
    corrupt_header(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(bytes, 16, engine::InternIdCodec::to_external(*Layout::find_uuid(valid, id(2))));
    corrupt_header(bytes, base::Damage::inconsistent);
    bytes = original;
    bytes[24] = 2;
    corrupt_header(bytes, base::Damage::invalid_value);
    bytes = original;
    replace_word(
        bytes, 25,
        engine::InternIdCodec::to_external(*Layout::find_name(valid, parent.definition.label)));
    corrupt_header(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(bytes, 33, 0);
    corrupt_header(bytes, base::Damage::inconsistent);
    auto birth_writer = unit.storage.begin();
    put(*birth_writer, key, original);
    auto birth = raw(valid, birth_key(valid, id(2)));
    replace_word(birth, 8, 4);
    put(*birth_writer, birth_key(valid, id(2)), birth);
    const auto future = birth_writer->commit();
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { static_cast<void>(Metadata::child_definition(future, id(2))); });
    auto candidate = unit.storage.begin();
    auto next = parent;
    next.next_child = next.next_child.next();
    auto foreign = adoption_definition(parent, id(3), 2);
    foreign.parent = id(99);
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { Metadata::write_adopting_child(*candidate, next, foreign); });
    auto wrong_label = adoption_definition(parent, id(3), 2);
    wrong_label.label = parent.definition.label + ".99";
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { Metadata::write_adopting_child(*candidate, next, wrong_label); });
    auto wrong_birth = adoption_definition(parent, id(3), 2);
    wrong_birth.creation_version.front().change = number(2);
    refuses<base::Damaged>(base::Damage::inconsistent,
                           [&] { Metadata::write_adopting_child(*candidate, next, wrong_birth); });
    candidate->abort();
}

void nested_birth_is_immutable_but_bounded_by_parent_ancestry() {
    Unit unit;
    engine::UnitDescriptor parent{
        id(1),     {id(2), id(1), core::HandleMode::overlay, "main.1", {{id(1), number(2)}}},
        number(4), {{id(1), number(5)}},
        false,     engine::ChildOrdinal::first()};
    auto initial = unit.storage.begin();
    Metadata::write(*initial, parent);
    initial->commit();
    const auto child = adoption_definition(parent, id(3), 1, core::HandleMode::cow);
    parent.next_child = parent.next_child.next();
    auto create = unit.storage.begin();
    Metadata::write_adopting_child(*create, parent, child);
    const auto born = create->commit();
    auto advance = unit.storage.begin();
    parent.change = number(5);
    parent.base.front().change = number(8);
    Metadata::write_preserving_children(*advance, parent);
    const auto latest = advance->commit();
    require(Metadata::child_definition(latest, id(3)) == child &&
                Metadata::child_definition(born, id(3)) == child,
            "later parent ancestry changed the committed nested birth view");
    const auto row = birth_key(latest, id(3), 1);
    const auto original = raw(latest, row);
    for (const auto outside : {1U, 9U}) {
        auto bytes = original;
        replace_word(bytes, 8, outside);
        auto writer = unit.storage.begin();
        put(*writer, row, bytes);
        const auto bad = writer->commit();
        refuses<base::Damaged>(base::Damage::inconsistent,
                               [&] { static_cast<void>(Metadata::child_definition(bad, id(3))); });
    }
}

void publication_row_holds_its_attempt_uuid_inline_and_names_its_damage() {
    Unit unit;
    const auto row = Layout::prefix(Layout::Index::publication);
    auto writer = unit.storage.begin();
    Metadata::write(*writer, root_descriptor());
    const auto before = Layout::intern_text(*writer, "before publication");
    Layout::publication(*writer, id(900), base::Bytes{});
    const auto after = Layout::intern_text(*writer, "after publication");
    require(engine::InternIdCodec::to_external(after) ==
                    engine::InternIdCodec::to_external(before) + 1 &&
                !Layout::find_uuid(*writer, id(900)),
            "publication interned its attempt UUID");
    const auto empty = writer->commit();
    require(Layout::publication(empty)->attempt == id(900) &&
                Layout::publication(empty)->prior.empty() && !Layout::find_uuid(empty, id(900)),
            "absent prior coordinate or pool-free attempt did not round-trip");
    require(raw(empty, row).size() == Layout::publication_prior_at,
            "absent prior coordinate is not an inline UUID and a zero length");

    const base::Bytes prior{7, 8, 9};
    auto second = unit.storage.begin();
    Layout::publication(*second, id(901), prior);
    const auto published = second->commit();
    const auto original = raw(published, row);
    base::Bytes expected;
    engine::model_detail::append_word(expected, core::NumericCodec::to_external(Layout::format_version));
    base::append(expected, id(901).bytes());
    engine::model_detail::append_word(expected, prior.size());
    base::append(expected, prior);
    require(original == expected && Layout::publication(published)->attempt == id(901) &&
                Layout::publication(published)->prior == prior,
            "publication row is missing the epoch, inline UUID or prior coordinate");

    const auto corrupt = [&](base::Bytes bytes, base::Damage reason) {
        auto candidate = unit.storage.begin();
        put(*candidate, row, bytes);
        const auto bad = candidate->commit();
        refuses<base::Damaged>(reason, [&] { static_cast<void>(Layout::publication(bad)); });
        require(Layout::publication(published)->attempt == id(901),
                "damaged successor changed a held publication");
    };
    auto bytes = original;
    bytes.resize(Layout::publication_prior_at - 1);
    corrupt(bytes, base::Damage::cut_short);
    bytes = original;
    bytes.pop_back();
    corrupt(bytes, base::Damage::inconsistent);
    bytes = original;
    bytes.push_back(0);
    corrupt(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(bytes, Layout::publication_length_at, prior.size() + 1);
    corrupt(bytes, base::Damage::inconsistent);
    bytes = original;
    replace_word(bytes, 0, 1);
    corrupt(bytes, base::Damage::invalid_value);

    // An earlier alpha's row, [pool ID][prior length][prior], is refused rather
    // than read as a UUID. Shared's prior starts with its own length word.
    base::Bytes framed;
    engine::model_detail::append_word(framed, prior.size());
    base::append(framed, prior);
    framed.push_back(0);
    base::Bytes earlier;
    engine::model_detail::append_word(earlier, 1);
    engine::model_detail::append_word(earlier, framed.size());
    base::append(earlier, framed);
    corrupt(earlier, base::Damage::cut_short);
    earlier.resize(16);
    corrupt(earlier, base::Damage::cut_short);
}
} // namespace

int main() {
    try {
        indexed_unit_metadata_round_trips_with_previous_roots_and_opaque_publication_links();
        child_definition_preserves_full_birth_and_current_ancestry_and_empty_text();
        selector_lists_are_indexed_and_loaded_only_by_explicit_history_or_children_access();
        malformed_metadata_has_named_damage_and_lazy_rows_are_validated_when_reached();
        row_wise_history_survives_a_packed_successor_and_reopen();
        packed_history_keeps_block_and_native_payload_boundaries();
        a_damaged_history_count_does_not_reach_a_stale_packed_block();
        structural_refusals_and_private_candidate_abort_preserve_the_published_root();
        normal_publication_preserves_child_rows_without_decoding_or_rewriting_them();
        committed_child_definitions_are_lazy_transactional_and_survive_rewrites();
        legacy_metadata_is_readable_without_inventing_child_definition_authority();
        child_definition_ordinal_owner_and_birth_damage_are_refused();
        nested_birth_is_immutable_but_bounded_by_parent_ancestry();
        publication_row_holds_its_attempt_uuid_inline_and_names_its_damage();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
