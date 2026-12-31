#include "audio/effects/advanced_eq.hpp"
#include "audio/effects/apo.hpp"
#include "audio/effects/bass_enhancer.hpp"
#include "audio/effects/delay.hpp"
#include "audio/effects/harp.hpp"
#include "audio/effects/piano.hpp"
#include "audio/effects/primitive_synth.hpp"
#include "audio/effects/fm_synth.hpp"
#include "audio/effects/state_bank.hpp"
#include "audio/effects/stereo.hpp"
#include "defs.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace audiox::effects;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kRate = static_cast<float>(SAMPLE_RATE);

std::vector<float> tone(uint32_t frames, float hz, float amplitude) {
    std::vector<float> out(frames);
    for (uint32_t i = 0; i < frames; ++i) out[i] = amplitude * float(std::sin(2 * kPi * hz * i / kRate));
    return out;
}

double amplitudeAt(const std::vector<float> &x, uint32_t first, float hz) {
    double re = 0, im = 0;
    for (uint32_t i = first; i < x.size(); ++i) {
        re += x[i] * std::sin(2 * kPi * hz * i / kRate);
        im += x[i] * std::cos(2 * kPi * hz * i / kRate);
    }
    return 2 * std::hypot(re, im) / double(x.size() - first);
}

double db(double ratio) { return 20 * std::log10(ratio); }

void defaultAdvancedEq(float *p, unsigned bands) {
    std::fill(p, p + kAdvancedEqParamCount, 0.0f);
    p[1] = float(bands);
    for (unsigned b = 0; b < kAdvancedEqMaxBands; ++b) {
        float *band = p + kAdvancedEqFirstBandParam + b * kAdvancedEqParamsPerBand;
        band[0] = AEQ_PEAK;
        band[1] = 1000;
        band[2] = 0;
        band[3] = 1.41f;
    }
}

std::vector<float> runAdvancedEq(const float *params, const std::vector<float> &in) {
    auto state = std::make_unique<AdvancedEqState>();
    std::vector<float> out(in.size());
    for (size_t off = 0; off < in.size(); off += 128) {
        const uint32_t n = uint32_t(std::min<size_t>(128, in.size() - off));
        processAdvancedEq(in.data() + off, out.data() + off, n, params, state.get());
    }
    return out;
}

void testAdvancedEq() {
    float p[kAdvancedEqParamCount];
    defaultAdvancedEq(p, 0);
    const auto in = tone(SAMPLE_RATE / 2, 1000, 0.25f);
    auto out = runAdvancedEq(p, in);
    for (size_t i = 0; i < in.size(); ++i) assert(out[i] == in[i]);

    // Bands beyond the count are ignored; band 1 boosts 1 kHz by 6 dB.
    defaultAdvancedEq(p, 1);
    p[kAdvancedEqFirstBandParam + 2] = 6;
    p[kAdvancedEqFirstBandParam + 4 + 2] = -20;
    out = runAdvancedEq(p, in);
    assert(std::fabs(db(amplitudeAt(out, SAMPLE_RATE / 10, 1000) / 0.25) - 6) < 0.1);

    p[0] = -6;
    out = runAdvancedEq(p, in);
    assert(std::fabs(db(amplitudeAt(out, SAMPLE_RATE / 10, 1000) / 0.25)) < 0.1);

    // A high-pass at 1 kHz leaves 10 kHz alone and removes 50 Hz.
    defaultAdvancedEq(p, 1);
    p[kAdvancedEqFirstBandParam] = AEQ_HIGH_PASS;
    p[kAdvancedEqFirstBandParam + 3] = 0.7071f;
    assert(std::fabs(db(amplitudeAt(runAdvancedEq(p, tone(SAMPLE_RATE / 2, 10000, 0.25f)), SAMPLE_RATE / 10,
                                    10000) / 0.25)) < 0.2);
    assert(db(amplitudeAt(runAdvancedEq(p, tone(SAMPLE_RATE / 2, 50, 0.25f)), SAMPLE_RATE / 10, 50) / 0.25) < -40);
}

