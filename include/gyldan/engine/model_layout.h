// Private indexed model representation. The unit interns UUIDs and names;
// persistent rows and reference cells contain only their local IDs.
// The one exception is the publication row, which holds its attempt UUID inline.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#include <gyldan/core/definition.h>
#include <gyldan/core/records.h>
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
        std::optional<core::KeyedPlacement> placement = std::nullopt;
        std::optional<core::ChangeNumber> run_start = std::nullopt;
        std::optional<core::LayerChange> continued_binding = std::nullopt;
        std::optional<core::ChangeNumber> last_write = std::nullopt;
    };
    enum class Index : std::uint64_t {
        next_creation = 1,
        instance = 2,
        slot = 3,
        creation = 4,
        concept_creation = 5,
        store_slot = 6,
        publication = 7,
        high_water = 8,
        map_activation = 9,
    };

    static constexpr auto format_version = core::ModelFormatVersion::first().next().next();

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

    static base::Bytes high_water_key(InternId instance, InternId property) {
        auto row = prefix(Index::high_water, instance);
        key_encoding::KeyWriter suffix;
        model_detail::number(suffix, InternIdCodec::to_external(property));
        base::append(row, suffix.bytes());
        return row;
    }

    template <class Read>
    static std::uint64_t high_water(Read &read, core::Uuid instance, std::string_view property) {
        const auto local = find_uuid(read, instance);
        const auto name = find_name(read, property);
        if (!local || !name) {
            return 0;
        }
        return high_water(read, *local, *name);
    }

    template <class Read>
    static std::uint64_t high_water(Read &read, InternId instance, InternId property) {
        const auto row = high_water_key(instance, property);
        const auto value = read.get(model_detail::storage_bytes(row));
        return value ? model_detail::word(model_detail::model_bytes(*value)) : 0;
    }

    static void raise_high_water(Writer &writer, InternId instance, InternId property,
                                 std::uint64_t rank) {
        if (rank <= high_water(writer, instance, property)) {
            return;
        }
        const auto row = high_water_key(instance, property);
        base::Bytes value;
        model_detail::append_word(value, rank);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(value));
    }

    static base::Bytes activation_key(InternId scope, InternId instance, InternId property) {
        auto row = prefix(Index::map_activation, scope);
        key_encoding::KeyWriter suffix;
        model_detail::number(suffix, InternIdCodec::to_external(instance));
        model_detail::number(suffix, InternIdCodec::to_external(property));
        base::append(row, suffix.bytes());
        return row;
    }

    static void write_activation(Writer &writer, const core::MapActivation &activation) {
        const auto scope = intern_uuid(writer, activation.scope);
        const auto instance = intern_uuid(writer, activation.instance);
        const auto property = intern_name(writer, activation.property);
        core::record_detail::Arena strings;
        using ActivationDocument = core::RecordDocument<taut::MapActivation>;
        const auto value = ActivationDocument::from_wire(strings.activation(activation));
        const auto key = activation_key(scope, instance, property);
        writer.put(model_detail::storage_bytes(key), model_detail::storage_bytes(value.encoded()));
        std::uint64_t rank{};
        for (const auto &entry : activation.entries) {
            rank = std::max({rank, entry.incarnation.rank, entry.placement.token.rank});
        }
        raise_high_water(writer, instance, property, rank);
    }

    template <class Read>
    static std::optional<core::MapActivation>
    activation(Read &read, core::Uuid scope, core::Uuid instance, std::string_view property) {
        const auto local_scope = find_uuid(read, scope);
        const auto local_instance = find_uuid(read, instance);
        const auto local_property = find_name(read, property);
        if (!local_scope || !local_instance || !local_property) {
            return std::nullopt;
        }
        const auto key = activation_key(*local_scope, *local_instance, *local_property);
        const auto value = read.get(model_detail::storage_bytes(key));
        if (!value) {
            return std::nullopt;
        }
        using ActivationDocument = core::RecordDocument<taut::MapActivation>;
        const auto bytes = model_detail::model_bytes(*value);
        core::DecodeLimits limits;
        // A stored row derives from an admitted journal commit. Its physical
        // length bounds the item count without reimposing the journal's
        // default on commits admitted with a larger read budget.
        limits.elements = core::NumericCodec::from_external<core::ElementLimit>(
            std::max<std::uint64_t>(core::default_decode_items, bytes.size()));
        const auto row = ActivationDocument::decode(bytes, limits);
        auto result = core::RecordFields::activation(row.wire());
        if (result.scope != scope || result.instance != instance || result.property != property) {
            throw base::Damaged(base::Damage::inconsistent, "activation row address");
        }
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

  private:
    static base::Bytes require_absent_instance_key(Writer &writer, InternId id) {
        auto key = prefix(Index::instance, id);
        if (writer.get(model_detail::storage_bytes(key))) {
            throw core::ValueError(core::ValueFault::conflicting_definition);
        }
        return key;
    }

    static void write_instance_row(Writer &writer, InternId concept_id, CreationNumber order,
                                   base::ByteView key) {
        base::Bytes cell;
        model_detail::append_word(cell, InternIdCodec::to_external(concept_id));
        model_detail::append_word(cell, CreationNumberCodec::to_external(order));
        writer.put(model_detail::storage_bytes(key), model_detail::storage_bytes(cell));
    }

    template <class Emit>
    static void emit_creation_index_rows(InternId id, InternId concept_id, CreationNumber order,
                                         Emit &&emit) {
        base::Bytes identity;
        model_detail::append_word(identity, InternIdCodec::to_external(id));
        key_encoding::KeyWriter global;
        model_detail::number(global, static_cast<std::uint64_t>(Index::creation));
        model_detail::number(global, CreationNumberCodec::to_external(order));
        emit(global.bytes(), identity);
        key_encoding::KeyWriter grouped;
        model_detail::number(grouped, static_cast<std::uint64_t>(Index::concept_creation));
        model_detail::number(grouped, InternIdCodec::to_external(concept_id));
        model_detail::number(grouped, CreationNumberCodec::to_external(order));
        emit(grouped.bytes(), identity);
    }

    static void write_creation_rows(Writer &writer, InternId id, InternId concept_id,
                                    CreationNumber order, base::ByteView key) {
        write_instance_row(writer, concept_id, order, key);
        emit_creation_index_rows(
            id, concept_id, order, [&writer](base::ByteView row, base::ByteView value) {
                writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(value));
            });
    }

    static auto fresh_row(base::ByteView key, base::ByteView value) {
        const auto key_bytes = model_detail::storage_bytes(key);
        const auto value_bytes = model_detail::storage_bytes(value);
        return typename Writer::FreshRow{
            std::vector<std::byte>(key_bytes.begin(), key_bytes.end()),
            std::vector<std::byte>(value_bytes.begin(), value_bytes.end())};
    }

    static void write_next_creation(Writer &writer, CreationNumber following) {
        const auto counter = prefix(Index::next_creation);
        base::Bytes next;
        model_detail::append_word(next, CreationNumberCodec::to_external(following));
        writer.put(model_detail::storage_bytes(counter), model_detail::storage_bytes(next));
    }

  public:
    static void create(Writer &writer, InternId id, InternId concept_id) {
        const auto key = require_absent_instance_key(writer, id);
        const auto order = next_creation(writer);
        const auto following =
            order.next(); // Refuse exhaustion before changing even the private writer.
        write_creation_rows(writer, id, concept_id, order, key);
        write_next_creation(writer, following);
    }

    static void create(Writer &writer, core::Uuid id, core::Uuid concept_id) {
        const auto local = intern_uuid(writer, id);
        const auto concept_local = intern_uuid(writer, concept_id);
        create(writer, local, concept_local);
    }

    template <class CreationRange>
    static bool try_create_batch(Writer &writer, const CreationRange &creations) {
        if (creations.size() < 2) {
            return false;
        }
        auto order = next_creation(writer);
        const auto first = CreationNumberCodec::to_external(order);
        const auto room = std::numeric_limits<std::uint64_t>::max() - first;
        if (creations.size() > room) {
            // Keep the ordinary creation checks and error order at exhaustion.
            return false;
        }
        const auto apply_creations = [&](auto &&write_rows) {
            for (const auto &creation : creations) {
                const auto id = intern_uuid(writer, creation.instance);
                const auto concept_id = intern_uuid(writer, creation.concept_id);
                const auto key = require_absent_instance_key(writer, id);
                write_rows(id, concept_id, order, key);
                order = order.next();
            }
        };
        if constexpr (requires(Writer &target, std::span<const typename Storage::KeyView> keys) {
                          target.intern_batch(keys);
                          target.put_fresh(std::vector<typename Writer::FreshRow>{});
                      }) {
            // Intern all instance and concept UUIDs in exact authored order through one
            // replayable batch, then submit Index::instance + both creation indexes together.
            constexpr std::size_t uuid_pool_size = 17;
            std::vector<std::byte> uuid_slab;
            uuid_slab.reserve(creations.size() * 2 * uuid_pool_size);
            const auto append_uuid = [&uuid_slab](core::Uuid id) {
                uuid_slab.push_back(std::byte{1});
                const auto raw = id.bytes();
                for (const auto byte : raw) {
                    uuid_slab.push_back(static_cast<std::byte>(byte));
                }
            };
            for (const auto &creation : creations) {
                append_uuid(creation.instance);
                append_uuid(creation.concept_id);
            }
            std::vector<typename Storage::KeyView> uuid_views;
            uuid_views.reserve(creations.size() * 2);
            for (std::size_t i = 0; i < creations.size() * 2; ++i) {
                uuid_views.emplace_back(uuid_slab.data() + i * uuid_pool_size, uuid_pool_size);
            }
            const auto interned = writer.intern_batch(uuid_views);

            std::vector<typename Writer::FreshRow> rows;
            rows.reserve(creations.size() * 3);
            std::unordered_set<std::uint64_t> seen_instances;
            seen_instances.reserve(creations.size());
            const auto collect = [&rows](base::ByteView key, base::ByteView value) {
                rows.push_back(fresh_row(key, value));
            };
            for (std::size_t i = 0; i < creations.size(); ++i) {
                const auto id_result = interned[i * 2];
                const auto concept_id = interned[i * 2 + 1].id;
                if (!seen_instances.insert(InternIdCodec::to_external(id_result.id)).second) {
                    throw core::ValueError(core::ValueFault::conflicting_definition);
                }
                const auto key = id_result.created
                                     ? prefix(Index::instance, id_result.id)
                                     : require_absent_instance_key(writer, id_result.id);
                base::Bytes cell;
                model_detail::append_word(cell, InternIdCodec::to_external(concept_id));
                model_detail::append_word(cell, CreationNumberCodec::to_external(order));
                collect(key, cell);
                emit_creation_index_rows(id_result.id, concept_id, order, collect);
                order = order.next();
            }
            writer.put_fresh(std::move(rows));
        } else if constexpr (requires(Writer &target) {
                                 target.put_fresh(std::vector<typename Writer::FreshRow>{});
                             }) {
            // Keep primary rows and identity allocation in authored order. The
            // writer sorts the creation indexes for one private, replayable batch.
            std::vector<typename Writer::FreshRow> rows;
            rows.reserve(creations.size() * 2);
            const auto collect = [&rows](base::ByteView key, base::ByteView value) {
                rows.push_back(fresh_row(key, value));
            };
            apply_creations([&](InternId id, InternId concept_id, CreationNumber number,
                                base::ByteView key) {
                write_instance_row(writer, concept_id, number, key);
                emit_creation_index_rows(id, concept_id, number, collect);
            });
            writer.put_fresh(std::move(rows));
        } else {
            apply_creations([&writer](InternId id, InternId concept_id, CreationNumber number,
                                     base::ByteView key) {
                write_creation_rows(writer, id, concept_id, number, key);
            });
        }
        write_next_creation(writer, order);
        return true;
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

    static void append_token(base::Bytes &cell, const core::PlacementToken &token) {
        model_detail::append_word(cell, token.rank);
        base::append(cell, token.origin.bytes());
    }

    static core::PlacementToken read_token(base::ByteView &cell) {
        if (cell.size() < 24) {
            throw base::Damaged(base::Damage::cut_short, "keyed placement token");
        }
        const auto rank = model_detail::word(cell.first(8));
        if (rank == 0) {
            throw base::Damaged(base::Damage::invalid_value, "zero placement rank");
        }
        core::Uuid::Bytes id{};
        std::ranges::copy(cell.subspan(8, id.size()), id.begin());
        cell = cell.subspan(24);
        return {rank, core::Uuid::from_bytes(id)};
    }

    static base::Bytes encode_slot(Writer &writer, InternId instance_id, InternId property,
                                   const core::Key &key, const std::optional<core::Value> &value,
                                   const std::optional<core::KeyedPlacement> &placement,
                                   std::optional<core::ChangeNumber> change,
                                   std::optional<core::LayerChange> continued_binding,
                                   bool prior_slot_known_absent) {
        auto cell = value_cell(writer, value);
        if (placement || change) {
            std::optional<core::ChangeNumber> run;
            if (value && change) {
                run.emplace(*change);
            }
            if (!prior_slot_known_absent) {
                const auto prior = slot(writer, instance_id, property, key);
                if (value && prior.value == value) {
                    if (prior.run_start) {
                        run = prior.run_start;
                    }
                    if (prior.continued_binding) {
                        continued_binding = prior.continued_binding;
                    }
                }
            }
            const auto authored = placement && placement->authored;
            const auto repeat = authored && placement->authored->recipe;
            base::Bytes encoded{4, static_cast<std::uint8_t>((run ? 1 : 0) | (placement ? 2 : 0) |
                                                             (authored ? 4 : 0) | (repeat ? 8 : 0) |
                                                             (continued_binding ? 16 : 0) |
                                                             (change ? 32 : 0))};
            if (change) {
                model_detail::append_word(encoded, core::ChangeNumberCodec::to_external(*change));
            }
            if (run) {
                model_detail::append_word(encoded, core::ChangeNumberCodec::to_external(*run));
            }
            if (continued_binding) {
                append_token(encoded, {core::ChangeNumberCodec::to_external(continued_binding->change),
                                       continued_binding->handle});
            }
            if (placement) {
                append_token(encoded, placement->incarnation);
                auto rank = placement->incarnation.rank;
                if (authored) {
                    append_token(encoded, placement->authored->token);
                    rank = std::max(rank, placement->authored->token.rank);
                }
                if (repeat) {
                    base::append(encoded, *placement->authored->recipe);
                }
                raise_high_water(writer, instance_id, property, rank);
            }
            base::append(encoded, cell);
            cell = std::move(encoded);
        }
        return cell;
    }

    static void write(Writer &writer, InternId instance_id, InternId property, const core::Key &key,
                      const std::optional<core::Value> &value,
                      const std::optional<core::KeyedPlacement> &placement = std::nullopt,
                      std::optional<core::ChangeNumber> change = std::nullopt,
                      std::optional<core::LayerChange> continued_binding = std::nullopt,
                      bool prior_slot_known_absent = false) {
        const auto row = slot_key(instance_id, property, key);
        const auto cell = encode_slot(writer, instance_id, property, key, value, placement, change,
                                      continued_binding, prior_slot_known_absent);
        writer.put(model_detail::storage_bytes(row), model_detail::storage_bytes(cell));
    }

    static void write(Writer &writer, const core::PropertyRef &slot,
                      const std::optional<core::Value> &value,
                      const std::optional<core::KeyedPlacement> &placement = std::nullopt,
                      std::optional<core::ChangeNumber> change = std::nullopt,
                      std::optional<core::LayerChange> continued_binding = std::nullopt,
                      bool prior_slot_known_absent = false) {
        const auto instance_id = intern_uuid(writer, slot.instance);
        const auto property = intern_name(writer, slot.property);
        write(writer, instance_id, property, slot.key, value, placement, change, continued_binding,
              prior_slot_known_absent);
    }

    static auto fresh_scalar_row(Writer &writer, const core::PropertyRef &slot,
                                 const std::optional<core::Value> &value,
                                 std::optional<core::ChangeNumber> change,
                                 std::optional<core::LayerChange> continued_binding) {
        const auto instance = intern_uuid(writer, slot.instance);
        const auto property = intern_name(writer, slot.property);
        const auto row = slot_key(instance, property, slot.key);
        const auto cell = encode_slot(writer, instance, property, slot.key, value, std::nullopt,
                                      change, continued_binding, true);
        return fresh_row(row, cell);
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

    // The publication row holds the model epoch, the attempt UUID's sixteen
    // bytes, the prior coordinate's length as a word, then the prior coordinate.
    static constexpr std::size_t publication_length_at = 8 + core::Uuid::Bytes{}.size();
    static constexpr std::size_t publication_prior_at = publication_length_at + 8;

    static void publication(Writer &writer, core::Uuid attempt, base::ByteView prior) {
        base::Bytes bytes;
        model_detail::append_word(bytes, core::NumericCodec::to_external(format_version));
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
        if (model_detail::word(bytes.first(8)) != core::NumericCodec::to_external(format_version)) {
            throw base::Damaged(base::Damage::invalid_value, "unsupported model format");
        }
        const auto size = model_detail::word(bytes.subspan(publication_length_at, 8));
        if (size != bytes.size() - publication_prior_at) {
            throw base::Damaged(base::Damage::inconsistent, "publication mark length");
        }
        const auto inline_uuid = bytes.subspan(8, core::Uuid::Bytes{}.size());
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
        if (tag == 4) {
            if (bytes.empty()) {
                throw base::Damaged(base::Damage::cut_short);
            }
            const auto flags = bytes.front();
            bytes = bytes.subspan(1);
            if (flags == 0 || flags > 63 || ((flags & 4) && !(flags & 2)) ||
                ((flags & 8) && !(flags & 4)) || ((flags & 16) && (flags & 3) != 3)) {
                throw base::Damaged(base::Damage::invalid_value, "slot metadata flags");
            }
            std::optional<core::ChangeNumber> last_write;
            if (flags & 32) {
                if (bytes.size() < 8) {
                    throw base::Damaged(base::Damage::cut_short);
                }
                last_write =
                    core::ChangeNumberCodec::from_external(model_detail::word(bytes.first(8)));
                if (*last_write == core::ChangeNumber::before_first()) {
                    throw base::Damaged(base::Damage::invalid_value, "zero writing change");
                }
                bytes = bytes.subspan(8);
            }
            std::optional<core::ChangeNumber> run;
            if (flags & 1) {
                const auto rank = model_detail::word(bytes.first(std::min<std::size_t>(8, bytes.size())));
                if (rank == 0) {
                    throw base::Damaged(base::Damage::invalid_value, "zero slot change");
                }
                run = core::ChangeNumberCodec::from_external(rank);
                bytes = bytes.subspan(8);
            }
            std::optional<core::LayerChange> continued_binding;
            if (flags & 16) {
                const auto source = read_token(bytes);
                continued_binding = core::LayerChange{source.origin, core::ChangeNumberCodec::from_external(source.rank)};
            }
            std::optional<core::KeyedPlacement> placement;
            if (flags & 2) {
                placement = core::KeyedPlacement{read_token(bytes), {}};
                if (flags & 4) {
                    placement->authored = core::MapPlacement{read_token(bytes), {}};
                    if (flags & 8) {
                        core::PlacementRecipe recipe{};
                        if (bytes.size() < recipe.size()) {
                            throw base::Damaged(base::Damage::cut_short);
                        }
                        std::ranges::copy(bytes.first(recipe.size()), recipe.begin());
                        placement->authored->recipe = recipe;
                        bytes = bytes.subspan(recipe.size());
                    }
                }
            }
            if (bytes.empty() || (bytes.front() == 0 && flags != 32) || bytes.front() == 4) {
                throw base::Damaged(base::Damage::invalid_value, "slot metadata on non-value cell");
            }
            auto result = cell(read, bytes);
            result.last_write = last_write;
            result.run_start = run;
            result.continued_binding = continued_binding;
            result.placement = placement;
            return result;
        }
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
