// Private indexed model representation. UUID/name bytes exist in the unit's
// canonical pool; persistent rows and reference cells contain only local IDs.
// The one exception is the publication row, which holds its attempt UUID inline.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <gyldan/core/definition.h>
#include <gyldan/engine/storage.h>
#include <gyldan/engine/value_codec.h>

namespace gyldan::engine {
class CreationNumber : public base::TypedNumber<CreationNumber, std::uint64_t> {
    friend struct base::NumberAccess;

    explicit constexpr CreationNumber(std::uint64_t value) noexcept : TypedNumber(value) {}

    static constexpr CreationNumber from_representation(std::uint64_t value) noexcept {
        return CreationNumber(value);
    }

  public:
    static constexpr CreationNumber first() noexcept {
        return CreationNumber(1);
    }

    constexpr CreationNumber next() const {
        if (base::NumberAccess::raw(*this) == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        return CreationNumber(base::NumberAccess::raw(*this) + 1);
    }
};

struct CreationNumberCodec {
    static constexpr std::uint64_t to_external(CreationNumber value) noexcept {
        return base::NumberAccess::raw(value);
    }

    static constexpr CreationNumber from_external(std::uint64_t value) {
        if (!value) {
            throw base::Damaged(base::Damage::invalid_value, "zero creation number");
        }
        return base::NumberAccess::make<CreationNumber>(value);
    }
};

namespace model_detail {
inline std::span<const std::byte> storage_bytes(base::ByteView bytes) noexcept {
    return {reinterpret_cast<const std::byte *>(bytes.data()), bytes.size()};
}

inline base::ByteView model_bytes(std::span<const std::byte> bytes) noexcept {
    return {reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()};
}

inline void append_word(base::Bytes &bytes, std::uint64_t word) {
    for (unsigned remaining = 8; remaining != 0; --remaining) {
        bytes.push_back(static_cast<std::uint8_t>(word >> ((remaining - 1) * 8)));
    }
}

inline std::uint64_t word(base::ByteView bytes) {
    if (bytes.size() < 8) {
        throw base::Damaged(base::Damage::cut_short);
    }
    if (bytes.size() > 8) {
        throw base::Damaged(base::Damage::trailing_bytes);
    }
    std::uint64_t result = 0;
    for (const auto byte : bytes) {
        result = (result << 8) | byte;
    }
    return result;
}

inline void number(key_encoding::KeyWriter &writer, std::uint64_t value) {
    writer.number(key_encoding::UnsignedWord64::from_native(value));
}

inline std::uint64_t number(key_encoding::KeyReader &reader) {
    const auto part = reader.next();
    if (part.kind != key_encoding::PartKind::number ||
        part.direction != key_encoding::Direction::ascending) {
        throw base::Damaged(base::Damage::unknown_kind, "model index field");
    }
    return std::get<key_encoding::UnsignedWord64>(part.value).native();
}

inline base::Bytes pool_uuid(core::Uuid uuid) {
    base::Bytes result{1};
    base::append(result, uuid.bytes());
    return result;
}

inline base::Bytes pool_name(std::string_view name) {
    base::Bytes result{2};
    base::append(result, base::view_of(name));
    return result;
}

template <class Function> decltype(auto) checked_key(Function &&function) {
    try {
        return std::forward<Function>(function)();
    } catch (const key_encoding::MalformedKey &error) {
        switch (error.fault()) {
        case key_encoding::KeyFault::unknown_kind: {
            throw base::Damaged(base::Damage::unknown_kind, "model index key");
        }
        case key_encoding::KeyFault::cut_short: {
            throw base::Damaged(base::Damage::cut_short, "model index key");
        }
        case key_encoding::KeyFault::not_canonical: {
            throw base::Damaged(base::Damage::not_canonical, "model index key");
        }
        default: {
            throw base::Damaged(base::Damage::invalid_value, "model index key");
        }
        }
    }
}
} // namespace model_detail

template <class Storage> struct ModelLayout {
    using InternId = typename Storage::InternId;
    using View = typename Storage::View;
    using Writer = typename Storage::Writer;

    struct Instance {
        core::Uuid concept_id;
        CreationNumber order;
    };

    struct Slot {
        bool found = false;
        bool tombstone = false;
        std::optional<core::Value> value;
    };
    enum class Index : std::uint64_t {
        next_creation = 1,
        instance = 2,
        slot = 3,
        creation = 4,
        concept_creation = 5,
        store_slot = 6,
        publication = 7
    };

    struct PublicationLink {
        core::Uuid attempt;
        base::Bytes prior;
    };

    static base::Bytes prefix(Index index) {
        key_encoding::KeyWriter key;
        model_detail::number(key, static_cast<std::uint64_t>(index));
        return key.take();
    }

    static base::Bytes prefix(Index index, InternId id) {
        key_encoding::KeyWriter key;
        model_detail::number(key, static_cast<std::uint64_t>(index));
        model_detail::number(key, InternIdCodec::to_external(id));
        return key.take();
    }

    static base::Bytes slot_prefix(InternId instance, InternId name) {
        key_encoding::KeyWriter key;
        model_detail::number(key, static_cast<std::uint64_t>(Index::slot));
        model_detail::number(key, InternIdCodec::to_external(instance));
        model_detail::number(key, InternIdCodec::to_external(name));
        return key.take();
    }

    static base::Bytes slot_key(InternId instance, InternId name, const core::Key &entry) {
        auto result = slot_prefix(instance, name);
        key_encoding::KeyWriter suffix;
        KeyCodec<>::append(suffix, entry);
        base::append(result, suffix.bytes());
        return result;
    }

    template <class Read> static std::optional<InternId> find_uuid(Read &read, core::Uuid id) {
        const auto bytes = model_detail::pool_uuid(id);
        return read.find_intern(model_detail::storage_bytes(bytes));
    }

    template <class Read>
    static std::optional<InternId> find_name(Read &read, std::string_view name) {
        const auto bytes = model_detail::pool_name(name);
        return read.find_intern(model_detail::storage_bytes(bytes));
    }

    static InternId intern_uuid(Writer &writer, core::Uuid id) {
        const auto bytes = model_detail::pool_uuid(id);
        return writer.intern(model_detail::storage_bytes(bytes));
    }

    static InternId intern_name(Writer &writer, std::string_view name) {
        core::require_property_name(name);
        return intern_text(writer, name);
    }

    static InternId intern_text(Writer &writer, std::string_view name) {
        const auto bytes = model_detail::pool_name(name);
        return writer.intern(model_detail::storage_bytes(bytes));
    }

    template <class Read> static core::Uuid uuid(Read &read, InternId id) {
        const auto bytes = model_detail::model_bytes(read.interned(id));
        if (bytes.size() != 17 || bytes.front() != 1) {
            throw base::Damaged(base::Damage::invalid_value, "interned UUID");
        }
        core::Uuid::Bytes value{};
        std::copy(bytes.begin() + 1, bytes.end(), value.begin());
        return core::Uuid::from_bytes(value);
    }

    template <class Read> static std::string name(Read &read, InternId id) {
        const auto bytes = model_detail::model_bytes(read.interned(id));
        if (bytes.empty() || bytes.front() != 2) {
            throw base::Damaged(base::Damage::invalid_value, "interned text");
        }
        return {reinterpret_cast<const char *>(bytes.data() + 1), bytes.size() - 1};
    }

    template <class Read> static CreationNumber next_creation(Read &read) {
        const auto key = prefix(Index::next_creation);
        const auto value = read.get(model_detail::storage_bytes(key));
        return value ? CreationNumberCodec::from_external(
                           model_detail::word(model_detail::model_bytes(*value)))
                     : CreationNumber::first();
    }

    template <class Read> static std::optional<Instance> instance(Read &read, InternId id) {
        const auto key = prefix(Index::instance, id);
        const auto bytes = read.get(model_detail::storage_bytes(key));
        if (!bytes) {
            return std::nullopt;
        }
        const auto value = model_detail::model_bytes(*bytes);
        if (value.size() != 16) {
            throw base::Damaged(value.size() < 16 ? base::Damage::cut_short
                                                  : base::Damage::trailing_bytes);
        }
        return Instance{
            uuid(read, InternIdCodec::from_external(model_detail::word(value.first(8)))),
            CreationNumberCodec::from_external(model_detail::word(value.subspan(8)))};
    }

    template <class Read> static std::optional<Instance> instance(Read &read, core::Uuid id) {
        const auto local = find_uuid(read, id);
        return local ? instance(read, *local) : std::nullopt;
    }

    static void create(Writer &writer, InternId id, InternId concept_id) {
        const auto key = prefix(Index::instance, id);
        if (writer.get(model_detail::storage_bytes(key))) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        const auto order = next_creation(writer);
        const auto following =
            order.next(); // Refuse exhaustion before changing even the private writer.
        base::Bytes cell;
        model_detail::append_word(cell, InternIdCodec::to_external(concept_id));
        model_detail::append_word(cell, CreationNumberCodec::to_external(order));
        writer.put(model_detail::storage_bytes(key), model_detail::storage_bytes(cell));
        base::Bytes identity;
        model_detail::append_word(identity, InternIdCodec::to_external(id));
        key_encoding::KeyWriter global;
        model_detail::number(global, static_cast<std::uint64_t>(Index::creation));
        model_detail::number(global, CreationNumberCodec::to_external(order));
        writer.put(model_detail::storage_bytes(global.bytes()),
                   model_detail::storage_bytes(identity));
        key_encoding::KeyWriter grouped;
        model_detail::number(grouped, static_cast<std::uint64_t>(Index::concept_creation));
        model_detail::number(grouped, InternIdCodec::to_external(concept_id));
        model_detail::number(grouped, CreationNumberCodec::to_external(order));
        writer.put(model_detail::storage_bytes(grouped.bytes()),
                   model_detail::storage_bytes(identity));
        const auto counter = prefix(Index::next_creation);
        base::Bytes next;
        model_detail::append_word(next, CreationNumberCodec::to_external(following));
        writer.put(model_detail::storage_bytes(counter), model_detail::storage_bytes(next));
    }

    static void create(Writer &writer, core::Uuid id, core::Uuid concept_id) {
        const auto local = intern_uuid(writer, id);
        const auto concept_local = intern_uuid(writer, concept_id);
        create(writer, local, concept_local);
    }

    static base::Bytes value_cell(Writer &writer, const std::optional<core::Value> &value) {
        base::Bytes cell;
        if (!value) {
            cell.push_back(0);
        } else if (value->is_reference()) {
            if (value->is_null_reference()) {
                cell.push_back(2);
            } else {
                const auto target = intern_uuid(writer, *value->as_reference());
                cell.push_back(3);
                model_detail::append_word(cell, InternIdCodec::to_external(target));
            }
        } else {
            cell.push_back(1);
            base::append(cell, ValueCodec<>::encode(*value));
        }
        return cell;
    }

    static void write(Writer &writer, InternId instance_id, InternId property, const core::Key &key,
                      const std::optional<core::Value> &value) {
        const auto cell = value_cell(writer, value);
        const auto row = slot_key(instance_id, property, key);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(cell));
    }

