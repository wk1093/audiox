#include "audio/effects/soundfont.hpp"
#include "defs.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

#define TSF_STATIC
#define TSF_IMPLEMENTATION
#ifdef AUDIOX_DSP_BITCODE
// Voices and all 16 MIDI channels are allocated by loadSoundFont, never by DSP.
#define TSF_MALLOC(size) nullptr
#define TSF_REALLOC(pointer, size) nullptr
#define TSF_FREE(pointer) ((void)0)
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <tsf.h>
#pragma GCC diagnostic pop

#ifndef AUDIOX_DSP_BITCODE
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace audiox::effects {

namespace {
float cleanSample(float value) { return std::isfinite(value) ? value : 0.0f; }

void selectPreset(SoundFontState *state, const float *params) {
    const int preset = std::isfinite(params[1]) ?
        static_cast<int>(std::clamp(params[1], 0.0f, float(state->presetCount - 1))) : 0;
    if (state->preset == preset) return;
    for (int channel = 0; channel < 16; ++channel) {
        tsf_channel_sounds_off_all(state->synth, channel);
        tsf_channel_set_presetindex(state->synth, channel, preset);
    }
    state->preset = preset;
}

void tuneVoices(SoundFontState *state) {
    auto *synth = state->synth;
    const int limit = std::min(synth->voiceNum, static_cast<int>(SoundFontState::kMaxVoices));
    for (int i = 0; i < synth->voiceNum; ++i) {
        auto &voice = synth->voices[i];
        if (voice.playingPreset < 0) continue;
        const auto &channel = synth->channels->channels[voice.playingChannel];
        const float bend = channel.pitchWheel == 8192 ? 0 :
            (channel.pitchWheel / 16383.0f * 2 - 1) * channel.pitchRange;
        const float pitchShift = (i < limit && state->voicePitchHz[static_cast<size_t>(i)] > 0.0f)
            ? (tuning::freqToMidi(state->voicePitchHz[static_cast<size_t>(i)]) -
               static_cast<float>(voice.playingKey))
            : 0.0f;
        tsf_voice_calcpitchratio(&voice, channel.tuning + bend + pitchShift, synth->outSampleRate);
    }
}

void noteOffByPitch(SoundFontState *state, int channel, float pitchHz) {
    auto *synth = state->synth;
    const int limit = std::min(synth->voiceNum, static_cast<int>(SoundFontState::kMaxVoices));
    int matchFirst = -1;
    unsigned int minPlayIndex = 0;
    for (int i = 0; i < limit; ++i) {
        auto &v = synth->voices[i];
        if (v.playingPreset == -1 || v.playingChannel != channel ||
            v.ampenv.segment >= TSF_SEGMENT_RELEASE || v.heldSustain) continue;
        if (!tuning::pitchMatches(state->voicePitchHz[static_cast<size_t>(i)], pitchHz)) continue;
        if (matchFirst < 0 || v.playIndex < minPlayIndex) {
            matchFirst = i;
            minPlayIndex = v.playIndex;
        }
    }
    if (matchFirst < 0) return;
    const unsigned sustain = synth->channels->channels[channel].sustain;
    for (int i = matchFirst; i < limit; ++i) {
        auto &v = synth->voices[i];
        if (v.playingPreset == -1 || v.playingChannel != channel ||
            v.ampenv.segment >= TSF_SEGMENT_RELEASE || v.heldSustain) continue;
        if (v.playIndex != minPlayIndex) continue;
        if (!tuning::pitchMatches(state->voicePitchHz[static_cast<size_t>(i)], pitchHz)) continue;
        if (sustain) v.heldSustain = 1;
        else tsf_voice_end(synth, &v);
    }
}
}

void resetSoundFont(SoundFontState *state) {
    if (!state || !state->synth) return;
    for (int i = 0; i < state->synth->voiceNum; ++i)
        state->synth->voices[i].playingPreset = -1;
    for (int channel = 0; channel < 16; ++channel) {
        tsf_channel_midi_control(state->synth, channel, 121, 0);
        tsf_channel_set_sustain(state->synth, channel, 0);
        tsf_channel_set_pitchwheel(state->synth, channel, 8192);
    }
    state->preset = -1;
    state->voicePitchHz.fill(0.0f);
}

bool soundFontHasPendingAudio(const SoundFontState &state) {
    return state.synth && tsf_active_voice_count(state.synth) > 0;
}

void soundFontEvent(SoundFontState *state, const float *params, const tuning::SynthEvent &event) {
    if (!state || !state->synth) return;
    selectPreset(state, params);
    const int channel = event.channel & 15;
    switch (event.kind) {
    case tuning::SynthEventKind::NoteOn: {
        if (!event.velocity) break;
        const float pitchHz = tuning::clampPitchHz(event.pitchHz);
        const int key = std::clamp(static_cast<int>(std::lround(tuning::freqToMidi(pitchHz))), 0, 127);
        const int prevLimit = std::min(state->synth->voiceNum, static_cast<int>(SoundFontState::kMaxVoices));
        unsigned int prevPlayIndex[SoundFontState::kMaxVoices]{};
        bool prevActive[SoundFontState::kMaxVoices]{};
        for (int i = 0; i < prevLimit; ++i) {
            prevActive[i] = state->synth->voices[i].playingPreset >= 0;
            prevPlayIndex[i] = state->synth->voices[i].playIndex;
        }
        tsf_channel_note_on(state->synth, channel, key, (event.velocity & 127) / 127.0f);
        const int newLimit = std::min(state->synth->voiceNum, static_cast<int>(SoundFontState::kMaxVoices));
        for (int i = 0; i < newLimit; ++i) {
            auto &v = state->synth->voices[i];
            if (v.playingPreset >= 0 && v.playingChannel == channel && v.playingKey == key &&
                (!prevActive[i] || v.playIndex != prevPlayIndex[i] || v.sourceSamplePosition == 0.0)) {
                state->voicePitchHz[static_cast<size_t>(i)] = pitchHz;
            }
        }
        break;
    }
    case tuning::SynthEventKind::NoteOff:
        noteOffByPitch(state, channel, tuning::clampPitchHz(event.pitchHz));
        break;
    case tuning::SynthEventKind::Sustain:
        tsf_channel_midi_control(state->synth, channel, 64, event.value >= 64 ? 127 : 0);
        break;
    case tuning::SynthEventKind::AllNotesOff:
        tsf_channel_midi_control(state->synth, channel, 123, 0);
        break;
    case tuning::SynthEventKind::AllSoundOff:
        tsf_channel_midi_control(state->synth, channel, 120, 0);
        state->voicePitchHz.fill(0.0f);
        break;
    case tuning::SynthEventKind::PitchBend: {
        const float semis = std::clamp(event.pitchBendSemis, -2.0f, 2.0f);
        const int wheel = std::clamp(static_cast<int>(std::lround(8192.0f + (semis / 2.0f) * 8192.0f)),
                                     0, 16383);
        tsf_channel_set_pitchwheel(state->synth, channel, wheel);
        break;
    }
    case tuning::SynthEventKind::ControlChange:
        tsf_channel_midi_control(state->synth, channel, event.control & 127, event.value & 127);
        break;
    case tuning::SynthEventKind::ProgramChange:
        tsf_channel_set_presetnumber(state->synth, channel, event.control & 127, channel == 9);
        break;
    default:
        break;
    }
    tuneVoices(state);
}

void processSoundFont(const StereoIo &io, uint32_t frames, const float *params, SoundFontState *state) {
    if (!params || !io.in[0] || !io.in[1] || !io.out[0] || !io.out[1]) return;
    const float gain = std::isfinite(params[0]) ? std::clamp(params[0], 0.0f, 4.0f) : 0.7f;
    if (state && state->synth) {
        selectPreset(state, params);
    }
    float buffer[2 * 128];
    for (uint32_t start = 0; start < frames; start += 128) {
        const uint32_t count = std::min(128U, frames - start);
        if (state && state->synth) tsf_render_float(state->synth, buffer, count, 0);
        else std::fill_n(buffer, 2 * count, 0.0f);
        for (uint32_t i = 0; i < count; ++i) {
            const float left = cleanSample(cleanSample(io.in[0][start + i]) + gain * buffer[2 * i]);
            const float right = cleanSample(cleanSample(io.in[1][start + i]) + gain * buffer[2 * i + 1]);
            io.out[0][start + i] = left;
            io.out[1][start + i] = io.out[0] == io.out[1] ? left * 0.5f + right * 0.5f : right;
        }
    }
}

#ifndef AUDIOX_DSP_BITCODE
namespace {
constexpr const char *kDirectory = ROOT_MOUNT_POINT "/soundfonts";
bool fail(std::string &error, const char *message) { error = message; return false; }
unsigned u16(const uint8_t *p) { return p[0] | (unsigned(p[1]) << 8); }
uint32_t u32(const uint8_t *p) { return u16(p) | (uint32_t(u16(p + 2)) << 16); }
struct Table { const uint8_t *data{}; size_t count{}; };

// Check RIFF boundaries and cross-table indices before passing uploaded data to TSF.
bool validateSf2(const uint8_t *data, size_t size, size_t &samples) {
    if (size < 12 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "sfbk", 4) ||
        u32(data + 4) != size - 8) return false;
    const char *ids[]{"phdr", "pbag", "pmod", "pgen", "inst", "ibag", "imod", "igen", "shdr"};
    const unsigned strides[]{38, 4, 10, 4, 22, 4, 10, 4, 46};
    Table tables[9]{};
    samples = 0;
    for (size_t pos = 12; pos < size;) {
        if (size - pos < 8) return false;
        const size_t length = u32(data + pos + 4);
        if (length > size - pos - 8) return false;
        if (!memcmp(data + pos, "LIST", 4)) {
            if (length < 4) return false;
            const bool pdta = !memcmp(data + pos + 8, "pdta", 4);
            const bool sdta = !memcmp(data + pos + 8, "sdta", 4);
            for (size_t sub = pos + 12, end = pos + 8 + length; (pdta || sdta) && sub < end;) {
                if (end - sub < 8) return false;
                const size_t bytes = u32(data + sub + 4);
                if (bytes > end - sub - 8 || (bytes & 1)) return false;
                if (sdta && !memcmp(data + sub, "smpl", 4)) {
                    if (samples || bytes < 4) return false;
                    samples = bytes / 2;
                }
                if (pdta) for (unsigned t = 0; t < 9; ++t) {
                    if (memcmp(data + sub, ids[t], 4)) continue;
                    if (tables[t].data || !bytes || bytes % strides[t]) return false;
                    tables[t] = {data + sub + 8, bytes / strides[t]};
                }
                sub += 8 + bytes;
            }
        }
        if (length & 1) return false;
        pos += 8 + length;
    }
    if (!samples) return false;
    for (const auto &table : tables) if (!table.data || !table.count) return false;
    if (tables[0].count < 2 || tables[0].count > 4097 ||
        tables[4].count < 2 || tables[8].count < 2) return false;
    auto indices = [&](unsigned from, unsigned offset, unsigned to) {
        unsigned previous = 0;
        for (size_t i = 0; i < tables[from].count; ++i) {
            unsigned index = u16(tables[from].data + strides[from] * i + offset);
            if (index < previous || index >= tables[to].count) return false;
            previous = index;
        }
        return true;
    };
    if (!indices(0, 24, 1) || !indices(1, 0, 3) || !indices(1, 2, 2) ||
        !indices(4, 20, 5) || !indices(5, 0, 7) || !indices(5, 2, 6)) return false;
    for (unsigned t : {3U, 7U}) for (size_t i = 0; i < tables[t].count; ++i) {
        const uint8_t *gen = tables[t].data + 4 * i;
        const unsigned op = u16(gen), value = u16(gen + 2);
        if ((op == 41 && value >= tables[4].count - 1) ||
            (op == 53 && value >= tables[8].count - 1)) return false;
    }
    return true;
}
}

