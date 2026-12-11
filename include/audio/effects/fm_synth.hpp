#pragma once

#include "audio/effects/stereo.hpp"
#include "defs.hpp"

#include <array>
#include <cstdint>

namespace audiox::effects {

struct FmSynthVoice {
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
    float carrierPhase{};
    float modPhase{};
    float env{};
    float modEnv{};
    float lastMod{};
    float velGain{1.0f};
    float panL{0.7071f};
    float panR{0.7071f};
};

struct FmSynthState {
    static constexpr uint32_t kMaxVoices = 12;
    std::array<FmSynthVoice, kMaxVoices> voices{};
    uint32_t noteSeq{};
    bool sustainPedal{};
    uint16_t edo{12};
    float pitchBendSemis{};
};

void resetFmSynth(FmSynthState *state);
bool fmSynthHasPendingAudio(const FmSynthState &state, float threshold = 1.0e-12f);
void fmSynthSetEdo(FmSynthState *state, uint16_t edo);
void fmSynthMidiEvent(FmSynthState *state, uint8_t status, uint8_t data0, uint8_t data1);

// params: [0]=gain [0,4]=0.7, [1]=ratio [0.5,12]=2.0,
//         [2]=fm_depth [0,8]=2.4, [3]=feedback [0,1]=0.15,
//         [4]=mod_decay_ms [10,4000]=420, [5]=attack_ms [1,2000]=4,
//         [6]=decay_ms [5,4000]=650, [7]=sustain [0,1]=0.35,
//         [8]=release_ms [5,5000]=250
void processFmSynth(const StereoIo &io, uint32_t frames, const float *params, FmSynthState *state);

} // namespace audiox::effects