void testApo() {
    const char text[] =
        "# AutoEQ\r\n"
        "Preamp: -6,5 dB\n"
        "Filter 1: ON LSC Fc 105 Hz Gain 5.5 dB Q 0.70\n"
        "Filter 2: ON PK Fc 2000 Hz Gain -3 dB Q 1.5\n"
        "Filter 3: OFF PK Fc 3000 Hz Gain 2 dB Q 1\n"
        "Filter 4: ON HS 12 dB Fc 8000 Hz Gain 4 dB\n"
        "Filter: ON PK Fc 500 Hz Gain 2 dB BW Oct 1.0\n"
        "Filter 6: ON HP Fc 20 Hz\n"
        "Channel: R\n"
        "Filter 7: ON PK Fc 100 Hz Gain 10 dB Q 1\n"
        "Channel: all\n"
        "Delay: 10 ms\n"
        "Filter 8: ON NO Fc 60 Hz\n";
    ApoImport import;
    assert(parseApo(text, sizeof(text) - 1, &import));
    assert(std::fabs(import.preampDb + 6.5f) < 1e-5f);
    assert(import.bandCount == 7);
    assert(import.bands[0].type == AEQ_LOW_SHELF && import.bands[0].hz == 105 && import.bands[0].gainDb == 5.5f);
    assert(import.bands[1].type == AEQ_PEAK && import.bands[1].q == 1.5f);
    assert(import.bands[2].type == AEQ_OFF);
    assert(import.bands[3].type == AEQ_HIGH_SHELF);
    // A corner-frequency shelf is converted to the RBJ centre (below the corner for a high shelf).
    assert(import.bands[3].hz < 8000);
    assert(std::fabs(import.bands[4].q - 1.414f) < 0.01f);
    assert(import.bands[5].type == AEQ_HIGH_PASS);
    assert(import.bands[6].type == AEQ_NOTCH && import.bands[6].hz == 60);
    assert(!import.warnings.empty());

    float values[kAdvancedEqParamCount];
    defaultAdvancedEq(values, 32);
    applyApo(import, values);
    assert(values[1] == 7 && std::fabs(values[0] + 6.5f) < 1e-5f);

    const std::string exported = exportApo(values);
    ApoImport round;
    assert(parseApo(exported.data(), exported.size(), &round));
    assert(round.bandCount == import.bandCount && std::fabs(round.preampDb - import.preampDb) < 1e-4f);
    for (unsigned i = 0; i < round.bandCount; ++i) {
        assert(round.bands[i].type == import.bands[i].type);
        assert(std::fabs(round.bands[i].hz - import.bands[i].hz) < 0.05f);
        assert(std::fabs(round.bands[i].gainDb - import.bands[i].gainDb) < 1e-3f);
        assert(std::fabs(round.bands[i].q - import.bands[i].q) < 1e-3f);
    }

    ApoImport empty;
    assert(!parseApo("Device: all\n", 12, &empty));

    std::string many;
    for (int i = 0; i < 40; ++i) many += "Filter: ON PK Fc 1000 Hz Gain 1 dB Q 1\n";
    ApoImport capped;
    assert(parseApo(many.data(), many.size(), &capped));
    assert(capped.bandCount == kAdvancedEqMaxBands && capped.skipped == 8);
}

void testBassEnhancer() {
    float p[] = {6, 8.5f, 0, 100, 20, 0, 0, 1};
    const auto in = tone(SAMPLE_RATE / 2, 60, 0.3f);
    std::vector<float> out(in.size());
    auto state = std::make_unique<BassEnhancerState>();
    processBassEnhancer(in.data(), out.data(), uint32_t(in.size()), p, state.get());
    // Harmonics appear at 120/180 Hz that are not in the input.
    const double harmonics = amplitudeAt(out, SAMPLE_RATE / 10, 120) + amplitudeAt(out, SAMPLE_RATE / 10, 180);
    assert(harmonics > 0.003);
    for (float v : out) assert(std::isfinite(v));

    // Silence in, silence out (no DC thump from the saturator bias).
    resetBassEnhancer(state.get());
    std::vector<float> silent(4096, 0.0f), quiet(4096);
    processBassEnhancer(silent.data(), quiet.data(), 4096, p, state.get());
    for (float v : quiet) assert(std::fabs(v) < 1e-6f);

    // Listen mode outputs only harmonics, so a 5 kHz tone above the scope vanishes.
    p[6] = 1;
    resetBassEnhancer(state.get());
    const auto high = tone(SAMPLE_RATE / 4, 5000, 0.3f);
    std::vector<float> highOut(high.size());
    processBassEnhancer(high.data(), highOut.data(), uint32_t(high.size()), p, state.get());
    assert(amplitudeAt(highOut, SAMPLE_RATE / 20, 5000) < 0.003);
}

void testBassEnhancerStateBank() {
    auto bank = std::make_unique<StateBank<BassEnhancerState>>();
    auto *first = bank->find("first", 0);
    auto *second = bank->find("second", 0);
    second->initialized = true;
    second->preLow[0].b0 = 5;
    second->preLow[0].z1 = 7;
    for (unsigned i = 0; i < 126; ++i) {
        const std::string id = "other" + std::to_string(i);
        assert(bank->find(id.c_str(), 0));
    }
    assert(bank->find("first", 0) == first);
    assert(bank->find("missing", 0, false) == nullptr);
    auto *replacement = bank->find("replacement", 0);
    assert(replacement == second);
    assert(!replacement->initialized);
    assert(replacement->preLow[0].b0 == 1);
    assert(replacement->preLow[0].z1 == 0);
    assert(bank->find("second", 0, false) == nullptr);
}

