// Merge distinct source streams against their recorded causal observations.
#pragma once
#include <gyldan/engine/capture/graph.h>
#include <limits>

namespace gyldan::engine::capture {
using EventKey = std::pair<core::Uuid, core::ChangeNumber>;
using TemporalRanks = std::map<EventKey, std::size_t>;

template <class Evidence, class Anchor>
TemporalRanks temporal_ranks(const core::Version &version, Evidence evidence, Anchor anchor,
                             TraversalWork *work = nullptr) {
    struct Stream {
        core::ChangeNumber limit;
        core::ChangeNumber applied = core::ChangeNumber::before_first();
        std::optional<Frontier> pending;
        std::size_t precedence = 0;
    };

    std::map<core::Uuid, Stream> streams;
    for (const auto &coordinate : version.layers()) {
        const auto [it, fresh] =
            streams.emplace(coordinate.handle,
                            Stream{coordinate.change, core::ChangeNumber::before_first(), {}, 0});
        if (!fresh) {
            it->second.limit = std::max(it->second.limit, coordinate.change);
        }
    }
    std::map<EventKey, Frontier> requirements;
    for (const auto &[id, stream] : streams) {
        for (auto change = core::ChangeNumber::before_first(); change < stream.limit;) {
            change = change.next();
            const core::LayerChange publication{id, change};
            if (work) {
                ++work->admissions;
            }
            const auto observed = evidence(publication);
            observe(requirements[{id, change}], observed);
            const auto captured = anchor(publication);
            // A Begin checkpoint is also a boundary on later changes of its
            // live ancestors. Keep the transaction before the first ancestor
            // change beyond that boundary, including on repeated branches.
            for (const auto index : live_nodes(captured)) {
                const auto prior = captured.layer(index);
                const auto source = streams.find(prior.handle);
                const auto reached = observed.find(prior.handle);
                const auto boundary = reached == observed.end()
                                          ? prior.change : std::max(prior.change, reached->second);
                if (prior.handle != id && source != streams.end() &&
                    boundary < source->second.limit) {
                    observe(requirements[{prior.handle, boundary.next()}], publication);
                }
            }
        }
    }
    TemporalRanks ranks;
    for (;;) {
        auto selected = streams.end();
        bool unfinished = false;
        for (auto it = streams.begin(); it != streams.end(); ++it) {
            auto &[id, stream] = *it;
            if (stream.applied == stream.limit) {
                continue;
            }
            unfinished = true;
            const auto next = stream.applied.next();
            if (!stream.pending) {
                stream.pending = requirements.at({id, next});
                const auto &layers = version.layers();
                const auto first = std::ranges::find_if(layers, [&](const auto &layer) {
                    return layer.handle == id && layer.change >= next;
                });
                stream.precedence = static_cast<std::size_t>(first - layers.begin());
            }
            const auto ready = std::ranges::all_of(*stream.pending, [&](const auto &bound) {
                const auto dependency = streams.find(bound.first);
                return dependency == streams.end() ||
                       dependency->second.applied >=
                           std::min(bound.second, dependency->second.limit);
            });
            if (ready &&
                (selected == streams.end() || stream.precedence < selected->second.precedence)) {
                selected = it;
            }
        }
        if (!unfinished) {
            return ranks;
        }
        if (selected == streams.end()) {
            throw base::Damaged(base::Damage::inconsistent, "cyclic publication observations");
        }
        auto &[id, stream] = *selected;
        stream.applied = stream.applied.next();
        stream.pending.reset();
        ranks.emplace(EventKey{id, stream.applied}, ranks.size());
    }
}

inline core::Version prefix(const core::Version &graph, const Frontier &limits) {
    core::VersionBuilder builder;
    std::vector<std::size_t> built;
    for (std::size_t index = 0; index < graph.graph().nodes.size(); ++index) {
        const auto &node = graph.graph().nodes[index];
        auto point = graph.layer(index);
        point.change = std::min(point.change, limits.at(point.handle));
        std::vector<core::VersionBuilder::Edge> parents;
        for (const auto &edge : node.links) {
            parents.emplace_back(static_cast<core::HandleMode>(edge.mode),
                                 built.at(static_cast<std::size_t>(edge.target)));
        }
        built.push_back(builder.node(point, parents));
    }
    return builder.finish(built.back());
}
} // namespace gyldan::engine::capture
