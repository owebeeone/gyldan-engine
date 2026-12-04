// Findings from a read-only comparison of captured receiver and live ancestor schemas.
#pragma once
#include <gyldan/core/identities.h>
#include <gyldan/engine/capture/graph.h>
#include <string>
#include <vector>

namespace gyldan::engine {
struct StructuralConflict {
    core::Uuid receiver;
    core::Uuid ancestor;
    core::Uuid concept_id;
    std::string property;
    core::Uuid receiver_definition;
    core::Uuid ancestor_definition;
    std::vector<core::Uuid> path{};
    std::string receiver_description;
    std::string ancestor_description;
};

struct StructuralAudit {
    std::vector<core::Uuid> scope;
    std::vector<core::Version> captures;
    std::vector<StructuralConflict> conflicts;
    std::vector<core::Uuid> missing;
};

class StructuralConflictError : public core::ValueError {
  public:
    explicit StructuralConflictError(StructuralConflict finding)
        : ValueError(core::ValueFault::migration_conflict), finding_(std::move(finding)),
          message_("migration_conflict: " + capture::path_text(finding_.path) + " " +
                   finding_.concept_id.text() + "." + finding_.property + " " +
                   finding_.receiver_description + " / " + finding_.ancestor_description) {}

    const char *what() const noexcept override {
        return message_.c_str();
    }

    const StructuralConflict &finding() const noexcept {
        return finding_;
    }

  private:
    StructuralConflict finding_;
    std::string message_;
};
} // namespace gyldan::engine
