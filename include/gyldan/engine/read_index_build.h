// The two build-time choices for the read index (ENG-48). A build names one
// through read_index_default.h, which the include path selects.
#pragma once

namespace gyldan::engine::read_index {
// Whether the engine is built with the read index at all.
enum class Build { with_index, without_index };

// Whether an open database's index serves reads. Tests and benchmarks may
// switch one database's index at run time.
enum class Switch { on, off };
} // namespace gyldan::engine::read_index
