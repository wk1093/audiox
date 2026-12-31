#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace audiox::tuning {

constexpr uint16_t kEdoDefault = 12U;
constexpr uint16_t kEdoMin = 1U;
constexpr uint16_t kEdoMax = 999U;
constexpr uint8_t kRootNoteDefault = 69U; // A4
constexpr float kReferenceHzDefault = 440.0f;
constexpr float kReferenceHzMin = 20.0f;
constexpr float kReferenceHzMax = 2000.0f;
constexpr float kTuningMinHz = 8.0f;
constexpr float kTuningMaxHz = 20000.0f;
constexpr uint8_t kMaxScalaDegrees = 128U;
constexpr size_t kScalaNameMax = 64U;
constexpr size_t kScalaDescMax = 96U;
constexpr size_t kScalaMaxInputBytes = 65536U;

enum TuningMode : uint8_t {
    TUNING_EDO = 0,
    TUNING_JUST = 1,
    TUNING_SCALA = 2,
};

enum JustIntonationPreset : uint8_t {
    JI_5_LIMIT = 0,
    JI_PYTHAGOREAN = 1,
    JI_7_LIMIT = 2,
    JI_MEANTONE = 3,
    JI_HARMONIC = 4,
    JI_PRESET_COUNT = 5,
};

struct TuningConfig {
    uint8_t mode{TUNING_EDO};
    uint8_t justPreset{JI_5_LIMIT};
    uint8_t rootNote{kRootNoteDefault};
    uint8_t scalaDegreeCount{0};
    uint16_t edo{kEdoDefault};
    uint16_t reserved{0};
    float referenceHz{kReferenceHzDefault};
    char scalaName[kScalaNameMax]{};
    char scalaDescription[kScalaDescMax]{};
    float scalaCents[kMaxScalaDegrees]{};
};

struct TuningTable {
    float noteHz[128]{};
    float noteSemis[128]{};

    float freqHz(uint8_t note) const { return noteHz[note & 0x7FU]; }
    float semis(uint8_t note) const { return noteSemis[note & 0x7FU]; }
    float pitchRatio(uint8_t note, uint8_t rootNote) const {
        const float denom = noteHz[rootNote & 0x7FU];
        return denom > 0.0f ? (noteHz[note & 0x7FU] / denom) : 1.0f;
    }
};

enum class SynthEventKind : uint8_t {
    NoteOn = 0,
    NoteOff = 1,
    Sustain = 2,
    AllNotesOff = 3,
    AllSoundOff = 4,
    PitchBend = 5,
    ControlChange = 6,
    ProgramChange = 7,
};

struct SynthEvent {
    SynthEventKind kind{SynthEventKind::NoteOn};
    uint8_t channel{};
    uint8_t velocity{};
    uint8_t control{};
    uint8_t value{};
    float pitchHz{};
    float pitchBendSemis{};
};

inline float clampPitchHz(float hz) {
    if (!std::isfinite(hz)) return kReferenceHzDefault;
    return std::clamp(hz, kTuningMinHz, kTuningMaxHz);
}

inline float freqToMidi(float freqHz) {
    const float safe = std::max(std::isfinite(freqHz) ? freqHz : kReferenceHzDefault, 1.0f);
    return 69.0f + 12.0f * std::log2(safe / 440.0f);
}

inline float midiToFreq12(float midi) {
    return 440.0f * std::pow(2.0f, (midi - 69.0f) / 12.0f);
}

inline bool pitchMatches(float a, float b) {
    if (!std::isfinite(a) || !std::isfinite(b) || a <= 0.0f || b <= 0.0f) return false;
    const float tol = std::max(0.01f, std::max(a, b) * 1.0e-4f);
    return std::fabs(a - b) <= tol;
}

inline const char *tuningModeToString(uint8_t mode) {
    switch (mode) {
    case TUNING_JUST: return "just";
    case TUNING_SCALA: return "scala";
    case TUNING_EDO:
    default: return "edo";
    }
}

