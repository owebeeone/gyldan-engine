// Engine-owned unit identity/checkpoint metadata in the ordinary ModelRoot.
// Every UUID/name field uses the unit's intern indexes. History uses indexed
// blocks, so one transaction's metadata can span multiple allocations.
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/identities.h>
#include <gyldan/engine/model_layout.h>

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
    std::optional<core::Uuid> parent;
    core::HandleMode mode = core::HandleMode::overlay;
    std::string label;
    // Empty for a root; complete parent-through-root birth view for a child.
    std::vector<core::LayerChange> creation_version;
    friend bool operator==(const UnitDefinition &, const UnitDefinition &) = default;
};

struct UnitDescriptor {
    core::Uuid database_uuid;
    UnitDefinition definition;
    core::ChangeNumber change = core::ChangeNumber::before_first();
    // Complete ancestors-only base of this numbered checkpoint.
    std::vector<core::LayerChange> base;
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
enum class UnitMetadataVersion : std::uint64_t {
    legacy = 1,
    child_definitions = 2,
    packed_history = 3
};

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
        validate(descriptor);
        validate(history);
        std::uint64_t children = 0;
        auto version = UnitMetadataVersion::packed_history;
        const auto row = key();
        if (const auto found = writer.get(model_detail::storage_bytes(row))) {
            const auto bytes = model_detail::model_bytes(*found);
            if (descriptor_version(bytes) == UnitMetadataVersion::legacy) {
                // ID-only registries keep their original version until adoption.
                version = UnitMetadataVersion::legacy;
            }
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
        write_body(writer, descriptor, history, children, nullptr, version);
    }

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
        std::vector<core::LayerChange> expected{{parent.definition.id, parent.change}};
        expected.insert(expected.end(), parent.base.begin(), parent.base.end());
        if (child.creation_version != expected) {
            throw base::Damaged(base::Damage::inconsistent,
                                "child adoption did not capture parent view");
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
        append_id(cell, Layout::intern_uuid(writer, *child.parent));
        cell.push_back(mode(child.mode));
        append_id(cell, Layout::intern_text(writer, child.label));
        model_detail::append_word(cell, static_cast<std::uint64_t>(child.creation_version.size()));
        put(writer, Entry::child_definition, child_index, cell);
        std::uint64_t position = 0;
        for (const auto point : child.creation_version) {
            cell.clear();
            append_id(cell, Layout::intern_uuid(writer, point.handle));
            model_detail::append_word(cell, core::ChangeNumberCodec::to_external(point.change));
            const auto row = child_birth_key(child_index, position++);
            writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(cell));
        }
        write_body(writer, parent, history, ordinal, nullptr);
    }

  private:
    static void write_body(Writer &writer, const UnitDescriptor &descriptor,
                           const UnitHistoryMetadata &history, std::uint64_t child_count,
                           const UnitChildrenMetadata *children,
                           UnitMetadataVersion version = UnitMetadataVersion::packed_history) {
        base::Bytes bytes;
        bytes.push_back(mode(descriptor.definition.mode));
        bytes.push_back(static_cast<std::uint8_t>(descriptor.closed ? Flag::yes : Flag::no));
        append_id(bytes, Layout::intern_uuid(writer, descriptor.database_uuid));
        append_id(bytes, Layout::intern_uuid(writer, descriptor.definition.id));
        if (descriptor.definition.parent) {
            append_id(bytes, Layout::intern_uuid(writer, *descriptor.definition.parent));
        } else {
            model_detail::append_word(bytes, absent_parent);
        }
        append_id(bytes, Layout::intern_text(writer, descriptor.definition.label));
        model_detail::append_word(bytes, core::ChangeNumberCodec::to_external(descriptor.change));
        model_detail::append_word(bytes, ChildOrdinalCodec::to_external(descriptor.next_child));
        model_detail::append_word(
            bytes, static_cast<std::uint64_t>(descriptor.definition.creation_version.size()));
        model_detail::append_word(bytes, static_cast<std::uint64_t>(descriptor.base.size()));
        model_detail::append_word(bytes, static_cast<std::uint64_t>(history.creations.size()));
        model_detail::append_word(bytes, static_cast<std::uint64_t>(history.touched.size()));
        model_detail::append_word(bytes, child_count);
        if (version != UnitMetadataVersion::legacy) {
            model_detail::append_word(bytes, static_cast<std::uint64_t>(version));
        }
        write_layers(writer, Entry::birth, descriptor.definition.creation_version);
        write_layers(writer, Entry::base, descriptor.base);
        const auto packed = version == UnitMetadataVersion::packed_history;
        const auto creation_blocks =
            write_history(writer, packed ? Entry::creation_block : Entry::creation,
                          history.creations, packed, [&](base::Bytes &cell, core::Uuid creation) {
                              append_id(cell, Layout::intern_uuid(writer, creation));
                          });
        const auto touch_blocks =
            write_history(writer, packed ? Entry::touch_block : Entry::touched, history.touched,
                          packed, [&](base::Bytes &cell, const core::PropertyRef &slot) {
                              append_id(cell, Layout::intern_uuid(writer, slot.instance));
                              append_id(cell, Layout::intern_name(writer, slot.property));
                              key_encoding::KeyWriter entry;
                              KeyCodec<>::append(entry, slot.key);
                              base::append(cell, entry.bytes());
                          });
        if (packed) {
            model_detail::append_word(bytes, creation_blocks);
            model_detail::append_word(bytes, touch_blocks);
        }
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

    // Explicit lazy history hydration. Ordinary descriptor reads inspect no
    // creation/touch rows. No Values or journal/attempt positions live here.
    template <class Read> static UnitHistoryMetadata history_metadata(Read &&reader) {
        const auto row = key();
        const auto found = reader.get(model_detail::storage_bytes(row));
        if (!found) {
            throw base::Damaged(base::Damage::missing, "Engine unit descriptor");
        }
        Decoder<std::remove_reference_t<Read>> decode(reader, model_detail::model_bytes(*found));
        return decode.history();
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
    // A legacy ID-only adoption supplies no invented birth/mode authority.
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
        touch_block = 9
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
        if (bytes.size() == descriptor_bytes) {
            return UnitMetadataVersion::legacy;
        }
        if (bytes.size() < versioned_descriptor_bytes) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto version = static_cast<UnitMetadataVersion>(
            model_detail::word(bytes.subspan(descriptor_bytes, 8)));
        std::size_t expected;
        switch (version) {
        case UnitMetadataVersion::child_definitions:
            expected = versioned_descriptor_bytes;
            break;
        case UnitMetadataVersion::packed_history:
            expected = packed_descriptor_bytes;
            break;
        default:
            throw base::Damaged(base::Damage::unknown_kind, "unit metadata version");
        }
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

    template <class Rows, class Encode>
    static std::uint64_t write_history(Writer &writer, Entry kind, const Rows &rows, bool packed,
                                       Encode encode) {
        base::Bytes cell;
        base::Bytes block;
        std::uint64_t position = 0;
        const auto flush = [&] {
            if (!block.empty()) {
                put(writer, kind, position++, block);
                block.clear();
            }
        };
        for (const auto &row : rows) {
            cell.clear();
            encode(cell, row);
            if (!packed || cell.size() > history_block_bytes) {
                flush();
                // A large selector keeps the original cell size in a block of its own.
                put(writer, kind, position++, cell);
            } else {
                if (cell.size() > history_block_bytes - block.size()) {
                    flush();
                }
                base::append(block, cell);
            }
        }
        flush();
        return position;
    }

    static void append_id(base::Bytes &bytes, InternId identity) {
        model_detail::append_word(bytes, InternIdCodec::to_external(identity));
    }

    static void write_layers(Writer &writer, Entry kind,
                             const std::vector<core::LayerChange> &layers) {
        std::uint64_t position = 0;
        for (const auto &layer : layers) {
            base::Bytes cell;
            append_id(cell, Layout::intern_uuid(writer, layer.handle));
            model_detail::append_word(cell, core::ChangeNumberCodec::to_external(layer.change));
            put(writer, kind, position++, cell);
        }
    }

    static void validate(const UnitDescriptor &descriptor) {
        static_cast<void>(mode(descriptor.definition.mode));
        const auto &definition = descriptor.definition;
        const auto ancestry = [&](const std::vector<core::LayerChange> &layers) {
            if (layers.empty() != !definition.parent.has_value() ||
                (!layers.empty() && layers.front().handle != *definition.parent)) {
                throw base::Damaged(base::Damage::inconsistent, "unit parent and full ancestry");
            }
            std::set<core::Uuid> seen;
            for (const auto &layer : layers) {
                if (layer.handle == definition.id || !seen.insert(layer.handle).second) {
                    throw base::Damaged(base::Damage::inconsistent, "repeated/self unit ancestry");
                }
            }
        };
        ancestry(definition.creation_version);
        ancestry(descriptor.base);
        if (definition.creation_version.size() != descriptor.base.size()) {
            throw base::Damaged(base::Damage::inconsistent, "incomplete unit ancestry");
        }
        for (std::size_t i = 0; i != descriptor.base.size(); ++i) {
            if (definition.creation_version[i].handle != descriptor.base[i].handle) {
                throw base::Damaged(base::Damage::inconsistent, "unit ancestry changed identity");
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
        static_cast<void>(mode(child.mode));
        if (child.id.is_nil() || child.id == parent.definition.id ||
            child.parent != parent.definition.id || ordinal == 0 ||
            ordinal >= ChildOrdinalCodec::to_external(parent.next_child) ||
            child.label != parent.definition.label + "." + std::to_string(ordinal) ||
            child.creation_version.size() != parent.base.size() + 1 ||
            child.creation_version.front().handle != parent.definition.id ||
            child.creation_version.front().change > parent.change ||
            std::ranges::any_of(child.creation_version,
                                [&](const auto point) { return point.handle == child.id; })) {
            throw base::Damaged(base::Damage::inconsistent,
                                "committed child definition ownership/ordinal/birth");
        }
        for (std::size_t index = 0; index < parent.base.size(); ++index) {
            const auto point = child.creation_version[index + 1];
            if (point.handle != parent.base[index].handle ||
                point.change > parent.base[index].change ||
                point.change < parent.definition.creation_version[index].change) {
                throw base::Damaged(base::Damage::inconsistent, "committed child ancestry bounds");
            }
        }
    }

    template <class Read> class Decoder {
      public:
        Decoder(Read &reader, base::ByteView bytes)
            : reader_(reader), version_(descriptor_version(bytes)),
              bytes_(bytes.first(descriptor_bytes)) {
            if (version_ == UnitMetadataVersion::packed_history) {
                history_block_counts_ = bytes.subspan(versioned_descriptor_bytes);
            }
        }

        UnitDescriptor descriptor() {
            const auto mode_byte = byte();
            core::HandleMode handle_mode;
            switch (static_cast<Mode>(mode_byte)) {
            case Mode::overlay:
                handle_mode = core::HandleMode::overlay;
                break;
            case Mode::cow:
                handle_mode = core::HandleMode::cow;
                break;
            default:
                throw base::Damaged(base::Damage::invalid_value, "unit mode");
            }
            const auto closed = byte();
            if (closed > static_cast<std::uint8_t>(Flag::yes)) {
                throw base::Damaged(base::Damage::invalid_value, "unit closed flag");
            }
            const auto database = uuid();
            const auto unit = uuid();
            const auto parent_id = word();
            const auto parent =
                parent_id == absent_parent ? std::nullopt : std::optional(resolve_uuid(parent_id));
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
            UnitDescriptor result{
                database,
                {unit, parent, handle_mode, label, layers(Entry::birth, birth_count)},
                change,
                layers(Entry::base, base_count),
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
            if (version_ == UnitMetadataVersion::legacy) {
                return std::nullopt;
            }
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
            const auto id = uuid(), owner = uuid();
            const auto encoded_mode = byte();
            if (encoded_mode > static_cast<std::uint8_t>(Mode::cow)) {
                throw base::Damaged(base::Damage::invalid_value, "child mode");
            }
            auto label = name();
            const auto count = word();
            if (!bytes_.empty()) {
                throw base::Damaged(base::Damage::trailing_bytes);
            }
            if (id != child || ordinal == 0 ||
                ordinal >= ChildOrdinalCodec::to_external(parent.next_child) ||
                count != parent.base.size() + 1) {
                throw base::Damaged(base::Damage::inconsistent, "child definition registry/arity");
            }
            const auto adopted = entry(Entry::child, ordinal - 1);
            if (adopted.size() != 8 || model_detail::word(adopted) != child_index) {
                throw base::Damaged(base::Damage::inconsistent,
                                    "child definition registry identity");
            }
            std::vector<core::LayerChange> birth;
            for (std::uint64_t position = 0; position < count; ++position) {
                const auto key = child_birth_key(child_index, position);
                const auto value = reader_.get(model_detail::storage_bytes(key));
                if (!value) {
                    throw base::Damaged(base::Damage::missing, "child birth entry");
                }
                const auto cell = model_detail::model_bytes(*value);
                if (cell.size() != 16) {
                    throw base::Damaged(cell.size() < 16 ? base::Damage::cut_short
                                                         : base::Damage::trailing_bytes);
                }
                birth.push_back(
                    {resolve_uuid(model_detail::word(cell.first(8))),
                     core::ChangeNumberCodec::from_external(model_detail::word(cell.subspan(8)))});
            }
            UnitDefinition definition{id, owner,
                                      encoded_mode == static_cast<std::uint8_t>(Mode::overlay)
                                          ? core::HandleMode::overlay
                                          : core::HandleMode::cow,
                                      std::move(label), std::move(birth)};
            validate_child(definition, parent, ordinal);
            return definition;
        }

        UnitHistoryMetadata history() {
            static_cast<void>(descriptor());
            UnitHistoryMetadata result;
            const auto packed = version_ == UnitMetadataVersion::packed_history;
            const auto creation_blocks =
                packed ? model_detail::word(history_block_counts_.first(8)) : creations_;
            const auto touch_blocks =
                packed ? model_detail::word(history_block_counts_.last(8)) : touched_;
            read_history(packed ? Entry::creation_block : Entry::creation, creations_,
                         creation_blocks, [&](base::ByteView &cell) {
                             if (cell.size() < 8) {
                                 throw base::Damaged(base::Damage::cut_short);
                             }
                             result.creations.push_back(
                                 resolve_uuid(model_detail::word(cell.first(8))));
                             cell = cell.subspan(8);
                         });
            read_history(packed ? Entry::touch_block : Entry::touched, touched_, touch_blocks,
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
                             result.touched.push_back(
                                 {instance, std::move(property), std::move(key)});
                         });
            validate(result);
            return result;
        }

      private:
        template <class Decode>
        void read_history(Entry kind, std::uint64_t count, std::uint64_t blocks, Decode decode) {
            const auto packed = version_ == UnitMetadataVersion::packed_history;
            // Only this publication's blocks are addressable. A successor can
            // have shorter lists while older keys still exist in its root.
            for (std::uint64_t position = 0; position != blocks; ++position) {
                if (count == 0) {
                    throw base::Damaged(base::Damage::inconsistent, "unit history block count");
                }
                auto cell = entry(kind, position);
                const auto singleton = !packed || cell.size() > history_block_bytes;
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

        std::vector<core::LayerChange> layers(Entry kind, std::uint64_t count) {
            std::vector<core::LayerChange> result;
            for (std::uint64_t position = 0; position != count; ++position) {
                const auto cell = entry(kind, position);
                if (cell.size() != 16) {
                    throw base::Damaged(cell.size() < 16 ? base::Damage::cut_short
                                                         : base::Damage::trailing_bytes);
                }
                result.push_back(
                    {resolve_uuid(model_detail::word(cell.first(8))),
                     core::ChangeNumberCodec::from_external(model_detail::word(cell.subspan(8)))});
            }
            return result;
        }

        Read &reader_;
        UnitMetadataVersion version_;
        base::ByteView bytes_;
        base::ByteView history_block_counts_;
        std::uint64_t creations_ = 0;
        std::uint64_t touched_ = 0;
        std::uint64_t children_ = 0;
    };
};
} // namespace gyldan::engine