void testCrossfeed() {
    const float p[] = {700, 4.5f, 1};
    const auto left = tone(SAMPLE_RATE / 2, 200, 0.3f);
    std::vector<float> zero(left.size(), 0.0f), outL(left.size()), outR(left.size());
    auto state = std::make_unique<CrossfeedState>();
    processCrossfeed({{left.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(left.size()), p, state.get());
    // Low frequencies bleed into the silent right channel, below the direct level.
    const double direct = amplitudeAt(outL, SAMPLE_RATE / 10, 200);
    const double bleed = amplitudeAt(outR, SAMPLE_RATE / 10, 200);
    assert(bleed > 0.05 * direct && bleed < direct);

    // Mono content stays mono, and in-place processing works.
    resetCrossfeed(state.get());
    std::vector<float> l = left, r = left;
    processCrossfeed({{l.data(), r.data()}, {l.data(), r.data()}}, uint32_t(l.size()), p, state.get());
    for (size_t i = 0; i < l.size(); ++i) assert(std::fabs(l[i] - r[i]) < 1e-6f);
}

void testMaximizer() {
    const float p[] = {-12, -1, 25};
    const float ceiling = std::pow(10.0f, -1.0f / 20.0f);
    std::vector<float> l(SAMPLE_RATE), r(SAMPLE_RATE), outL(l.size()), outR(r.size());
    uint32_t seed = 1;
    for (size_t i = 0; i < l.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        const float noise = float(int32_t(seed)) / 2147483648.0f;
        l[i] = 0.4f * float(std::sin(2 * kPi * 80 * i / kRate)) + 0.3f * noise;
        r[i] = (i % 4800 == 0) ? 1.0f : 0.1f * noise;
    }
    auto state = std::make_unique<MaximizerState>();
    for (size_t off = 0; off < l.size(); off += 64) {
        const uint32_t n = uint32_t(std::min<size_t>(64, l.size() - off));
        processMaximizer({{l.data() + off, r.data() + off}, {outL.data() + off, outR.data() + off}}, n, p,
                         state.get());
    }
    float peak = 0;
    for (size_t i = 0; i < l.size(); ++i) peak = std::max({peak, std::fabs(outL[i]), std::fabs(outR[i])});
    assert(peak <= ceiling + 1e-6f);
    assert(peak > 0.8f * ceiling);

    // Quiet input is boosted by -threshold once the lookahead latency has passed.
    resetMaximizer(state.get());
    const auto quiet = tone(SAMPLE_RATE / 4, 1000, 0.01f);
    std::vector<float> qL(quiet.size()), qR(quiet.size());
    processMaximizer({{quiet.data(), quiet.data()}, {qL.data(), qR.data()}}, uint32_t(quiet.size()), p, state.get());
    assert(std::fabs(db(amplitudeAt(qL, SAMPLE_RATE / 20, 1000) / 0.01) - 12) < 0.2);
}

void testDelay() {
    auto state = std::make_unique<DelayState>();
    assert(!delayHasPendingAudio(*state));

    // Pure delay mode (feedback=0, mix=1): single delayed impulse with no repeats.
    std::vector<float> in(2048, 0.0f), out(2048, 0.0f);
    in[0] = 1.0f;
    processDelay(in.data(), out.data(), uint32_t(in.size()), 10.0f, 0.0f, 1.0f, 1.0f, state.get());
    for (size_t i = 0; i < 478; ++i) assert(std::fabs(out[i]) < 1e-6f);
    assert(out[480] > 0.99f);
    for (size_t i = 483; i < out.size(); ++i) assert(std::fabs(out[i]) < 1e-6f);
    assert(!delayHasPendingAudio(*state));

    // Feedback mode (delay=5ms=240 samples, feedback=0.5, mix=0.5): multiple decaying echoes.
    resetDelay(state.get());
    processDelay(in.data(), out.data(), uint32_t(in.size()), 5.0f, 0.5f, 0.5f, 1.0f, state.get());
    assert(std::fabs(out[0] - 0.5f) < 1e-5f);
    assert(std::fabs(out[240] - 0.5f) < 0.02f);
    assert(std::fabs(out[480] - 0.25f) < 0.02f);
    assert(std::fabs(out[720] - 0.125f) < 0.02f);
    assert(delayHasPendingAudio(*state));

    // Flushing silence eventually drains the feedback tail cleanly.
    std::vector<float> zero(2048, 0.0f), flushOut(2048, 0.0f);
    for (int block = 0; block < 40 && delayHasPendingAudio(*state); ++block) {
        processDelay(zero.data(), flushOut.data(), uint32_t(zero.size()), 5.0f, 0.5f, 0.5f, 1.0f, state.get());
    }
    assert(!delayHasPendingAudio(*state));
}

void testHarp() {
    auto state = std::make_unique<HarpState>();
    const float params[] = {0.8f, 0.994f, 0.65f, 0.15f, 0.5f, 0.25f};
    std::vector<float> zero(2048, 0.0f), outL(2048, 0.0f), outR(2048, 0.0f);

    assert(!harpHasPendingAudio(*state));
    processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    for (size_t i = 0; i < outL.size(); ++i) {
        assert(std::fabs(outL[i]) < 1e-6f && std::fabs(outR[i]) < 1e-6f);
    }

    // Note-On (A4 = 440 Hz) excites Karplus-Strong string and creates audible output.
    const auto noteOn = [](float hz, uint8_t vel = 100) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOn;
        ev.pitchHz = hz;
        ev.velocity = vel;
        return ev;
    };
    const auto noteOff = [](float hz) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOff;
        ev.pitchHz = hz;
        return ev;
    };
    const auto allNotesOff = []() {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::AllNotesOff;
        return ev;
    };

    harpEvent(state.get(), noteOn(440.0f, 100));
    assert(harpHasPendingAudio(*state));
    processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    float peak = 0.0f;
    for (size_t i = 0; i < outL.size(); ++i) {
        assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
        peak = std::max({peak, std::fabs(outL[i]), std::fabs(outR[i])});
    }
    assert(peak > 0.05f);

    // Note-Off + time decays tail to silence cleanly.
    harpEvent(state.get(), noteOff(440.0f));
    const float fastDampParams[] = {0.8f, 0.92f, 0.5f, 0.8f, 0.5f, 0.25f};
    for (int block = 0; block < 120 && harpHasPendingAudio(*state); ++block) {
        processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()),
                    fastDampParams, state.get());
    }
    assert(!harpHasPendingAudio(*state));

    // All-Notes-Off damps active voices rapidly.
    harpEvent(state.get(), noteOn(audiox::tuning::midiToFreq12(60.0f), 110));
    processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    harpEvent(state.get(), allNotesOff());
    for (int block = 0; block < 40 && harpHasPendingAudio(*state); ++block) {
        processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()),
                    fastDampParams, state.get());
    }
    assert(!harpHasPendingAudio(*state));

    // Note-Off in the same block as its Note-On (fast "slap") still releases the string.
    const float e4 = audiox::tuning::midiToFreq12(64.0f);
    harpEvent(state.get(), noteOn(e4, 120));
    harpEvent(state.get(), noteOff(e4));
    for (int block = 0; block < 120 && harpHasPendingAudio(*state); ++block) {
        processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()),
                    fastDampParams, state.get());
    }
    assert(!harpHasPendingAudio(*state));
}

