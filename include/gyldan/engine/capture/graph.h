// Operations on canonical captures. Each reachable node is visited once,
// including when several direct links share a captured subview.
#pragma once
#include <gyldan/core/identities.h>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <set>
#include <map>

namespace gyldan::engine::capture {
// Keep all occurrence coordinates in the canonical graph. Materialize a standalone
// projection only when a caller requests its complete Version.
class Subview {
    struct Projection {
        core::Version graph;
        std::size_t index;
        std::once_flag ready;
        std::optional<core::Version> result;

        Projection(core::Version v, std::size_t i) : graph(std::move(v)), index(i) {}
    };

    std::optional<core::Version> root_;
    std::shared_ptr<Projection> source_;

  public:
    Subview() = default;

    Subview(core::Version v) : root_(std::move(v)) {}

    Subview(core::Version v, std::size_t index) {
        if (index + 1 == v.graph().nodes.size()) {
            root_ = std::move(v);
        } else {
            source_ = std::make_shared<Projection>(std::move(v), index);
        }
    }

    bool has_value() const {
        return root_ || source_;
    }

    explicit operator bool() const {
        return has_value();
    }

    const core::Version &graph() const {
        return root_ ? *root_ : source_->graph;
    }

    std::size_t index() const {
        return root_ ? root_->graph().nodes.size() - 1 : source_->index;
    }

    const core::Version &operator*() const {
        if (root_) {
            return *root_;
        }
        std::call_once(source_->ready,
                       [&] { source_->result = source_->graph.subview(source_->index); });
        return *source_->result;
    }

