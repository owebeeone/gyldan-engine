#include "world.h"
#include <gyldan/engine/value_codec.h>

namespace engine_consumer {
gyldan::core::Uuid database_id() {
    return gyldan::core::Uuid::parse("00000000-0000-4000-8000-000000000500");
}

bool codec_round_trip(const gyldan::core::Value &value) {
    const auto bytes = gyldan::engine::ValueCodec<>::encode(value);
    return gyldan::engine::ValueCodec<>::decode(bytes) == value;
}
} // namespace engine_consumer