void testPiano() {
    auto state = std::make_unique<PianoState>();
    const float params[] = {0.7f, 0.6f, 1.2f, 60.0f, 0.25f, 0.35f, 1.0f, 1.0f};
    std::vector<float> zero(2048, 0.0f), outL(2048, 0.0f), outR(2048, 0.0f);

    assert(!pianoHasPendingAudio(*state));
    processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    for (size_t i = 0; i < outL.size(); ++i) {
        assert(std::fabs(outL[i]) < 1e-6f && std::fabs(outR[i]) < 1e-6f);
    }

    auto noteOn = [](float hz, uint8_t vel = 100) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOn;
        ev.pitchHz = hz;
        ev.velocity = vel;
        return ev;
    };
    auto noteOff = [](float hz) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOff;
        ev.pitchHz = hz;
        return ev;
    };
    auto sustain = [](bool down) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::Sustain;
        ev.value = down ? 127 : 0;
        return ev;
    };
    const float c4 = audiox::tuning::midiToFreq12(60.0f);

    // Sustain pedal holds note across Note-Off until pedal lifts.
    pianoEvent(state.get(), sustain(true));
    pianoEvent(state.get(), noteOn(c4, 100));
    processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    float peak = 0.0f;
    for (size_t i = 0; i < outL.size(); ++i) {
        assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
        peak = std::max({peak, std::fabs(outL[i]), std::fabs(outR[i])});
    }
    assert(peak > 0.05f);
    pianoEvent(state.get(), noteOff(c4));
    for (int block = 0; block < 10; ++block) {
        processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params,
                     state.get());
    }
    assert(pianoHasPendingAudio(*state));

    // Releasing sustain pedal triggers voice release and eventual silence.
    pianoEvent(state.get(), sustain(false));
    for (int block = 0; block < 60 && pianoHasPendingAudio(*state); ++block) {
        processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params,
                     state.get());
    }
    assert(!pianoHasPendingAudio(*state));

    // Note-Off in the same block as its Note-On (fast chord "slap") still releases every key.
    for (uint8_t n : {uint8_t(57), uint8_t(60), uint8_t(64)})
        pianoEvent(state.get(), noteOn(audiox::tuning::midiToFreq12(n), 110));
    for (uint8_t n : {uint8_t(57), uint8_t(60), uint8_t(64)})
        pianoEvent(state.get(), noteOff(audiox::tuning::midiToFreq12(n)));
    for (int block = 0; block < 60 && pianoHasPendingAudio(*state); ++block) {
        processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params,
                     state.get());
    }
    assert(!pianoHasPendingAudio(*state));

    // Velocity-nonlinear felt hammer brightness: ff (vel 120) excites higher harmonic ratio than p (vel 40).
    resetPiano(state.get());
    std::vector<float> ppOut(SAMPLE_RATE / 4, 0.0f), ppR(SAMPLE_RATE / 4, 0.0f);
    std::vector<float> zeroLong(SAMPLE_RATE / 4, 0.0f);
    pianoEvent(state.get(), noteOn(440.0f, 40)); // A4 p (440 Hz)
    processPiano({{zeroLong.data(), zeroLong.data()}, {ppOut.data(), ppR.data()}}, uint32_t(ppOut.size()), params,
                 state.get());
    const double ppF1 = amplitudeAt(ppOut, 1024, 440.0f);
    const double ppH5 = amplitudeAt(ppOut, 1024, 2200.0f);
    assert(ppF1 > 0.003);

    resetPiano(state.get());
    std::vector<float> ffOut(SAMPLE_RATE / 4, 0.0f), ffR(SAMPLE_RATE / 4, 0.0f);
    pianoEvent(state.get(), noteOn(440.0f, 120)); // A4 ff (440 Hz)
    processPiano({{zeroLong.data(), zeroLong.data()}, {ffOut.data(), ffR.data()}}, uint32_t(ffOut.size()), params,
                 state.get());
    const double ffF1 = amplitudeAt(ffOut, 1024, 440.0f);
    const double ffH5 = amplitudeAt(ffOut, 1024, 2200.0f);
    assert(ffF1 > ppF1);
    assert((ffH5 / ffF1) > (ppH5 / ppF1) * 1.25);

    // Zero velocity-dependent detune: peak fundamental frequency matches across soft and loud hits.
    auto peakHzAround = [&](const std::vector<float> &buf, float targetHz) {
        double bestAmp = 0.0;
        float bestHz = targetHz;
        for (float f = targetHz - 6.0f; f <= targetHz + 6.0f; f += 0.25f) {
            const double a = amplitudeAt(buf, 1024, f);
            if (a > bestAmp) {
                bestAmp = a;
                bestHz = f;
            }
        }
        return bestHz;
    };
    assert(std::fabs(peakHzAround(ppOut, 440.0f) - peakHzAround(ffOut, 440.0f)) <= 0.5f);

    // Rich chord sustains cleanly without clipping or instability.
    resetPiano(state.get());
    for (uint8_t n : {uint8_t(48), uint8_t(55), uint8_t(60), uint8_t(64), uint8_t(67)}) {
        pianoEvent(state.get(), noteOn(audiox::tuning::midiToFreq12(n), 105));
    }
    processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}}, uint32_t(zero.size()), params, state.get());
    float chordPeak = 0.0f;
    for (size_t i = 0; i < outL.size(); ++i) {
        assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
        chordPeak = std::max({chordPeak, std::fabs(outL[i]), std::fabs(outR[i])});
    }
    assert(chordPeak > 0.25f && chordPeak < 1.5f);

    // High (0), Balanced (1), and Economy (2) quality modes all produce clean pitched output.
    for (float q : {0.0f, 1.0f, 2.0f}) {
        resetPiano(state.get());
        const float qParams[] = {0.7f, 0.6f, 1.5f, 220.0f, 0.25f, 0.35f, q, 1.0f};
        std::vector<float> qOutL(SAMPLE_RATE / 8, 0.0f), qOutR(SAMPLE_RATE / 8, 0.0f);
        std::vector<float> qZero(SAMPLE_RATE / 8, 0.0f);
        pianoEvent(state.get(), noteOn(c4, 100));
        processPiano({{qZero.data(), qZero.data()}, {qOutL.data(), qOutR.data()}}, uint32_t(qOutL.size()),
                     qParams, state.get());
        assert(amplitudeAt(qOutL, 512, 261.63f) > 0.01);
    }

    // Low-velocity response stays audible at default velocity_curve=1.0, and lower velocity_curve boosts soft notes.
    auto softNotePeak = [&](float velocityCurve) {
        resetPiano(state.get());
        const float vParams[] = {0.7f, 0.6f, 1.5f, 220.0f, 0.25f, 0.35f, 1.0f, velocityCurve};
        std::vector<float> vOutL(SAMPLE_RATE / 8, 0.0f), vOutR(SAMPLE_RATE / 8, 0.0f);
        std::vector<float> vZero(SAMPLE_RATE / 8, 0.0f);
        pianoEvent(state.get(), noteOn(c4, 20));
        processPiano({{vZero.data(), vZero.data()}, {vOutL.data(), vOutR.data()}}, uint32_t(vOutL.size()),
                     vParams, state.get());
        float peak = 0.0f;
        for (float s : vOutL) {
            peak = std::max(peak, std::fabs(s));
        }
        return peak;
    };
    const float defaultSoftPeak = softNotePeak(1.0f);
    assert(defaultSoftPeak > 0.02f);
    assert(softNotePeak(0.4f) > defaultSoftPeak);
    assert(defaultSoftPeak > softNotePeak(1.8f));
}