    const core::Version *operator->() const {
        return &**this;
    }
};

struct TraversalWork {
    std::size_t nodes = 0, links = 0, local_slots = 0, admissions = 0;
};

struct LivePublication {
    core::ChangeNumber change;
    const std::vector<core::ParentLink> &links;
};

template <class Lookup>
core::Version live_graph(core::Uuid root, Lookup lookup, std::set<core::Uuid> &live,
                         TraversalWork *work = nullptr) {
    core::VersionBuilder builder;
    std::map<core::Uuid, std::size_t> completed;
    std::unordered_map<core::Version, std::size_t> frozen;
    const auto visit = [&](const auto &self, core::Uuid id) -> std::size_t {
        if (const auto known = completed.find(id); known != completed.end()) {
            return known->second;
        }
        if (!live.insert(id).second) {
            throw core::StateError(core::StateFault::migration_scan_incomplete);
        }
        const auto publication = lookup(id);
        if (work) {
            ++work->nodes;
        }
        std::vector<core::VersionBuilder::Edge> parents;
        for (const auto &edge : publication.links) {
            if (work) {
                ++work->links;
            }
            std::size_t target;
            if (edge.mode == core::HandleMode::cow) {
                auto [it, added] = frozen.try_emplace(edge.capture, 0);
                if (added) {
                    it->second = builder.import_version(edge.capture);
                }
                target = it->second;
            } else {
                target = self(self, edge.parent);
            }
            parents.emplace_back(edge.mode, target);
        }
        const auto index = builder.node({id, publication.change}, parents);
        completed.emplace(id, index);
        return index;
    };
    return builder.finish(visit(visit, root));
}

inline std::vector<std::size_t> precedence(const core::Version &version, std::size_t root) {
    const auto &nodes = version.graph().nodes;
    std::vector<bool> visited(nodes.size());
    std::vector<std::size_t> order, pending{root};
    while (!pending.empty()) {
        const auto index = pending.back();
        pending.pop_back();
        if (visited[index]) {
            continue;
        }
        visited[index] = true;
        order.push_back(index);
        const auto &links = nodes[index].links;
        for (auto it = links.rbegin(); it != links.rend(); ++it) {
            pending.push_back(static_cast<std::size_t>(it->target));
        }
    }
    return order;
}

inline std::vector<std::size_t> precedence(const core::Version &version) {
    return precedence(version, version.graph().nodes.size() - 1);
}

using Frontier = std::map<core::Uuid, core::ChangeNumber>;

inline void observe(Frontier &frontier, core::LayerChange coordinate) {
    const auto [it, inserted] = frontier.emplace(coordinate.handle, coordinate.change);
    if (!inserted && it->second < coordinate.change) {
        it->second = coordinate.change;
    }
}

inline void observe(Frontier &frontier, const Frontier &other) {
    for (const auto &[handle, change] : other) {
        observe(frontier, {handle, change});
    }
}

inline std::vector<std::size_t> live_nodes(const core::Version &version) {
    const auto &nodes = version.graph().nodes;
    std::vector<std::size_t> order, pending{nodes.size() - 1};
    std::set<std::size_t> seen;
    while (!pending.empty()) {
        const auto index = pending.back();
        pending.pop_back();
        if (!seen.insert(index).second) {
            continue;
        }
        order.push_back(index);
        for (auto it = nodes[index].links.rbegin(); it != nodes[index].links.rend(); ++it) {
            if (it->mode == 0) {
                pending.push_back(static_cast<std::size_t>(it->target));
            }
        }
    }
    return order;
}

// Return one overlay-only witness without expanding other ancestry paths.
inline std::vector<core::Uuid> live_path(const core::Version &graph, std::size_t ancestor) {
    const auto root = graph.graph().nodes.size() - 1;
    std::map<std::size_t, std::size_t> predecessor{{root, root}};
    std::vector<std::size_t> queue{root};
    for (std::size_t i = 0; i < queue.size() && !predecessor.contains(ancestor); ++i) {
        const auto index = queue[i];
        for (const auto &link : graph.graph().nodes[index].links) {
            const auto target = static_cast<std::size_t>(link.target);
            if (link.mode == 0 && predecessor.emplace(target, index).second) {
                queue.push_back(target);
            }
        }
    }
    std::vector<core::Uuid> path;
    if (predecessor.contains(ancestor)) {
        for (auto i = ancestor;; i = predecessor.at(i)) {
            path.push_back(graph.layer(i).handle);
            if (i == root) {
                break;
            }
        }
        std::ranges::reverse(path);
    }
    return path;
}

inline std::string path_text(const std::vector<core::Uuid> &path) {
    std::string text;
    for (auto id : path) {
        if (!text.empty()) {
            text += " -> ";
        }
        text += id.text();
    }
    return text;
}

// Build original and substituted coordinates together so a COW edge always
// selects its untouched target, including where a live path also reaches it.
inline core::Version replace_live(const core::Version &graph, const core::Version &replacement,
                                  bool zero_descendants = false) {
    core::VersionBuilder builder;
    const auto substitute = builder.import_version(replacement);
    std::vector<std::size_t> original, updated;
    for (std::size_t index = 0; index < graph.graph().nodes.size(); ++index) {
        auto point = graph.layer(index);
        std::vector<core::VersionBuilder::Edge> before, after;
        for (const auto &edge : graph.graph().nodes[index].links) {
            const auto target = static_cast<std::size_t>(edge.target);
            const auto mode = static_cast<core::HandleMode>(edge.mode);
            before.emplace_back(mode, original[target]);
            after.emplace_back(mode,
                               mode == core::HandleMode::cow ? original[target] : updated[target]);
        }
        original.push_back(builder.node(point, before));
        if (point.handle == replacement.layers().front().handle) {
            updated.push_back(substitute);
        } else if (before == after) {
            updated.push_back(original.back());
        } else {
            if (zero_descendants) {
                point.change = core::ChangeNumber::before_first();
            }
            updated.push_back(builder.node(point, after));
        }
    }
    return builder.finish(updated.back());
}

// Detached conversion may need an older observed source inside a frozen
// branch. The caller proves the selected occurrence and its lower bound.
inline core::Version replace_occurrence(const core::Version &graph, std::size_t selected,
                                        const core::Version &replacement, bool zero_descendants) {
    core::VersionBuilder builder;
    const auto substitute = builder.import_version(replacement);
    std::vector<std::size_t> result;
    std::vector<bool> changed;
    for (std::size_t index = 0; index < graph.graph().nodes.size(); ++index) {
        auto point = graph.layer(index);
        bool affected = index == selected;
        std::vector<core::VersionBuilder::Edge> links;
        for (const auto &edge : graph.graph().nodes[index].links) {
            const auto target = static_cast<std::size_t>(edge.target);
            links.emplace_back(static_cast<core::HandleMode>(edge.mode),result[target]);
            affected = affected || changed[target];
        }
        if (index != selected && affected && zero_descendants) { point.change = core::ChangeNumber::before_first(); }
        result.push_back(index == selected ? substitute : builder.node(point,links));
        changed.push_back(affected);
    }
    return builder.finish(result.back());
}

inline bool satisfies(const core::Version &graph, const core::Version &required, bool root_only) {
    std::map<std::pair<std::size_t, std::size_t>, bool> memo;
    const auto matches = [&](const auto &self, std::size_t have, std::size_t need) -> bool {
        const auto key = std::pair{have, need};
        if (const auto known = memo.find(key); known != memo.end()) {
            return known->second;
        }
        const auto a = graph.layer(have), b = required.layer(need);
        const auto &edges = graph.graph().nodes[have].links;
        const auto &target = required.graph().nodes[need].links;
        bool ok = a.handle == b.handle && a.change >= b.change && edges.size() == target.size();
        for (std::size_t i = 0; ok && i < edges.size(); ++i) {
            const auto lhs = static_cast<std::size_t>(edges[i].target);
            const auto rhs = static_cast<std::size_t>(target[i].target);
            ok = edges[i].mode == target[i].mode &&
                 (edges[i].mode == 1 ? graph.subview(lhs) == required.subview(rhs)
                                     : self(self, lhs, rhs));
        }
        memo.emplace(key, ok);
        return ok;
    };
    if (root_only) {
        return matches(matches, graph.graph().nodes.size() - 1, required.graph().nodes.size() - 1);
    }
    for (std::size_t i = 0; i < graph.graph().nodes.size(); ++i) {
        if (matches(matches, i, required.graph().nodes.size() - 1)) {
            return true;
        }
    }
    return false;
}

inline bool at_least(const core::Version &graph, const core::Version &lower) {
    return satisfies(graph, lower, true);
}

inline bool covers(const core::Version &graph, const core::Version &required) {
    return satisfies(graph, required, false);
}

inline core::Version at_change(const core::Version &version, core::ChangeNumber change) {
    const auto root = version.layers().front();
    if (root.change == change) {
        return version;
    }
    std::vector<std::pair<core::HandleMode, core::Version>> parents;
    for (const auto &link : version.graph().nodes.back().links) {
        parents.emplace_back(link.mode == 0 ? core::HandleMode::overlay : core::HandleMode::cow,
                             version.subview(static_cast<std::size_t>(link.target)));
    }
    return core::Version::compose({root.handle, change}, parents);
}
} // namespace gyldan::engine::capture