struct SoundFontBank {
    tsf *synth{};
    ~SoundFontBank() { if (synth) tsf_close(synth); }
};

namespace {
std::mutex bankMutex;
std::map<std::string, std::weak_ptr<SoundFontBank>> banks;

std::shared_ptr<SoundFontBank> readBank(int fd, std::string &error) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 12 ||
        uint64_t(st.st_size) > kSoundFontMaxBytes) {
        fail(error, "SoundFont must be a regular SF2 file up to 64 MiB");
        return nullptr;
    }
    void *mapping = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapping == MAP_FAILED) { fail(error, "Cannot read SoundFont"); return nullptr; }
    const auto *data = static_cast<const uint8_t *>(mapping);
    auto bank = std::make_shared<SoundFontBank>();
    size_t samples = 0;
    if (validateSf2(data, st.st_size, samples)) bank->synth = tsf_load_memory(data, st.st_size);
    munmap(mapping, st.st_size);
    if (!bank->synth) { fail(error, "Invalid or unsupported SF2 SoundFont"); return nullptr; }
    for (int p = 0; p < bank->synth->presetNum; ++p) {
        const auto &preset = bank->synth->presets[p];
        for (int r = 0; r < preset.regionNum; ++r) {
            const auto &region = preset.regions[r];
            if (region.offset >= region.end || region.end > samples || !region.sample_rate ||
                (region.loop_mode && (region.loop_start < region.offset ||
                 region.loop_end <= region.loop_start || region.loop_end >= region.end))) {
                fail(error, "Invalid SoundFont sample region");
                return nullptr;
            }
        }
    }
    return bank;
}

