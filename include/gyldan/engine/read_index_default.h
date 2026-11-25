#pragma once
#include <gyldan/engine/read_index_build.h>

namespace gyldan::engine::read_index {
// The read index is built in and on. This configuration header is the only
// place the choice is made. A build configured with GYLDAN_ENGINE_READ_INDEX
// off puts cmake/read-index-off first on the include path, which replaces this
// header with one that builds the engine without the index.
inline constexpr Build read_index_build = Build::with_index;
inline constexpr Switch read_index_default = Switch::on;

// What the build does where a layer would be stamped: here, issue the stamp.
struct StampIssue {
    template <class Issue> static auto stamp(Issue &&issue) {
        return issue();
    }
};
} // namespace gyldan::engine::read_index
