// Engine-owned unit identity/checkpoint metadata in the ordinary ModelRoot.
// Every UUID/name field uses the unit's intern indexes. History uses indexed
// blocks, so one transaction's metadata can span multiple allocations.
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/identities.h>
#include <gyldan/engine/model_layout.h>
#include <gyldan/engine/capture/graph.h>

namespace gyldan::engine {
class ChildOrdinal : public base::TypedNumber<ChildOrdinal, std::uint64_t> {
    friend struct base::NumberAccess;

    explicit constexpr ChildOrdinal(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr ChildOrdinal from_representation(std::uint64_t value) {
        if (value == 0) {
            throw base::Damaged(base::Damage::invalid_value, "zero child ordinal");
        }
        return ChildOrdinal(value);
    }

  public:
    static constexpr ChildOrdinal first() noexcept {
        return ChildOrdinal(1);
    }

    constexpr ChildOrdinal next() const {
        if (base::NumberAccess::raw(*this) == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        return ChildOrdinal(base::NumberAccess::raw(*this) + 1);
    }
};

struct ChildOrdinalCodec {
    static constexpr ChildOrdinal from_external(std::uint64_t value) {
        return base::NumberAccess::make<ChildOrdinal>(value);
    }

    static constexpr std::uint64_t to_external(ChildOrdinal value) noexcept {
        return base::NumberAccess::raw(value);
    }
};

struct UnitDefinition {
    core::Uuid id;
    std::vector<core::ParentLink> links;
    std::string label;

    std::optional<core::Uuid> owner() const {
        return links.empty() ? std::nullopt : std::optional(links.front().parent);
    }

    core::Version birth() const {
        std::vector<std::pair<core::HandleMode, core::Version>> parents;
        for (const auto &link : links) {
            if (link.capture.layers().front().handle != link.parent ||
                std::ranges::any_of(link.capture.layers(),
                                    [&](const auto &layer) { return layer.handle == id; })) {
                throw base::Damaged(base::Damage::inconsistent, "child link identity");
            }
            parents.emplace_back(link.mode, link.capture);
        }
        return core::Version::compose({id, core::ChangeNumber::before_first()}, parents);
    }

    static UnitDefinition from_birth(std::string label, const core::Version &graph) {
        const auto root = graph.layers().front();
        if (root.change != core::ChangeNumber::before_first()) {
            throw base::Damaged(base::Damage::inconsistent, "unit birth change");
        }
        UnitDefinition result{root.handle, {}, std::move(label)};
        for (const auto &edge : graph.graph().nodes.back().links) {
            const auto target = static_cast<std::size_t>(edge.target);
            result.links.push_back(
                {graph.layer(target).handle,
                 edge.mode == 0 ? core::HandleMode::overlay : core::HandleMode::cow,
                 graph.subview(target)});
        }
        return result;
    }
    friend bool operator==(const UnitDefinition &, const UnitDefinition &) = default;
};

struct UnitDescriptor {
    core::Uuid database_uuid;
    UnitDefinition definition;
    core::ChangeNumber change = core::ChangeNumber::before_first();
    // Exact checkpoint, including captured link order and frozen subtrees.
    core::Version checkpoint;

    const core::Version &version() const noexcept {
        return checkpoint;
    }

    std::vector<core::LayerChange> ancestors() const {
        const auto &v = checkpoint.layers();
        return {v.begin() + 1, v.end()};
    }
    bool closed = false;
    ChildOrdinal next_child = ChildOrdinal::first();
    friend bool operator==(const UnitDescriptor &, const UnitDescriptor &) = default;
};

struct UnitHistoryMetadata {
    std::vector<core::Uuid> creations;
    std::vector<core::PropertyRef> touched;
};

struct UnitChildrenMetadata {
    // This committed order is adoption authority. Physical/catalog candidates
    // may include abandoned children and cannot add entries to this list.
    std::vector<core::Uuid> children;
};
enum class UnitMetadataVersion : std::uint64_t { captured_graph = 4 };

template <class Storage> struct UnitMetadata {
    using Layout = ModelLayout<Storage>;
    using Writer = typename Storage::Writer;
    using InternId = typename Storage::InternId;
    enum class Index : std::uint64_t { descriptor = 8 };

    static base::Bytes key() {
        key_encoding::KeyWriter writer;
        model_detail::number(writer, static_cast<std::uint64_t>(Index::descriptor));
        return writer.take();
    }

    template <class Read> static capture::Frontier frontier(Read &reader) {
        capture::Frontier result;
        const auto row = entry_key(Entry::frontier_length, 0);
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            return result;
        }
        const auto count = model_detail::word(model_detail::model_bytes(*found));
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto key = entry_key(Entry::frontier, i);
            const auto value = reader.get(model_detail::storage_bytes(key));
            if (!value) {
                throw base::Damaged(base::Damage::missing, "causal frontier row");
            }
            const auto cell = model_detail::model_bytes(*value);
            if (cell.size() != 16) {
                throw base::Damaged(base::Damage::inconsistent, "causal frontier row");
            }
            const auto id = Layout::uuid(
                reader, InternIdCodec::from_external(model_detail::word(cell.first(8))));
            const auto change =
                core::ChangeNumberCodec::from_external(model_detail::word(cell.last(8)));
            if (!result.emplace(id, change).second) {
                throw base::Damaged(base::Damage::inconsistent, "duplicate causal frontier handle");
            }
        }
        return result;
    }