std::shared_ptr<SoundFontBank> getBank(const char *name, std::string &error) {
    if (!validSoundFontName(name)) { fail(error, "Invalid .sf2 filename"); return nullptr; }
    std::lock_guard<std::mutex> lock(bankMutex);
    const std::string path = std::string(kDirectory) + "/" + name;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) { fail(error, "SoundFont file unavailable"); return nullptr; }
    if (auto bank = banks[name].lock()) { close(fd); return bank; }
    auto bank = readBank(fd, error);
    close(fd);
    if (bank) banks[name] = bank;
    return bank;
}
}

SoundFontState::~SoundFontState() {
    std::lock_guard<std::mutex> lock(bankMutex);
    if (synth) tsf_close(synth);
}

bool validSoundFontName(const char *name) {
    if (!name) return false;
    const size_t length = strnlen(name, kSoundFontNameMax);
    if (length < 5 || length >= kSoundFontNameMax || name[0] == '.' ||
        strcasecmp(name + length - 4, ".sf2")) return false;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(name); *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == ' ' || *p == '_' || *p == '-' || *p == '.'))
            return false;
    return true;
}

bool listSoundFonts(std::vector<std::string> &names, std::string &error) {
    names.clear();
    DIR *dir = opendir(kDirectory);
    if (!dir) return errno == ENOENT || fail(error, "Cannot list SoundFonts");
    bool ok = true;
    errno = 0;
    while (dirent *entry = readdir(dir)) {
        if (validSoundFontName(entry->d_name)) names.emplace_back(entry->d_name);
        errno = 0;
    }
    if (errno) ok = fail(error, "Cannot read SoundFont directory");
    closedir(dir);
    std::sort(names.begin(), names.end());
    return ok;
}

