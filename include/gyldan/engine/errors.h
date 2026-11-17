#pragma once

#include <string>
#include <gyldan/base/byte_quantity.h>
#include <gyldan/core/errors.h>

namespace gyldan::engine {

// Counts refer to the encoded value-cell payload, after model encoding and
// before UnitStorage's length framing. The limit accounts for that framing
// and the provider's advertised uniform allocation overhead deductions.
class ValueTooLarge : public core::ValueError {
    base::ByteCount requested_;
    base::ByteCount limit_;
    std::string message_;

  public:
    ValueTooLarge(base::ByteCount requested, base::ByteCount limit)
        : core::ValueError(core::ValueFault::value_too_large), requested_(requested), limit_(limit),
          message_("Encoded value needs " + std::to_string(base::NumberAccess::raw(requested)) +
                   " stored bytes; configured storage payload limit is " +
                   std::to_string(base::NumberAccess::raw(limit)) + " bytes") {}

    base::ByteCount requested_stored_bytes() const noexcept {
        return requested_;
    }

    base::ByteCount payload_limit() const noexcept {
        return limit_;
    }

    const char *what() const noexcept override {
        return message_.c_str();
    }
};

} // namespace gyldan::engine
