#pragma once

#include "defs.hpp"

#include <array>
#include <cstdint>

namespace audiox::effects {

struct DelayState {
    static constexpr uint32_t kMaxDelaySamples = SAMPLE_RATE * 2U;
    static constexpr uint32_t kBufferSize = kMaxDelaySamples + 4U;

    std::array<float, kBufferSize> buffer{};
    uint32_t writeIndex{};
    float smoothedSamples{};
    bool initialized{};
    uint32_t tailCountdown{};
};

void resetDelay(DelayState *state);
bool delayHasPendingAudio(const DelayState &state, float threshold = 1.0e-12f);

// delayMs [0,2000]=250; feedback [0,0.95]=0.35; mix [0,1]=0.5; outputGain [0,4]=1.
// With feedback=0 and mix=1, acts as a pure signal delay without echo.
void processDelay(const float *in,
                  float *out,
                  uint32_t frames,
                  float delayMs,
                  float feedback,
                  float mix,
                  float outputGain,
                  DelayState *state);

} // namespace audiox::effects
