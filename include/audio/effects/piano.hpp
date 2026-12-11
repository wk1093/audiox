#pragma once

#include "audio/effects/stereo.hpp"
#include "defs.hpp"

#include <array>
#include <cstdint>

namespace audiox::effects {

struct PianoPhasor {
    float u{};
    float v{};
    float cr{};
    float sr{};
    float crR{};
    float srR{};
    bool longitudinal{};
};

struct PianoVoice {
    static constexpr uint32_t kMaxModes = 112;
    static constexpr uint32_t kAttackSize = 1200; // 25 ms @ 48 kHz for contact + thump + scrape

    bool active{};
    bool released{};
    bool sustained{};
    bool needsTrigger{};
    bool hasDamper{true};
    uint8_t note{};
    uint8_t velocity{};
    uint16_t edo{12};
    uint32_t age{};

    uint32_t modeCount{};
    uint32_t attackLen{};
    uint32_t attackPos{};
    uint32_t coff{};
    uint32_t releaseAge{};
    uint32_t damperSamples{};

    float f0{};
    float tonePeakAmp{};
    float peakAmp{};
    float damperScale{1.0f};

    // Synthesized release damper felt noise state (30 ms @ 48 kHz).
    uint32_t dampNoiseLen{};
    uint32_t dampNoisePos{};
    float dampNoiseLp{};
    float dampNoiseGain{};

    std::array<PianoPhasor, kMaxModes> modes{};
    std::array<float, kAttackSize> attack{};
};

struct PianoBiquad {
    float b0{}, b1{}, b2{}, a1{}, a2{};
    float z1{}, z2{};
};

struct PianoState {
    static constexpr uint32_t kMaxVoices = 12;
    static constexpr uint32_t kAdmittanceBins = 751; // 0..12000 Hz at 16 Hz step
    static constexpr uint32_t kBoardBlock = 128;
    static constexpr uint32_t kBoardFft = 256;
    static constexpr uint32_t kBoardBins = kBoardFft / 2U + 1U; // 129
    static constexpr uint32_t kBoardParts = 31;                  // 31 * 128 + 128 = 4096 taps (~85 ms)

    // StereoReverb buffer lengths scaled from coopiano's 44.1 kHz primes to 48 kHz.
    static constexpr uint32_t kRevLen0 = 1625;
    static constexpr uint32_t kRevLen1 = 1743;
    static constexpr uint32_t kRevLen2 = 1901;
    static constexpr uint32_t kRevLen3 = 2032;
    static constexpr uint32_t kRevLen4 = 2176;
    static constexpr uint32_t kRevLen5 = 2319;
    static constexpr uint32_t kRevLen6 = 2483;
    static constexpr uint32_t kRevLen7 = 2637;
    static constexpr uint32_t kPredelayLen = 576; // 12 ms @ 48 kHz
    static constexpr uint32_t kEarlyLen = 1600;   // > 31 ms @ 48 kHz
    static constexpr uint32_t kDiffLen0 = 208;
    static constexpr uint32_t kDiffLen1 = 367;
    static constexpr uint32_t kDiffLen2 = 230;
    static constexpr uint32_t kDiffLen3 = 406;

    std::array<PianoVoice, kMaxVoices> voices{};
    uint32_t rngState{0x87654321u};
    uint32_t noteSeq{};
    bool sustainPedal{};
    uint16_t edo{12};
    float pitchBendSemis{};

    bool boardInit{};
    uint8_t quality{1}; // 0=High, 1=Balanced, 2=Economy
    uint32_t boardTailSamples{};

    // coopiano BridgeAdmittance lookup (real/imag s/kg, step = 16 Hz).
    std::array<float, kAdmittanceBins> admitRe{};
    std::array<float, kAdmittanceBins> admitIm{};

    // Precomputed structural wood knock table (5 resonances over 25 ms).
    std::array<float, PianoVoice::kAttackSize> structKnock{};

    // Low-frequency spruce body modes (60..240 Hz).
    PianoBiquad belly0{};
    PianoBiquad belly1{};
    PianoBiquad belly2{};
    PianoBiquad belly3{};

    // Zero-latency StreamingSoundboard: 128 direct FIR head + partitioned overlap-save tail.
    std::array<float, kBoardBlock> boardHeadL{};
    std::array<float, kBoardBlock> boardHeadR{};
    std::array<float, 2 * kBoardBlock> boardHistory{};
    std::array<float, kBoardBlock> boardInput{};
    std::array<float, kBoardBlock> boardPrevInput{};
    std::array<float, kBoardBlock> boardTailL{};
    std::array<float, kBoardBlock> boardTailR{};
    std::array<float, kBoardParts * kBoardBins> irReL{};
    std::array<float, kBoardParts * kBoardBins> irImL{};
    std::array<float, kBoardParts * kBoardBins> irReR{};
    std::array<float, kBoardParts * kBoardBins> irImR{};
    std::array<float, kBoardParts * kBoardBins> fdlRe{};
    std::array<float, kBoardParts * kBoardBins> fdlIm{};
    uint32_t boardPos{};
    uint32_t boardCursor{};
    uint32_t boardFdlHead{};

    // Precomputed StereoReverb coefficients + DC blockers.
    float dcX0{}, dcY0{}, dcX1{}, dcY1{};
    float revHpCoef{}, revLpCoef{};
    std::array<float, 8> revFb{};

    // Fixed-storage port of coopiano's StereoReverb (reverb.hpp).
    std::array<float, kRevLen0> revLine0{};
    std::array<float, kRevLen1> revLine1{};
    std::array<float, kRevLen2> revLine2{};
    std::array<float, kRevLen3> revLine3{};
    std::array<float, kRevLen4> revLine4{};
    std::array<float, kRevLen5> revLine5{};
    std::array<float, kRevLen6> revLine6{};
    std::array<float, kRevLen7> revLine7{};
    std::array<uint32_t, 8> revHead{};
    std::array<float, 8> revFiltered{};

    std::array<float, kPredelayLen> revPre0{};
    std::array<float, kPredelayLen> revPre1{};
    uint32_t revPreHead0{}, revPreHead1{};

    std::array<float, kEarlyLen> revEarly0{};
    std::array<float, kEarlyLen> revEarly1{};
    uint32_t revEarlyHead0{}, revEarlyHead1{};

    std::array<float, kDiffLen0> revDiff0{};
    std::array<float, kDiffLen1> revDiff1{};
    std::array<float, kDiffLen2> revDiff2{};
    std::array<float, kDiffLen3> revDiff3{};
    std::array<uint32_t, 4> revDiffHead{};

    std::array<float, 2> revHpPrev{};
    std::array<float, 2> revHpState{};
};

void resetPiano(PianoState *state);
bool pianoHasPendingAudio(const PianoState &state, float threshold = 1.0e-12f);
void pianoSetEdo(PianoState *state, uint16_t edo);
void pianoMidiEvent(PianoState *state, uint8_t status, uint8_t data0, uint8_t data1);

// params: [0]=gain [0,4]=0.7, [1]=brightness [0,1]=0.6, [2]=decay [0.2,4]=1.5,
//         [3]=release_ms [20,1500]=220, [4]=detune [0,1]=0.25, [5]=hammer [0,1]=0.35,
//         [6]=quality [0,2]=1 (0=High, 1=Balanced, 2=Economy),
//         [7]=velocity_curve [0.25,2]=1 (lower boosts soft notes, higher widens dynamic range)
void processPiano(const StereoIo &io, uint32_t frames, const float *params, PianoState *state);

} // namespace audiox::effects
