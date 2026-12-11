#pragma once

#include "audio/effects/stereo.hpp"
#include "defs.hpp"

#include <array>
#include <cstdint>

namespace audiox::effects {

enum PrimitiveWaveform : uint8_t {
    PRIM_WAVE_SINE = 0,
    PRIM_WAVE_TRIANGLE = 1,
    PRIM_WAVE_SAW = 2,
    PRIM_WAVE_SUPERSAW = 3,
    PRIM_WAVE_SQUARE = 4,
    PRIM_WAVE_PULSE = 5,
};

struct PrimitiveSynthVoice {
    static constexpr uint32_t kSupersawVoices = 7;
    enum EnvStage : uint8_t {
        ENV_OFF = 0,
        ENV_ATTACK = 1,
        ENV_DECAY = 2,
        ENV_SUSTAIN = 3,
        ENV_RELEASE = 4,
    };

    bool active{};
    bool released{};
    bool sustained{};
    bool needsTrigger{};
    uint8_t note{};
    uint8_t velocity{};
    uint16_t edo{12};
    EnvStage stage{ENV_OFF};
    uint32_t age{};
    float env{};
    float velGain{1.0f};
    float panL{0.7071f};
    float panR{0.7071f};
    float svfLowL{};
    float svfBandL{};
    float svfLowR{};
    float svfBandR{};
    std::array<float, kSupersawVoices> phases{};
};

struct PrimitiveSynthState {
    static constexpr uint32_t kMaxVoices = 12;
    std::array<PrimitiveSynthVoice, kMaxVoices> voices{};
    uint32_t rngState{0x2468ace1u};
    uint32_t noteSeq{};
    bool sustainPedal{};
    uint16_t edo{12};
    float pitchBendSemis{};
};

void resetPrimitiveSynth(PrimitiveSynthState *state);
bool primitiveSynthHasPendingAudio(const PrimitiveSynthState &state, float threshold = 1.0e-12f);
void primitiveSynthSetEdo(PrimitiveSynthState *state, uint16_t edo);
void primitiveSynthMidiEvent(PrimitiveSynthState *state, uint8_t status, uint8_t data0, uint8_t data1);

// params: [0]=gain [0,4]=0.7, [1]=waveform [0,5]=2 (Saw),
//         [2]=detune [0,1]=0.35, [3]=attack_ms [1,2000]=8,
//         [4]=decay_ms [5,4000]=220, [5]=sustain [0,1]=0.65,
//         [6]=release_ms [5,5000]=180, [7]=cutoff_hz [120,18000]=8500,
//         [8]=resonance [0,0.90]=0.15
void processPrimitiveSynth(const StereoIo &io, uint32_t frames, const float *params,
                           PrimitiveSynthState *state);

} // namespace audiox::effects