void testPrimitiveSynth() {
    auto state = std::make_unique<PrimitiveSynthState>();
    resetPrimitiveSynth(state.get());
    assert(!primitiveSynthHasPendingAudio(*state));

    std::vector<float> zero(256, 0.0f);
    std::vector<float> outL(256, 0.0f);
    std::vector<float> outR(256, 0.0f);
    float params[9] = {0.8f, 2.0f, 0.5f, 4.0f, 120.0f, 0.6f, 40.0f, 9000.0f, 0.2f};

    auto noteOn = [](float hz, uint8_t vel = 100) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOn;
        ev.pitchHz = hz;
        ev.velocity = vel;
        return ev;
    };
    auto noteOff = [](float hz) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOff;
        ev.pitchHz = hz;
        return ev;
    };
    auto sustain = [](bool down) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::Sustain;
        ev.value = down ? 127 : 0;
        return ev;
    };
    const float c4 = audiox::tuning::midiToFreq12(60.0f);

    for (int wave = PRIM_WAVE_SINE; wave <= PRIM_WAVE_PULSE; ++wave) {
        resetPrimitiveSynth(state.get());
        params[1] = static_cast<float>(wave);
        primitiveSynthEvent(state.get(), noteOn(c4, 110));
        assert(primitiveSynthHasPendingAudio(*state));
        float peakL = 0.0f, peakR = 0.0f, diffSum = 0.0f;
        for (int block = 0; block < 4; ++block) {
            processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                                  uint32_t(outL.size()), params, state.get());
            for (size_t i = 0; i < outL.size(); ++i) {
                assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
                peakL = std::max(peakL, std::fabs(outL[i]));
                peakR = std::max(peakR, std::fabs(outR[i]));
                diffSum += std::fabs(outL[i] - outR[i]);
            }
        }
        assert(peakL > 0.05f && peakR > 0.05f);
        if (wave == PRIM_WAVE_SUPERSAW) assert(diffSum > 0.1f);
        // ADSR release tail finishes cleanly.
        primitiveSynthEvent(state.get(), noteOff(c4));
        for (int block = 0; block < 80 && primitiveSynthHasPendingAudio(*state); ++block) {
            processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                                  uint32_t(outL.size()), params, state.get());
        }
        assert(!primitiveSynthHasPendingAudio(*state));
    }

    // Note-Off in the same block as its Note-On still releases the voice.
    const float g4 = audiox::tuning::midiToFreq12(67.0f);
    resetPrimitiveSynth(state.get());
    primitiveSynthEvent(state.get(), noteOn(g4, 110));
    primitiveSynthEvent(state.get(), noteOff(g4));
    for (int block = 0; block < 80 && primitiveSynthHasPendingAudio(*state); ++block) {
        processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                              uint32_t(outL.size()), params, state.get());
    }
    assert(!primitiveSynthHasPendingAudio(*state));

    // Sustain pedal holds note until released.
    const float e4 = audiox::tuning::midiToFreq12(64.0f);
    resetPrimitiveSynth(state.get());
    primitiveSynthEvent(state.get(), sustain(true));
    primitiveSynthEvent(state.get(), noteOn(e4, 100));
    processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                          uint32_t(outL.size()), params, state.get());
    primitiveSynthEvent(state.get(), noteOff(e4));
    for (int block = 0; block < 20; ++block) {
        processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                              uint32_t(outL.size()), params, state.get());
    }
    assert(primitiveSynthHasPendingAudio(*state));
    primitiveSynthEvent(state.get(), sustain(false));
    for (int block = 0; block < 80 && primitiveSynthHasPendingAudio(*state); ++block) {
        processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                              uint32_t(outL.size()), params, state.get());
    }
    assert(!primitiveSynthHasPendingAudio(*state));
}

