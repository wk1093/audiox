#pragma once

#include "audio/effects/stereo.hpp"
#include <cstdint>
#include <memory>
#include <string>

namespace audiox::effects {

struct LooperState {
    enum Mode { Empty, Recording, Playing, Overdubbing, Stopped };
    std::unique_ptr<float[]> buffer;
    uint32_t capacity{}, length{}, position{};
    Mode mode{Empty};
    uint8_t down[16][128]{}, buttons[3]{}, pending[128]{};
    uint32_t pendingCount{};
};

// Allocate and touch recording storage on the worker control thread, never in DSP.
std::shared_ptr<LooperState> createLooper(uint32_t sampleRate, std::string &error);
void resetLooper(LooperState *state);
void looperMidiEvent(LooperState *state, uint8_t status, uint8_t note, uint8_t velocity);
bool looperHasPendingAudio(const LooperState &state);
void processLooper(const StereoIo &io, uint32_t frames, const float *params, LooperState *state);

} // namespace audiox::effects
