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
void require(bool condition, const char* message) { if (!condition) { throw std::runtime_error(message); } }
template<class Error, class Reason, class Operation>
void refuses(Reason reason, Operation&& operation) {
    try { operation(); }
    catch (const Error& error) { require(error.reason() == reason, "wrong unit metadata refusal"); return; }
    throw std::runtime_error("expected unit metadata refusal");
}
Uuid id(std::uint16_t value) {
    Uuid::Bytes bytes{};
    for (std::size_t i = 0; i != bytes.size(); ++i) { bytes[i] = static_cast<std::uint8_t>(31 + i * 7); }
    bytes[14] = static_cast<std::uint8_t>(value >> 8); bytes[15] = static_cast<std::uint8_t>(value);
    return Uuid::from_bytes(bytes);
}
ChangeNumber number(unsigned value) { return core::NumericCodec::from_external<ChangeNumber>(value); }
struct Unit {
    std::shared_ptr<Base> base = std::make_shared<Base>(generations::SegmentSize::smallest());
    Storage storage{base};
};
engine::UnitDescriptor root_descriptor() {
    return {id(1), {id(1), std::nullopt, core::HandleMode::overlay, std::string("root\0binary-label-content", 25), {}},
        number(0), {}, false, engine::ChildOrdinal::first()};
}
base::Bytes subkey(std::uint64_t kind, std::uint64_t position) {
    key_encoding::KeyWriter writer;
    engine::model_detail::number(writer, 8);
    engine::model_detail::number(writer, kind);
    engine::model_detail::number(writer, position);
    return writer.take();
}
base::Bytes raw(const Storage::View& view, const base::Bytes& key) {
    const auto found = view.get(engine::model_detail::storage_bytes(key));
    require(found.has_value(), "missing fixture row");
    const auto bytes = engine::model_detail::model_bytes(*found);
    return {bytes.begin(), bytes.end()};
}
void put(Storage::Writer& writer, const base::Bytes& key, base::ByteView bytes) {
    writer.put(engine::model_detail::storage_bytes(key), engine::model_detail::storage_bytes(bytes));
}
bool same_history(const engine::UnitHistoryMetadata& a, const engine::UnitHistoryMetadata& b) {
    if (a.creations != b.creations || a.touched.size() != b.touched.size()) { return false; }
    for (std::size_t i = 0; i != a.touched.size(); ++i) {
        const auto& left = a.touched[i]; const auto& right = b.touched[i];
        if (left.instance != right.instance || left.property != right.property || left.key != right.key) { return false; }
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
    const engine::UnitHistoryMetadata history{{id(200)}, {{id(200), std::string("n\0ame", 5), Key::text(std::string("k\0ey", 4))}}};
    base::Bytes native_position(64);
    for (std::size_t i = 0; i != native_position.size(); ++i) { native_position[i] = static_cast<std::uint8_t>(255 - i); }
    auto update = unit.storage.begin();
    Metadata::write(*update, changed, history, children);
    Layout::publication(*update, id(900), native_position);
    const auto published = update->commit();
    require(Metadata::require(published) == changed && same_history(Metadata::history_metadata(published), history),
            "unit descriptor/history selectors did not survive real indexed storage");
    require(Metadata::children_metadata(published).children == children.children, "committed child order was not persisted");
    require(Layout::publication(published)->attempt == id(900) && Layout::publication(published)->prior == native_position,
            "unit metadata changed unrelated opaque publication coordinates");
    require(Metadata::require(before) == initial && Metadata::history_metadata(before).creations.empty(), "successor modified a held metadata root");
    const auto previous = published.previous();
    require(previous && Metadata::require(*previous) == initial && !previous->previous(), "persisted previous-root chain lost the descriptor");
    Storage reopened(unit.base);
    require(Metadata::require(reopened.latest()) == changed, "descriptor reopen depended on a process cache or journal replay");
    const auto bytes = raw(published, Metadata::key());
    require(bytes.size() == 90, "core descriptor grew with history/child lists or acquired a baseline/position payload");
    const auto identity = initial.definition.id.bytes();
    require(std::search(bytes.begin(), bytes.end(), identity.begin(), identity.end()) == bytes.end(), "descriptor duplicated a raw UUID instead of its pool ID");
    const auto label = base::view_of(initial.definition.label);
    require(std::search(bytes.begin(), bytes.end(), label.begin(), label.end()) == bytes.end(), "descriptor duplicated raw label bytes");
    const auto local = *Layout::find_uuid(published, initial.database_uuid);
    require(engine::model_detail::word(base::ByteView(bytes).subspan(2, 8)) == engine::InternIdCodec::to_external(local) &&
            engine::model_detail::word(base::ByteView(bytes).subspan(10, 8)) == engine::InternIdCodec::to_external(local),
            "equal logical/unit UUIDs did not share their canonical pool ID");

    auto last = unit.storage.begin();
    auto latest = changed; latest.change = number(2); latest.closed = true;
    Metadata::write(*last, latest, {}, children);
    const auto final = last->commit();
    require(Metadata::history_metadata(final).touched.empty() && Metadata::history_metadata(final).creations.empty(),
            "stale metadata rows escaped beyond authoritative current counts");
    require(same_history(Metadata::history_metadata(*final.previous()), history), "previous checkpoint selectors were overwritten");
}

void child_definition_preserves_full_birth_and_current_ancestry_and_empty_text() {
    Unit unit;
    const engine::UnitDescriptor descriptor{id(10), {id(13), id(12), core::HandleMode::cow, {},
        {{id(12), number(5)}, {id(11), number(1)}}}, number(7), {{id(12), number(9)}, {id(11), number(3)}}, false,
        engine::ChildOrdinal::first()};
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor);
    const auto view = writer->commit();
    require(Metadata::require(view) == descriptor, "child mode/empty text/birth ancestry/current base did not round-trip");
    const auto label = *Layout::find_name(view, "");
    require(Layout::name(view, label).empty(), "empty unit text was confused with an absent pool entry");
    auto slot_writer = unit.storage.begin();
    refuses<core::ValueError>(core::ValueFault::empty_property_name, [&] { static_cast<void>(Layout::intern_name(*slot_writer, "")); });
    slot_writer->abort();
}

