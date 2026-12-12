#include "audio/effects/looper.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

namespace audiox::effects {
namespace {
enum Action { Pedal, Stop, Clear };

void command(LooperState &loop, unsigned action) {
    if (action == Clear) {
        loop.length = loop.position = 0;
        loop.mode = LooperState::Empty;
    } else if (action == Stop) {
        loop.mode = loop.length ? LooperState::Stopped : LooperState::Empty;
        loop.position = 0;
    } else if (loop.mode == LooperState::Empty) {
        loop.length = loop.position = 0;
        loop.mode = LooperState::Recording;
    } else if (loop.mode == LooperState::Recording) {
        loop.mode = loop.length ? LooperState::Playing : LooperState::Empty;
        loop.position = 0;
    } else if (loop.mode == LooperState::Playing) {
        loop.mode = LooperState::Overdubbing;
    } else {
        loop.mode = LooperState::Playing;
        if (loop.position >= loop.length) loop.position = 0;
    }
}
}

std::shared_ptr<LooperState> createLooper(uint32_t sampleRate, std::string &error) {
    if (!sampleRate || sampleRate > std::numeric_limits<uint32_t>::max() / 60 ||
        uint64_t(sampleRate) * 120 > std::numeric_limits<size_t>::max() / sizeof(float)) {
        error = "invalid looper sample rate";
        return nullptr;
    }
    auto state = std::make_shared<LooperState>();
    state->capacity = sampleRate * 60;
    state->buffer.reset(new (std::nothrow) float[size_t(state->capacity) * 2]{});
    if (!state->buffer) {
        error = "could not allocate looper recording storage";
        return nullptr;
    }
    return state;
}

void resetLooper(LooperState *state) {
    if (!state) return;
    command(*state, Clear);
    memset(state->down, 0, sizeof(state->down));
    memset(state->buttons, 0, sizeof(state->buttons));
    state->pendingCount = 0;
}

void looperMidiEvent(LooperState *state, uint8_t status, uint8_t note, uint8_t velocity) {
    const unsigned kind = status & 0xf0u;
    if (!state || note > 127 || (kind != 0x90u && kind != 0x80u)) return;
    const unsigned channel = status & 15u;
    const bool pressed = kind == 0x90u && velocity != 0;
    const bool previous = state->down[channel][note];
    state->down[channel][note] = pressed;
    if (pressed && !previous && state->pendingCount < sizeof(state->pending))
        state->pending[state->pendingCount++] = note;
}

bool looperHasPendingAudio(const LooperState &state) {
    return state.pendingCount || state.mode == LooperState::Recording ||
        state.mode == LooperState::Playing || state.mode == LooperState::Overdubbing;
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processLooper(const StereoIo &io, uint32_t frames, const float *params, LooperState *state) {
    if (!state || !state->buffer || !params) return;
    for (unsigned action = 0; action < 3; ++action) {
        const bool pressed = params[action] >= 0.5f;
        if (pressed && !state->buttons[action]) command(*state, action);
        state->buttons[action] = pressed;
    }
    // MIDI is delivered before processing; use this block's note mappings.
    for (uint32_t event = 0; event < state->pendingCount; ++event)
        for (int action = Clear; action >= Pedal; --action)
            if (state->pending[event] == uint8_t(params[action + 3])) {
                command(*state, unsigned(action));
                break;
            }
    state->pendingCount = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const float input[2] = {
            std::isfinite(io.in[0][frame]) ? io.in[0][frame] : 0.0f,
            std::isfinite(io.in[1][frame]) ? io.in[1][frame] : 0.0f,
        };
        float recorded[2]{};
        if (state->mode == LooperState::Recording) {
            for (unsigned channel = 0; channel < 2; ++channel)
                state->buffer[size_t(channel) * state->capacity + state->length] = input[channel];
            if (++state->length == state->capacity) {
                state->mode = LooperState::Playing;
                state->position = 0;
            }
        } else if ((state->mode == LooperState::Playing || state->mode == LooperState::Overdubbing) &&
                   state->length) {
            for (unsigned channel = 0; channel < 2; ++channel) {
                float &sample = state->buffer[size_t(channel) * state->capacity + state->position];
                recorded[channel] = sample;
                if (state->mode == LooperState::Overdubbing)
                    sample = std::clamp(sample * params[6] + input[channel], -8.0f, 8.0f);
            }
            if (++state->position == state->length) state->position = 0;
        }
        for (unsigned channel = 0; channel < 2; ++channel)
            io.out[channel][frame] = input[channel] + recorded[channel] * params[7];
    }
}
#endif
} // namespace audiox::effects