void testFmSynth() {
    auto state = std::make_unique<FmSynthState>();
    resetFmSynth(state.get());
    assert(!fmSynthHasPendingAudio(*state));

    std::vector<float> zero(256, 0.0f);
    std::vector<float> outL(256, 0.0f);
    std::vector<float> outR(256, 0.0f);
    float params[9] = {0.8f, 2.0f, 3.0f, 0.2f, 200.0f, 4.0f, 240.0f, 0.4f, 40.0f};

    const float d4 = audiox::tuning::midiToFreq12(62.0f);
    audiox::tuning::SynthEvent on{};
    on.kind = audiox::tuning::SynthEventKind::NoteOn;
    on.pitchHz = d4;
    on.velocity = 115;
    fmSynthEvent(state.get(), on);
    assert(fmSynthHasPendingAudio(*state));
    float peak = 0.0f;
    for (int block = 0; block < 6; ++block) {
        processFmSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                       uint32_t(outL.size()), params, state.get());
        for (size_t i = 0; i < outL.size(); ++i) {
            assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
            peak = std::max(peak, std::fabs(outL[i]));
        }
    }
    assert(peak > 0.05f);

    audiox::tuning::SynthEvent off{};
    off.kind = audiox::tuning::SynthEventKind::NoteOff;
    off.pitchHz = d4;
    fmSynthEvent(state.get(), off);
    for (int block = 0; block < 80 && fmSynthHasPendingAudio(*state); ++block) {
        processFmSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                       uint32_t(outL.size()), params, state.get());
    }
    assert(!fmSynthHasPendingAudio(*state));
}

