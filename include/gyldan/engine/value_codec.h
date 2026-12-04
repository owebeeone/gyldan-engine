// Private immutable value-cell bytes. Logical journals use Core's own codec.
#pragma once
#include <bit>
#include <gyldan/base/bytes.h>
#include <gyldan/base/byte_quantity.h>
#include <gyldan/core/value.h>
#include <gyldan/core/key.h>
#include <gyldan/key_encoding/key_encoding.h>

namespace gyldan::engine {

template <class Traits = core::FoundationTraits> class ValueCodec {
    enum class Kind : std::uint8_t { text = 1, integer, real, bigint, boolean, null, reference, bytes };
    using Value = core::BasicValue<Traits>;

    static void word(base::Bytes &output, std::uint64_t bits) {
        for (unsigned remaining = 8; remaining != 0; --remaining) {
            output.push_back(static_cast<std::uint8_t>(bits >> ((remaining - 1) * 8)));
        }
    }

    static std::uint64_t word(base::ByteView bytes) {
        if (bytes.size() < 8) {
            throw base::Damaged(base::Damage::cut_short);
        }
        if (bytes.size() > 8) {
            throw base::Damaged(base::Damage::trailing_bytes);
        }
        std::uint64_t result = 0;
        for (const auto byte : bytes) {
            result = (result << 8U) | byte;
        }
        return result;
    }

    static void exact(base::ByteView bytes, base::ByteCount count) {
        const auto size = base::NumberAccess::raw(count);
        if (bytes.size() < size) {
            throw base::Damaged(base::Damage::cut_short);
        }
        if (bytes.size() > size) {
            throw base::Damaged(base::Damage::trailing_bytes);
        }
    }

  public:
    static base::Bytes encode(const Value &value) {
        base::Bytes result;
        switch (value.kind()) {
        case core::ValueKind::text: {
            result.push_back(static_cast<std::uint8_t>(Kind::text));
            base::append(result, base::view_of(value.as_string()));
            break;
        }
        case core::ValueKind::integer: {
            result.push_back(static_cast<std::uint8_t>(Kind::integer));
            word(result,
                 std::bit_cast<std::uint64_t>(core::NumericCodec::to_external(value.as_integer())));
            break;
        }
        case core::ValueKind::real: {
            result.push_back(static_cast<std::uint8_t>(Kind::real));
            word(result, std::bit_cast<std::uint64_t>(value.as_real()));
            break;
        }
        case core::ValueKind::bigint: {
            result.push_back(static_cast<std::uint8_t>(Kind::bigint));
            result.push_back(value.as_bigint().sign() == bigint::Sign::negative ? 1 : 0);
            base::append(result, value.as_bigint().stored_magnitude());
            break;
        }
        case core::ValueKind::boolean: {
            result = {static_cast<std::uint8_t>(Kind::boolean),
                      static_cast<std::uint8_t>(value.as_boolean())};
            break;
        }
        case core::ValueKind::null: {
            result.push_back(static_cast<std::uint8_t>(Kind::null));
            break;
        }
        case core::ValueKind::reference: {
            result = {static_cast<std::uint8_t>(Kind::reference),
                      static_cast<std::uint8_t>(value.as_reference().has_value())};
            if (value.as_reference()) {
                base::append(result, value.as_reference()->bytes());
            }
            break;
        }
        case core::ValueKind::bytes: {
            result.push_back(static_cast<std::uint8_t>(Kind::bytes));
            base::append(result, value.as_bytes());
            break;
        }
        }
        return result;
    }

    static Value decode(base::ByteView bytes) {
        if (bytes.empty()) {
            throw base::Damaged(base::Damage::cut_short);
        }
        const auto kind = static_cast<Kind>(bytes.front());
        bytes = bytes.subspan(1);
        switch (kind) {
        case Kind::text: {
            typename Traits::text_type text;
            if (!bytes.empty()) {
                text.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            }
            return Value::string(std::move(text));
        }
        case Kind::integer: {
            return Value::integer(
                core::NumericCodec::integer(std::bit_cast<std::int64_t>(word(bytes))));
        }
        case Kind::real: {
            return Value::real(std::bit_cast<double>(word(bytes)));
        }
        case Kind::bigint: {
            if (bytes.empty()) {
                throw base::Damaged(base::Damage::cut_short);
            }
            const auto negative = bytes.front();
            const auto magnitude = bytes.subspan(1);
            if (negative > 1 || (!magnitude.empty() && magnitude.front() == 0) ||
                (negative && magnitude.empty())) {
                throw base::Damaged(base::Damage::not_canonical);
            }
            return Value::bigint(Traits::bigint_type::from_stored_magnitude(
                negative ? bigint::Sign::negative : bigint::Sign::non_negative, magnitude));
        }
        case Kind::boolean: {
            exact(bytes, base::ByteCount::bytes(1));
            if (bytes.front() > 1) {
                throw base::Damaged(base::Damage::invalid_value);
            }
            return Value::boolean(bytes.front() != 0);
        }
        case Kind::null: {
            exact(bytes, base::ByteCount::bytes(0));
            return Value::null();
        }
        case Kind::reference: {
            if (bytes.empty()) {
                throw base::Damaged(base::Damage::cut_short);
            }
            const auto present = bytes.front();
            bytes = bytes.subspan(1);
            if (present == 0) {
                exact(bytes, base::ByteCount::bytes(0));
                return Value::null_reference();
            }
            if (present != 1) {
                throw base::Damaged(base::Damage::invalid_value);
            }
            typename Traits::uuid_type::Bytes id{};
            exact(bytes, base::ByteCount::bytes(id.size()));
            std::copy(bytes.begin(), bytes.end(), id.begin());
            return Value::reference(Traits::uuid_type::from_bytes(id));
        }
        case Kind::bytes: {
            return Value::bytes(base::Bytes(bytes.begin(), bytes.end()));
        }
        }
        throw base::Damaged(base::Damage::unknown_kind);
    }
};

// One explicit bridge between Core's semantic key and the ordered tuple API.
template <class Traits = core::FoundationTraits> struct KeyCodec {
    using Key = core::BasicKey<Traits>;

    static void append(key_encoding::KeyWriter &writer, const Key &key) {
        switch (key.kind()) {
        case core::KeyKind::none: {
            writer.none();
            break;
        }
        case core::KeyKind::boolean: {
            writer.boolean(key.as_flag());
            break;
        }
        case core::KeyKind::integer: {
            if (key.is_large_integer()) {
                const auto &integer = key.as_large_integer();
                writer.integer(integer.sign() == bigint::Sign::negative
                                   ? key_encoding::Sign::negative
                                   : key_encoding::Sign::non_negative,
                               integer.magnitude());
            } else {
                writer.integer(key_encoding::SignedInteger64::from_native(
                    core::NumericCodec::to_external(*key.as_index())));
            }
            break;
        }
        case core::KeyKind::real: {
            writer.real(key.as_real());
            break;
        }
        case core::KeyKind::text: {
            writer.text(key.as_text());
            break;
        }
        }
    }

    static Key decode(const key_encoding::Part &part) {
        switch (part.kind) {
        case key_encoding::PartKind::none: {
            return Key::none();
        }
        case key_encoding::PartKind::boolean: {
            return Key::flag(std::get<bool>(part.value));
        }
        case key_encoding::PartKind::integer: {
            const auto &integer = std::get<key_encoding::IntegerPart>(part.value);
            return Key::integer(Traits::bigint_type::from_magnitude(
                integer.sign == key_encoding::Sign::negative ? bigint::Sign::negative
                                                             : bigint::Sign::non_negative,
                integer.magnitude));
        }
        case key_encoding::PartKind::real: {
            return Key::real(std::get<double>(part.value));
        }
        case key_encoding::PartKind::text: {
            return Key::text(std::get<std::string>(part.value));
        }
        default: {
            throw base::Damaged(base::Damage::unknown_kind);
        }
        }
    }
};

} // namespace gyldan::engine