    static void write(Writer &writer, const core::PropertyRef &slot,
                      const std::optional<core::Value> &value) {
        const auto instance_id = intern_uuid(writer, slot.instance);
        const auto property = intern_name(writer, slot.property);
        write(writer, instance_id, property, slot.key, value);
    }

    static base::Bytes store_key(InternId property, const core::Key &key) {
        auto result = prefix(Index::store_slot, property);
        key_encoding::KeyWriter suffix;
        KeyCodec<>::append(suffix, key);
        base::append(result, suffix.bytes());
        return result;
    }

    static void write_store(Writer &writer, std::string_view property, const core::Key &key,
                            const std::optional<core::Value> &value) {
        const auto name_id = intern_name(writer, property);
        const auto cell = value_cell(writer, value);
        const auto row = store_key(name_id, key);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(cell));
    }

    template <class Read>
    static Slot store_slot(Read &read, std::string_view property, const core::Key &key) {
        core::require_property_name(property);
        const auto name_id = find_name(read, property);
        if (!name_id) {
            return {};
        }
        const auto row = store_key(*name_id, key);
        const auto bytes = read.get(model_detail::storage_bytes(row));
        return bytes ? cell(read, model_detail::model_bytes(*bytes)) : Slot{};
    }

    // The publication row is the attempt UUID's sixteen bytes, the prior
    // coordinate's length as a word, then the prior coordinate. The UUID is
    // stored as is: a commit adds nothing to the canonical pool for it.
    static constexpr std::size_t publication_length_at = core::Uuid::Bytes{}.size();
    static constexpr std::size_t publication_prior_at = publication_length_at + 8;