inline uint8_t tuningModeFromString(const char *value) {
    if (!value) return TUNING_EDO;
    if (std::strcmp(value, "just") == 0) return TUNING_JUST;
    if (std::strcmp(value, "scala") == 0) return TUNING_SCALA;
    return TUNING_EDO;
}

inline bool isValidTuningModeString(const char *value) {
    if (!value) return false;
    return std::strcmp(value, "edo") == 0 ||
           std::strcmp(value, "just") == 0 ||
           std::strcmp(value, "scala") == 0;
}

inline const char *justPresetToString(uint8_t preset) {
    switch (preset) {
    case JI_PYTHAGOREAN: return "pythagorean";
    case JI_7_LIMIT: return "7-limit";
    case JI_MEANTONE: return "meantone";
    case JI_HARMONIC: return "harmonic";
    case JI_5_LIMIT:
    default: return "5-limit";
    }
}

inline const char *justPresetLabel(uint8_t preset) {
    switch (preset) {
    case JI_PYTHAGOREAN: return "Pythagorean (3-Limit)";
    case JI_7_LIMIT: return "7-Limit (Septimal)";
    case JI_MEANTONE: return "Quarter-Comma Meantone";
    case JI_HARMONIC: return "Harmonic Series (16–32)";
    case JI_5_LIMIT:
    default: return "5-Limit (Ptolemaic)";
    }
}

inline bool parseJustPresetString(const char *value, uint8_t &out) {
    if (!value) return false;
    if (std::strcmp(value, "5-limit") == 0) { out = JI_5_LIMIT; return true; }
    if (std::strcmp(value, "pythagorean") == 0) { out = JI_PYTHAGOREAN; return true; }
    if (std::strcmp(value, "7-limit") == 0) { out = JI_7_LIMIT; return true; }
    if (std::strcmp(value, "meantone") == 0) { out = JI_MEANTONE; return true; }
    if (std::strcmp(value, "harmonic") == 0) { out = JI_HARMONIC; return true; }
    return false;
}

inline TuningConfig defaultTuningConfig() {
    TuningConfig cfg{};
    cfg.mode = TUNING_EDO;
    cfg.justPreset = JI_5_LIMIT;
    cfg.rootNote = kRootNoteDefault;
    cfg.edo = kEdoDefault;
    cfg.referenceHz = kReferenceHzDefault;
    return cfg;
}

inline void sanitizeTuningText(const char *src, char *dst, size_t dstSize) {
    if (!dst || dstSize == 0) return;
    dst[0] = '\0';
    if (!src) return;
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0' && out + 1 < dstSize; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '\r' || c == '\n' || c == '\t') {
            if (out > 0 && dst[out - 1] != ' ') dst[out++] = ' ';
        } else if (c >= 0x20U && c != 0x7FU) {
            dst[out++] = static_cast<char>(c);
        }
    }
    while (out > 0 && dst[out - 1] == ' ') --out;
    dst[out] = '\0';
}

