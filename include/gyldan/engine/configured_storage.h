#pragma once
#include <gyldan/engine/storage.h>

namespace gyldan::engine {
// A native working copy uses one storage implementation for every tree layout.
template <class Base, store::Checking Check = store::default_check>
using ConfiguredUnitStorage = UnitStorage<Base, bplus_tree::RuntimeCapacity,
                                          radix_map::RuntimeWidth, Check>;
} // namespace gyldan::engine