    static void write_frontier(Writer &writer, const capture::Frontier &observed) {
        auto prior = frontier(writer);
        const auto old_size = prior.size();
        capture::observe(prior, observed);
        if (old_size != prior.size()) {
            base::Bytes size;
            model_detail::append_word(size, prior.size());
            put(writer, Entry::frontier_length, 0, size);
        }
        std::uint64_t index = 0;
        for (const auto &[id, change] : prior) {
            base::Bytes cell;
            append_id(cell, Layout::intern_uuid(writer, id));
            model_detail::append_word(cell, core::ChangeNumberCodec::to_external(change));
            const auto key = entry_key(Entry::frontier, index++);
            const auto old = writer.get(model_detail::storage_bytes(key));
            if (!old || !std::ranges::equal(cell, model_detail::model_bytes(*old))) {
                writer.put(model_detail::storage_bytes(key), model_detail::storage_bytes(cell));
            }
        }
    }

    static void validate_checkpoint(const UnitDescriptor &descriptor) {
        validate(descriptor);
    }

    // Engine supplies the complete definition to the factory before preparing
    // a child and refuses child creation while the parent's transaction is
    // open. Its unnumbered parent publication installs this child registry.
    static void write(Writer &writer, const UnitDescriptor &descriptor,
                      const UnitHistoryMetadata &history = {},
                      const UnitChildrenMetadata &children = {}) {
        validate(descriptor);
        validate(history);
        validate(children, descriptor);
        write_body(writer, descriptor, history,
                   static_cast<std::uint64_t>(children.children.size()), &children);
    }

    // A normal numbered publication changes no child registry. Preserve its
    // indexed child rows/count from the existing root without decoding,
    // allocating or rewriting a list of the unit's children.
    static void write_preserving_children(Writer &writer, const UnitDescriptor &descriptor,
                                          const UnitHistoryMetadata &history = {}) {
        validate(history);
        preserve_registry(writer, descriptor, history);
    }

    // Only for resolved, unique final effects. Live preparation coalesces
    // assignments, and replay checks decision coverage and final identities.
    // Project borrowed rows directly into blocks, without another list or set.
    template <class Creations, class Writes>
    static void write_resolved(Writer &writer, const UnitDescriptor &descriptor,
                               const Creations &instances, const Writes &writes) {
        auto ids = instances | std::views::transform([](const auto &row) { return row.instance; });
        auto slots = writes | std::views::transform([](const auto &row) -> const core::PropertyRef & {
            return row.slot;
        });
        struct Rows {
            decltype(ids) creations;
            decltype(slots) touched;
        };
        preserve_registry(writer, descriptor, Rows{ids, slots});
    }

  private:
    template <class History>
    static void preserve_registry(Writer &writer, const UnitDescriptor &descriptor,
                                  const History &history) {
        validate(descriptor);
        std::uint64_t children = 0;
        const auto row = key();
        if (const auto found = writer.get(model_detail::storage_bytes(row))) {
            const auto bytes = model_detail::model_bytes(*found);
            descriptor_version(bytes);
            children = model_detail::word(bytes.subspan(child_count_offset, 8));
            const auto previous_next = ChildOrdinalCodec::from_external(
                model_detail::word(bytes.subspan(next_child_offset, 8)));
            if (children == std::numeric_limits<std::uint64_t>::max() ||
                ChildOrdinalCodec::to_external(previous_next) != children + 1) {
                throw base::Damaged(base::Damage::inconsistent,
                                    "next child ordinal and committed registry");
            }
        }
        if (children == std::numeric_limits<std::uint64_t>::max() ||
            ChildOrdinalCodec::to_external(descriptor.next_child) != children + 1) {
            throw base::Damaged(base::Damage::inconsistent, "preserved child ordinal");
        }
        write_body(writer, descriptor, history, children, nullptr);
    }