    static void publication(Writer &writer, core::Uuid attempt, base::ByteView prior) {
        base::Bytes bytes;
        base::append(bytes, attempt.bytes());
        model_detail::append_word(bytes, static_cast<std::uint64_t>(prior.size()));
        base::append(bytes, prior);
        const auto row = prefix(Index::publication);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(bytes));
    }

    template <class Read> static std::optional<PublicationLink> publication(Read &read) {
        const auto row = prefix(Index::publication);
        const auto found = read.get(model_detail::storage_bytes(row));
        if (!found) {
            return std::nullopt;
        }
        const auto bytes = model_detail::model_bytes(*found);
        if (bytes.size() < publication_prior_at) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto size = model_detail::word(bytes.subspan(publication_length_at, 8));
        if (size != bytes.size() - publication_prior_at) {
            throw base::Damaged(base::Damage::inconsistent, "publication mark length");
        }
        const auto inline_uuid = bytes.first(publication_length_at);
        core::Uuid::Bytes attempt{};
        std::copy(inline_uuid.begin(), inline_uuid.end(), attempt.begin());
        const auto prior = bytes.subspan(publication_prior_at);
        return PublicationLink{core::Uuid::from_bytes(attempt),
                               base::Bytes(prior.begin(), prior.end())};
    }

    template <class Read> static Slot cell(Read &read, base::ByteView bytes) {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto tag = bytes.front();
        bytes = bytes.subspan(1);
        if (tag == 0 || tag == 2) {
            if (!bytes.empty()) {
                throw base::Damaged(base::Damage::trailing_bytes);
            }
            return tag == 0 ? Slot{true, true, std::nullopt}
                            : Slot{true, false, core::Value::null_reference()};
        }
        if (tag == 3) {
            return {true, false,
                    core::Value::reference(
                        uuid(read, InternIdCodec::from_external(model_detail::word(bytes))))};
        }
        if (tag != 1) {
            throw base::Damaged(base::Damage::unknown_kind);
        }
        auto value = ValueCodec<>::decode(bytes);
        if (value.is_reference()) {
            throw base::Damaged(base::Damage::not_canonical, "noninterned reference cell");
        }
        return {true, false, std::move(value)};
    }

    template <class Read>
    static Slot slot(Read &read, InternId instance_id, InternId property, const core::Key &entry) {
        const auto key = slot_key(instance_id, property, entry);
        const auto bytes = read.get(model_detail::storage_bytes(key));
        return bytes ? cell(read, model_detail::model_bytes(*bytes)) : Slot{};
    }

    template <class Read> static Slot slot(Read &read, const core::PropertyRef &slot) {
        const auto instance_id = find_uuid(read, slot.instance);
        const auto property = find_name(read, slot.property);
        return instance_id && property ? ModelLayout::slot(read, *instance_id, *property, slot.key)
                                       : Slot{};
    }

    template <class Read, class Visit> static void for_each_own_slot(Read &read, Visit &&visit) {
        const auto begin = prefix(Index::slot);
        read.for_prefix(model_detail::storage_bytes(begin),
                        [&](auto key, auto value) { decode_slot(read, key, value, visit); });
    }

    template <class Read, class Visit>
    static void for_slots(Read &read, core::Uuid instance, std::optional<std::string_view> property,
                          Visit &&visit) {
        const auto id = find_uuid(read, instance);
        if (!id) {
            return;
        }
        auto begin = prefix(Index::slot, *id);
        if (property) {
            const auto name_id = find_name(read, *property);
            if (!name_id) {
                return;
            }
            begin = slot_prefix(*id, *name_id);
        }
        read.for_prefix(model_detail::storage_bytes(begin),
                        [&](auto key, auto value) { decode_slot(read, key, value, visit); });
    }

    template <class Read>
    static std::vector<core::PropertyRef> own_slots(Read &read, core::Uuid instance) {
        std::vector<core::PropertyRef> result;
        for_slots(read, instance, std::nullopt,
                  [&](auto slot, const Slot &) { result.push_back(std::move(slot)); });
        return result;
    }

    template <class Read> static std::vector<core::Uuid> own_creations(Read &read) {
        return creations(read, prefix(Index::creation), std::nullopt);
    }

    template <class Read>
    static std::vector<core::Uuid> instances_of(Read &read, core::Uuid concept_id) {
        const auto id = find_uuid(read, concept_id);
        return id ? creations(read, prefix(Index::concept_creation, *id), concept_id)
                  : std::vector<core::Uuid>{};
    }

  private:
    template <class Read, class Visit>
    static void decode_slot(Read &read, typename Storage::KeyView row,
                            typename Storage::Bytes bytes, Visit &visit) {
        model_detail::checked_key([&] {
            key_encoding::KeyReader key(model_detail::model_bytes(row));
            if (model_detail::number(key) != static_cast<std::uint64_t>(Index::slot)) {
                throw base::Damaged(base::Damage::unknown_kind);
            }
            const auto owner = InternIdCodec::from_external(model_detail::number(key));
            const auto property = InternIdCodec::from_external(model_detail::number(key));
            const auto part = key.next();
            if (part.direction != key_encoding::Direction::ascending) {
                throw base::Damaged(base::Damage::not_canonical, "descending model slot key");
            }
            auto entry = KeyCodec<>::decode(part);
            if (!key.at_end()) {
                throw base::Damaged(base::Damage::trailing_bytes);
            }
            std::invoke(
                visit, core::PropertyRef{uuid(read, owner), name(read, property), std::move(entry)},
                cell(read, model_detail::model_bytes(bytes)));
        });
    }

    template <class Read>
    static std::vector<core::Uuid> creations(Read &read, const base::Bytes &begin,
                                             std::optional<core::Uuid> concept_id) {
        std::vector<core::Uuid> result;
        read.for_prefix(model_detail::storage_bytes(begin), [&](auto row, auto bytes) {
            model_detail::checked_key([&] {
                key_encoding::KeyReader key(model_detail::model_bytes(row));
                const auto kind = model_detail::number(key);
                if (kind != static_cast<std::uint64_t>(concept_id ? Index::concept_creation
                                                                  : Index::creation)) {
                    throw base::Damaged(base::Damage::unknown_kind);
                }
                if (concept_id) {
                    (void)model_detail::number(key);
                }
                const auto order = CreationNumberCodec::from_external(model_detail::number(key));
                if (!key.at_end()) {
                    throw base::Damaged(base::Damage::trailing_bytes);
                }
                const auto id = InternIdCodec::from_external(
                    model_detail::word(model_detail::model_bytes(bytes)));
                const auto value = instance(read, id);
                if (!value || value->order != order ||
                    (concept_id && value->concept_id != *concept_id)) {
                    throw base::Damaged(base::Damage::inconsistent, "creation index and instance");
                }
                result.push_back(uuid(read, id));
            });
        });
        return result;
    }
};
} // namespace gyldan::engine
