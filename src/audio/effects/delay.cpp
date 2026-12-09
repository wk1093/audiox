#include "audio/effects/delay.hpp"

#include <algorithm>
#include <cmath>

namespace audiox::effects {

void resetDelay(DelayState *state) {
    if (!state) return;
    state->buffer.fill(0.0f);
    state->writeIndex = 0;
    state->smoothedSamples = 0.0f;
    state->initialized = false;
    state->tailCountdown = 0;
}

bool delayHasPendingAudio(const DelayState &state, float threshold) {
    (void)threshold;
    return state.tailCountdown > 0U;
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processDelay(const float *in,
                  float *out,
                  uint32_t frames,
                  float delayMs,
                  float feedback,
                  float mix,
                  float outputGain,
                  DelayState *state) {
    if (!in || !out || !state) return;

    const float ms = std::isfinite(delayMs) ? std::clamp(delayMs, 0.0f, 2000.0f) : 250.0f;
    const float fb = std::isfinite(feedback) ? std::clamp(feedback, 0.0f, 0.95f) : 0.35f;
    const float wetMix = std::isfinite(mix) ? std::clamp(mix, 0.0f, 1.0f) : 0.5f;
    const float outGain = std::isfinite(outputGain) ? std::clamp(outputGain, 0.0f, 4.0f) : 1.0f;

    const float targetSamples = std::clamp((ms * 0.001f) * static_cast<float>(SAMPLE_RATE),
                                           0.0f, static_cast<float>(DelayState::kMaxDelaySamples));
    if (!state->initialized) {
        state->smoothedSamples = targetSamples;
        state->initialized = true;
    }

    constexpr uint32_t kSize = DelayState::kBufferSize;
    constexpr float kSmoothAlpha = 0.0025f;

    for (uint32_t i = 0; i < frames; ++i) {
        const float raw = in[i];
        const float x = std::isfinite(raw) ? raw : 0.0f;

        state->smoothedSamples += kSmoothAlpha * (targetSamples - state->smoothedSamples);
        if (std::fabs(targetSamples - state->smoothedSamples) < 1.0e-4f) {
            state->smoothedSamples = targetSamples;
        }
        const float delaySamples = state->smoothedSamples;

        float delayed = x;
        if (delaySamples >= 1.0e-4f) {
            const float readOffset = static_cast<float>(state->writeIndex) - delaySamples;
            float wrapped = std::fmod(readOffset, static_cast<float>(kSize));
            if (wrapped < 0.0f) wrapped += static_cast<float>(kSize);
            const uint32_t idx0 = static_cast<uint32_t>(wrapped) % kSize;
            const uint32_t idx1 = (idx0 + 1U) % kSize;
            const float frac = wrapped - std::floor(wrapped);
            const float a = state->buffer[idx0];
            const float b = state->buffer[idx1];
            delayed = a + (b - a) * frac;
        }

        float fbSample = x + delayed * fb;
        if (std::fabs(fbSample) < 1.0e-20f) fbSample = 0.0f;
        fbSample = std::clamp(fbSample, -8.0f, 8.0f);
        state->buffer[state->writeIndex] = fbSample;
        state->writeIndex = (state->writeIndex + 1U) % kSize;

        const uint32_t tailNeeded = static_cast<uint32_t>(std::ceil(delaySamples)) + 16U;
        if (std::fabs(x) > 1.0e-12f || (fb > 0.0f && std::fabs(delayed * fb) > 1.0e-12f)) {
            if (state->tailCountdown < tailNeeded) state->tailCountdown = tailNeeded;
        } else if (state->tailCountdown > 0U) {
            --state->tailCountdown;
        }

        const float mixed = x * (1.0f - wetMix) + delayed * wetMix;
        out[i] = mixed * outGain;
    }
}
#endif

} // namespace audiox::effects
