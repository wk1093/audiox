#include "audio/effects/primitive_synth.hpp"

#include <algorithm>
#include <cmath>

namespace audiox::effects {

#ifndef AUDIOX_DSP_RUNTIME_ONLY
namespace {

constexpr float kTwoPi = 6.28318530718f;
constexpr float kPi = 3.14159265359f;
constexpr float kSupersawDetune[PrimitiveSynthVoice::kSupersawVoices] = {
    -1.0f, -0.62f, -0.22f, 0.0f, 0.23f, 0.61f, 0.99f
};
constexpr float kSupersawGain[PrimitiveSynthVoice::kSupersawVoices] = {
    0.13f, 0.16f, 0.19f, 0.28f, 0.19f, 0.16f, 0.13f
};

inline float cleanSample(float x) { return std::isfinite(x) ? x : 0.0f; }

inline float polyBlep(float t, float dt) {
    if (dt <= 0.0f || dt >= 0.5f) return 0.0f;
    if (t < dt) {
        t /= dt;
        return t + t - t * t - 1.0f;
    }
    if (t > 1.0f - dt) {
        t = (t - 1.0f) / dt;
        return t * t + t + t + 1.0f;
    }
    return 0.0f;
}

inline float advancePhase(float &phase, float dt) {
    phase += dt;
    if (phase >= 1.0f) phase -= std::floor(phase);
    return phase;
}

inline float sawSample(float t, float dt) {
    return (2.0f * t - 1.0f) - polyBlep(t, dt);
}

inline float squareSample(float t, float dt, float duty) {
    const float raw = (t < duty) ? 1.0f : -1.0f;
    float second = t + (1.0f - duty);
    if (second >= 1.0f) second -= 1.0f;
    return raw + polyBlep(t, dt) - polyBlep(second, dt);
}

uint32_t nextRand(uint32_t &state) {
    uint32_t x = state ? state : 0x6d2b79f5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

inline float randUnit(uint32_t &state) {
    return static_cast<float>(nextRand(state) >> 8) * (1.0f / 16777216.0f);
}

void triggerVoice(PrimitiveSynthVoice &v, uint8_t note, uint8_t velocity, uint32_t age,
                  uint32_t &rng) {
    v.active = true;
    v.released = false;
    v.sustained = false;
    v.needsTrigger = false;
    v.note = note;
    v.velocity = velocity;
    v.stage = PrimitiveSynthVoice::ENV_ATTACK;
    v.age = age;
    v.env = 0.0f;
    v.svfLowL = v.svfBandL = 0.0f;
    v.svfLowR = v.svfBandR = 0.0f;

    const float velNorm = std::clamp(static_cast<float>(velocity) / 127.0f, 0.05f, 1.0f);
    v.velGain = std::pow(velNorm, 1.25f) * 0.45f;

    for (uint32_t o = 0; o < PrimitiveSynthVoice::kSupersawVoices; ++o) {
        v.phases[o] = (o == 3) ? 0.0f : randUnit(rng);
    }

    const float pan = std::clamp((static_cast<float>(note) - 60.0f) / 36.0f, -1.0f, 1.0f) * 0.35f;
    const float angle = (pan * 0.5f + 0.5f) * 1.5707963f;
    v.panL = std::cos(angle);
    v.panR = std::sin(angle);
}

} // namespace
#endif

void resetPrimitiveSynth(PrimitiveSynthState *state) {
    if (!state) return;
    for (auto &v : state->voices) {
        v = {};
        v.panL = 0.7071f;
        v.panR = 0.7071f;
    }
    state->sustainPedal = false;
    state->edo = 12U;
    state->pitchBendSemis = 0.0f;
}

void primitiveSynthSetEdo(PrimitiveSynthState *state, uint16_t edo) {
    if (!state) return;
    state->edo = (edo >= 1U && edo <= 999U) ? edo : 12U;
}

bool primitiveSynthHasPendingAudio(const PrimitiveSynthState &state, float threshold) {
    (void)threshold;
    for (const auto &v : state.voices) {
        if (v.active) return true;
    }
    return false;
}

void primitiveSynthMidiEvent(PrimitiveSynthState *state, uint8_t status, uint8_t data0, uint8_t data1) {
    if (!state) return;
    const uint8_t kind = status & 0xF0u;
    if (kind == 0x90u && data1 > 0u) {
        const uint8_t note = data0 & 0x7Fu;
        const uint8_t velocity = data1 & 0x7Fu;
        PrimitiveSynthVoice *chosen = nullptr;
        for (auto &v : state->voices) {
            if (!v.active) {
                chosen = &v;
                break;
            }
        }
        if (!chosen) {
            chosen = &state->voices[0];
            for (auto &v : state->voices) {
                if (v.note == note) {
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
        chosen->needsTrigger = true;
        chosen->note = note;
        chosen->velocity = velocity;
        chosen->edo = (state->edo >= 1U && state->edo <= 999U) ? state->edo : 12U;
        chosen->stage = PrimitiveSynthVoice::ENV_ATTACK;
        chosen->age = ++state->noteSeq;
        chosen->env = 0.0f;
        return;
    }
    if (kind == 0x80u || (kind == 0x90u && data1 == 0u)) {
        const uint8_t note = data0 & 0x7Fu;
        for (auto &v : state->voices) {
            if (v.active && v.note == note && !v.released) {
                if (state->sustainPedal) {
                    v.sustained = true;
                } else {
                    v.released = true;
                    v.stage = PrimitiveSynthVoice::ENV_RELEASE;
                }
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
                        v.stage = PrimitiveSynthVoice::ENV_RELEASE;
                    }
                }
            }
        } else if (data0 == 120u || data0 == 123u) {
            state->sustainPedal = false;
            for (auto &v : state->voices) {
                if (!v.active) continue;
                v.sustained = false;
                v.released = true;
                v.stage = PrimitiveSynthVoice::ENV_RELEASE;
                if (data0 == 120u) {
                    v.active = false;
                    v.needsTrigger = false;
                    v.env = 0.0f;
                    v.stage = PrimitiveSynthVoice::ENV_OFF;
                }
            }
        }
    } else if (kind == 0xE0u) {
        const int bend = (static_cast<int>(data1) << 7) | static_cast<int>(data0);
        state->pitchBendSemis = (static_cast<float>(bend - 8192) / 8192.0f) * 2.0f;
    }
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processPrimitiveSynth(const StereoIo &io, uint32_t frames, const float *params,
                           PrimitiveSynthState *state) {
    if (!state || !params || !io.in[0] || !io.in[1] || !io.out[0] || !io.out[1]) return;

    const float gain = std::isfinite(params[0]) ? std::clamp(params[0], 0.0f, 4.0f) : 0.7f;
    const uint8_t waveform = static_cast<uint8_t>(std::clamp(std::lround(std::isfinite(params[1]) ? params[1] : 2.0f), 0L, 5L));
    const float detune = std::isfinite(params[2]) ? std::clamp(params[2], 0.0f, 1.0f) : 0.35f;
    const float attackMs = std::isfinite(params[3]) ? std::clamp(params[3], 1.0f, 2000.0f) : 8.0f;
    const float decayMs = std::isfinite(params[4]) ? std::clamp(params[4], 5.0f, 4000.0f) : 220.0f;
    const float sustain = std::isfinite(params[5]) ? std::clamp(params[5], 0.0f, 1.0f) : 0.65f;
    const float releaseMs = std::isfinite(params[6]) ? std::clamp(params[6], 5.0f, 5000.0f) : 180.0f;
    const float cutoffHz = std::isfinite(params[7]) ? std::clamp(params[7], 120.0f, 18000.0f) : 8500.0f;
    const float resonance = std::isfinite(params[8]) ? std::clamp(params[8], 0.0f, 0.90f) : 0.15f;

    const float sr = static_cast<float>(SAMPLE_RATE);
    const float attackStep = 1.0f / std::max(1.0f, attackMs * 0.001f * sr);
    const float decayCoeff = std::exp(-4.5f / std::max(1.0f, decayMs * 0.001f * sr));
    const float releaseCoeff = std::exp(-4.5f / std::max(1.0f, releaseMs * 0.001f * sr));
    const float maxDetuneCents = 0.5f + 55.0f * detune * std::sqrt(detune);
    const float bendRatio = std::pow(2.0f, state->pitchBendSemis / 12.0f);
    const float svfQ = 1.0f - 0.90f * resonance;

    for (auto &v : state->voices) {
        if (v.active && v.needsTrigger) {
            triggerVoice(v, v.note, v.velocity, v.age, state->rngState);
        }
    }

    for (uint32_t i = 0; i < frames; ++i) {
        float mixL = 0.0f;
        float mixR = 0.0f;

        for (auto &v : state->voices) {
            if (!v.active) continue;

            if (v.stage == PrimitiveSynthVoice::ENV_ATTACK) {
                v.env += attackStep;
                if (v.env >= 1.0f) {
                    v.env = 1.0f;
                    v.stage = PrimitiveSynthVoice::ENV_DECAY;
                }
            } else if (v.stage == PrimitiveSynthVoice::ENV_DECAY) {
                v.env = sustain + (v.env - sustain) * decayCoeff;
                if (std::fabs(v.env - sustain) < 1.0e-4f) {
                    v.env = sustain;
                    v.stage = PrimitiveSynthVoice::ENV_SUSTAIN;
                }
            } else if (v.stage == PrimitiveSynthVoice::ENV_SUSTAIN) {
                v.env = sustain;
            } else if (v.stage == PrimitiveSynthVoice::ENV_RELEASE) {
                v.env *= releaseCoeff;
                if (v.env < 1.0e-5f) {
                    v.active = false;
                    v.env = 0.0f;
                    v.stage = PrimitiveSynthVoice::ENV_OFF;
                    continue;
                }
            }

            const float edoVal = static_cast<float>((v.edo >= 1U && v.edo <= 999U) ? v.edo : 12U);
            const float baseFreq = 440.0f * std::pow(2.0f, (static_cast<float>(v.note) - 69.0f) / edoVal) * bendRatio;
            const float dt = std::min(baseFreq / sr, 0.45f);

            float oscL = 0.0f;
            float oscR = 0.0f;
            if (waveform == PRIM_WAVE_SINE) {
                const float t = advancePhase(v.phases[0], dt);
                oscL = oscR = std::sin(kTwoPi * t);
            } else if (waveform == PRIM_WAVE_TRIANGLE) {
                const float t = advancePhase(v.phases[0], dt);
                const float tri = (t < 0.25f) ? (4.0f * t) :
                                  (t < 0.75f) ? (2.0f - 4.0f * t) : (4.0f * t - 4.0f);
                oscL = oscR = tri;
            } else if (waveform == PRIM_WAVE_SAW) {
                const float t = advancePhase(v.phases[0], dt);
                oscL = oscR = sawSample(t, dt);
            } else if (waveform == PRIM_WAVE_SUPERSAW) {
                for (uint32_t o = 0; o < PrimitiveSynthVoice::kSupersawVoices; ++o) {
                    const float cents = kSupersawDetune[o] * maxDetuneCents;
                    const float odt = std::min(dt * std::pow(2.0f, cents / 1200.0f), 0.45f);
                    const float t = advancePhase(v.phases[o], odt);
                    const float s = sawSample(t, odt) * kSupersawGain[o];
                    const float spread = kSupersawDetune[o] * (0.25f + 0.65f * detune);
                    const float gL = std::sqrt(std::clamp(0.5f * (1.0f - spread), 0.05f, 0.95f));
                    const float gR = std::sqrt(std::clamp(0.5f * (1.0f + spread), 0.05f, 0.95f));
                    oscL += s * gL;
                    oscR += s * gR;
                }
            } else if (waveform == PRIM_WAVE_SQUARE) {
                const float t = advancePhase(v.phases[0], dt);
                oscL = oscR = squareSample(t, dt, 0.5f);
            } else {
                const float t = advancePhase(v.phases[0], dt);
                oscL = oscR = squareSample(t, dt, 0.25f);
            }

            if (waveform != PRIM_WAVE_SUPERSAW) {
                oscL *= v.panL;
                oscR *= v.panR;
            }

            const float velNorm = static_cast<float>(v.velocity) / 127.0f;
            const float effCutoff = std::clamp(cutoffHz * (0.45f + 0.65f * velNorm) * (0.55f + 0.45f * v.env),
                                               80.0f, sr * 0.42f);
            // 2x oversampled Chamberlin SVF low-pass for clean resonance across the whole cutoff range.
            const float f = std::min(2.0f * std::sin(kPi * effCutoff / (2.0f * sr)), 0.95f);
            for (int step = 0; step < 2; ++step) {
                const float highL = oscL - v.svfLowL - svfQ * v.svfBandL;
                v.svfBandL += f * highL;
                v.svfLowL += f * v.svfBandL;

                const float highR = oscR - v.svfLowR - svfQ * v.svfBandR;
                v.svfBandR += f * highR;
                v.svfLowR += f * v.svfBandR;
            }

            const float amp = v.env * v.velGain;
            mixL += v.svfLowL * amp;
            mixR += v.svfLowR * amp;
        }

        const float inL = cleanSample(io.in[0][i]);
        const float inR = cleanSample(io.in[1][i]);
        io.out[0][i] = inL + std::tanh(mixL * gain);
        io.out[1][i] = inR + std::tanh(mixR * gain);
    }
}
#endif

} // namespace audiox::effects
