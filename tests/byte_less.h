#pragma once
#include <algorithm>
#include <cstddef>

namespace engine_test {
// Keep the independent oracle's byte ordering explicit. GCC 14's optimized
// vector spaceship implementation can diagnose an impossible memcmp bound.
struct ByteLess {
    template <class Bytes> bool operator()(const Bytes &left, const Bytes &right) const noexcept {
        const auto common = std::min(left.size(), right.size());
        for (std::size_t at = 0; at < common; ++at) {
            if (left[at] < right[at]) {
                return true;
            }
            if (right[at] < left[at]) {
                return false;
            }
        }
        return left.size() < right.size();
    }
};
} // namespace engine_test
