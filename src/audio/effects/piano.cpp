#include "audio/effects/piano.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace audiox::effects {

#ifndef AUDIOX_DSP_RUNTIME_ONLY
namespace {

constexpr float kPi = 3.14159265359f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kFA4 = 440.0f;
constexpr float kFLimit = 17500.0f;
constexpr uint32_t kContactMaxModes = 28;
constexpr uint32_t kContactMaxStrings = 3;
constexpr uint32_t kMaxPhantoms = 10;

inline float cleanSample(float x) { return std::isfinite(x) ? x : 0.0f; }

uint64_t nextRand64(uint64_t &state) {
    uint64_t x = state ? state : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

float rand01(uint64_t &state) {
    return static_cast<float>((nextRand64(state) >> 40) & 0xFFFFFFULL) * (1.0f / 16777216.0f);
}

float randBipolar(uint64_t &state) { return rand01(state) * 2.0f - 1.0f; }

float randBipolar32(uint32_t &state) {
    uint32_t x = state ? state : 0x9e3779b9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return static_cast<float>(static_cast<int32_t>(x)) * (1.0f / 2147483648.0f);
}

float randNormal32(uint32_t &state) {
    return (randBipolar32(state) + randBipolar32(state)) * 0.70710678f;
}

inline float smoothstep(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

inline float midiToFreq(float m) {
    const float x = (m - 69.0f) / (m < 69.0f ? 48.0f : 39.0f);
    const float devCents = 14.0f * x * x * x + 16.0f * std::pow(x, 7.0f);
    return kFA4 * std::pow(2.0f, (m - 69.0f + devCents / 100.0f) / 12.0f);
}

template <size_t N>
float interpLog(float m, const float (&knots)[N][2]) {
    if (m <= knots[0][0]) return knots[0][1];
    if (m >= knots[N - 1][0]) return knots[N - 1][1];
    for (size_t i = 1; i < N; ++i) {
        if (m <= knots[i][0]) {
            const float t = (m - knots[i - 1][0]) / (knots[i][0] - knots[i - 1][0]);
            return std::exp(std::log(knots[i - 1][1]) +
                            t * (std::log(knots[i][1]) - std::log(knots[i - 1][1])));
        }
    }
    return knots[N - 1][1];
}

struct KeyParams {
    float f0;
    float L;
    float T;
    float mu;
    float mS;
    float B;
    float alpha;
    float t60_1;
    float c2;
    float mH;
    float K;
    float p;
    float fastRatio;
    float detScale;
    float fLong1;
    float sigmaH;
    float strikeLevelGain;
    float horizontalRatio;
    float longitudinalGain;
    float bridgeCoupling;
    uint32_t nStrings;
    bool hasDamper;
};

KeyParams makeKeyParams(float midi,
                        float freqHz,
                        float brightness,
                        float decayParam,
                        float detuneParam) {
    const float stiffnessScale = std::clamp(0.28f + brightness * 1.033f, 0.25f, 3.0f);
    const float feltWidthScale = std::clamp(1.82f - brightness * 0.70f, 0.65f, 2.0f);
    const float decayScale = std::clamp(decayParam / 1.36f, 0.20f, 3.0f);
    const float unisonScale = std::clamp(detuneParam * 1.40f, 0.0f, 2.5f);

    KeyParams k{};
    k.f0 = std::isfinite(freqHz) && freqHz > 0.0f ? freqHz : midiToFreq(midi);

    static constexpr float kLengthPts[][2] = {
        {21.0f, 1.92f}, {36.0f, 1.30f}, {48.0f, 0.92f}, {60.0f, 0.65f},
        {69.0f, 0.41f}, {84.0f, 0.185f}, {108.0f, 0.052f}
    };
    k.L = interpLog(midi, kLengthPts);
    k.T = (midi < 40.0f) ? 760.0f : 700.0f;
    const float c = 2.0f * k.L * k.f0;
    k.mu = k.T / (c * c);
    k.mS = k.mu * k.L;

    k.B = (7.0e-4f * std::pow(k.f0 / kFA4, 1.4f) +
           1.0e-4f * std::clamp(55.0f / k.f0, 0.0f, 2.2f)) * 0.85f;

    static constexpr float kAlphaPts[][2] = {
        {21.0f, 0.125f}, {60.0f, 0.118f}, {84.0f, 0.10f}, {108.0f, 0.065f}
    };
    k.alpha = interpLog(midi, kAlphaPts);

    static constexpr float kT60Pts[][2] = {
        {21.0f, 58.0f}, {45.0f, 48.0f}, {57.0f, 35.0f}, {69.0f, 24.0f},
        {81.0f, 14.0f}, {84.0f, 10.0f}, {96.0f, 4.2f}, {108.0f, 1.2f}
    };
    k.t60_1 = interpLog(midi, kT60Pts);

    static constexpr float kC2Pts[][2] = {
        {21.0f, 3.0f}, {33.0f, 2.5f}, {44.0f, 1.6f}, {52.0f, 1.0f},
        {60.0f, 0.6f}, {72.0f, 0.5f}, {108.0f, 0.5f}
    };
    k.c2 = 1.0e-7f * interpLog(midi, kC2Pts);

    const float trebleMix = smoothstep((midi - 84.0f) / 6.0f);
    const float trebleDecay = (midi >= 90.0f) ? 0.38f : (1.0f + (0.38f - 1.0f) * trebleMix);
    k.t60_1 *= trebleDecay * decayScale;

    const float t = std::clamp((midi - 21.0f) / 87.0f, 0.0f, 1.0f);
    k.mH = (11.0f - 7.0f * t) * 1.0e-3f * 1.3f;
    k.p = 2.85f + 0.85f * t;
    k.K = std::pow(10.0f, 10.70f + 2.15f * t);

    float trebleHammer = std::clamp(midi - 72.0f, 0.0f, 36.0f);
    trebleHammer = (trebleHammer < 3.0f) ? (trebleHammer * trebleHammer / 6.0f) : (trebleHammer - 1.5f);
    k.K *= std::pow(10.0f, 4.0f * trebleHammer / 34.5f);

    const float gentleTreble = smoothstep((midi - 84.0f) / 12.0f);
    k.K *= std::pow(10.0f, -0.4f * gentleTreble);
    k.K *= stiffnessScale;

    const float strikeOctaves = std::clamp((midi - 72.0f) / 12.0f, 0.0f, 3.0f);
    const float strikeDb = (strikeOctaves <= 1.0f) ? (-3.0f * strikeOctaves * strikeOctaves)
                                                   : (3.0f - 6.0f * strikeOctaves);
    const float topTrim = smoothstep((midi - 84.0f) / 24.0f);
    k.strikeLevelGain = std::pow(10.0f, (strikeDb - 2.0f * topTrim + 1.0f * gentleTreble) / 20.0f);

    static constexpr float kFastRatioPts[][2] = {
        {21.0f, 7.0f}, {69.0f, 6.5f}, {84.0f, 3.0f}, {96.0f, 2.0f}, {108.0f, 1.5f}
    };
    k.fastRatio = std::max(1.0f, interpLog(midi, kFastRatioPts) * 0.95f);

    k.detScale = std::clamp(620.0f / k.f0, 0.30f, 1.0f) * unisonScale;
    const float trebleUnison = smoothstep((midi - 79.0f) / 5.0f);
    k.detScale += trebleUnison * std::max(0.0f, 0.875f * (detuneParam > 0.0f ? 1.0f : 0.0f) - k.detScale);

    static constexpr float kWoundPts[][2] = {
        {21.0f, 0.75f}, {33.0f, 0.79f}, {41.0f, 0.86f}, {47.0f, 1.0f}, {108.0f, 1.0f}
    };
    k.fLong1 = 5100.0f * interpLog(midi, kWoundPts) / (2.0f * k.L);

    static constexpr float kSigmaPts[][2] = {
        {21.0f, 0.013f}, {60.0f, 0.010f}, {84.0f, 0.007f}, {108.0f, 0.004f}
    };
    k.sigmaH = interpLog(midi, kSigmaPts) * feltWidthScale;

    k.horizontalRatio = 0.4f;
    k.longitudinalGain = 0.22f;
    k.bridgeCoupling = 1.0f;
    k.nStrings = (midi < 31.0f) ? 1U : (midi < 41.0f) ? 2U : 3U;
    k.hasDamper = (k.f0 < 1400.0f);
    return k;
}

inline float bridgeTrans(const KeyParams &k, float f) {
    static constexpr float FQ[] = {250, 400, 600, 900, 1250, 1700, 2200, 3000, 4000};
    static constexpr float DB[] = {0, +1, +1, +2, +2, +8, +3, 0, 0};
    float db = 0.0f;
    if (f > FQ[0] && f < FQ[8]) {
        int i = 0;
        while (f > FQ[i + 1]) ++i;
        const float u = std::log(f / FQ[i]) / std::log(FQ[i + 1] / FQ[i]);
        db = DB[i] + u * (DB[i + 1] - DB[i]);
    }
    const float s = std::clamp(std::log(523.25f / k.f0) / std::log(523.25f / 440.0f), 0.0f, 1.0f);
    const float bass = smoothstep(std::log2(midiToFreq(56.0f) / k.f0) / (16.0f / 12.0f));
    const float low = smoothstep(std::log2(400.0f / std::max(1.0f, f)) / std::log2(400.0f / 150.0f));
    const float mid = std::exp(-0.5f * std::pow(std::log2(std::max(1.0f, f) / 850.0f) / 0.7f, 2.0f));
    float shapedDb = s * db * (1.0f - bass) + bass * (6.0f * low - 4.0f * mid);
    shapedDb += -1.5f * std::exp(-0.5f * std::pow(std::log2(std::max(1.0f, f) / 1200.0f) / 0.9f, 2.0f));
    return std::pow(10.0f, shapedDb / 20.0f) * k.strikeLevelGain;
}

inline float trebleTilt(const KeyParams &k, float f) {
    const float r = smoothstep(std::log2(k.f0 / midiToFreq(79.0f)) * 12.0f / 5.0f);
    const float x = std::log2(std::max(1.0f, f) / (1.4f * k.f0));
    if (r <= 0.0f || x <= 0.0f) return 1.0f;
    return std::pow(10.0f, -r * std::min(12.0f * x, 18.0f) / 20.0f);
}

inline float admitAt(const std::array<float, PianoState::kAdmittanceBins> &lut, float fHz, float fallback) {
    if (fHz >= 12000.0f) return fallback;
    const float pos = std::clamp(fHz / 16.0f, 0.0f, static_cast<float>(PianoState::kAdmittanceBins - 2U));
    const uint32_t idx = static_cast<uint32_t>(pos);
    const float frac = pos - static_cast<float>(idx);
    return lut[idx] + frac * (lut[idx + 1U] - lut[idx]);
}

inline float aftersoundShare(uint32_t partial) {
    return (partial == 1U) ? 0.35f : (partial == 2U) ? 0.60f : 1.0f;
}

inline float fastPolarizationDecay(const KeyParams &k, const PianoState &state, float slowSigma, float fHz) {
    const float base = std::log(1000.0f) / k.t60_1;
    float prompt = base * k.fastRatio;
    if (k.bridgeCoupling > 0.0f && fHz < 12000.0f) {
        const float ratio = std::clamp(3.0f * admitAt(state.admitRe, fHz, 1.5e-3f) / 1.5e-3f, 0.1f, 8.0f);
        prompt *= ratio;
    }
    return prompt + std::max(0.0f, slowSigma - base) * std::sqrt(k.fastRatio);
}

inline float boardRadiation(float f, float trebleCornerHz) {
    return (f * f / (f * f + 70.0f * 70.0f)) /
           (1.0f + std::pow(f / trebleCornerHz, 1.8f));
}

inline float boardModeSpacing(float f) { return 3.2f + f * 0.0042f; }

void fftComplex(float *re, float *im, uint32_t n, bool inverse) {
    for (uint32_t i = 1, j = 0; i < n; ++i) {
        uint32_t bit = n >> 1U;
        for (; j & bit; bit >>= 1U) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (uint32_t len = 2; len <= n; len <<= 1U) {
        const float ang = kTwoPi / static_cast<float>(len) * (inverse ? 1.0f : -1.0f);
        const float wlr = std::cos(ang);
        const float wli = std::sin(ang);
        for (uint32_t i = 0; i < n; i += len) {
            float wr = 1.0f, wi = 0.0f;
            const uint32_t half = len >> 1U;
            for (uint32_t j = 0; j < half; ++j) {
                const uint32_t u = i + j;
                const uint32_t v = u + half;
                const float xr = re[u], xi = im[u];
                const float yr = re[v] * wr - im[v] * wi;
                const float yi = re[v] * wi + im[v] * wr;
                re[u] = xr + yr;
                im[u] = xi + yi;
                re[v] = xr - yr;
                im[v] = xi - yi;
                const float nwr = wr * wlr - wi * wli;
                wi = wr * wli + wi * wlr;
                wr = nwr;
            }
        }
    }
    if (inverse) {
        const float inv = 1.0f / static_cast<float>(n);
        for (uint32_t i = 0; i < n; ++i) {
            re[i] *= inv;
            im[i] *= inv;
        }
    }
}

void flattenIrInPlace(float *ir, uint32_t irLen) {
    constexpr uint32_t n = 8192;
    constexpr uint32_t half = n / 2U;
    std::array<float, n> hRe{}, hIm{};
    for (uint32_t i = 0; i < irLen; ++i) hRe[i] = ir[i];
    fftComplex(hRe.data(), hIm.data(), n, false);

    std::array<float, half + 1U> logMag{}, cumSum{}, smooth{};
    float cum = 0.0f;
    for (uint32_t i = 0; i <= half; ++i) {
        const float mag = std::sqrt(hRe[i] * hRe[i] + hIm[i] * hIm[i]);
        logMag[i] = std::log(mag + 1.0e-12f);
        cum += logMag[i];
        cumSum[i] = cum;
    }
    const float sr = static_cast<float>(SAMPLE_RATE);
    for (uint32_t i = 0; i <= half; ++i) {
        const uint32_t lo = static_cast<uint32_t>(static_cast<float>(i) / 1.122f);
        const uint32_t hi = std::min(half, static_cast<uint32_t>(static_cast<float>(i) * 1.122f) + 1U);
        if (hi <= lo) {
            smooth[i] = logMag[i];
        } else {
            const float prevCum = (lo > 0U) ? cumSum[lo - 1U] : 0.0f;
            smooth[i] = (cumSum[hi] - prevCum) / static_cast<float>(hi - lo + 1U);
        }
    }

    std::array<float, n> cRe{}, cIm{};
    for (uint32_t i = 0; i <= half; ++i) {
        const float f = static_cast<float>(i) * sr / static_cast<float>(n);
        const float target = std::max(1.0e-5f, boardRadiation(f, 3800.0f)) /
                             std::sqrt(1.0f + std::pow(f / 17500.0f, 12.0f));
        const float ripple = std::clamp(logMag[i] - smooth[i], -2.302585f, 2.302585f);
        const float keep = 0.25f + 0.75f * std::clamp((450.0f - f) / 250.0f, 0.0f, 1.0f);
        const float val = std::log(target) - smooth[i] - (1.0f - keep) * ripple;
        cRe[i] = val;
        if (i > 0U && i < half) cRe[n - i] = val;
    }
    fftComplex(cRe.data(), cIm.data(), n, true);
    for (uint32_t i = 1; i < half; ++i) {
        cRe[i] *= 2.0f;
        cIm[i] *= 2.0f;
    }
    for (uint32_t i = half + 1U; i < n; ++i) {
        cRe[i] = 0.0f;
        cIm[i] = 0.0f;
    }
    fftComplex(cRe.data(), cIm.data(), n, false);
    for (uint32_t i = 0; i < n; ++i) {
        const float e = std::exp(std::clamp(cRe[i], -8.0f, 8.0f));
        const float mRe = e * std::cos(cIm[i]);
        const float mIm = e * std::sin(cIm[i]);
        const float hr = hRe[i], hi = hIm[i];
        hRe[i] = hr * mRe - hi * mIm;
        hIm[i] = hr * mIm + hi * mRe;
    }
    fftComplex(hRe.data(), hIm.data(), n, true);
    for (uint32_t i = 0; i < irLen; ++i) ir[i] = hRe[i];
}

inline void makeSpruceBelly(PianoBiquad &b, float freqHz, float q, float gain) {
    const float w0 = kTwoPi * freqHz / static_cast<float>(SAMPLE_RATE);
    const float sn = std::sin(w0);
    const float cs = std::cos(w0);
    const float alpha = sn / (2.0f * q);
    const float a0 = 1.0f + alpha;
    b.b0 = (alpha * gain) / a0;
    b.b1 = 0.0f;
    b.b2 = (-alpha * gain) / a0;
    b.a1 = (-2.0f * cs) / a0;
    b.a2 = (1.0f - alpha) / a0;
    b.z1 = b.z2 = 0.0f;
}

inline float runBiquad(PianoBiquad &b, float x) {
    const float y = b.b0 * x + b.z1;
    b.z1 = b.b1 * x - b.a1 * y + b.z2;
    b.z2 = b.b2 * x - b.a2 * y;
    if (std::fabs(b.z1) < 1.0e-20f) b.z1 = 0.0f;
    if (std::fabs(b.z2) < 1.0e-20f) b.z2 = 0.0f;
    return y;
}

void initSoundboard(PianoState &state) {
    state.boardInit = true;
    const float sr = static_cast<float>(SAMPLE_RATE);

    // 1. Precompute structural wood knock table once.
    {
        static constexpr float kStructFreq[5] = {89.0f, 117.0f, 163.0f, 231.0f, 277.0f};
        static constexpr float kStructWeight[5] = {1.0f, 0.65f, 0.32f, 0.20f, 0.28f};
        state.structKnock.fill(0.0f);
        for (int j = 0; j < 5; ++j) {
            const float decay = 8.0f + 0.01f * kStructFreq[j];
            for (uint32_t i = 0; i < PianoVoice::kAttackSize; ++i) {
                const float tm = static_cast<float>(i) / sr;
                const float rise = 1.0f - std::exp(-tm / 0.003f);
                state.structKnock[i] += kStructWeight[j] * rise * rise *
                                        std::exp(-decay * tm) * std::sin(kTwoPi * kStructFreq[j] * tm);
            }
        }
    }

    // 2. Build coopiano BridgeAdmittance table (16 Hz spacing, mean 1.5e-3 s/kg in 150-300 Hz).
    {
        uint64_t admitRng = 0x6272696467655aULL;
        constexpr uint32_t kMaxPlateModes = 650;
        std::array<float, kMaxPlateModes> fm{}, sm{}, am{};
        uint32_t modeCount = 0;
        for (float f = 55.0f; f < 14400.0f && modeCount < kMaxPlateModes;
             f += 15.0f * (0.6f + 0.8f * rand01(admitRng))) {
            const float phi2 = -std::log(std::max(1.0e-6f, rand01(admitRng)));
            fm[modeCount] = f;
            sm[modeCount] = kPi * 0.03f * f;
            am[modeCount] = phi2;
            ++modeCount;
        }
        for (uint32_t i = 1; i < PianoState::kAdmittanceBins; ++i) {
            const float f = static_cast<float>(i) * 16.0f;
            const float w = kTwoPi * f;
            float yr = 0.0f, yi = 0.0f;
            for (uint32_t m = 0; m < modeCount; ++m) {
                const float wm = kTwoPi * fm[m];
                const float dr = wm * wm - w * w;
                const float di = 2.0f * sm[m] * w;
                const float denom = dr * dr + di * di + 1.0e-12f;
                yr += am[m] * (w * di) / denom;
                yi += am[m] * (w * dr) / denom;
            }
            const float trend = 1.0f / (1.0f + f / 400.0f);
            state.admitRe[i] = yr * trend;
            state.admitIm[i] = yi * trend;
        }
        state.admitRe[0] = state.admitRe[1];
        state.admitIm[0] = 0.0f;
        float sum = 0.0f;
        int cnt = 0;
        for (uint32_t i = 9; i <= 19; ++i) {
            sum += state.admitRe[i];
            ++cnt;
        }
        const float scale = 1.5e-3f / std::max(1.0e-12f, sum / static_cast<float>(cnt));
        for (uint32_t i = 0; i < PianoState::kAdmittanceBins; ++i) {
            state.admitRe[i] *= scale;
            state.admitIm[i] *= scale;
        }
    }

    // 3. Build 4096-tap modal spruce soundboard IR.
    {
        constexpr uint32_t kIrLen = PianoState::kBoardBlock * (PianoState::kBoardParts + 1U);
        std::array<float, kIrLen> irL{}, irR{};
        uint64_t rng = 0xb0a4d5eedULL;
        float f = 48.0f;
        while (f < 16500.0f) {
            float t60 = (0.04f + 0.30f * std::pow(100.0f / f, 0.7f)) * 1.10f;
            t60 = std::min(t60, 0.45f * 1.10f);
            const float sig = std::log(1000.0f) / t60;
            const float amp = boardRadiation(f, 3800.0f) * std::pow(10.0f, randBipolar(rng) * 3.0f / 20.0f);
            const float phL = rand01(rng) * kTwoPi;
            const float coher = std::clamp(f / 700.0f, 0.0f, 1.0f);
            const float phR = phL + coher * randBipolar(rng) * kPi;
            const float ampR = amp * std::pow(10.0f, coher * randBipolar(rng) * 3.0f / 20.0f);

            const float r = std::exp(-sig / sr);
            const float w = kTwoPi * f / sr;
            const float stRe = r * std::cos(w);
            const float stIm = r * std::sin(w);
            float zLr = amp * std::cos(phL), zLi = amp * std::sin(phL);
            float zRr = ampR * std::cos(phR), zRi = ampR * std::sin(phR);

            const uint32_t len = std::min<uint32_t>(kIrLen, static_cast<uint32_t>(t60 * 1.15f * sr));
            for (uint32_t i = 0; i < len; ++i) {
                irL[i] += zLi;
                irR[i] += zRi;
                const float nLr = zLr * stRe - zLi * stIm;
                zLi = zLr * stIm + zLi * stRe;
                zLr = nLr;
                const float nRr = zRr * stRe - zRi * stIm;
                zRi = zRr * stIm + zRi * stRe;
                zRr = nRr;
            }
            f += boardModeSpacing(f) * (0.75f + 0.5f * rand01(rng));
        }

        flattenIrInPlace(irL.data(), kIrLen);
        flattenIrInPlace(irR.data(), kIrLen);

        float energy = 0.0f;
        for (uint32_t i = 0; i < kIrLen; ++i) energy += irL[i] * irL[i] + irR[i] * irR[i];
        const float normScale = 1.0f / std::sqrt(std::max(1.0e-12f, energy * 0.5f));
        for (uint32_t i = 0; i < kIrLen; ++i) {
            irL[i] *= normScale;
            irR[i] *= normScale;
        }

        for (uint32_t i = 0; i < PianoState::kBoardBlock; ++i) {
            state.boardHeadL[i] = irL[i];
            state.boardHeadR[i] = irR[i];
        }
        for (uint32_t p = 0; p < PianoState::kBoardParts; ++p) {
            std::array<float, PianoState::kBoardFft> fftReL{}, fftImL{}, fftReR{}, fftImR{};
            const uint32_t base = PianoState::kBoardBlock * (p + 1U);
            for (uint32_t i = 0; i < PianoState::kBoardBlock; ++i) {
                fftReL[i] = irL[base + i];
                fftReR[i] = irR[base + i];
            }
            fftComplex(fftReL.data(), fftImL.data(), PianoState::kBoardFft, false);
            fftComplex(fftReR.data(), fftImR.data(), PianoState::kBoardFft, false);
            const uint32_t off = p * PianoState::kBoardBins;
            for (uint32_t b = 0; b < PianoState::kBoardBins; ++b) {
                state.irReL[off + b] = fftReL[b];
                state.irImL[off + b] = fftImL[b];
                state.irReR[off + b] = fftReR[b];
                state.irImR[off + b] = fftImR[b];
            }
        }
    }

    state.boardHistory.fill(0.0f);
    state.boardInput.fill(0.0f);
    state.boardPrevInput.fill(0.0f);
    state.boardTailL.fill(0.0f);
    state.boardTailR.fill(0.0f);
    state.fdlRe.fill(0.0f);
    state.fdlIm.fill(0.0f);
    state.boardPos = state.boardCursor = state.boardFdlHead = 0;

    makeSpruceBelly(state.belly0, 82.0f, 3.0f, 0.24f);
    makeSpruceBelly(state.belly1, 134.0f, 3.4f, 0.20f);
    makeSpruceBelly(state.belly2, 198.0f, 3.8f, 0.16f);
    makeSpruceBelly(state.belly3, 278.0f, 4.0f, 0.12f);

    state.dcX0 = state.dcY0 = state.dcX1 = state.dcY1 = 0.0f;

    // 4. Precompute StereoReverb constants once.
    state.revHpCoef = std::exp(-kTwoPi * 150.0f / sr);
    state.revLpCoef = std::exp(-kTwoPi * 5500.0f / sr);
    static constexpr uint32_t kRevLens[8] = {
        PianoState::kRevLen0, PianoState::kRevLen1, PianoState::kRevLen2, PianoState::kRevLen3,
        PianoState::kRevLen4, PianoState::kRevLen5, PianoState::kRevLen6, PianoState::kRevLen7,
    };
    for (int i = 0; i < 8; ++i) {
        state.revFb[i] = std::pow(10.0f, -3.0f * static_cast<float>(kRevLens[i]) / (sr * 1.1f));
    }

    state.revLine0.fill(0.0f); state.revLine1.fill(0.0f);
    state.revLine2.fill(0.0f); state.revLine3.fill(0.0f);
    state.revLine4.fill(0.0f); state.revLine5.fill(0.0f);
    state.revLine6.fill(0.0f); state.revLine7.fill(0.0f);
    state.revHead.fill(0U);
    state.revFiltered.fill(0.0f);
    state.revPre0.fill(0.0f); state.revPre1.fill(0.0f);
    state.revPreHead0 = state.revPreHead1 = 0;
    state.revEarly0.fill(0.0f); state.revEarly1.fill(0.0f);
    state.revEarlyHead0 = state.revEarlyHead1 = 0;
    state.revDiff0.fill(0.0f); state.revDiff1.fill(0.0f);
    state.revDiff2.fill(0.0f); state.revDiff3.fill(0.0f);
    state.revDiffHead.fill(0U);
    state.revHpPrev.fill(0.0f);
    state.revHpState.fill(0.0f);
}

void processSoundboardSample(PianoState &state, float inSample, uint32_t activeParts, float &outL, float &outR) {
    constexpr uint32_t B = PianoState::kBoardBlock;
    state.boardInput[state.boardPos] = inSample;
    state.boardCursor = (state.boardCursor + B - 1U) % B;
    state.boardHistory[state.boardCursor] = state.boardHistory[state.boardCursor + B] = inSample;
    const float *hist = state.boardHistory.data() + state.boardCursor;
    float firL = 0.0f, firR = 0.0f;
    for (uint32_t tap = 0; tap < B; ++tap) {
        const float s = hist[tap];
        firL += s * state.boardHeadL[tap];
        firR += s * state.boardHeadR[tap];
    }
    const float belly = runBiquad(state.belly0, inSample) +
                        runBiquad(state.belly1, inSample) +
                        runBiquad(state.belly2, inSample) +
                        runBiquad(state.belly3, inSample);
    outL = firL + state.boardTailL[state.boardPos] + belly * 0.55f;
    outR = firR + state.boardTailR[state.boardPos] + belly * 0.55f;

    if (++state.boardPos == B) {
        if (activeParts > 0U) {
            std::array<float, PianoState::kBoardFft> inRe{}, inIm{}, accReL{}, accImL{}, accReR{}, accImR{};
            for (uint32_t i = 0; i < B; ++i) {
                inRe[i] = state.boardPrevInput[i];
                inRe[B + i] = state.boardInput[i];
                state.boardPrevInput[i] = state.boardInput[i];
            }
            fftComplex(inRe.data(), inIm.data(), PianoState::kBoardFft, false);

            const uint32_t headOff = state.boardFdlHead * PianoState::kBoardBins;
            for (uint32_t b = 0; b < PianoState::kBoardBins; ++b) {
                state.fdlRe[headOff + b] = inRe[b];
                state.fdlIm[headOff + b] = inIm[b];
            }

            for (uint32_t p = 0; p < activeParts; ++p) {
                const uint32_t slot = (state.boardFdlHead + PianoState::kBoardParts - p) % PianoState::kBoardParts;
                const uint32_t sOff = slot * PianoState::kBoardBins;
                const uint32_t hOff = p * PianoState::kBoardBins;
                for (uint32_t b = 0; b < PianoState::kBoardBins; ++b) {
                    const float xr = state.fdlRe[sOff + b];
                    const float xi = state.fdlIm[sOff + b];
                    const float hrL = state.irReL[hOff + b], hiL = state.irImL[hOff + b];
                    accReL[b] += xr * hrL - xi * hiL;
                    accImL[b] += xr * hiL + xi * hrL;
                    const float hrR = state.irReR[hOff + b], hiR = state.irImR[hOff + b];
                    accReR[b] += xr * hrR - xi * hiR;
                    accImR[b] += xr * hiR + xi * hrR;
                }
            }
            for (uint32_t b = 1; b < B; ++b) {
                const uint32_t mirror = PianoState::kBoardFft - b;
                accReL[mirror] = accReL[b];
                accImL[mirror] = -accImL[b];
                accReR[mirror] = accReR[b];
                accImR[mirror] = -accImR[b];
            }
            fftComplex(accReL.data(), accImL.data(), PianoState::kBoardFft, true);
            fftComplex(accReR.data(), accImR.data(), PianoState::kBoardFft, true);
            for (uint32_t i = 0; i < B; ++i) {
                state.boardTailL[i] = accReL[B + i];
                state.boardTailR[i] = accReR[B + i];
            }
            state.boardFdlHead = (state.boardFdlHead + 1U) % PianoState::kBoardParts;
        } else {
            state.boardTailL.fill(0.0f);
            state.boardTailR.fill(0.0f);
        }
        state.boardPos = 0;
    }
}

template <size_t N>
inline float stepAllpass(std::array<float, N> &buf, uint32_t &head, float value) {
    constexpr float kDiff = 0.6f;
    const float delayed = buf[head];
    const float out = delayed - kDiff * value;
    const float pushed = value + kDiff * out;
    buf[head] = std::fabs(pushed) < 1.0e-20f ? 0.0f : pushed;
    if (++head == N) head = 0;
    return out;
}

template <size_t N>
inline float tapDelay(const std::array<float, N> &buf, uint32_t head, uint32_t lag) {
    return buf[(head + N - lag) % N];
}

template <size_t N>
inline void pushDelay(std::array<float, N> &buf, uint32_t &head, float value) {
    buf[head] = std::fabs(value) < 1.0e-20f ? 0.0f : value;
    if (++head == N) head = 0;
}

void processReverbSample(PianoState &st, float mix, bool lateEnabled, float &left, float &right) {
    if (mix <= 1.0e-5f) return;
    const float hpCoef = st.revHpCoef;
    const float lpCoef = st.revLpCoef;
    constexpr float kNorm = 0.35355339f;

    float in[2] = {left, right};
    for (int c = 0; c < 2; ++c) {
        const float val = in[c] - st.revHpPrev[c] + hpCoef * st.revHpState[c];
        st.revHpPrev[c] = in[c];
        st.revHpState[c] = std::fabs(val) < 1.0e-20f ? 0.0f : val;
    }
    in[0] = st.revPre0[st.revPreHead0];
    pushDelay(st.revPre0, st.revPreHead0, st.revHpState[0]);
    in[1] = st.revPre1[st.revPreHead1];
    pushDelay(st.revPre1, st.revPreHead1, st.revHpState[1]);

    const float earlyL = 0.55f * tapDelay(st.revEarly0, st.revEarlyHead0, 336U) +
                         0.30f * tapDelay(st.revEarly1, st.revEarlyHead1, 816U) -
                         0.15f * tapDelay(st.revEarly0, st.revEarlyHead0, 1392U);
    const float earlyR = 0.55f * tapDelay(st.revEarly1, st.revEarlyHead1, 528U) +
                         0.30f * tapDelay(st.revEarly0, st.revEarlyHead0, 1104U) -
                         0.15f * tapDelay(st.revEarly1, st.revEarlyHead1, 1488U);
    pushDelay(st.revEarly0, st.revEarlyHead0, in[0]);
    pushDelay(st.revEarly1, st.revEarlyHead1, in[1]);

    if (!lateEnabled) {
        left += mix * 0.55f * earlyL;
        right += mix * 0.55f * earlyR;
        return;
    }

    const float dl = stepAllpass(st.revDiff1, st.revDiffHead[1], stepAllpass(st.revDiff0, st.revDiffHead[0], in[0]));
    const float dr = stepAllpass(st.revDiff3, st.revDiffHead[3], stepAllpass(st.revDiff2, st.revDiffHead[2], in[1]));

    const float del[8] = {
        st.revLine0[st.revHead[0]], st.revLine1[st.revHead[1]],
        st.revLine2[st.revHead[2]], st.revLine3[st.revHead[3]],
        st.revLine4[st.revHead[4]], st.revLine5[st.revHead[5]],
        st.revLine6[st.revHead[6]], st.revLine7[st.revHead[7]],
    };
    const float lateL = del[0] + del[1] - del[2] - del[3] + del[4] + del[5] - del[6] - del[7];
    const float lateR = del[0] - del[1] + del[2] - del[3] + del[4] - del[5] + del[6] - del[7];

    float mixed[8]{};
    for (int i = 0; i < 8; ++i) {
        float f = (1.0f - lpCoef) * del[i] + lpCoef * st.revFiltered[i];
        if (std::fabs(f) < 1.0e-20f) f = 0.0f;
        st.revFiltered[i] = f;
        mixed[i] = f;
    }
    for (int width = 1; width < 8; width *= 2) {
        for (int start = 0; start < 8; start += 2 * width) {
            for (int j = 0; j < width; ++j) {
                const float a = mixed[start + j], b = mixed[start + j + width];
                mixed[start + j] = a + b;
                mixed[start + j + width] = a - b;
            }
        }
    }
    static constexpr uint32_t kRevLens[8] = {
        PianoState::kRevLen0, PianoState::kRevLen1, PianoState::kRevLen2, PianoState::kRevLen3,
        PianoState::kRevLen4, PianoState::kRevLen5, PianoState::kRevLen6, PianoState::kRevLen7,
    };
    static constexpr float kInputRight[8] = {1, 1, 1, 1, -1, -1, -1, -1};
    float *lines[8] = {
        st.revLine0.data(), st.revLine1.data(), st.revLine2.data(), st.revLine3.data(),
        st.revLine4.data(), st.revLine5.data(), st.revLine6.data(), st.revLine7.data(),
    };
    for (int i = 0; i < 8; ++i) {
        const float v = kNorm * (dl + kInputRight[i] * dr + st.revFb[i] * mixed[i]);
        lines[i][st.revHead[i]] = std::fabs(v) < 1.0e-20f ? 0.0f : v;
        if (++st.revHead[i] == kRevLens[i]) st.revHead[i] = 0;
    }

    left += mix * (0.45f * earlyL + 0.70f * kNorm * lateL);
    right += mix * (0.45f * earlyR + 0.70f * kNorm * lateR);
}

inline float limitOutput(float x) {
    constexpr float kKnee = 0.8f;
    const float a = std::fabs(x);
    if (a <= kKnee) return x;
    return std::copysign(kKnee + (1.0f - kKnee) * std::tanh((a - kKnee) / (1.0f - kKnee)), x);
}

struct ContactString {
    uint32_t nModes{};
    std::array<float, kContactMaxModes> w{};
    std::array<float, kContactMaxModes> sig{};
    std::array<float, kContactMaxModes> g{};
    std::array<float, kContactMaxModes> sA{};
    std::array<float, kContactMaxModes> wBr{};
    std::array<float, kContactMaxModes> q{};
    std::array<float, kContactMaxModes> qd{};
};

void buildContactString(const KeyParams &k,
                        const PianoState &state,
                        float detuneCents,
                        uint32_t maxModes,
                        ContactString &s) {
    const float f0 = k.f0 * std::pow(2.0f, detuneCents / 1200.0f);
    const float sig1 = std::log(1000.0f) / k.t60_1;
    const float Zs = std::sqrt(k.T * k.mS / k.L);
    uint32_t count = 0;
    for (uint32_t n = 1; n <= maxModes; ++n) {
        const float nf = static_cast<float>(n);
        float fn = nf * f0 * std::sqrt(1.0f + k.B * nf * nf);
        if (fn > kFLimit) break;
        const float sig = sig1 + k.c2 * (fn * fn - f0 * f0) / (1.0f + fn / 2500.0f) +
                          0.8f * std::pow(fn / 4000.0f, 3.0f);
        if (k.bridgeCoupling > 0.0f && fn < 12000.0f) {
            fn += k.bridgeCoupling * f0 * Zs * admitAt(state.admitIm, fn, 0.0f) / kPi;
        }
        const float wn = kTwoPi * fn;
        s.w[count] = wn;
        s.sig[count] = sig;
        const float hw = std::exp(-0.5f * std::pow(nf * kPi * k.sigmaH / k.L, 2.0f));
        const float sa = std::sin(nf * kPi * k.alpha) * hw;
        s.sA[count] = sa;
        s.g[count] = 2.0f / k.mS * sa;
        s.wBr[count] = k.T * (nf * kPi / k.L) * ((n & 1U) ? -1.0f : 1.0f) *
                       bridgeTrans(k, fn) * trebleTilt(k, fn);
        s.q[count] = 0.0f;
        s.qd[count] = 0.0f;
        ++count;
    }
    s.nModes = count;
}

void triggerPianoVoice(PianoVoice &v,
                       PianoState &state,
                       float brightness,
                       float decayParam,
                       float releaseMs,
                       float detune,
                       float hammer,
                       uint8_t quality,
                       float velocityCurve) {
    // Keep released/sustained: a note-off may arrive in the same block as its note-on.
    v.needsTrigger = false;
    v.releaseAge = 0;
    v.dampNoisePos = v.dampNoiseLen = 0;

    float freq = tuning::clampPitchHz(v.pitchHz) * std::pow(2.0f, state.pitchBendSemis / 12.0f);
    float midi = tuning::freqToMidi(freq);
    while (midi < 21.0f) {
        midi += 12.0f;
        freq *= 2.0f;
    }
    while (midi > 108.0f) {
        midi -= 12.0f;
        freq *= 0.5f;
    }

    const KeyParams k = makeKeyParams(midi, freq, brightness, decayParam, detune);
    v.f0 = k.f0;
    v.hasDamper = k.hasDamper;
    v.damperScale = std::clamp(releaseMs / 220.0f, 0.15f, 4.0f);
    v.damperSamples = static_cast<uint32_t>(0.040f * static_cast<float>(SAMPLE_RATE));

    const float velocity = std::clamp(static_cast<float>(v.velocity) / 127.0f, 0.02f, 1.0f);
    const float effVel = 0.20f + 0.80f * std::pow(velocity, 1.15f * velocityCurve);
    const float vH0 = 6.0f * std::pow(effVel, 1.35f);

    const uint32_t noteSeedBit = static_cast<uint32_t>(std::floor(k.f0 * 1024.0f + 0.5f));
    uint64_t tuningRng = 0x7069616e6fULL ^ noteSeedBit;
    uint64_t strikeRng = 0x51a90ULL ^ (static_cast<uint64_t>(noteSeedBit) * 0x9e3779b97f4a7c15ULL) ^ v.age;

    const uint32_t effStrings = (quality == 0U) ? k.nStrings
                              : (quality == 1U) ? std::min<uint32_t>(k.nStrings, 2U)
                                                : 1U;
    const uint32_t maxStringModes = (quality == 0U)
        ? ((effStrings == 1U) ? 28U : (effStrings == 2U) ? 22U : 16U)
        : (quality == 1U)
            ? ((effStrings == 1U) ? 20U : 14U)
            : 14U;
    const uint32_t maxPhantoms = (quality == 0U) ? 10U : (quality == 1U) ? 6U : 0U;

    // Solve hammer contact once against an equivalent single-string stack scaled by effStrings,
    // which cuts ODE cost up to 3x while preserving the identical contact force curve.
    ContactString contactStr{};
    buildContactString(k, state, 0.0f, maxStringModes, contactStr);

    const float sr = static_cast<float>(SAMPLE_RATE);
    const uint32_t os = (midi >= 84.0f) ? 16U : (midi >= 70.0f) ? 12U : 8U;
    const float dt = 1.0f / (sr * static_cast<float>(os));
    const uint32_t maxSteps = os * 360U;

    float yH = 0.0f, vH = vH0;
    bool touched = false, separated = false;
    uint32_t coff = 0;
    v.attack.fill(0.0f);

    const float effScale = static_cast<float>(effStrings);
    const float baseMirrorGain = (1.0f + k.horizontalRatio) * effScale;

    for (uint32_t step = 0; step < maxSteps; ++step) {
        if (separated && (step % os) == 0U) break;
        if ((step % os) == 0U && coff < PianoVoice::kAttackSize) {
            float fb = 0.0f;
            for (uint32_t n = 0; n < contactStr.nModes; ++n) fb += contactStr.wBr[n] * contactStr.q[n];
            v.attack[coff++] = fb * baseMirrorGain;
        }
        float yS = 0.0f;
        for (uint32_t n = 0; n < contactStr.nModes; ++n) yS += contactStr.sA[n] * contactStr.q[n];
        const float delta = yH - yS;
        float force = 0.0f;
        bool inContact = false;
        if (!separated && delta > 0.0f) {
            inContact = true;
            float ydS = 0.0f;
            for (uint32_t n = 0; n < contactStr.nModes; ++n) ydS += contactStr.sA[n] * contactStr.qd[n];
            const float ddot = vH - ydS;
            force = k.K * std::pow(delta, k.p) * std::max(0.0f, 1.0f + 0.12f * ddot);
            if (!std::isfinite(force) || force < 0.0f) force = 0.0f;
            force = std::min(force, 2000.0f);
        }
        for (uint32_t n = 0; n < contactStr.nModes; ++n) {
            contactStr.qd[n] += dt * (-contactStr.w[n] * contactStr.w[n] * contactStr.q[n] -
                                      2.0f * contactStr.sig[n] * contactStr.qd[n] + contactStr.g[n] * force);
            contactStr.q[n] += dt * contactStr.qd[n];
        }
        if (inContact) touched = true;
        if (!separated && touched && !inContact && vH < 0.0f) separated = true;
        vH -= dt * (force * effScale) / k.mH;
        yH += dt * vH;
    }

    v.coff = coff;
    v.attackPos = 0;

    // Distribute contact (q, qd) into prompt/aftersound modes across effStrings detuned strings.
    const float ds = v.damperScale;
    const float keyDampSig = k.hasDamper
        ? (std::log(1000.0f) / std::clamp(ds * 0.25f * std::pow(220.0f / k.f0, 0.3f), 0.06f * ds, 0.45f * ds))
        : 0.0f;

    const float upper = smoothstep(std::log2(k.f0 / midiToFreq(72.0f)) * 3.0f);
    const float high = smoothstep(std::log2(k.f0 / midiToFreq(76.0f)) * 4.0f);
    const float topTail = smoothstep(std::log2(k.f0 / midiToFreq(84.0f)) * 2.0f);
    const float lastOctave = smoothstep(std::log2(k.f0 / midiToFreq(96.0f)));
    const float midRatio = std::clamp(k.f0 / 350.0f, 0.0f, 1.0f);
    const float midLongScale = midRatio * midRatio * (3.0f - 2.0f * midRatio);

    static constexpr float kDet3[3] = {-1.15f, 0.1f, 0.7f};
    static constexpr float kDet2[2] = {-0.75f, 0.75f};

    uint32_t mCount = 0;
    float peakAmp = 0.0f;
    float tonePeakAmp = 0.0f;

    struct ParentPool { float re, im, w, sig; };
    std::array<ParentPool, 10> parV{};
    uint32_t pvCount = 0;

    for (uint32_t si = 0; si < effStrings; ++si) {
        const float asym = (effStrings == 2U) ? (si == 0U ? 0.25f : -0.25f) : 0.0f;
        const float mirrorW = (1.0f + k.horizontalRatio) * (1.0f + asym + 0.13f * randBipolar(strikeRng));
        const float dCents = (effStrings == 1U)
            ? 0.0f
            : ((effStrings == 2U ? kDet2[si] : kDet3[si]) * k.detScale * (0.8f + 0.4f * randBipolar(tuningRng)));
        const float detRatio = std::pow(2.0f, dCents / 1200.0f);

        for (uint32_t n = 0; n < contactStr.nModes && mCount + 1U < PianoVoice::kMaxModes; ++n) {
            const float w = contactStr.w[n] * detRatio;
            float sg = contactStr.sig[n];
            const float q = contactStr.q[n];
            const float qd = contactStr.qd[n];
            if (q == 0.0f && qd == 0.0f) continue;

            const float wBr = contactStr.wBr[n] * mirrorW;
            const float dampSig = k.hasDamper ? keyDampSig : sg;
            float sgv = fastPolarizationDecay(k, state, sg, w / kTwoPi);
            sg *= 1.0f - 0.45f * topTail - 0.25f * lastOctave;
            const float loss = upper * 0.6f * static_cast<float>(std::min<uint32_t>(n, 3U));
            sg += loss;
            sgv += loss;

            const float earlyRate = ((n == 0U) ? 10.0f : (5.0f + 2.0f * std::min<uint32_t>(n, 3U) + 3.0f * high)) *
                                    (1.0f + 0.6f * lastOctave);
            const float earlyMix = (n == 0U) ? high : upper;
            sgv += earlyMix * std::max(0.0f, earlyRate - sgv);

            const float tailScale = (n == 0U) ? 1.0f : (n == 1U) ? (0.85f - 0.20f * high) : (0.75f - 0.25f * high);
            const float share = k.horizontalRatio * aftersoundShare(n + 1U) * (1.0f + upper * (tailScale - 1.0f));

            const float sv = 1.0f / (1.0f + share);
            const float zvRe = sv * q * wBr;
            const float zvIm = -sv * ((qd + sgv * q) / w) * wBr;
            const float ampV = std::sqrt(zvRe * zvRe + zvIm * zvIm);
            const float rV = std::exp(-sgv / sr);
            const float rVR = std::exp(-std::max(dampSig, sgv) / sr);
            const float wStep = w / sr;
            const float cW = std::cos(wStep), sW = std::sin(wStep);
            v.modes[mCount++] = {zvRe, zvIm, rV * cW, rV * sW, rVR * cW, rVR * sW, false};

            // Horizontal polarization: add micro-detune; in Economy (1-string), keep subtle unison warmth.
            const float epsH = (effStrings == 1U && detune > 0.0f)
                ? (k.detScale * 0.000577f) // ~1 cent in radians fraction
                : (2.5e-6f * (1.0f + 0.8f * randBipolar(tuningRng)));
            const float dw = (wStep * epsH);
            const float cWh = cW - sW * dw;
            const float sWh = sW + cW * dw;
            const float sh = share * sv;
            const float zhRe = sh * q * wBr;
            const float zhIm = -sh * ((qd + sg * q) / (w * (1.0f + epsH))) * wBr;
            const float ampH = std::sqrt(zhRe * zhRe + zhIm * zhIm);
            const float rH = std::exp(-sg / sr);
            const float rHR = std::exp(-std::max(dampSig, sg) / sr);
            v.modes[mCount++] = {zhRe, zhIm, rH * cWh, rH * sWh, rHR * cWh, rHR * sWh, false};

            peakAmp = std::max({peakAmp, ampV, ampH});
            tonePeakAmp = std::max({tonePeakAmp, ampV, ampH});

            if (si == 0U && maxPhantoms > 0U && midLongScale > 0.0f &&
                (w / kTwoPi) < 3500.0f && pvCount < parV.size()) {
                parV[pvCount++] = {zvRe, zvIm, w, sgv};
            }
        }
    }

    if (maxPhantoms > 0U && midLongScale > 0.0f && pvCount >= 2U) {
        uint32_t phAdded = 0;
        for (uint32_t i = 0; i < pvCount && phAdded < maxPhantoms && mCount < PianoVoice::kMaxModes; ++i) {
            for (uint32_t j = i; j < pvCount && phAdded < maxPhantoms && mCount < PianoVoice::kMaxModes; ++j) {
                if (j - i > 2U) continue;
                const float wPh = parV[i].w + parV[j].w;
                const float fPh = wPh / kTwoPi;
                if (fPh > 6500.0f) continue;
                const float sel = (i == j) ? 0.5f : 1.0f;
                const float det = std::fabs(fPh / std::max(1.0f, k.fLong1) - 1.0f);
                const float longGain = 1.0f + 0.6f * std::exp(-(det * det) / (2.0f * 0.08f * 0.08f));
                const float soften = 1.0f / (1.0f + std::pow(fPh / 1400.0f, 3.0f));
                const float g = k.longitudinalGain * sel * longGain * midLongScale * soften;
                const float zRe = g * (parV[i].re * parV[j].re - parV[i].im * parV[j].im);
                const float zIm = g * (parV[i].re * parV[j].im + parV[i].im * parV[j].re);
                const float ampPh = std::sqrt(zRe * zRe + zIm * zIm);
                if (ampPh < peakAmp * 1.0e-4f) continue;
                const float sgPh = parV[i].sig + parV[j].sig;
                const float rPh = std::exp(-sgPh / sr);
                const float rPhR = std::exp(-std::max(2.0f * keyDampSig, sgPh) / sr);
                const float wPhStep = wPh / sr;
                const float cP = std::cos(wPhStep), sP = std::sin(wPhStep);
                v.modes[mCount++] = {zRe, zIm, rPh * cP, rPh * sP, rPhR * cP, rPhR * sP, true};
                peakAmp = std::max(peakAmp, ampPh);
                ++phAdded;
            }
        }
    }

    v.modeCount = mCount;
    v.peakAmp = std::max(peakAmp, 1.0e-6f);
    v.tonePeakAmp = std::max(tonePeakAmp, 1.0e-6f);

    const float knockScaleParam = hammer / 0.35f;
    const uint32_t kLen = std::min<uint32_t>(PianoVoice::kAttackSize, static_cast<uint32_t>(0.012f * sr));
    const uint32_t sLen = PianoVoice::kAttackSize;
    v.attackLen = std::max({v.coff, kLen, sLen});

    const float excess = std::max(0.0f, velocity - 0.5f);
    const float restrained = std::min(velocity, 0.5f) + 0.12f * std::tanh(excess / 0.12f);
    const float lowMid = std::clamp(std::log2(880.0f / k.f0), 0.0f, 1.0f);
    const float knockVel = velocity + lowMid * (restrained - velocity);
    const float actionGain = 2.2f * knockScaleParam * v.tonePeakAmp * knockVel;
    const float trebleKnock = smoothstep(std::log2(k.f0 / midiToFreq(84.0f)));
    const float topOctave = smoothstep(std::log2(k.f0 / midiToFreq(96.0f)));
    const float thump = actionGain * (1.0f + 0.8f * trebleKnock * (1.0f - topOctave));

    float lpa = 0.0f, lpb = 0.0f;
    for (uint32_t i = 0; i < kLen; ++i) {
        const float x = static_cast<float>(i) / static_cast<float>(kLen);
        const float pulse = std::sin(kPi * x) * std::sin(kPi * x);
        lpa = 0.92f * lpa + 0.08f * randNormal32(state.rngState);
        lpb = 0.92f * lpb + 0.08f * lpa;
        v.attack[i] += thump * (pulse + 3.4f * lpb * std::sin(kPi * x));
    }

    const float body = smoothstep(std::log2(k.f0 / midiToFreq(68.0f)) * 1.5f);
    if (knockScaleParam > 0.0f && body > 0.0f) {
        const float scale = 0.20f * body * actionGain;
        for (uint32_t i = 0; i < v.attackLen; ++i) {
            v.attack[i] += scale * state.structKnock[i];
        }
    }

    const float scrapeGain = 0.011f * knockScaleParam * v.tonePeakAmp * std::pow(velocity, 1.8f);
    float h1 = 0.0f, x1 = 0.0f, lp2 = 0.0f;
    for (uint32_t i = 0; i < sLen; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(sLen);
        lp2 = 0.45f * lp2 + 0.55f * randNormal32(state.rngState);
        const float hp = lp2 - x1 + 0.93f * h1;
        x1 = lp2;
        h1 = hp;
        const float env = std::exp(-7.0f * u) * (1.0f - std::exp(-40.0f * u));
        v.attack[i] += scrapeGain * hp * env;
    }

    if (knockScaleParam > 0.0f && trebleKnock > 0.0f) {
        float ma = 0.0f, mb = 0.0f, mc = 0.0f;
        for (uint32_t i = 0; i < kLen; ++i) {
            const float tm = static_cast<float>(i) / sr;
            const float env = (1.0f - std::exp(-tm / 0.0015f)) * std::exp(-tm / 0.004f);
            ma = 0.8f * ma + 0.2f * randNormal32(state.rngState);
            mb = 0.8f * mb + 0.2f * ma;
            mc = 0.8f * mc + 0.2f * mb;
            v.attack[i] += 11.0f * trebleKnock * actionGain * env * mc;
        }
    }

    v.dampNoiseLen = k.hasDamper ? static_cast<uint32_t>(0.030f * sr) : 0U;
    v.dampNoiseGain = 0.0035f * knockScaleParam * v.tonePeakAmp * (0.4f + 0.6f * velocity) *
                      std::clamp(std::pow(261.0f / k.f0, 0.3f), 0.5f, 1.4f);
    v.dampNoiseLp = 0.0f;
    v.dampNoisePos = 0U;
}

} // namespace
#endif

void resetPiano(PianoState *state) {
    if (!state) return;
    for (auto &v : state->voices) {
        v.active = false;
        v.released = false;
        v.sustained = false;
        v.needsTrigger = false;
        v.modeCount = 0;
        v.attackPos = 0;
        v.attackLen = 0;
        v.dampNoisePos = 0;
        v.dampNoiseLen = 0;
        v.peakAmp = 0.0f;
    }
    state->sustainPedal = false;
    state->pitchBendSemis = 0.0f;
    state->boardInit = false;
    state->boardTailSamples = 0;
}

bool pianoHasPendingAudio(const PianoState &state, float threshold) {
    (void)threshold;
    if (state.boardTailSamples > 0U) return true;
    for (const auto &v : state.voices) {
        if (v.active) return true;
    }
    return false;
}

void pianoEvent(PianoState *state, const tuning::SynthEvent &event) {
    if (!state) return;
    switch (event.kind) {
    case tuning::SynthEventKind::NoteOn: {
        if (event.velocity == 0u) break;
        const float pitchHz = tuning::clampPitchHz(event.pitchHz);
        const uint32_t voiceLimit = (state->quality == 0U) ? 12U : (state->quality == 1U) ? 10U : 8U;
        PianoVoice *chosen = nullptr;
        for (uint32_t vi = 0; vi < voiceLimit; ++vi) {
            if (!state->voices[vi].active) {
                chosen = &state->voices[vi];
                break;
            }
        }
        if (!chosen) {
            chosen = &state->voices[0];
            for (uint32_t vi = 0; vi < voiceLimit; ++vi) {
                auto &v = state->voices[vi];
                if (tuning::pitchMatches(v.pitchHz, pitchHz)) {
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
        chosen->pitchHz = pitchHz;
        chosen->velocity = event.velocity & 0x7Fu;
        chosen->age = ++state->noteSeq;
        chosen->peakAmp = 1.0f;
        break;
    }
    case tuning::SynthEventKind::NoteOff: {
        const float pitchHz = tuning::clampPitchHz(event.pitchHz);
        for (auto &v : state->voices) {
            if (v.active && tuning::pitchMatches(v.pitchHz, pitchHz) && !v.released) {
                if (state->sustainPedal) v.sustained = true;
                else v.released = true;
            }
        }
        break;
    }
    case tuning::SynthEventKind::Sustain: {
        const bool down = event.value >= 64u;
        state->sustainPedal = down;
        if (!down) {
            for (auto &v : state->voices) {
                if (v.active && v.sustained) {
                    v.sustained = false;
                    v.released = true;
                }
            }
        }
        break;
    }
    case tuning::SynthEventKind::AllNotesOff:
    case tuning::SynthEventKind::AllSoundOff: {
        const bool immediate = event.kind == tuning::SynthEventKind::AllSoundOff;
        state->sustainPedal = false;
        for (auto &v : state->voices) {
            if (v.active) {
                v.sustained = false;
                v.released = true;
                if (immediate) {
                    v.active = false;
                    v.needsTrigger = false;
                }
            }
        }
        if (immediate) {
            state->boardTailSamples = 0;
        }
        break;
    }
    case tuning::SynthEventKind::PitchBend:
        state->pitchBendSemis = std::clamp(event.pitchBendSemis, -24.0f, 24.0f);
        break;
    default:
        break;
    }
}

#ifndef AUDIOX_DSP_RUNTIME_ONLY
void processPiano(const StereoIo &io, uint32_t frames, const float *params, PianoState *state) {
    if (!state || !params || !io.in[0] || !io.in[1] || !io.out[0] || !io.out[1]) return;

    if (!state->boardInit) {
        initSoundboard(*state);
    }

    const float gain = std::isfinite(params[0]) ? std::clamp(params[0], 0.0f, 4.0f) : 0.7f;
    const float brightness = std::isfinite(params[1]) ? std::clamp(params[1], 0.0f, 1.0f) : 0.6f;
    const float decaySec = std::isfinite(params[2]) ? std::clamp(params[2], 0.2f, 4.0f) : 1.5f;
    const float releaseMs = std::isfinite(params[3]) ? std::clamp(params[3], 20.0f, 1500.0f) : 220.0f;
    const float detune = std::isfinite(params[4]) ? std::clamp(params[4], 0.0f, 1.0f) : 0.25f;
    const float hammer = std::isfinite(params[5]) ? std::clamp(params[5], 0.0f, 1.0f) : 0.35f;
    const int rawQ = std::isfinite(params[6]) ? static_cast<int>(std::floor(params[6] + 0.5f)) : 1;
    const uint8_t quality = static_cast<uint8_t>(std::clamp(rawQ, 0, 2));
    const float velocityCurve = std::isfinite(params[7]) ? std::clamp(params[7], 0.25f, 2.0f) : 1.0f;
    state->quality = quality;

    const uint32_t activeParts = (quality == 0U) ? PianoState::kBoardParts : (quality == 1U) ? 15U : 0U;
    const bool lateReverb = (quality != 2U);

    for (auto &v : state->voices) {
        if (v.active && v.needsTrigger) {
            triggerPianoVoice(v, *state, brightness, decaySec, releaseMs, detune, hammer, quality, velocityCurve);
        }
    }

    const float sr = static_cast<float>(SAMPLE_RATE);
    const float dcPole = std::exp(-kTwoPi * 20.0f / sr);
    const float reverbMix = state->sustainPedal ? 0.34f : 0.26f;
    const float masterGain = 0.0022f * (gain / 0.7f);
    constexpr float kKillThresh = 3.1622777e-5f;
    constexpr uint32_t kLongRise = 96U;

    for (uint32_t i = 0; i < frames; ++i) {
        float bridgeForce = 0.0f;
        bool anyVoiceActive = false;

        for (auto &v : state->voices) {
            if (!v.active) continue;
            anyVoiceActive = true;

            float voiceForce = 0.0f;
            const uint32_t samplePos = v.attackPos;
            if (samplePos < v.attackLen) {
                voiceForce += v.attack[samplePos];
            }

            if (samplePos >= v.coff) {
                const uint32_t age = samplePos - v.coff;
                const uint32_t count = v.modeCount;
                const bool inRelease = v.released && v.hasDamper;

                if (age < kLongRise) {
                    const float t = static_cast<float>(age) / static_cast<float>(kLongRise);
                    const float longOnset = t * t * (3.0f - 2.0f * t);
                    float dampt = 0.0f;
                    if (inRelease) {
                        dampt = (v.releaseAge < v.damperSamples)
                            ? (static_cast<float>(v.releaseAge) / static_cast<float>(v.damperSamples))
                            : 1.0f;
                        ++v.releaseAge;
                    }
                    for (uint32_t m = 0; m < count; ++m) {
                        auto &p = v.modes[m];
                        voiceForce += p.longitudinal ? (p.u * longOnset) : p.u;
                        const float cr = inRelease ? (p.cr + dampt * (p.crR - p.cr)) : p.cr;
                        const float srStep = inRelease ? (p.sr + dampt * (p.srR - p.sr)) : p.sr;
                        const float nextU = p.u * cr - p.v * srStep;
                        p.v = p.u * srStep + p.v * cr;
                        p.u = nextU;
                    }
                } else if (!inRelease) {
                    // Hot sustain loop: completely branch-free across all active phasors.
                    float sum = 0.0f;
                    for (uint32_t m = 0; m < count; ++m) {
                        auto &p = v.modes[m];
                        sum += p.u;
                        const float nextU = p.u * p.cr - p.v * p.sr;
                        p.v = p.u * p.sr + p.v * p.cr;
                        p.u = nextU;
                    }
                    voiceForce += sum;
                } else {
                    const float dampt = (v.releaseAge < v.damperSamples)
                        ? (static_cast<float>(v.releaseAge) / static_cast<float>(v.damperSamples))
                        : 1.0f;
                    ++v.releaseAge;
                    float sum = 0.0f;
                    if (dampt >= 1.0f) {
                        for (uint32_t m = 0; m < count; ++m) {
                            auto &p = v.modes[m];
                            sum += p.u;
                            const float nextU = p.u * p.crR - p.v * p.srR;
                            p.v = p.u * p.srR + p.v * p.crR;
                            p.u = nextU;
                        }
                    } else {
                        for (uint32_t m = 0; m < count; ++m) {
                            auto &p = v.modes[m];
                            sum += p.u;
                            const float cr = p.cr + dampt * (p.crR - p.cr);
                            const float srStep = p.sr + dampt * (p.srR - p.sr);
                            const float nextU = p.u * cr - p.v * srStep;
                            p.v = p.u * srStep + p.v * cr;
                            p.u = nextU;
                        }
                    }
                    voiceForce += sum;
                }

                if (inRelease && v.dampNoisePos < v.dampNoiseLen) {
                    const float u = static_cast<float>(v.dampNoisePos) / static_cast<float>(v.dampNoiseLen);
                    v.dampNoiseLp = 0.85f * v.dampNoiseLp + 0.15f * randNormal32(state->rngState);
                    const float env = std::exp(-4.0f * u) * (1.0f - std::exp(-25.0f * u));
                    voiceForce += v.dampNoiseGain * v.dampNoiseLp * env;
                    ++v.dampNoisePos;
                }
            }
            ++v.attackPos;
            bridgeForce += voiceForce;
        }

        if (anyVoiceActive) {
            state->boardTailSamples = 52000U;
        } else if (state->boardTailSamples > 0U) {
            --state->boardTailSamples;
        }

        float outL = 0.0f, outR = 0.0f;
        if (state->boardTailSamples > 0U) {
            processSoundboardSample(*state, bridgeForce, activeParts, outL, outR);

            const float dcL = outL - state->dcX0 + dcPole * state->dcY0;
            state->dcX0 = outL;
            state->dcY0 = std::fabs(dcL) < 1.0e-20f ? 0.0f : dcL;
            outL = state->dcY0;

            const float dcR = outR - state->dcX1 + dcPole * state->dcY1;
            state->dcX1 = outR;
            state->dcY1 = std::fabs(dcR) < 1.0e-20f ? 0.0f : dcR;
            outR = state->dcY1;

            processReverbSample(*state, reverbMix, lateReverb, outL, outR);
        }

        const float inL = cleanSample(io.in[0][i]);
        const float inR = cleanSample(io.in[1][i]);
        io.out[0][i] = inL + limitOutput(outL * masterGain);
        io.out[1][i] = inR + limitOutput(outR * masterGain);
    }

    // Compact dead modes once per block so sustained chords shrink rapidly over time.
    for (auto &v : state->voices) {
        if (!v.active || v.attackPos < v.coff) continue;
        const float killCut = v.peakAmp * kKillThresh;
        uint32_t writeIdx = 0;
        for (uint32_t m = 0; m < v.modeCount; ++m) {
            const auto &p = v.modes[m];
            if (std::fabs(p.u) + std::fabs(p.v) >= killCut) {
                if (writeIdx != m) v.modes[writeIdx] = p;
                ++writeIdx;
            }
        }
        v.modeCount = writeIdx;
        if (v.modeCount == 0U && v.attackPos >= v.attackLen &&
            (!v.released || !v.hasDamper || v.dampNoisePos >= v.dampNoiseLen)) {
            v.active = false;
        }
    }
}
#endif

} // namespace audiox::effects