inline void fillJustPresetCents(uint8_t preset, double centsOut[12]) {
    if (preset == JI_MEANTONE) {
        // 1/4-comma meantone: fifth = 5^(1/4), reduced to [0, 1200).
        // Chromatic pitch classes: C, C#, D, Eb, E, F, F#, G, Ab, A, Bb, B (12 notes ending on 1200).
        const double fifthCents = 300.0 * std::log2(5.0);
        constexpr int kFifthSteps[11] = {7, 2, -3, 4, -1, 6, 1, 8, 3, -2, 5};
        for (int i = 0; i < 11; ++i) {
            double c = std::fmod(kFifthSteps[i] * fifthCents, 1200.0);
            if (c < 0.0) c += 1200.0;
            centsOut[i] = c;
        }
        centsOut[11] = 1200.0;
        return;
    }

    static constexpr double k5Limit[12] = {
        16.0 / 15.0, 9.0 / 8.0, 6.0 / 5.0, 5.0 / 4.0, 4.0 / 3.0, 45.0 / 32.0,
        3.0 / 2.0,   8.0 / 5.0, 5.0 / 3.0, 9.0 / 5.0, 15.0 / 8.0, 2.0 / 1.0,
    };
    static constexpr double kPythagorean[12] = {
        256.0 / 243.0, 9.0 / 8.0,   32.0 / 27.0, 81.0 / 64.0,  4.0 / 3.0,    729.0 / 512.0,
        3.0 / 2.0,     128.0 / 81.0, 27.0 / 16.0, 16.0 / 9.0,  243.0 / 128.0, 2.0 / 1.0,
    };
    static constexpr double k7Limit[12] = {
        15.0 / 14.0, 9.0 / 8.0, 6.0 / 5.0, 5.0 / 4.0, 4.0 / 3.0, 7.0 / 5.0,
        3.0 / 2.0,   8.0 / 5.0, 5.0 / 3.0, 7.0 / 4.0, 15.0 / 8.0, 2.0 / 1.0,
    };
    static constexpr double kHarmonic[12] = {
        17.0 / 16.0, 9.0 / 8.0, 19.0 / 16.0, 5.0 / 4.0, 21.0 / 16.0, 11.0 / 8.0,
        3.0 / 2.0,   13.0 / 8.0, 27.0 / 16.0, 7.0 / 4.0, 15.0 / 8.0, 2.0 / 1.0,
    };

    const double *ratios = k5Limit;
    switch (preset) {
    case JI_PYTHAGOREAN: ratios = kPythagorean; break;
    case JI_7_LIMIT: ratios = k7Limit; break;
    case JI_HARMONIC: ratios = kHarmonic; break;
    case JI_5_LIMIT:
    default: ratios = k5Limit; break;
    }
    for (int i = 0; i < 12; ++i) {
        centsOut[i] = 1200.0 * std::log2(ratios[i]);
    }
}

inline float edoFreqHz(uint16_t edo,
                       uint8_t note,
                       uint8_t rootNote = kRootNoteDefault,
                       float referenceHz = kReferenceHzDefault) {
    const uint16_t effEdo = (edo >= kEdoMin && edo <= kEdoMax) ? edo : kEdoDefault;
    const double ref = (std::isfinite(referenceHz) && referenceHz >= kReferenceHzMin &&
                        referenceHz <= kReferenceHzMax)
        ? static_cast<double>(referenceHz)
        : static_cast<double>(kReferenceHzDefault);
    const double steps = static_cast<double>(note & 0x7FU) - static_cast<double>(rootNote & 0x7FU);
    const double hz = ref * std::exp2(steps / static_cast<double>(effEdo));
    return clampPitchHz(static_cast<float>(hz));
}

inline void normalizeTuningConfig(TuningConfig &cfg) {
    if (cfg.mode > TUNING_SCALA) cfg.mode = TUNING_EDO;
    if (cfg.justPreset >= JI_PRESET_COUNT) cfg.justPreset = JI_5_LIMIT;
    cfg.rootNote = static_cast<uint8_t>(std::min<uint8_t>(cfg.rootNote, 127U));
    if (cfg.edo < kEdoMin || cfg.edo > kEdoMax) cfg.edo = kEdoDefault;
    if (!std::isfinite(cfg.referenceHz) || cfg.referenceHz < kReferenceHzMin ||
        cfg.referenceHz > kReferenceHzMax) {
        cfg.referenceHz = kReferenceHzDefault;
    }
    if (cfg.scalaDegreeCount > kMaxScalaDegrees) cfg.scalaDegreeCount = 0U;
    for (uint8_t i = 0; i < cfg.scalaDegreeCount; ++i) {
        if (!std::isfinite(cfg.scalaCents[i])) {
            cfg.scalaDegreeCount = 0U;
            break;
        }
    }
    if (cfg.scalaDegreeCount > 0U && cfg.scalaCents[cfg.scalaDegreeCount - 1U] <= 0.0f) {
        cfg.scalaDegreeCount = 0U;
    }
    cfg.scalaName[kScalaNameMax - 1U] = '\0';
    cfg.scalaDescription[kScalaDescMax - 1U] = '\0';
}

