#pragma once
#include <gyldan/engine/read_index_build.h>

namespace gyldan::engine::read_index {
// Replacement for include/gyldan/engine/read_index_default.h, selected when
// GYLDAN_ENGINE_READ_INDEX is off. No layer is stamped, so every read takes
// the direct path.
inline constexpr Build read_index_build = Build::without_index;
inline constexpr Switch read_index_default = Switch::off;
} // namespace gyldan::engine::read_index
