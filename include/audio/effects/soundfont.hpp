#pragma once

#include "audio/effects/stereo.hpp"
#include "audio/tuning.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct tsf;

namespace audiox::effects {

constexpr size_t kSoundFontMaxBytes = 64U * 1024U * 1024U;
constexpr size_t kSoundFontNameMax = 160;
struct SoundFontBank;
struct SoundFontPreset {
    int index, bank, program;
    std::string name;
};
struct SoundFontState {
    static constexpr size_t kMaxVoices = 64;
    tsf *synth{};
    int preset{-1};
    uint32_t presetCount{};
    std::array<float, kMaxVoices> voicePitchHz{};
    std::shared_ptr<SoundFontBank> bank;
    ~SoundFontState();
};

bool validSoundFontName(const char *name);
bool listSoundFonts(std::vector<std::string> &names, std::string &error);
std::shared_ptr<SoundFontState> loadSoundFont(const char *name, std::string &error);
bool soundFontPresets(const char *name, std::vector<SoundFontPreset> &presets, std::string &error);
bool installSoundFont(int fd, const char *name, std::string &error);
void resetSoundFont(SoundFontState *state);
bool soundFontHasPendingAudio(const SoundFontState &state);
void soundFontEvent(SoundFontState *state, const float *params, const tuning::SynthEvent &event);
void processSoundFont(const StereoIo &io, uint32_t frames, const float *params, SoundFontState *state);

} // namespace audiox::effects