inline void buildTuningTable(const TuningConfig &input, TuningTable &out) {
    TuningConfig cfg = input;
    normalizeTuningConfig(cfg);
    const double ref = static_cast<double>(cfg.referenceHz);
    const int root = static_cast<int>(cfg.rootNote);

    double degreeCents[kMaxScalaDegrees]{};
    int degreeCount = 0;
    double periodCents = 1200.0;

    if (cfg.mode == TUNING_JUST) {
        fillJustPresetCents(cfg.justPreset, degreeCents);
        degreeCount = 12;
        periodCents = degreeCents[11];
    } else if (cfg.mode == TUNING_SCALA && cfg.scalaDegreeCount > 0U) {
        degreeCount = static_cast<int>(cfg.scalaDegreeCount);
        for (int i = 0; i < degreeCount; ++i) {
            degreeCents[i] = static_cast<double>(cfg.scalaCents[i]);
        }
        periodCents = degreeCents[degreeCount - 1];
    }

    for (int note = 0; note < 128; ++note) {
        double cents = 0.0;
        if (degreeCount > 0 && periodCents > 0.0) {
            const int offset = note - root;
            int periods = offset / degreeCount;
            int degree = offset % degreeCount;
            if (degree < 0) {
                degree += degreeCount;
                --periods;
            }
            cents = static_cast<double>(periods) * periodCents +
                    (degree == 0 ? 0.0 : degreeCents[degree - 1]);
        } else {
            const double steps = static_cast<double>(note - root);
            cents = steps * (1200.0 / static_cast<double>(cfg.edo));
        }
        const double rawHz = ref * std::exp2(cents / 1200.0);
        const float hz = clampPitchHz(static_cast<float>(rawHz));
        out.noteHz[note] = hz;
        out.noteSemis[note] = freqToMidi(hz);
    }
}

inline bool parseScalaPitchToken(const char *token, double &centsOut) {
    if (!token || !token[0]) return false;
    const char *dot = std::strchr(token, '.');
    const char *slash = std::strchr(token, '/');
    if (dot && slash) return false;

    if (dot) {
        char *end = nullptr;
        const double value = std::strtod(token, &end);
        if (!end || end == token || *end != '\0' || !std::isfinite(value)) return false;
        if (std::fabs(value) > 120000.0) return false;
        centsOut = value;
        return true;
    }

    if (slash) {
        if (slash == token || slash[1] == '\0') return false;
        if (std::strchr(slash + 1, '/') != nullptr) return false;
        char *endNum = nullptr;
        const double num = std::strtod(token, &endNum);
        if (!endNum || endNum != slash || !std::isfinite(num) || num <= 0.0) return false;
        char *endDen = nullptr;
        const double den = std::strtod(slash + 1, &endDen);
        if (!endDen || endDen == slash + 1 || *endDen != '\0' || !std::isfinite(den) || den <= 0.0) {
            return false;
        }
        const double ratio = num / den;
        if (!std::isfinite(ratio) || ratio <= 0.0) return false;
        centsOut = 1200.0 * std::log2(ratio);
        return std::isfinite(centsOut) && std::fabs(centsOut) <= 120000.0;
    }

    // Plain integer ratio N/1 per Scala specification.
    char *end = nullptr;
    const long long num = std::strtoll(token, &end, 10);
    if (!end || end == token || *end != '\0' || num <= 0) return false;
    centsOut = 1200.0 * std::log2(static_cast<double>(num));
    return std::isfinite(centsOut) && std::fabs(centsOut) <= 120000.0;
}

