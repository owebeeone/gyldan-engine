// Traverse recorded Begin and birth anchors at each receiver occurrence.
#pragma once
#include <gyldan/engine/capture/graph.h>

namespace gyldan::engine::capture {
using EventKey = std::pair<core::Uuid, core::ChangeNumber>;

struct TemporalStep {
    core::LayerChange source;
    core::Version before;
    core::Version after;
    bool first;
};

template <class Evidence, class Checkpoint>
std::vector<TemporalStep> temporal_steps(const core::Version &endpoint, Evidence evidence,
                                         Checkpoint checkpoint, TraversalWork *work = nullptr) {
    using Node = std::size_t;
    using Links = std::vector<std::pair<core::HandleMode, Node>>;
    using NodeKey = std::pair<EventKey, Links>;
    std::vector<NodeKey> nodes;
    std::map<NodeKey, Node> interned;
    const auto node = [&](core::LayerChange point, Links links) {
        const NodeKey key{{point.handle, point.change}, std::move(links)};
        const auto [found, fresh] = interned.emplace(key, nodes.size());
        if (fresh) {
            nodes.push_back(key);
        }
        return found->second;
    };
    const auto import = [&](const core::Version &graph) {
        std::vector<Node> built;
        for (std::size_t i = 0; i < graph.graph().nodes.size(); ++i) {
            Links links;
            for (const auto &edge : graph.graph().nodes[i].links) {
                links.emplace_back(static_cast<core::HandleMode>(edge.mode),
                                   built.at(static_cast<std::size_t>(edge.target)));
            }
            built.push_back(node(graph.layer(i), std::move(links)));
        }
        return built.back();
    };
    const auto export_graph = [&](Node root) {
        core::VersionBuilder builder;
        std::map<Node, std::size_t> built;
        const auto visit = [&](const auto &self, Node id) -> std::size_t {
            if (const auto found = built.find(id); found != built.end()) {
                return found->second;
            }
            std::vector<core::VersionBuilder::Edge> links;
            for (const auto &[mode, parent] : nodes.at(id).second) {
                links.emplace_back(mode, self(self, parent));
            }
            const auto &point = nodes.at(id).first;
            const auto result = builder.node({point.first, point.second}, links);
            built.emplace(id, result);
            return result;
        };
        return builder.finish(visit(visit, root));
    };
    const auto limit = import(endpoint);
    std::map<EventKey, Node> publications;
    std::map<EventKey, Frontier> observations;
    const auto publication = [&](EventKey point) {
        const auto found = publications.find(point);
        if (found != publications.end()) {
            return found->second;
        }
        const auto result = import(checkpoint(core::LayerChange{point.first, point.second}));
        publications.emplace(point, result);
        return result;
    };
    std::map<std::pair<Node, Node>, bool> compared;
    const auto within = [&](const auto &self, Node lower, Node upper) -> bool {
        if (lower == upper) {
            return true;
        }
        const auto key = std::pair{lower, upper};
        if (const auto found = compared.find(key); found != compared.end()) {
            return found->second;
        }
        const auto a = nodes.at(lower), b = nodes.at(upper);
        bool result = a.first.first == b.first.first && a.first.second <= b.first.second &&
                      a.second.size() == b.second.size();
        for (std::size_t i = 0; result && i < a.second.size(); ++i) {
            result = a.second[i].first == b.second[i].first &&
                     (a.second[i].first != core::HandleMode::cow ||
                      a.second[i].second == b.second[i].second) &&
                     self(self, a.second[i].second, b.second[i].second);
        }
        compared.emplace(key, result);
        return result;
    };
    std::map<Node, Node> beginnings;
    const auto begin = [&](const auto &self, Node id) -> Node {
        if (const auto found = beginnings.find(id); found != beginnings.end()) {
            return found->second;
        }
        const auto original = nodes.at(id);
        Links links;
        for (const auto &[mode, parent] : original.second) {
            links.emplace_back(mode, self(self, parent));
        }
        const auto result =
            node({original.first.first, core::ChangeNumber::before_first()}, std::move(links));
        beginnings.emplace(id, result);
        return result;
    };
    auto current = begin(begin, limit);
    Frontier bounds, consumed;
    for (const auto &point : endpoint.layers()) {
        observe(bounds, point);
        consumed.try_emplace(point.handle, core::ChangeNumber::before_first());
    }

    struct Position {
        std::optional<EventKey> event;
        std::map<std::size_t, Node> blocked;
    };

    std::vector<TemporalStep> result;
    auto before = export_graph(current);
    while (current != limit) {
        std::map<std::pair<Node, Node>, Position> positions;
        std::vector<EventKey> candidates;
        std::set<EventKey> seen;
        const auto available = [&](const auto &self, Node view, Node target) -> void {
            const auto key = std::pair{view, target};
            if (positions.contains(key)) {
                return;
            }
            if (view == target) {
                positions.emplace(key, Position{});
                return;
            }
            const auto here = nodes.at(view), there = nodes.at(target);
            std::optional<EventKey> event;
            if (here.first.second < there.first.second) {
                event = EventKey{here.first.first, here.first.second.next()};
            }
            auto anchors = event ? nodes.at(publication(*event)).second : there.second;
            if (here.first.second == core::ChangeNumber::before_first()) {
                const auto birth = nodes.at(publication(here.first)).second;
                if (birth.size() != here.second.size()) {
                    throw base::Damaged(base::Damage::inconsistent);
                }
                for (std::size_t i = 0; i < birth.size(); ++i) {
                    if (!within(within, birth[i].second, here.second[i].second)) {
                        anchors = birth;
                        event.reset();
                        break;
                    }
                }
            }
            if (anchors.size() != here.second.size()) {
                throw base::Damaged(base::Damage::inconsistent);
            }
            Position position;
            for (std::size_t i = 0; i < anchors.size(); ++i) {
                if (!within(within, anchors[i].second, here.second[i].second)) {
                    position.blocked.emplace(i, anchors[i].second);
                }
            }
            if (position.blocked.empty()) {
                position.event = event;
            }
            positions.emplace(key, position);
            if (position.event && seen.insert(*position.event).second) {
                candidates.push_back(*position.event);
            }
            for (const auto &[edge, bound] : position.blocked) {
                self(self, here.second[edge].second, bound);
            }
        };
        available(available, current, limit);
        std::optional<EventKey> selected;
        for (const auto &candidate : candidates) {
            if (candidate.second <= consumed.at(candidate.first)) {
                selected = candidate;
                break;
            }
            if (candidate.second != consumed.at(candidate.first).next()) {
                continue;
            }
            const auto [found, fresh] = observations.try_emplace(candidate);
            if (fresh) {
                if (work) {
                    ++work->admissions;
                }
                found->second = evidence(core::LayerChange{candidate.first, candidate.second});
            }
            const bool ready = std::ranges::all_of(found->second, [&](const auto &dependency) {
                const auto bound = bounds.find(dependency.first);
                return dependency.first == candidate.first || bound == bounds.end() ||
                       consumed.at(dependency.first) >= std::min(bound->second, dependency.second);
            });
            if (ready) {
                selected = candidate;
                break;
            }
        }
        if (!selected) {
            throw base::Damaged(base::Damage::inconsistent, "captured history anchors");
        }
        std::map<std::pair<Node, Node>, Node> updated;
        const auto advance = [&](const auto &self, Node view, Node target) -> Node {
            const auto key = std::pair{view, target};
            if (const auto found = updated.find(key); found != updated.end()) {
                return found->second;
            }
            const auto position = positions.at(key);
            auto here = nodes.at(view);
            if (position.event == selected) {
                here.first = *selected;
            } else {
                for (const auto &[edge, bound] : position.blocked) {
                    here.second[edge].second = self(self, here.second[edge].second, bound);
                }
            }
            const auto advanced =
                node({here.first.first, here.first.second}, std::move(here.second));
            updated.emplace(key, advanced);
            return advanced;
        };
        current = advance(advance, current, limit);
        auto after = export_graph(current);
        const bool first = consumed.at(selected->first) < selected->second;
        consumed.at(selected->first) = std::max(consumed.at(selected->first), selected->second);
        result.push_back({{selected->first, selected->second}, before, after, first});
        before = std::move(after);
    }
    return result;
}
} // namespace gyldan::engine::capture
