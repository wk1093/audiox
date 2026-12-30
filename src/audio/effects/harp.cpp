#include "audio/effects/harp.hpp"

#include <algorithm>
#include <cmath>

namespace audiox::effects {

#ifndef AUDIOX_DSP_RUNTIME_ONLY
namespace {

inline float cleanSample(float x) { return std::isfinite(x) ? x : 0.0f; }

uint32_t nextRand(uint32_t &state) {
    uint32_t x = state ? state : 0x6d2b79f5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

float randBipolar(uint32_t &state) {
    return static_cast<float>(static_cast<int32_t>(nextRand(state))) * (1.0f / 2147483648.0f);
}

void exciteHarpVoice(HarpVoice &v, uint32_t &rng, float brightness, float stereoWidth) {
    // Keep released/sustained: a note-off may arrive in the same block as its note-on.
    v.needsExcite = false;
    v.prevSample = 0.0f;
    v.allpassIn = 0.0f;
    v.allpassOut = 0.0f;
    v.dcX1 = 0.0f;
    v.dcY1 = 0.0f;
    v.envPeak = 1.0f;
    v.silentRun = 0;

    const float edoVal = static_cast<float>((v.edo >= 1U && v.edo <= 999U) ? v.edo : 12U);
    float note = 69.0f + (static_cast<float>(v.note) - 69.0f) * (12.0f / edoVal);
    const float panNote = note;
    while (note < 21.0f) note += 12.0f;
    const float freq = 440.0f * std::pow(2.0f, (note - 69.0f) / 12.0f);
    // Account for ~0.5 sample phase delay of the loop averaging filter.
    float totalDelay = static_cast<float>(SAMPLE_RATE) / freq - 0.5f;
    totalDelay = std::clamp(totalDelay, 4.0f, static_cast<float>(v.line.size() - 2U));

    float intPart = std::floor(totalDelay);
    float frac = totalDelay - intPart;
    if (frac < 0.1f && intPart > 3.0f) {
        intPart -= 1.0f;
        frac += 1.0f;
    }
    v.delayLen = static_cast<uint32_t>(intPart);
    v.allpassCoeff = (1.0f - frac) / (1.0f + frac);
    v.writePos = 0;
    v.line.fill(0.0f);

    const float velNorm = std::clamp(static_cast<float>(v.velocity) / 127.0f, 0.05f, 1.0f);
    const float amp = std::pow(velNorm, 1.3f) * 0.65f;
    const float bright = std::clamp(brightness * (0.65f + 0.35f * velNorm), 0.05f, 1.0f);
    const float lpfAlpha = 0.15f + 0.80f * bright;

    // Generate zero-mean filtered noise burst shaped like a soft finger/plectrum pluck.
    float lp = 0.0f;
    double mean = 0.0;
    for (uint32_t i = 0; i < v.delayLen; ++i) {
        const float n = randBipolar(rng);
        lp += lpfAlpha * (n - lp);
        const float phase = static_cast<float>(i) / static_cast<float>(v.delayLen);
        const float env = std::sin(3.14159265f * phase);
        const float sample = lp * (0.35f + 0.65f * env) * amp;
        v.line[i] = sample;
        mean += sample;
    }
    const float dc = static_cast<float>(mean / static_cast<double>(v.delayLen));
    for (uint32_t i = 0; i < v.delayLen; ++i) {
        v.line[i] -= dc;
    }

    const float pan = std::clamp((panNote - 60.0f) / 30.0f, -1.0f, 1.0f) * stereoWidth;
    const float angle = (pan * 0.5f + 0.5f) * 1.5707963f;
    v.panL = std::cos(angle);
    v.panR = std::sin(angle);
}

} // namespace
#endif

void resetHarp(HarpState *state) {
    if (!state) return;
    for (auto &v : state->voices) {
        v.active = false;
        v.released = false;
        v.sustained = false;
        v.needsExcite = false;
        v.envPeak = 0.0f;
        v.silentRun = 0;
        v.line.fill(0.0f);
    }
    state->sustainPedal = false;
    state->edo = 12U;
    state->pitchBendSemis = 0.0f;
    state->bodyZ1L = state->bodyZ2L = 0.0f;
    state->bodyZ1R = state->bodyZ2R = 0.0f;
}

void harpSetEdo(HarpState *state, uint16_t edo) {
    if (!state) return;
    state->edo = (edo >= 1U && edo <= 999U) ? edo : 12U;
}

bool harpHasPendingAudio(const HarpState &state, float threshold) {
    (void)threshold;
    for (const auto &v : state.voices) {
        if (v.active) return true;
    }
    return false;
}

void harpMidiEvent(HarpState *state, uint8_t status, uint8_t data0, uint8_t data1) {
    if (!state) return;
    const uint8_t kind = status & 0xF0u;
    if (kind == 0x90u && data1 > 0u) {
        HarpVoice *chosen = nullptr;
        for (auto &v : state->voices) {
            if (!v.active) {
                chosen = &v;
                break;
            }
        }
        if (!chosen) {
            chosen = &state->voices[0];
            for (auto &v : state->voices) {
                if (v.note == data0) {
                    chosen = &v;
                    break;
                }
                if ((v.released && !chosen->released) ||
                    (v.released == chosen->released && v.age < chosen->age)) {
                    chosen = &v;
                }
            }
        }
        chosen->active = true;
        chosen->released = false;
        chosen->sustained = false;
        chosen->needsExcite = true;
        chosen->note = data0 & 0x7Fu;
        chosen->velocity = data1 & 0x7Fu;
        chosen->edo = (state->edo >= 1U && state->edo <= 999U) ? state->edo : 12U;
        chosen->age = ++state->noteSeq;
        chosen->envPeak = 1.0f;
        return;
    }
    if (kind == 0x80u || (kind == 0x90u && data1 == 0u)) {
        const uint8_t note = data0 & 0x7Fu;
        for (auto &v : state->voices) {
            if (v.active && v.note == note && !v.released) {
                if (state->sustainPedal) v.sustained = true;
                else v.released = true;
            }
        }
        return;
    }
    if (kind == 0xB0u) {
        if (data0 == 64u) {
            const bool down = data1 >= 64u;
            state->sustainPedal = down;
            if (!down) {
                for (auto &v : state->voices) {
                    if (v.active && v.sustained) {
                        v.sustained = false;
                        v.released = true;
                    }
                }
            }
        } else if (data0 == 120u || data0 == 123u) {
            state->sustainPedal = false;
            for (auto &v : state->voices) {
                if (v.active) {
                    v.sustained = false;
                    v.released = true;
                    if (data0 == 120u) {
                        v.active = false;
                        v.needsExcite = false;
                    }
                }
            }
        }
    } else if (kind == 0xE0u) {
        const int bend = (static_cast<int>(data1) << 7) | static_cast<int>(data0);
        state->pitchBendSemis = (static_cast<float>(bend - 8192) / 8192.0f) * 2.0f;
    }
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processHarp(const StereoIo &io, uint32_t frames, const float *params, HarpState *state) {
    if (!state || !params || !io.in[0] || !io.in[1] || !io.out[0] || !io.out[1]) return;

    const float gain = std::isfinite(params[0]) ? std::clamp(params[0], 0.0f, 4.0f) : 0.8f;
    const float decay = std::isfinite(params[1]) ? std::clamp(params[1], 0.90f, 0.999f) : 0.994f;
    const float brightness = std::isfinite(params[2]) ? std::clamp(params[2], 0.0f, 1.0f) : 0.65f;
    const float damping = std::isfinite(params[3]) ? std::clamp(params[3], 0.0f, 1.0f) : 0.15f;
    const float stereoWidth = std::isfinite(params[4]) ? std::clamp(params[4], 0.0f, 1.0f) : 0.5f;
    const float body = std::isfinite(params[5]) ? std::clamp(params[5], 0.0f, 1.0f) : 0.25f;

    for (auto &v : state->voices) {
        if (v.active && v.needsExcite) {
            exciteHarpVoice(v, state->rngState, brightness, stereoWidth);
        }
    }

    const float blend = 0.5f * (1.0f - brightness * 0.85f);
    // Gentle body filter (~220 Hz lowpass resonance added softly).
    const float bodyAlpha = 0.028f;

    for (uint32_t i = 0; i < frames; ++i) {
        float mixL = 0.0f;
        float mixR = 0.0f;

        for (auto &v : state->voices) {
            if (!v.active || v.delayLen == 0U) continue;

            const float raw = v.line[v.writePos];
            const float filtered = raw * (1.0f - blend) + v.prevSample * blend;
            v.prevSample = raw;

            // Pitch-aware attenuation so high notes still sing nicely while staying natural.
            const float pitchScale = std::clamp(static_cast<float>(v.delayLen) / 180.0f, 0.25f, 1.0f);
            float loopDecay = 1.0f - (1.0f - decay) * (0.45f + 0.55f / pitchScale);
            if (v.released && damping > 0.0f) {
                loopDecay *= (1.0f - damping * 0.06f);
            }
            loopDecay = std::clamp(loopDecay, 0.70f, 0.9995f);

            float nextVal = filtered * loopDecay;
            // Thiran 1st-order allpass for exact fractional delay tuning.
            const float apOut = v.allpassCoeff * (nextVal - v.allpassOut) + v.allpassIn;
            v.allpassIn = nextVal;
            v.allpassOut = std::fabs(apOut) < 1.0e-20f ? 0.0f : apOut;

            v.line[v.writePos] = v.allpassOut;
            v.writePos = (v.writePos + 1U) % v.delayLen;

            // DC blocker on output.
            const float dcY = raw - v.dcX1 + 0.995f * v.dcY1;
            v.dcX1 = raw;
            v.dcY1 = std::fabs(dcY) < 1.0e-20f ? 0.0f : dcY;

            const float mag = std::fabs(dcY);
            if (mag < 1.0e-6f) {
                if (++v.silentRun > v.delayLen + 256U) {
                    v.active = false;
                }
            } else {
                v.silentRun = 0;
            }

            mixL += dcY * v.panL;
            mixR += dcY * v.panR;
        }

        if (body > 0.0f) {
            state->bodyZ1L += bodyAlpha * (mixL - state->bodyZ1L);
            state->bodyZ2L += bodyAlpha * (state->bodyZ1L - state->bodyZ2L);
            state->bodyZ1R += bodyAlpha * (mixR - state->bodyZ1R);
            state->bodyZ2R += bodyAlpha * (state->bodyZ1R - state->bodyZ2R);
            mixL += (state->bodyZ1L - 0.5f * state->bodyZ2L) * (body * 0.7f);
            mixR += (state->bodyZ1R - 0.5f * state->bodyZ2R) * (body * 0.7f);
        }

        const float inL = cleanSample(io.in[0][i]);
        const float inR = cleanSample(io.in[1][i]);
        io.out[0][i] = inL + std::tanh(mixL * gain);
        io.out[1][i] = inR + std::tanh(mixR * gain);
    }
}
#endif

} // namespace audiox::effects
