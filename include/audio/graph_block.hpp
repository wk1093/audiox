#pragma once

#include <cmath>
#include <cstdint>
#include "audio/effects/slot.hpp"

namespace audiox::graph {

constexpr unsigned kGraphNodes = 64;
constexpr unsigned kGraphChannels = 16;
struct BlockNode {
    float **inputs{};
    float **outputs{};
    float *inputStorage[kGraphChannels]{};
    float *outputStorage[kGraphChannels]{};
    uint8_t *contributions{};
    uint16_t *silentChannels{};
    audiox::effects::SlotParams params{};
    void *states[kGraphChannels]{};
    const void *plan{};
    float gain{};
    float instrumentGain{1.0f};
    uint8_t channels{}, outputChannels{};
    bool effect{}, plugin{}, blocked{};
};
struct Block {
    BlockNode nodes[kGraphNodes]{};
    float *silence{};
    uint64_t *processedChannels{};
    void *pluginContext{};
    void (*processPlugin)(void *, uint32_t){};
};
struct BlockRoute {
    uint32_t src{}, dst{}, srcChannel{}, dstChannel{};
};

// Built-in synths sum their generated signal with dry input; plugins expose only their combined output.
inline void scaleInstrumentOutput(float *out, const float *dry, uint32_t frames, float gain) {
    if (gain == 1.0f) return;
    for (uint32_t i = 0; i < frames; ++i) {
        const float input = dry && std::isfinite(dry[i]) ? dry[i] : 0.0f;
        out[i] = gain == 0.0f ? input : input + (out[i] - input) * gain;
    }
}

} // namespace audiox::graph
