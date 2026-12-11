#pragma once

#include "audio/effects/stereo.hpp"
#include "defs.hpp"

#include <array>
#include <cstdint>

namespace audiox::effects {

struct HarpVoice {
    bool active{};
    bool released{};
    bool sustained{};
    bool needsExcite{};
    uint8_t note{};
    uint8_t velocity{};
    uint16_t edo{12};
    uint32_t age{};
    uint32_t delayLen{};
    uint32_t writePos{};
    float allpassCoeff{};
    float allpassIn{};
    float allpassOut{};
    float prevSample{};
    float dcX1{};
    float dcY1{};
    float envPeak{};
    uint32_t silentRun{};
    float panL{0.7071f};
    float panR{0.7071f};
    std::array<float, 2048> line{};
};

struct HarpState {
    static constexpr uint32_t kMaxVoices = 12;
    std::array<HarpVoice, kMaxVoices> voices{};
    uint32_t rngState{0x12345678u};
    uint32_t noteSeq{};
    bool sustainPedal{};
    uint16_t edo{12};
    float pitchBendSemis{};
    float bodyZ1L{}, bodyZ2L{};
    float bodyZ1R{}, bodyZ2R{};
};

void resetHarp(HarpState *state);
bool harpHasPendingAudio(const HarpState &state, float threshold = 1.0e-12f);
void harpSetEdo(HarpState *state, uint16_t edo);
void harpMidiEvent(HarpState *state, uint8_t status, uint8_t data0, uint8_t data1);

// params: [0]=gain [0,4]=0.8, [1]=decay [0.90,0.999]=0.994,
//         [2]=brightness [0,1]=0.65, [3]=damping [0,1]=0.15,
//         [4]=stereo_width [0,1]=0.5, [5]=body [0,1]=0.25
void processHarp(const StereoIo &io, uint32_t frames, const float *params, HarpState *state);

} // namespace audiox::effects