std::shared_ptr<SoundFontState> loadSoundFont(const char *name, std::string &error) {
    auto bank = getBank(name, error);
    if (!bank) return nullptr;
    auto state = std::make_shared<SoundFontState>();
    state->bank = std::move(bank);
    {
        std::lock_guard<std::mutex> lock(bankMutex);
        state->synth = tsf_copy(state->bank->synth);
    }
    if (!state->synth || !tsf_set_max_voices(state->synth, 64) ||
        !tsf_channel_set_presetindex(state->synth, 15, 0)) {
        fail(error, "Cannot allocate SoundFont voices");
        return nullptr;
    }
    tsf_set_output(state->synth, TSF_STEREO_INTERLEAVED, SAMPLE_RATE, 0);
    state->presetCount = state->bank->synth->presetNum;
    return state;
}

bool soundFontPresets(const char *name, std::vector<SoundFontPreset> &presets, std::string &error) {
    auto bank = getBank(name, error);
    if (!bank) return false;
    presets.clear();
    for (int i = 0; i < bank->synth->presetNum; ++i) {
        const auto &p = bank->synth->presets[i];
        presets.push_back({i, p.bank, p.preset, p.presetName});
    }
    return true;
}

bool installSoundFont(int fd, const char *name, std::string &error) {
    if (!validSoundFontName(name)) return fail(error, "Invalid .sf2 filename");
    if (!readBank(fd, error)) return false;
    if (mkdir(kDirectory, 0755) && errno != EEXIST) return fail(error, "Cannot create SoundFonts folder");
    std::string temporary = std::string(kDirectory) + "/.upload-XXXXXX";
    int output = mkstemp(temporary.data());
    if (output < 0) return fail(error, "Cannot stage SoundFont");
    bool ok = lseek(fd, 0, SEEK_SET) == 0;
    char buffer[65536];
    while (ok) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = count == 0; break; }
        for (ssize_t pos = 0; pos < count;) {
            const ssize_t written = write(output, buffer + pos, count - pos);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { ok = false; break; }
            pos += written;
        }
    }
    if (ok) ok = fsync(output) == 0;
    if (close(output)) ok = false;
    const std::string path = std::string(kDirectory) + "/" + name;
    if (ok && link(temporary.c_str(), path.c_str())) {
        error = errno == EEXIST ? "A SoundFont with this filename already exists" : "Cannot install SoundFont";
        ok = false;
    }
    unlink(temporary.c_str());
    if (ok) {
        int directory = open(kDirectory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        ok = directory >= 0 && fsync(directory) == 0;
        if (directory >= 0) close(directory);
    }
    if (!ok && error.empty()) error = "Cannot durably store SoundFont";
    return ok;
}
#endif
} // namespace audiox::effects
