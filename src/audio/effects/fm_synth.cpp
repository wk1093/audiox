#include "audio/effects/fm_synth.hpp"

#include <algorithm>
#include <cmath>

namespace audiox::effects {

#ifndef AUDIOX_DSP_RUNTIME_ONLY
namespace {

constexpr float kTwoPi = 6.28318530718f;

inline float cleanSample(float x) { return std::isfinite(x) ? x : 0.0f; }

inline void wrapPhase(float &phase) {
    if (phase >= 1.0f) phase -= std::floor(phase);
}

void prepareVoice(FmSynthVoice &v) {
    v.needsTrigger = false;
    const float velNorm = std::clamp(static_cast<float>(v.velocity) / 127.0f, 0.05f, 1.0f);
    v.velGain = std::pow(velNorm, 1.2f) * 0.45f;
    v.carrierPhase = 0.0f;
    v.modPhase = 0.0f;
    v.modEnv = 1.0f;
    v.lastMod = 0.0f;

    const float pan = std::clamp((static_cast<float>(v.note) - 60.0f) / 36.0f, -1.0f, 1.0f) * 0.35f;
    const float angle = (pan * 0.5f + 0.5f) * 1.5707963f;
    v.panL = std::cos(angle);
    v.panR = std::sin(angle);
}

} // namespace
#endif

void resetFmSynth(FmSynthState *state) {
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

void fmSynthSetEdo(FmSynthState *state, uint16_t edo) {
    if (!state) return;
    state->edo = (edo >= 1U && edo <= 999U) ? edo : 12U;
}

bool fmSynthHasPendingAudio(const FmSynthState &state, float threshold) {
    (void)threshold;
    for (const auto &v : state.voices) {
        if (v.active) return true;
    }
    return false;
}

void fmSynthMidiEvent(FmSynthState *state, uint8_t status, uint8_t data0, uint8_t data1) {
    if (!state) return;
    const uint8_t kind = status & 0xF0u;
    if (kind == 0x90u && data1 > 0u) {
        const uint8_t note = data0 & 0x7Fu;
        const uint8_t velocity = data1 & 0x7Fu;
        FmSynthVoice *chosen = nullptr;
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
        chosen->stage = FmSynthVoice::ENV_ATTACK;
        chosen->age = ++state->noteSeq;
        chosen->env = 0.0f;
        chosen->modEnv = 0.0f;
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
                    v.stage = FmSynthVoice::ENV_RELEASE;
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
                        v.stage = FmSynthVoice::ENV_RELEASE;
                    }
                }
            }
        } else if (data0 == 120u || data0 == 123u) {
            state->sustainPedal = false;
            for (auto &v : state->voices) {
                if (!v.active) continue;
                v.sustained = false;
                v.released = true;
                v.stage = FmSynthVoice::ENV_RELEASE;
                if (data0 == 120u) {
                    v.active = false;
                    v.needsTrigger = false;
                    v.env = 0.0f;
                    v.stage = FmSynthVoice::ENV_OFF;
                }
            }
        }
    } else if (kind == 0xE0u) {
        const int bend = (static_cast<int>(data1) << 7) | static_cast<int>(data0);
        state->pitchBendSemis = (static_cast<float>(bend - 8192) / 8192.0f) * 2.0f;
    }
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processFmSynth(const StereoIo &io, uint32_t frames, const float *params, FmSynthState *state) {
    if (!state || !params || !io.in[0] || !io.in[1] || !io.out[0] || !io.out[1]) return;

    const float gain = std::isfinite(params[0]) ? std::clamp(params[0], 0.0f, 4.0f) : 0.7f;
    const float ratio = std::isfinite(params[1]) ? std::clamp(params[1], 0.5f, 12.0f) : 2.0f;
    const float fmDepth = std::isfinite(params[2]) ? std::clamp(params[2], 0.0f, 8.0f) : 2.4f;
    const float feedback = std::isfinite(params[3]) ? std::clamp(params[3], 0.0f, 1.0f) : 0.15f;
    const float modDecayMs = std::isfinite(params[4]) ? std::clamp(params[4], 10.0f, 4000.0f) : 420.0f;
    const float attackMs = std::isfinite(params[5]) ? std::clamp(params[5], 1.0f, 2000.0f) : 4.0f;
    const float decayMs = std::isfinite(params[6]) ? std::clamp(params[6], 5.0f, 4000.0f) : 650.0f;
    const float sustain = std::isfinite(params[7]) ? std::clamp(params[7], 0.0f, 1.0f) : 0.35f;
    const float releaseMs = std::isfinite(params[8]) ? std::clamp(params[8], 5.0f, 5000.0f) : 250.0f;

    const float sr = static_cast<float>(SAMPLE_RATE);
    const float attackStep = 1.0f / std::max(1.0f, attackMs * 0.001f * sr);
    const float decayCoeff = std::exp(-4.5f / std::max(1.0f, decayMs * 0.001f * sr));
    const float modDecayCoeff = std::exp(-4.5f / std::max(1.0f, modDecayMs * 0.001f * sr));
    const float releaseCoeff = std::exp(-4.5f / std::max(1.0f, releaseMs * 0.001f * sr));
    const float bendRatio = std::pow(2.0f, state->pitchBendSemis / 12.0f);
    const float fbAmount = feedback * 1.1f;

    for (auto &v : state->voices) {
        if (v.active && v.needsTrigger) {
            prepareVoice(v);
        }
    }

    for (uint32_t i = 0; i < frames; ++i) {
        float mixL = 0.0f;
        float mixR = 0.0f;

        for (auto &v : state->voices) {
            if (!v.active) continue;

            if (v.stage == FmSynthVoice::ENV_ATTACK) {
                v.env += attackStep;
                if (v.env >= 1.0f) {
                    v.env = 1.0f;
                    v.stage = FmSynthVoice::ENV_DECAY;
                }
            } else if (v.stage == FmSynthVoice::ENV_DECAY) {
                v.env = sustain + (v.env - sustain) * decayCoeff;
                if (std::fabs(v.env - sustain) < 1.0e-4f) {
                    v.env = sustain;
                    v.stage = FmSynthVoice::ENV_SUSTAIN;
                }
            } else if (v.stage == FmSynthVoice::ENV_SUSTAIN) {
                v.env = sustain;
            } else if (v.stage == FmSynthVoice::ENV_RELEASE) {
                v.env *= releaseCoeff;
                if (v.env < 1.0e-5f) {
                    v.active = false;
                    v.env = 0.0f;
                    v.stage = FmSynthVoice::ENV_OFF;
                    continue;
                }
            }

            v.modEnv *= modDecayCoeff;
            const float edoVal = static_cast<float>((v.edo >= 1U && v.edo <= 999U) ? v.edo : 12U);
            const float freq = 440.0f * std::pow(2.0f, (static_cast<float>(v.note) - 69.0f) / edoVal) * bendRatio;
            const float dt = std::min(freq / sr, 0.45f);
            const float modDt = std::min(dt * ratio, 0.45f);

            v.modPhase += modDt;
            wrapPhase(v.modPhase);
            const float modOut = std::sin(kTwoPi * v.modPhase + v.lastMod * fbAmount);
            v.lastMod = modOut;

            const float velScale = 0.35f + 0.65f * (static_cast<float>(v.velocity) / 127.0f);
            const float index = fmDepth * velScale * (0.15f + 0.85f * v.modEnv);
            v.carrierPhase += dt;
            wrapPhase(v.carrierPhase);
            const float sample = std::sin(kTwoPi * v.carrierPhase + modOut * index) * v.env * v.velGain;

            mixL += sample * v.panL;
            mixR += sample * v.panR;
        }

        const float inL = cleanSample(io.in[0][i]);
        const float inR = cleanSample(io.in[1][i]);
        io.out[0][i] = inL + std::tanh(mixL * gain);
        io.out[1][i] = inR + std::tanh(mixR * gain);
    }
}
#endif

} // namespace audiox::effects