float measurePosZeroCrossingFreq(const std::vector<float> &samples) {
    std::vector<size_t> crossings;
    for (size_t i = 1; i < samples.size(); ++i) {
        if (samples[i - 1] <= 0.0f && samples[i] > 0.0f) {
            crossings.push_back(i);
        }
    }
    assert(crossings.size() >= 6);
    const size_t spanSamples = crossings.back() - crossings.front();
    const float avgPeriod = static_cast<float>(spanSamples) / static_cast<float>(crossings.size() - 1);
    return static_cast<float>(SAMPLE_RATE) / avgPeriod;
}

void testCustomEdo() {
    std::vector<float> zero(256, 0.0f);
    std::vector<float> outL(256, 0.0f);
    std::vector<float> outR(256, 0.0f);
    auto noteOn = [](float hz, uint8_t vel = 110) {
        audiox::tuning::SynthEvent ev{};
        ev.kind = audiox::tuning::SynthEventKind::NoteOn;
        ev.pitchHz = hz;
        ev.velocity = vel;
        return ev;
    };

    // Build EDO tuning tables and verify synths reproduce the exact pitch input.
    audiox::tuning::TuningConfig cfg19 = audiox::tuning::defaultTuningConfig();
    cfg19.mode = audiox::tuning::TUNING_EDO;
    cfg19.edo = 19;
    audiox::tuning::TuningTable tbl19{};
    audiox::tuning::buildTuningTable(cfg19, tbl19);
    assert(std::fabs(tbl19.freqHz(88) - 880.0f) < 0.05f);

    audiox::tuning::TuningConfig cfg24 = audiox::tuning::defaultTuningConfig();
    cfg24.mode = audiox::tuning::TUNING_EDO;
    cfg24.edo = 24;
    audiox::tuning::TuningTable tbl24{};
    audiox::tuning::buildTuningTable(cfg24, tbl24);
    assert(std::fabs(tbl24.freqHz(81) - 622.254f) < 0.05f);

    // 1. Primitive synth (sine wave, wide open filter): pitch from 19-EDO note 88 = 880 Hz.
    {
        auto state = std::make_unique<PrimitiveSynthState>();
        resetPrimitiveSynth(state.get());
        float params[10] = {0.8f, 0.0f, 0.0f, 1.0f, 10.0f, 1.0f, 40.0f, 18000.0f, 0.0f, 0.0f};
        primitiveSynthEvent(state.get(), noteOn(tbl19.freqHz(88)));
        std::vector<float> steady;
        for (int block = 0; block < 16; ++block) {
            processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                                  uint32_t(outL.size()), params, state.get());
            if (block >= 4) steady.insert(steady.end(), outL.begin(), outL.end());
        }
        const float f880 = measurePosZeroCrossingFreq(steady);
        assert(std::fabs(f880 - 880.0f) < 12.0f);

        // 24-EDO note 81 (half octave = 440 * sqrt(2) ~ 622.25 Hz).
        resetPrimitiveSynth(state.get());
        primitiveSynthEvent(state.get(), noteOn(tbl24.freqHz(81)));
        steady.clear();
        for (int block = 0; block < 16; ++block) {
            processPrimitiveSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                                  uint32_t(outL.size()), params, state.get());
            if (block >= 4) steady.insert(steady.end(), outL.begin(), outL.end());
        }
        const float fQuarter = measurePosZeroCrossingFreq(steady);
        assert(std::fabs(fQuarter - 622.25f) < 12.0f);
    }

    // 2. FM synth (pure carrier sine): 19-EDO note 88 = 880 Hz; Just Intonation pure 5/4 third = 550 Hz.
    {
        auto state = std::make_unique<FmSynthState>();
        resetFmSynth(state.get());
        float params[9] = {0.8f, 1.0f, 0.0f, 0.0f, 100.0f, 1.0f, 10.0f, 1.0f, 40.0f};
        fmSynthEvent(state.get(), noteOn(tbl19.freqHz(88)));
        std::vector<float> steady;
        for (int block = 0; block < 16; ++block) {
            processFmSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                           uint32_t(outL.size()), params, state.get());
            if (block >= 4) steady.insert(steady.end(), outL.begin(), outL.end());
        }
        assert(std::fabs(measurePosZeroCrossingFreq(steady) - 880.0f) < 12.0f);

        audiox::tuning::TuningConfig cfgJi = audiox::tuning::defaultTuningConfig();
        cfgJi.mode = audiox::tuning::TUNING_JUST;
        cfgJi.justPreset = audiox::tuning::JI_5_LIMIT;
        cfgJi.rootNote = 69;
        cfgJi.referenceHz = 440.0f;
        audiox::tuning::TuningTable tblJi{};
        audiox::tuning::buildTuningTable(cfgJi, tblJi);
        assert(std::fabs(tblJi.freqHz(73) - 550.0f) < 0.05f); // 5/4 pure major third above 440 Hz
        assert(std::fabs(tblJi.freqHz(76) - 660.0f) < 0.05f); // 3/2 pure fifth above 440 Hz

        resetFmSynth(state.get());
        fmSynthEvent(state.get(), noteOn(tblJi.freqHz(73)));
        steady.clear();
        for (int block = 0; block < 16; ++block) {
            processFmSynth({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                           uint32_t(outL.size()), params, state.get());
            if (block >= 4) steady.insert(steady.end(), outL.begin(), outL.end());
        }
        assert(std::fabs(measurePosZeroCrossingFreq(steady) - 550.0f) < 10.0f);
    }

    // 3. Just Intonation presets and custom Scala (.scl) parser (ratios, cents, integer, non-octave tritave).
    {
        for (uint8_t p = 0; p < audiox::tuning::JI_PRESET_COUNT; ++p) {
            audiox::tuning::TuningConfig cfg = audiox::tuning::defaultTuningConfig();
            cfg.mode = audiox::tuning::TUNING_JUST;
            cfg.justPreset = p;
            audiox::tuning::TuningTable tbl{};
            audiox::tuning::buildTuningTable(cfg, tbl);
            assert(std::fabs(tbl.freqHz(69) - 440.0f) < 0.01f);
            assert(std::fabs(tbl.freqHz(81) - 880.0f) < 0.05f);
            for (int n = 1; n < 128; ++n) {
                assert(tbl.noteHz[n] >= tbl.noteHz[n - 1]);
                assert(std::isfinite(tbl.noteHz[n]));
            }
        }

        // Bohlen-Pierce tritave scale (3/1 equave, mixed ratios/cents/integers + comments).
        const char *scl =
            "! bp_test.scl\n"
            "!\n"
            "Mini Tritave Test\n"
            " 4\n"
            "!\n"
            " 300.0 cents step\n"
            " 5/3\n"
            " 7/3\n"
            " 3\n";
        audiox::tuning::TuningConfig scalaCfg = audiox::tuning::defaultTuningConfig();
        char err[128]{};
        assert(audiox::tuning::parseScalaScale(scl, std::strlen(scl), scalaCfg, err, sizeof(err)));
        assert(scalaCfg.mode == audiox::tuning::TUNING_SCALA);
        assert(scalaCfg.scalaDegreeCount == 4);
        assert(std::strcmp(scalaCfg.scalaDescription, "Mini Tritave Test") == 0);
        audiox::tuning::TuningTable scalaTbl{};
        audiox::tuning::buildTuningTable(scalaCfg, scalaTbl);
        assert(std::fabs(scalaTbl.freqHz(69) - 440.0f) < 0.05f);
        assert(std::fabs(scalaTbl.freqHz(71) - (440.0f * 5.0f / 3.0f)) < 0.5f);
        assert(std::fabs(scalaTbl.freqHz(73) - (440.0f * 3.0f)) < 0.5f); // Tritave = 1320 Hz!
        assert(std::fabs(scalaTbl.freqHz(65) - (440.0f / 3.0f)) < 0.5f); // Negative wrap!

        // Invalid Scala files are rejected cleanly.
        const char *badScl = "Bad\n2\n1/0\n2/1\n";
        assert(!audiox::tuning::parseScalaScale(badScl, std::strlen(badScl), scalaCfg, err, sizeof(err)));
    }

    // 4. Harp and Piano accept arbitrary pitches cleanly without NaN or silence.
    {
        auto harp = std::make_unique<HarpState>();
        resetHarp(harp.get());
        float harpParams[6] = {0.8f, 0.994f, 0.65f, 0.15f, 0.5f, 0.25f};
        harpEvent(harp.get(), noteOn(440.0f, 100));
        float harpPeak = 0.0f;
        for (int block = 0; block < 4; ++block) {
            processHarp({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                        uint32_t(outL.size()), harpParams, harp.get());
            for (float s : outL) {
                assert(std::isfinite(s));
                harpPeak = std::max(harpPeak, std::fabs(s));
            }
        }
        assert(harpPeak > 0.01f);

        auto piano = std::make_unique<PianoState>();
        resetPiano(piano.get());
        float pianoParams[8] = {0.8f, 0.6f, 1.5f, 220.0f, 0.25f, 0.35f, 2.0f, 1.0f};
        pianoEvent(piano.get(), noteOn(440.0f, 100));
        float pianoPeak = 0.0f;
        for (int block = 0; block < 6; ++block) {
            processPiano({{zero.data(), zero.data()}, {outL.data(), outR.data()}},
                         uint32_t(outL.size()), pianoParams, piano.get());
            for (float s : outL) {
                assert(std::isfinite(s));
                pianoPeak = std::max(pianoPeak, std::fabs(s));
            }
        }
        assert(pianoPeak > 0.005f);
    }
}

} // namespace

int main() {
    testAdvancedEq();
    testApo();
    testBassEnhancer();
    testBassEnhancerStateBank();
    testCrossfeed();
    testMaximizer();
    testDelay();
    testHarp();
    testPiano();
    testPrimitiveSynth();
    testFmSynth();
    testCustomEdo();
    std::puts("advanced EQ, APO, bass enhancer, crossfeed, maximizer, delay, harp, piano, primitive_synth, fm_synth and custom EDO tests passed");
    return 0;
}