  public:
    // Append one actual creation definition in the parent's private
    // publication. Existing IDs/definitions are retained without hydration.
    static void write_adopting_child(Writer &writer, const UnitDescriptor &parent,
                                     const UnitDefinition &child,
                                     const UnitHistoryMetadata &history = {}) {
        validate(parent);
        validate(history);
        const auto previous = require(writer);
        if (previous.database_uuid != parent.database_uuid ||
            previous.definition != parent.definition || previous.change != parent.change ||
            previous.closed || parent.closed || parent.next_child != previous.next_child.next()) {
            throw base::Damaged(base::Damage::inconsistent, "child adoption publication/ordinal");
        }
        const auto ordinal = ChildOrdinalCodec::to_external(previous.next_child);
        validate_child(child, parent, ordinal);
        if (child.links.front().capture != parent.version()) {
            throw base::Damaged(base::Damage::inconsistent, "owner creation checkpoint");
        }
        if (const auto pooled = Layout::find_uuid(writer, child.id)) {
            const auto raw = InternIdCodec::to_external(*pooled);
            for (std::uint64_t position = 0; position + 1 < ordinal; ++position) {
                const auto row = entry_key(Entry::child, position);
                const auto found = writer.get(model_detail::storage_bytes(row));
                if (!found) {
                    throw base::Damaged(base::Damage::missing, "committed child row");
                }
                const auto bytes = model_detail::model_bytes(*found);
                if (bytes.size() != 8) {
                    throw base::Damaged(base::Damage::inconsistent, "committed child row");
                }
                if (model_detail::word(bytes) == raw) {
                    throw base::Damaged(base::Damage::not_canonical, "repeated child adoption");
                }
            }
        }
        const auto child_id = Layout::intern_uuid(writer, child.id);
        const auto child_index = InternIdCodec::to_external(child_id);
        base::Bytes cell;
        append_id(cell, child_id);
        put(writer, Entry::child, ordinal - 1, cell);
        cell.clear();
        model_detail::append_word(cell, ordinal);
        append_id(cell, child_id);
        append_id(cell, Layout::intern_text(writer, child.label));
        const auto birth = child.birth();
        model_detail::append_word(cell, birth.bytes().size());
        put(writer, Entry::child_definition, child_index, cell);
        write_graph(writer, birth,
                    [&](std::uint64_t block) { return child_birth_key(child_index, block); });
        write_body(writer, parent, history, ordinal, nullptr);
    }

  private:
    template <class History>
    static void write_body(Writer &writer, const UnitDescriptor &descriptor,
                           const History &history, std::uint64_t child_count,
                           const UnitChildrenMetadata *children) {
        base::Bytes bytes;
        bytes.push_back(0);
        bytes.push_back(static_cast<std::uint8_t>(descriptor.closed ? Flag::yes : Flag::no));
        append_id(bytes, Layout::intern_uuid(writer, descriptor.database_uuid));
        append_id(bytes, Layout::intern_uuid(writer, descriptor.definition.id));
        model_detail::append_word(bytes, absent_parent);
        append_id(bytes, Layout::intern_text(writer, descriptor.definition.label));
        model_detail::append_word(bytes, core::ChangeNumberCodec::to_external(descriptor.change));
        model_detail::append_word(bytes, ChildOrdinalCodec::to_external(descriptor.next_child));
        model_detail::append_word(
            bytes, static_cast<std::uint64_t>(descriptor.definition.birth().bytes().size()));
        model_detail::append_word(bytes,
                                  static_cast<std::uint64_t>(descriptor.version().bytes().size()));
        model_detail::append_word(bytes, static_cast<std::uint64_t>(history.creations.size()));
        model_detail::append_word(bytes, static_cast<std::uint64_t>(history.touched.size()));
        model_detail::append_word(bytes, child_count);
        model_detail::append_word(bytes, static_cast<std::uint64_t>(UnitMetadataVersion::captured_graph));
        write_graph(writer, descriptor.definition.birth(),
                    [&](auto block) { return entry_key(Entry::birth, block); });
        write_graph(writer, descriptor.version(),
                    [&](auto block) { return entry_key(Entry::base, block); });
        const auto creation_blocks =
            write_history(writer, Entry::creation_block,
                          history.creations, [&](base::Bytes &cell, core::Uuid creation) {
                              append_id(cell, Layout::intern_uuid(writer, creation));
                          });
        const auto touch_blocks =
            write_history(writer, Entry::touch_block, history.touched, [&](base::Bytes &cell, const core::PropertyRef &slot) {
                              encode_touch(writer, cell, slot);
                          });
        model_detail::append_word(bytes, creation_blocks);
        model_detail::append_word(bytes, touch_blocks);
        if (children) {
            std::uint64_t position = 0;
            for (const auto child : children->children) {
                base::Bytes cell;
                append_id(cell, Layout::intern_uuid(writer, child));
                put(writer, Entry::child, position++, cell);
            }
        }
        const auto row = key();
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(bytes));
    }

