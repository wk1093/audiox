#pragma once

#include "audio/context.hpp"

#include <cstring>

namespace audiox::graph {

// Keep direct routes first, then helper paths in saved incoming/outgoing order.
inline uint16_t expandRoutingHelper(AudioGraphState *graph) {
    AudioGraphEdgeInfo compiled[AUDIO_GRAPH_MAX_EDGES]{};
    uint16_t count = 0;
    uint16_t skipped = 0;
    uint32_t visited = 0;
    auto append = [&](const AudioGraphEdgeInfo &edge) {
        if (count < AUDIO_GRAPH_MAX_EDGES) compiled[count++] = edge;
        else if (skipped < UINT16_MAX) ++skipped;
    };
    for (uint16_t i = 0; i < graph->edgeCount; ++i) {
        const auto &edge = graph->edges[i];
        if (!isRoutingHelperId(edge.src) && !isRoutingHelperId(edge.dst)) {
            append(edge);
        }
    }
    bool visiting[AUDIO_GRAPH_MAX_EDGES]{};
    auto follow = [&](auto &&self, const AudioGraphEdgeInfo &incoming) -> void {
        // Chained fan-out can produce exponentially many paths from a small saved graph.
        if (++visited > UINT16_MAX) { skipped = UINT16_MAX; return; }
        for (uint16_t j = 0; j < graph->edgeCount; ++j) {
            const auto &outgoing = graph->edges[j];
            if (strcmp(outgoing.src, incoming.dst) != 0 ||
                incoming.dstChannel != outgoing.srcChannel) continue;
            if (visiting[j]) { if (skipped < UINT16_MAX) ++skipped; continue; }
            AudioGraphEdgeInfo edge{};
            memcpy(edge.src, incoming.src, sizeof(edge.src));
            memcpy(edge.dst, outgoing.dst, sizeof(edge.dst));
            edge.srcChannel = incoming.srcChannel;
            edge.dstChannel = outgoing.dstChannel;
            if (isRoutingHelperId(edge.dst)) {
                if (visited > UINT16_MAX) continue;
                visiting[j] = true;
                self(self, edge);
                visiting[j] = false;
            } else {
                append(edge);
            }
        }
    };
    for (uint16_t i = 0; i < graph->edgeCount; ++i) {
        const auto &incoming = graph->edges[i];
        if (!isRoutingHelperId(incoming.dst) || isRoutingHelperId(incoming.src)) continue;
        visiting[i] = true;
        follow(follow, incoming);
        visiting[i] = false;
    }
    memcpy(graph->edges, compiled, sizeof(compiled));
    graph->edgeCount = count;
    return skipped;
}

} // namespace audiox::graph