struct CountingRead {
    Storage::View view;
    unsigned rows = 0;
    auto get(Storage::KeyView key) { ++rows; return view.get(key); }
    auto interned(engine::InternId identity) { return view.interned(identity); }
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
    require(equivalent_monolithic_size > base::NumberAccess::raw(generations::SegmentSize::smallest().bytes()),
            "fixture does not exceed one segment as a monolithic cell");
    CountingRead core_read{view};
    require(Metadata::require(core_read) == descriptor && core_read.rows == 1, "ordinary metadata read scanned transaction selectors or children");
    require(same_history(Metadata::history_metadata(view), history), "indexed large transaction metadata was truncated");
    require(Metadata::children_metadata(view).children == children.children, "indexed ordered child registry was truncated");
    require(raw(view, Metadata::key()).size() == 90, "main descriptor contains unbounded list payloads");
}

void malformed_metadata_has_named_damage_and_lazy_rows_are_validated_when_reached() {
    Unit unit;
    const auto descriptor = root_descriptor();
    auto writer = unit.storage.begin();
    Metadata::write(*writer, descriptor, {{id(200)}, {{id(200), "property", Key::none()}}});
    const auto valid = writer->commit();
    const auto original = raw(valid, Metadata::key());
    const auto corrupt_main = [&](base::Bytes bytes, base::Damage reason) {
        auto corrupt = unit.storage.begin(); put(*corrupt, Metadata::key(), bytes); const auto bad = corrupt->commit();
        refuses<base::Damaged>(reason, [&] { static_cast<void>(Metadata::require(bad)); });
        require(Metadata::require(valid) == descriptor, "damaged successor invalidated a held metadata root");
    };
    auto bytes = original; bytes.pop_back(); corrupt_main(bytes, base::Damage::cut_short);
    bytes = original; bytes.push_back(0); corrupt_main(bytes, base::Damage::trailing_bytes);
    bytes = original; bytes[0] = 2; corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original; bytes[1] = 2; corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original; std::fill(bytes.begin() + 42, bytes.begin() + 50, 0); corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original; std::copy(bytes.begin() + 10, bytes.begin() + 18, bytes.begin() + 18); corrupt_main(bytes, base::Damage::inconsistent);
    bytes = original; std::copy(bytes.begin() + 10, bytes.begin() + 18, bytes.begin() + 26); corrupt_main(bytes, base::Damage::invalid_value);
    bytes = original; std::fill(bytes.begin() + 10, bytes.begin() + 18, 255); corrupt_main(bytes, base::Damage::missing);
    bytes = original; bytes.back() = 1; corrupt_main(bytes, base::Damage::inconsistent);

    auto corrupt = unit.storage.begin();
    put(*corrupt, Metadata::key(), original);
    const auto touched_key = subkey(4, 0);
    auto touched = raw(valid, touched_key); touched[16] = 255;
    put(*corrupt, touched_key, touched);
    const auto bad_touch = corrupt->commit();
    require(Metadata::require(bad_touch) == descriptor, "core-only read eagerly reached unrelated history selectors");
    refuses<base::Damaged>(base::Damage::unknown_kind, [&] { static_cast<void>(Metadata::history_metadata(bad_touch)); });

    auto registered = descriptor; registered.next_child = registered.next_child.next();
    auto child_writer = unit.storage.begin();
    Metadata::write(*child_writer, registered, {}, {{id(2)}});
    child_writer->erase(engine::model_detail::storage_bytes(subkey(5, 0)));
    const auto missing_child = child_writer->commit();
    require(Metadata::require(missing_child) == registered, "core read scanned the committed children list");
    refuses<base::Damaged>(base::Damage::missing, [&] { static_cast<void>(Metadata::children_metadata(missing_child)); });
}