  public:
    template <class Read> static std::optional<UnitDescriptor> read(Read &&reader) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            return std::nullopt;
        }
        Decoder<std::remove_reference_t<Read>> decode(reader, model_detail::model_bytes(*found));
        return decode.descriptor();
    }

    template <class Read> static UnitDescriptor require(Read &&reader) {
        auto descriptor = read(reader);
        if (!descriptor) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        return std::move(*descriptor);
    }

    // Published roots already have unique selectors. Decode one block at a
    // time without building a second selector set for a point query.
    template <class Read, class Creation, class Touch>
    static void visit_history(Read &&reader, Creation &&creation, Touch &&touch) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        Decoder<std::remove_reference_t<Read>> decode(reader, model_detail::model_bytes(*found));
        decode.visit_history(creation, touch);
    }

    // Explicit lazy history hydration. Ordinary descriptor reads inspect no
    // creation/touch rows. No Values or journal/attempt positions live here.
    enum class Lists { both, creations, touched };

    template <class Read>
    static UnitHistoryMetadata history_metadata(Read &&reader, Lists lists = Lists::both) {
        UnitHistoryMetadata result;
        visit_history(reader, [&](core::Uuid id) {
            if (lists != Lists::touched) {
                result.creations.push_back(id);
            }
        }, [&](core::PropertyRef slot) {
            if (lists != Lists::creations) {
                result.touched.push_back(std::move(slot));
            }
        });
        validate(result);
        return result;
    }

    template <class Read> static UnitChildrenMetadata children_metadata(Read &&reader) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        Decoder<std::remove_reference_t<Read>> decode(reader, model_detail::model_bytes(*found));
        return decode.children();
    }

    template <class Read> static UnitMetadataVersion format(Read &&reader) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        return descriptor_version(model_detail::model_bytes(*found));
    }

    // This lookup never opens a child and reads no other child's definition.
    template <class Read>
    static std::optional<UnitDefinition> child_definition(Read &&reader, core::Uuid child) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        Decoder<std::remove_reference_t<Read>> decode(reader, model_detail::model_bytes(*found));
        return decode.child_definition(child);
    }

  private:
    enum class Flag : std::uint8_t { no = 0, yes = 1 };
    enum class Mode : std::uint8_t { overlay = 0, cow = 1 };
    enum class Entry : std::uint64_t {
        birth = 1,
        base = 2,
        creation = 3,
        touched = 4,
        child = 5,
        child_definition = 6,
        child_birth = 7,
        creation_block = 8,
        touch_block = 9,
        frontier_length = 10,
        frontier = 11
    };
    static constexpr std::uint64_t absent_parent = 0;
    static constexpr std::size_t descriptor_bytes = 90;
    static constexpr std::size_t versioned_descriptor_bytes = descriptor_bytes + 8;
    static constexpr std::size_t packed_descriptor_bytes = versioned_descriptor_bytes + 16;
    static constexpr std::size_t next_child_offset = 42;
    static constexpr std::size_t child_count_offset = 82;
    static constexpr std::size_t history_block_bytes = 4096;

    static UnitMetadataVersion descriptor_version(base::ByteView bytes) {
        if (bytes.size() < descriptor_bytes) {
            throw base::Damaged(base::Damage::cut_short);
        }
        if (bytes.size() < versioned_descriptor_bytes) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto version = static_cast<UnitMetadataVersion>(
            model_detail::word(bytes.subspan(descriptor_bytes, 8)));
        if (version != UnitMetadataVersion::captured_graph) {
            throw base::Damaged(base::Damage::unknown_kind, "unit metadata version");
        }
        const auto expected = packed_descriptor_bytes;
        if (bytes.size() != expected) {
            throw base::Damaged(bytes.size() < expected ? base::Damage::cut_short
                                                        : base::Damage::trailing_bytes);
        }
        return version;
    }

    static std::uint8_t mode(core::HandleMode value) {
        switch (value) {
        case core::HandleMode::overlay:
            return static_cast<std::uint8_t>(Mode::overlay);
        case core::HandleMode::cow:
            return static_cast<std::uint8_t>(Mode::cow);
        }
        throw base::Damaged(base::Damage::invalid_value, "unit mode");
    }

    static base::Bytes entry_key(Entry kind, std::uint64_t position) {
        key_encoding::KeyWriter writer;
        model_detail::number(writer, static_cast<std::uint64_t>(Index::descriptor));
        model_detail::number(writer, static_cast<std::uint64_t>(kind));
        model_detail::number(writer, position);
        return writer.take();
    }

    static base::Bytes child_birth_key(std::uint64_t child, std::uint64_t position) {
        key_encoding::KeyWriter writer;
        model_detail::number(writer, static_cast<std::uint64_t>(Index::descriptor));
        model_detail::number(writer, static_cast<std::uint64_t>(Entry::child_birth));
        model_detail::number(writer, child);
        model_detail::number(writer, position);
        return writer.take();
    }

    static void put(Writer &writer, Entry kind, std::uint64_t position, base::ByteView cell) {
        const auto row = entry_key(kind, position);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(cell));
    }

    struct HistoryBlocks {
        Entry kind;
        std::uint64_t rows = 0;
        std::uint64_t blocks = 0;
        base::Bytes block{};

        std::uint64_t size() const noexcept { return rows; }

        void flush(Writer &writer) {
            if (!block.empty()) {
                put(writer, kind, blocks++, block);
                block.clear();
            }
        }

        void append(Writer &writer, const base::Bytes &cell) {
            if (cell.size() > history_block_bytes - block.size()) {
                flush(writer);
            }
            if (cell.size() > history_block_bytes) {
                put(writer, kind, blocks++, cell);
            } else {
                base::append(block, cell);
            }
            ++rows;
        }
    };

    template <class Encode>
    static std::uint64_t write_history(Writer &, Entry, const HistoryBlocks &rows, Encode) {
        return rows.blocks;
    }

    template <class Rows, class Encode>
    static std::uint64_t write_history(Writer &writer, Entry kind, const Rows &rows,
                                       Encode encode) {
        HistoryBlocks output{kind};
        base::Bytes cell;
        for (const auto &row : rows) {
            cell.clear();
            encode(cell, row);
            output.append(writer, cell);
        }
        output.flush(writer);
        return output.blocks;
    }

    static void encode_touch(Writer &writer, base::Bytes &cell, const core::PropertyRef &slot) {
        append_id(cell, Layout::intern_uuid(writer, slot.instance));
        append_id(cell, Layout::intern_name(writer, slot.property));
        key_encoding::KeyWriter entry;
        KeyCodec<>::append(entry, slot.key);
        base::append(cell, entry.bytes());
    }

  public:
    // Stream selectors alongside resolved model operations. Only the final
    // descriptor makes the block counts part of the candidate publication.
    template <class Project>
    static void write_streamed(Writer &writer, const UnitDescriptor &descriptor,
                               Project &&project) {
        struct History {
            HistoryBlocks creations{Entry::creation_block};
            HistoryBlocks touched{Entry::touch_block};
        } history;
        base::Bytes cell;
        project([&](core::Uuid id) {
            cell.clear();
            append_id(cell, Layout::intern_uuid(writer, id));
            history.creations.append(writer, cell);
        }, [&](const core::PropertyRef &slot) {
            cell.clear();
            encode_touch(writer, cell, slot);
            history.touched.append(writer, cell);
        });
        history.creations.flush(writer);
        history.touched.flush(writer);
        preserve_registry(writer, descriptor, history);
    }

  private:
    static void append_id(base::Bytes &bytes, InternId identity) {
        model_detail::append_word(bytes, InternIdCodec::to_external(identity));
    }

    template <class Key>
    static void write_graph(Writer &writer, const core::Version &graph, Key key) {
        base::ByteView bytes(graph.bytes());
        std::uint64_t block = 0;
        while (!bytes.empty()) {
            const auto part = bytes.first(std::min(bytes.size(), history_block_bytes));
            const auto row = key(block++);
            writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(part));
            bytes = bytes.subspan(part.size());
        }
    }

    static void validate(const UnitDescriptor &descriptor) {
        const auto &v = descriptor.version();
        if (v.layers().front() != core::LayerChange{descriptor.definition.id, descriptor.change}) {
            throw base::Damaged(base::Damage::inconsistent, "checkpoint identity");
        }
        const auto &edges = v.graph().nodes.back().links;
        const auto &expected = descriptor.definition.links;
        if (edges.size() != expected.size()) {
            throw base::Damaged(base::Damage::inconsistent, "checkpoint topology");
        }
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const auto target = static_cast<std::size_t>(edges[i].target);
            const auto coordinate = v.layer(target);
            if (coordinate.handle != expected[i].parent ||
                edges[i].mode != mode(expected[i].mode) ||
                (expected[i].mode == core::HandleMode::cow
                    ? v.subview(target) != expected[i].capture
                    : !capture::at_least(v.subview(target),expected[i].capture))) {
                throw base::Damaged(base::Damage::inconsistent, "checkpoint link");
            }
        }
    }

    static void validate(const UnitHistoryMetadata &history) {
        std::set<core::Uuid> created;
        for (const auto creation : history.creations) {
            if (!created.insert(creation).second) {
                throw base::Damaged(base::Damage::not_canonical, "duplicate creation selector");
            }
        }
        std::set<std::tuple<core::Uuid, std::string, core::Key>> touched;
        for (const auto &slot : history.touched) {
            if (slot.property.empty()) {
                throw base::Damaged(base::Damage::invalid_value, "empty touched property");
            }
            if (!touched.emplace(slot.instance, slot.property, slot.key).second) {
                throw base::Damaged(base::Damage::not_canonical, "duplicate touched selector");
            }
        }
    }

    static void validate(const UnitChildrenMetadata &children, const UnitDescriptor &descriptor) {
        const auto count = static_cast<std::uint64_t>(children.children.size());
        if (count == std::numeric_limits<std::uint64_t>::max() ||
            ChildOrdinalCodec::to_external(descriptor.next_child) != count + 1) {
            throw base::Damaged(base::Damage::inconsistent,
                                "next child ordinal and committed registry");
        }
        std::set<core::Uuid> seen;
        for (const auto child : children.children) {
            if (child == descriptor.definition.id || !seen.insert(child).second) {
                throw base::Damaged(base::Damage::not_canonical, "repeated/self committed child");
            }
        }
    }

    static void validate_child(const UnitDefinition &child, const UnitDescriptor &parent,
                               std::uint64_t ordinal) {
        if (child.id.is_nil() || child.id == parent.definition.id ||
            child.owner() != parent.definition.id || ordinal == 0 ||
            ordinal >= ChildOrdinalCodec::to_external(parent.next_child) ||
            child.label != parent.definition.label + "." + std::to_string(ordinal) ||
            !capture::at_least(parent.version(), child.links.front().capture)) {
            throw base::Damaged(base::Damage::inconsistent, "committed child definition");
        }
        (void)child.birth();
    }

    template <class Read> class Decoder {
      public:
        Decoder(Read &reader, base::ByteView bytes)
            : reader_(reader) {
            descriptor_version(bytes);
            bytes_ = bytes.first(descriptor_bytes);
            history_block_counts_ = bytes.subspan(versioned_descriptor_bytes);
        }

        UnitDescriptor descriptor() {
            if (byte() != 0) {
                throw base::Damaged(base::Damage::invalid_value, "reserved unit descriptor");
            }
            const auto closed = byte();
            if (closed > static_cast<std::uint8_t>(Flag::yes)) {
                throw base::Damaged(base::Damage::invalid_value, "unit closed flag");
            }
            const auto database = uuid();
            const auto unit = uuid();
            if (word() != absent_parent) {
                throw base::Damaged(base::Damage::inconsistent, "reserved parent field");
            }
            const auto label = name();
            const auto change = core::ChangeNumberCodec::from_external(word());
            const auto next = ChildOrdinalCodec::from_external(word());
            const auto birth_count = word();
            const auto base_count = word();
            creations_ = word();
            touched_ = word();
            children_ = word();
            if (children_ == std::numeric_limits<std::uint64_t>::max() ||
                ChildOrdinalCodec::to_external(next) != children_ + 1) {
                throw base::Damaged(base::Damage::inconsistent,
                                    "next child ordinal and committed registry");
            }
            if (!bytes_.empty()) {
                throw base::Damaged(base::Damage::trailing_bytes);
            }
            const auto birth =
                graph(birth_count, [&](auto block) { return entry_key(Entry::birth, block); });
            if (birth.layers().front().handle != unit) {
                throw base::Damaged(base::Damage::inconsistent, "unit birth identity");
            }
            UnitDescriptor result{
                database,
                UnitDefinition::from_birth(label, birth),
                change,
                graph(base_count, [&](auto block) { return entry_key(Entry::base, block); }),
                closed != static_cast<std::uint8_t>(Flag::no),
                next};
            validate(result);
            return result;
        }

        UnitChildrenMetadata children() {
            const auto core = descriptor();
            UnitChildrenMetadata result;
            for (std::uint64_t position = 0; position != children_; ++position) {
                const auto cell = entry(Entry::child, position);
                if (cell.size() != 8) {
                    throw base::Damaged(cell.size() < 8 ? base::Damage::cut_short
                                                        : base::Damage::trailing_bytes);
                }
                result.children.push_back(resolve_uuid(model_detail::word(cell)));
            }
            validate(result, core);
            return result;
        }

        std::optional<UnitDefinition> child_definition(core::Uuid child) {
            const auto parent = descriptor();
            const auto pooled = Layout::find_uuid(reader_, child);
            if (!pooled) {
                return std::nullopt;
            }
            const auto child_index = InternIdCodec::to_external(*pooled);
            const auto row = entry_key(Entry::child_definition, child_index);
            const auto found = reader_.get(model_detail::storage_bytes(row));
            if (!found) {
                return std::nullopt;
            }
            bytes_ = model_detail::model_bytes(*found);
            const auto ordinal = word();
            const auto id = uuid();
            auto label = name();
            const auto count = word();
            if (!bytes_.empty()) {
                throw base::Damaged(base::Damage::trailing_bytes);
            }
            if (id != child || ordinal == 0 ||
                ordinal >= ChildOrdinalCodec::to_external(parent.next_child)) {
                throw base::Damaged(base::Damage::inconsistent, "child definition registry/arity");
            }
            const auto adopted = entry(Entry::child, ordinal - 1);
            if (adopted.size() != 8 || model_detail::word(adopted) != child_index) {
                throw base::Damaged(base::Damage::inconsistent,
                                    "child definition registry identity");
            }
            const auto birth =
                graph(count, [&](auto block) { return child_birth_key(child_index, block); });
            auto definition = UnitDefinition::from_birth(std::move(label), birth);
            if (definition.id != id) {
                throw base::Damaged(base::Damage::inconsistent, "child definition identity");
            }
            validate_child(definition, parent, ordinal);
            return definition;
        }

        template <class Creation, class Touch>
        void visit_history(Creation &creation, Touch &touch) {
            static_cast<void>(descriptor());
            const auto creation_blocks =
                model_detail::word(history_block_counts_.first(8));
            const auto touch_blocks =
                model_detail::word(history_block_counts_.last(8));
            read_history(Entry::creation_block, creations_,
                         creation_blocks, [&](base::ByteView &cell) {
                             if (cell.size() < 8) {
                                 throw base::Damaged(base::Damage::cut_short);
                             }
                             creation(resolve_uuid(model_detail::word(cell.first(8))));
                             cell = cell.subspan(8);
                         });
            read_history(Entry::touch_block, touched_, touch_blocks,
                         [&](base::ByteView &cell) {
                             if (cell.size() < 16) {
                                 throw base::Damaged(base::Damage::cut_short);
                             }
                             const auto instance = resolve_uuid(model_detail::word(cell.first(8)));
                             auto property = resolve_name(model_detail::word(cell.subspan(8, 8)));
                             auto key = model_detail::checked_key([&] {
                                 key_encoding::KeyReader reader(cell.subspan(16));
                                 const auto part = reader.next();
                                 if (part.direction != key_encoding::Direction::ascending) {
                                     throw base::Damaged(base::Damage::not_canonical);
                                 }
                                 auto decoded = KeyCodec<>::decode(part);
                                 cell = cell.subspan(16 + reader.position().native());
                                 return decoded;
                             });
                             if (property.empty()) {
                                 throw base::Damaged(base::Damage::invalid_value,
                                                     "empty touched property");
                             }
                             touch(core::PropertyRef{instance, std::move(property), std::move(key)});
                         });
        }

      private:
        template <class Decode>
        void read_history(Entry kind, std::uint64_t count, std::uint64_t blocks, Decode decode) {
            // Only this publication's blocks are addressable. A successor can
            // have shorter lists while older keys still exist in its root.
            for (std::uint64_t position = 0; position != blocks; ++position) {
                if (count == 0) {
                    throw base::Damaged(base::Damage::inconsistent, "unit history block count");
                }
                auto cell = entry(kind, position);
                const auto singleton = cell.size() > history_block_bytes;
                do {
                    decode(cell);
                    --count;
                    if (!cell.empty() && (singleton || count == 0)) {
                        throw base::Damaged(base::Damage::trailing_bytes);
                    }
                } while (!cell.empty());
            }
            if (count != 0) {
                throw base::Damaged(base::Damage::inconsistent, "unit history entry count");
            }
        }

        std::uint8_t byte() {
            if (bytes_.empty()) {
                throw base::Damaged(base::Damage::cut_short);
            }
            const auto result = bytes_.front();
            bytes_ = bytes_.subspan(1);
            return result;
        }

        std::uint64_t word() {
            if (bytes_.size() < 8) {
                throw base::Damaged(base::Damage::cut_short);
            }
            const auto result = model_detail::word(bytes_.first(8));
            bytes_ = bytes_.subspan(8);
            return result;
        }

        core::Uuid resolve_uuid(std::uint64_t raw) {
            try {
                return Layout::uuid(reader_, InternIdCodec::from_external(raw));
            } catch (const store::InvalidReference &) {
                throw base::Damaged(base::Damage::missing, "unit UUID pool entry");
            }
        }

        std::string resolve_name(std::uint64_t raw) {
            try {
                return Layout::name(reader_, InternIdCodec::from_external(raw));
            } catch (const store::InvalidReference &) {
                throw base::Damaged(base::Damage::missing, "unit text pool entry");
            }
        }

        core::Uuid uuid() {
            return resolve_uuid(word());
        }

        std::string name() {
            return resolve_name(word());
        }

        base::ByteView entry(Entry kind, std::uint64_t position) {
            const auto row = entry_key(kind, position);
            const auto found = reader_.get(model_detail::storage_bytes(row));
            if (!found) {
                throw base::Damaged(base::Damage::missing, "unit metadata list entry");
            }
            return model_detail::model_bytes(*found);
        }

        template <class Key> core::Version graph(std::uint64_t length, Key key) {
            base::Bytes bytes;
            for (std::uint64_t block = 0; length; ++block) {
                const auto row = key(block);
                const auto found = reader_.get(model_detail::storage_bytes(row));
                if (!found) {
                    throw base::Damaged(base::Damage::missing, "unit capture graph");
                }
                const auto part = model_detail::model_bytes(*found);
                if (part.size() != std::min<std::uint64_t>(length, history_block_bytes)) {
                    throw base::Damaged(part.size() <
                                                std::min<std::uint64_t>(length, history_block_bytes)
                                            ? base::Damage::cut_short
                                            : base::Damage::trailing_bytes,
                                        "unit capture block length");
                }
                base::append(bytes, part);
                length -= part.size();
            }
            try {
                return core::Version::from_bytes(bytes);
            } catch (const core::ValueError &) {
                throw base::Damaged(base::Damage::invalid_value, "invalid unit capture");
            }
        }

        Read &reader_;
        base::ByteView bytes_;
        base::ByteView history_block_counts_;
        std::uint64_t creations_ = 0;
        std::uint64_t touched_ = 0;
        std::uint64_t children_ = 0;
    };
};
} // namespace gyldan::engine
