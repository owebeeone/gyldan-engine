#pragma once
#include <gyldan/engine/storage.h>

namespace gyldan::engine {
// A native working copy uses one storage implementation for every tree layout.
template <class Base> using ConfiguredUnitStorage = UnitStorage<Base>;
} // namespace gyldan::engine
