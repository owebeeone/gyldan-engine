#pragma once
#include <string_view>

namespace gyldan::engine::migration {
// Receipt writes must go through migration replay validation.
inline constexpr std::string_view applied_store_property = "migration_applied";
} // namespace gyldan::engine::migration