inline bool parseScalaScale(const char *text,
                            size_t len,
                            TuningConfig &out,
                            char *err,
                            size_t errSize) {
    auto fail = [&](const char *msg) {
        if (err && errSize > 0) std::snprintf(err, errSize, "%s", msg);
        return false;
    };
    if (!text || len == 0) return fail("Empty Scala file");
    if (len > kScalaMaxInputBytes) return fail("Scala file is too large (max 64 KiB)");

    bool haveDesc = false;
    bool haveCount = false;
    int expectedCount = 0;
    int parsedCount = 0;
    char desc[kScalaDescMax]{};
    float cents[kMaxScalaDegrees]{};

    size_t pos = 0;
    while (pos < len) {
        size_t lineEnd = pos;
        while (lineEnd < len && text[lineEnd] != '\n' && text[lineEnd] != '\r') {
            ++lineEnd;
        }
        size_t start = pos;
        size_t end = lineEnd;
        // Advance pos past CRLF/LF/CR.
        pos = lineEnd;
        if (pos < len && text[pos] == '\r') ++pos;
        if (pos < len && text[pos] == '\n') ++pos;

        while (start < end && (text[start] == ' ' || text[start] == '\t')) ++start;
        while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;

        // Comment lines start with '!'.
        if (start < end && text[start] == '!') continue;

        if (!haveDesc) {
            char tmp[256]{};
            const size_t n = std::min(end - start, sizeof(tmp) - 1);
            if (n > 0) std::memcpy(tmp, text + start, n);
            tmp[n] = '\0';
            sanitizeTuningText(tmp, desc, sizeof(desc));
            haveDesc = true;
            continue;
        }

        if (start == end) continue;

        if (!haveCount) {
            char buf[64]{};
            const size_t n = std::min(end - start, sizeof(buf) - 1);
            std::memcpy(buf, text + start, n);
            buf[n] = '\0';
            char *numEnd = nullptr;
            const long count = std::strtol(buf, &numEnd, 10);
            if (!numEnd || numEnd == buf || count < 1 || count > static_cast<long>(kMaxScalaDegrees)) {
                return fail("Invalid Scala note count (expected 1-128)");
            }
            while (*numEnd == ' ' || *numEnd == '\t') ++numEnd;
            if (*numEnd != '\0') return fail("Invalid Scala note count line");
            expectedCount = static_cast<int>(count);
            haveCount = true;
            continue;
        }

        if (parsedCount >= expectedCount) {
            return fail("Scala file has more pitch entries than declared");
        }

        // First whitespace-separated token is the pitch value; trailing text is allowed comment.
        size_t tokEnd = start;
        while (tokEnd < end && text[tokEnd] != ' ' && text[tokEnd] != '\t') ++tokEnd;
        char token[64]{};
        const size_t tokLen = tokEnd - start;
        if (tokLen == 0 || tokLen >= sizeof(token)) {
            return fail("Invalid Scala pitch entry");
        }
        std::memcpy(token, text + start, tokLen);
        token[tokLen] = '\0';

        double c = 0.0;
        if (!parseScalaPitchToken(token, c)) {
            return fail("Invalid Scala pitch ratio or cents value");
        }
        cents[parsedCount++] = static_cast<float>(c);
    }

    if (!haveDesc || !haveCount) return fail("Incomplete Scala file (missing header or note count)");
    if (parsedCount != expectedCount) {
        return fail("Scala file has fewer pitch entries than declared");
    }
    if (cents[expectedCount - 1] <= 0.0f) {
        return fail("Scala period (last entry) must be positive");
    }

    out.mode = TUNING_SCALA;
    out.scalaDegreeCount = static_cast<uint8_t>(expectedCount);
    std::memcpy(out.scalaDescription, desc, sizeof(desc));
    std::fill_n(out.scalaCents, kMaxScalaDegrees, 0.0f);
    for (int i = 0; i < expectedCount; ++i) {
        out.scalaCents[i] = cents[i];
    }
    return true;
}

} // namespace audiox::tuning