void structural_refusals_and_private_candidate_abort_preserve_the_published_root() {
    Unit unit;
    auto empty = unit.storage.latest();
    require(!Metadata::read(empty), "empty storage fabricated a unit descriptor");
    refuses<base::Damaged>(base::Damage::missing, [&] { static_cast<void>(Metadata::require(empty)); });
    const auto original = root_descriptor();
    auto writer = unit.storage.begin(); Metadata::write(*writer, original); const auto published = writer->commit();
    auto candidate = unit.storage.begin();
    auto self = original; self.definition.parent = self.definition.id;
    self.definition.creation_version = {{self.definition.id, number(0)}}; self.base = self.definition.creation_version;
    refuses<base::Damaged>(base::Damage::inconsistent, [&] { Metadata::write(*candidate, self); });
    refuses<base::Damaged>(base::Damage::not_canonical, [&] { Metadata::write(*candidate, original, {{id(200), id(200)}, {}}); });
    auto next = original; next.next_child = next.next_child.next();
    refuses<base::Damaged>(base::Damage::inconsistent, [&] { Metadata::write(*candidate, next); });
    next = original; next.closed = true;
    Metadata::write(*candidate, next);
    require(Metadata::require(unit.storage.latest()) == original, "private metadata write was visible before publication");
    candidate->abort();
    require(Metadata::require(unit.storage.latest()) == original && Metadata::require(published) == original,
            "aborted metadata candidate changed a published descriptor");
    refuses<core::StateError>(core::StateFault::number_exhausted, [&] {
        static_cast<void>(engine::ChildOrdinalCodec::from_external(std::numeric_limits<std::uint64_t>::max()).next());
    });
}
void normal_publication_preserves_child_rows_without_decoding_or_rewriting_them() {
    Unit unit;
    auto descriptor = root_descriptor(); descriptor.next_child = descriptor.next_child.next();
    auto first = unit.storage.begin(); Metadata::write(*first, descriptor, {}, {{id(2)}}); const auto before = first->commit();
    const auto child_key = subkey(5, 0);
    const auto prior_cell = before.get(engine::model_detail::storage_bytes(child_key));
    auto writer = unit.storage.begin();
    descriptor.change = number(1);
    Metadata::write_preserving_children(*writer, descriptor, {{id(200)}, {}});
    const auto after = writer->commit();
    const auto retained_cell = after.get(engine::model_detail::storage_bytes(child_key));
    require(prior_cell && retained_cell && prior_cell->data() == retained_cell->data() &&
            Metadata::children_metadata(after).children == std::vector{id(2)}, "normal publication copied or replaced committed child rows");
    auto corrupt = unit.storage.begin(); corrupt->erase(engine::model_detail::storage_bytes(child_key)); const auto missing = corrupt->commit();
    auto preserve = unit.storage.begin(); descriptor.change = number(2);
    Metadata::write_preserving_children(*preserve, descriptor);
    const auto published = preserve->commit();
    require(Metadata::require(published) == descriptor, "preservation scanned missing child entries rather than fixed count/ordinal fields");
    refuses<base::Damaged>(base::Damage::missing, [&] { static_cast<void>(Metadata::children_metadata(published)); });
    require(Metadata::require(missing).change == number(1), "preserved metadata changed a previous root");
    Unit fresh; auto empty_writer = fresh.storage.begin(); const auto initial = root_descriptor();
    Metadata::write_preserving_children(*empty_writer, initial); const auto initial_view = empty_writer->commit();
    require(Metadata::require(initial_view) == initial && Metadata::children_metadata(initial_view).children.empty(),
            "new root could not preserve its named empty registry");
}
} // namespace

int main() {
    try {
        indexed_unit_metadata_round_trips_with_previous_roots_and_opaque_publication_links();
        child_definition_preserves_full_birth_and_current_ancestry_and_empty_text();
        selector_lists_are_indexed_and_loaded_only_by_explicit_history_or_children_access();
        malformed_metadata_has_named_damage_and_lazy_rows_are_validated_when_reached();
        structural_refusals_and_private_candidate_abort_preserve_the_published_root();
        normal_publication_preserves_child_rows_without_decoding_or_rewriting_them();
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
