#pragma once

#include <memory>
#include <gyldan/engine/database.h>
#include <gyldan/generations/generations.h>

namespace engine_consumer {
struct HeapUnits {
    using Provider = gyldan::generations::GenerationStore<gyldan::generations::HeapSegments>;
    using Storage = gyldan::engine::UnitStorage<Provider>;

    Storage make(const gyldan::core::Uuid &) const {
        return Storage(std::make_shared<Provider>(gyldan::generations::SegmentSize::smallest()));
    }
};

using Database = gyldan::engine::BasicDatabase<HeapUnits>;
gyldan::core::Uuid database_id();
bool codec_round_trip(const gyldan::core::Value &value);
} // namespace engine_consumer
