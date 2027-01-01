#pragma once
#include "config/controls.hpp"
#include "config/features.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <vector>
#include <string>
#include <sys/types.h>
#include "defs.hpp"
#include "audio/tuning.hpp"
#include "config/schema.hpp"
#include "../context.hpp"
#include "midi/usb.hpp"

#define CONFIG_REAL_FILE_PATH CONFIG_ROOT_DIR "/config.txt"
#define CONFIG_STAGING_FILE_PATH CONFIG_ROOT_DIR "/config.staging.txt"
#define ROUTING_REAL_FILE_PATH CONFIG_ROOT_DIR "/routing.txt"
#define MIDI_MAP_REAL_FILE_PATH CONFIG_ROOT_DIR "/midi_map.txt"
#define SCRIPTS_FILE_PATH CONFIG_ROOT_DIR "/scripts.txt"
#define FX_PARAMS_FILE_PATH CONFIG_ROOT_DIR "/fx_params.txt"
#define VOLUMES_FILE_PATH CONFIG_ROOT_DIR "/volumes.txt"
inline constexpr const char *SCRIPT_CONFIG_FILES[] = {
    "config.txt", "config.staging.txt", "routing.txt", "midi_map.txt", "fx_params.txt", "volumes.txt"
};
#define SFX_ROOT_DIR ROOT_MOUNT_POINT "/sfx"

#define MIDI_MAPPINGS_MAX 64
#define MIDI_SFX_PATH_MAX 160
#define MIDI_SOUND_LIGHTS_MAX MIDI_MAPPINGS_MAX
#define MIDI_SOUND_MODES_MAX MIDI_MAPPINGS_MAX
#define MIDI_SOUND_SYNTHS_MAX MIDI_MAPPINGS_MAX
#define MIDI_SOUND_EDOS_MAX MIDI_MAPPINGS_MAX
#define MIDI_EDO_DEFAULT 12U
#define MIDI_EDO_MIN 1U
#define MIDI_EDO_MAX 999U
#define SOUNDBOARD_ORDER_MAX 64
#define SOUNDBOARD_GRID_ROWS_MAX 8
#define SOUNDBOARD_GRID_COLUMNS_MAX 8
#define SOUNDBOARD_GRID_CELLS_MAX (SOUNDBOARD_GRID_ROWS_MAX * SOUNDBOARD_GRID_COLUMNS_MAX)
#define SOUNDBOARD_GRID_ELEMENTS_MAX (SOUNDBOARD_GRID_CELLS_MAX + 2)
#define SOUNDBOARD_GRID_STOP_ALL_ID "__stop_all__"
#define SOUNDBOARD_GRID_SAMPLER_TOGGLE_ID "__sampler_toggle__"
#define MIDI_ACTION_MAPPINGS_MAX MIDI_MAPPINGS_MAX
#define MIDI_CC_VOLUME_MAPPINGS_MAX 16
#define MIDI_EFFECT_STATES_MAX 32
#define MIDI_EFFECT_PARAMS_MAX 1024
#define MIDI_EFFECT_CC_MAPPINGS_MAX 64
#define MIDI_EFFECT_TOGGLE_MAPPINGS_MAX 32
#define MIDI_EFFECT_LIGHT_MAPPINGS_MAX 32
#define VOLUME_ENTRIES_MAX 64

struct VolumeEntry {
    char thingId[64];
    float gain; // 0.0 - 1.0
};

struct MidiCcVolumeMapping {
    uint8_t cc;
    char thingId[64];
};

struct MidiEffectState {
    char effectId[64];
    char type[24];
    uint8_t enabled;
    float gain;
    float drive;
    float clip;
    float output;
    char name[64];
    uint8_t midiHook;
    uint8_t hasMidiHook;
    char soundfont[160];
};

struct MidiEffectParam {
    char effectId[64];
    char param[24];
    float value;
};

struct MidiEffectCcMapping {
    uint8_t cc;
    char effectId[64];
    char param[24];
};

struct MidiEffectToggleMapping {
    uint8_t note;
    char effectId[64];
};

struct MidiEffectLightMapping {
    char effectId[64];
    uint8_t enabledVel;
    uint8_t bypassedVel;
};

struct RouterConfig {
    RouterConfig();

    int getRouteCount() const;
    void getRoute(int index, char *out, size_t out_sz) const;
    void setRoute(int index, const char *route);
    void addRoute(const char *route);
    void removeRoute(int index);
    void replaceAllRoutes(const char *const *routes, size_t count);
    bool hasRoutingHelper() const;
    void setRoutingHelper(bool enabled);
    std::vector<std::string> routingHelpers() const;
    int updateRoutingHelper(bool create, std::string &id);
    int replaceSceneRoutes(const std::vector<std::string> &routes, bool helper);
    int replaceSceneRoutes(const std::vector<std::string> &routes, const std::vector<std::string> &helpers);
};

struct MidiDeviceMode {
    char id[512]{};
    uint8_t keyboard{0};
};

inline bool isRoutingHelperId(const char *id) {
    if (!id) return false;
    if (strcmp(id, "routing_helper") == 0) return true;
    if (strncmp(id, "routing_helper_", 15) != 0 || !id[15]) return false;
    for (const char *p = id + 15; *p; ++p) if (*p < '0' || *p > '9') return false;
    return strlen(id) < 64;
}

enum UpdateChannel : uint8_t {
    UPDATE_CHANNEL_DEFAULT = 0,
    UPDATE_CHANNEL_STABLE = 1,
    UPDATE_CHANNEL_NIGHTLY = 2,
};

struct ConfigData {
    uint32_t sampleRate;
    uint32_t playbackChannels;
    uint32_t captureChannels;
    uint32_t sampleSize;
    uint8_t soundboardMode;
    uint8_t framebufferSoundboard;
    uint8_t midiPassthrough;
    uint8_t keyboardMacros;
    // Zero (the default for configs without the key) keeps WebUI update notifications enabled.
    uint8_t updateNotificationsOff;
    uint8_t updateChannel;
    uint8_t hatV1Confirmed;
    uint8_t easyMode;
    uint32_t schemaVersion;
    HatFanCurve hatFanCurve;
    audiox::features::FeatureFlags features;
    audiox::features::FeatureFlags easyModePrevFeatures;
};

bool applyScriptSetting(ConfigData &config, const char *key, const ScriptStateEntry &value);

enum SoundboardMode : uint8_t {
    SOUNDBOARD_MODE_PLAY = 0,
    SOUNDBOARD_MODE_HOLD = 1,
};

enum MidiActionType : uint8_t {
    MIDI_ACTION_NONE = 0,
    MIDI_ACTION_STOP_ALL = 1,
    MIDI_ACTION_SAMPLER_TOGGLE = 2,
    MIDI_ACTION_PASSTHROUGH_TOGGLE = 3,
    MIDI_ACTION_SUSTAIN_TOGGLE = 4,
};

const char *soundboardModeToString(uint8_t mode);
uint8_t soundboardModeFromString(const char *value);


// Global MIDI lighting config: one velocity per state, one channel for all output.
// "mapped"  = button is assigned to a sound but not active
// "playing" = clip is playing in non-hold mode but button is no longer held
// "stop_all" = button assigned to stop-all action
struct MidiLightGlobal {
    uint8_t channel;    // MIDI channel 0-15
    uint8_t mappedVel;  // note-on velocity for mapped/idle state (0 = off)
    uint8_t playingVel; // note-on velocity for playing state
    uint8_t stopAllVel; // note-on velocity for stop-all action mapping
};

// Per-sound lighting override.  If present, these velocities replace global values
// for that specific sound.  Fields marked has* = 0 fall back to global.
struct MidiSoundLight {
    char sfxPath[MIDI_SFX_PATH_MAX]; // basename, e.g. "kick.wav"
    uint8_t hasMapped;
    uint8_t hasPlaying;
    uint8_t mappedVel;
    uint8_t playingVel;
};

struct MidiSoundMode {
    char sfxPath[MIDI_SFX_PATH_MAX]; // basename, e.g. "kick.wav"
    uint8_t mode;                    // SoundboardMode
};

struct MidiSoundSynth {
    char sfxPath[MIDI_SFX_PATH_MAX]; // basename, e.g. "song.mid"
    char effectId[64];               // e.g. "fx_piano"
};

struct MidiSoundEdo {
    char sfxPath[MIDI_SFX_PATH_MAX]; // basename, e.g. "song.mid"
    uint16_t edo;                    // Equal divisions of the octave (default 12, non-MPE)
};

struct SoundboardOrderEntry {
    char sfxPath[MIDI_SFX_PATH_MAX];
};

enum SoundboardLayoutMode : uint8_t {
    SOUNDBOARD_LAYOUT_NORMAL = 0,
    SOUNDBOARD_LAYOUT_GRID = 1,
};

enum SoundboardGridCorner : uint8_t {
    SOUNDBOARD_GRID_TOP_LEFT = 0,
    SOUNDBOARD_GRID_TOP_RIGHT = 1,
    SOUNDBOARD_GRID_BOTTOM_LEFT = 2,
    SOUNDBOARD_GRID_BOTTOM_RIGHT = 3,
    SOUNDBOARD_GRID_CORNER_COUNT = 4,
};

struct SoundboardGridCell {
    char sfxPath[MIDI_SFX_PATH_MAX];
    uint8_t row;
    uint8_t column;
};

struct MidiActionMapping {
    uint8_t note;
    uint8_t action; // MidiActionType
    uint8_t channel{0}; // Used only by passthrough toggle; older bindings default to channel 0.
};

// Contents of midi_map.txt: note→sfx mappings plus lighting config.
struct MidiMapData {
    uint32_t chordCount;
    ScriptDefinition chords[SCRIPTS_MAX];
    uint32_t mappingCount;
    struct MidiMapping {
        uint8_t note;
        char sfxPath[MIDI_SFX_PATH_MAX];
    } mappings[MIDI_MAPPINGS_MAX];
    MidiLightGlobal globalLight;
    uint32_t soundLightCount;
    MidiSoundLight soundLights[MIDI_SOUND_LIGHTS_MAX];
    uint32_t soundModeCount;
    MidiSoundMode soundModes[MIDI_SOUND_MODES_MAX];
    uint32_t soundSynthCount;
    MidiSoundSynth soundSynths[MIDI_SOUND_SYNTHS_MAX];
    uint32_t soundEdoCount;
    MidiSoundEdo soundEdos[MIDI_SOUND_EDOS_MAX];
    uint32_t soundOrderCount;
    SoundboardOrderEntry soundOrder[SOUNDBOARD_ORDER_MAX];
    uint8_t soundboardLayout;
    uint8_t gridRows;
    uint8_t gridColumns;
    uint8_t gridInitialized;
    uint8_t gridCornerMask;
    uint8_t gridCornerNotes[SOUNDBOARD_GRID_CORNER_COUNT];
    uint32_t gridCellCount;
    SoundboardGridCell gridCells[SOUNDBOARD_GRID_CELLS_MAX];
    uint32_t actionMappingCount;
    MidiActionMapping actionMappings[MIDI_ACTION_MAPPINGS_MAX];
    uint8_t samplerKeyboardEnabled;
    uint8_t samplerKeyboardChannel;
    uint8_t samplerRootNote;
    std::vector<MidiDeviceMode> deviceModes;
    std::vector<VirtualControl> virtualControls;
    uint32_t ccVolumeMappingCount;
    MidiCcVolumeMapping ccVolumeMappings[MIDI_CC_VOLUME_MAPPINGS_MAX];
    uint32_t effectStateCount;
    MidiEffectState effectStates[MIDI_EFFECT_STATES_MAX];
    uint32_t effectParamCount;
    MidiEffectParam effectParams[MIDI_EFFECT_PARAMS_MAX];
    uint32_t effectCcMappingCount;
    MidiEffectCcMapping effectCcMappings[MIDI_EFFECT_CC_MAPPINGS_MAX];
    uint32_t effectToggleMappingCount;
    MidiEffectToggleMapping effectToggleMappings[MIDI_EFFECT_TOGGLE_MAPPINGS_MAX];
    uint32_t effectLightMappingCount;
    MidiEffectLightMapping effectLightMappings[MIDI_EFFECT_LIGHT_MAPPINGS_MAX];
    audiox::tuning::TuningConfig tuning;
};

bool soundboardGridNote(const MidiMapData *data, uint8_t row, uint8_t column, uint8_t *note);
uint8_t soundboardGridAction(const char *element);
bool midiEffectNameValid(const char *name);
void midiEffectDisplayName(const MidiMapData &map, const char *id, const char *type,
                           char *out, size_t capacity);

// stat() fingerprint used to detect config file changes, including writes made outside ConfigStore.
struct ConfigFileStamp {
    bool exists;
    dev_t dev;
    ino_t ino;
    off_t size;
    timespec mtime;
    timespec ctime;
};
// Returns false if the file could not be stat()ed for a reason other than not existing.
bool configFileStamp(const char *path, ConfigFileStamp *out);
bool configFileStampEqual(const ConfigFileStamp &a, const ConfigFileStamp &b);
// File timestamps are coarse, so a file changed shortly before it was cached could change again
// without a visible stamp difference. Such entries are re-read until they age out.
bool configFileStampSettled(const ConfigFileStamp &stamp, const timespec &cachedAt);

struct ConfigStore {
    // For interacting with the config files
    Audiox *app;

    ConfigStore(Audiox *context);
    ConfigData readConfigFile() const;
    int readScriptSettings(ConfigData *out) const;
    int writeScriptSetting(const char *key, const ScriptStateEntry &value);
    int readStagingConfigFile(ConfigData *out) const;
    int writeConfigFile(ConfigData *cfg);
    int readScriptConfig(const char *name, char *out, size_t capacity, size_t *length) const;
    int writeScriptConfig(const char *name, const char *text, size_t length);

    // midi_map.txt: note→sfx mappings + lighting config (separate from config.txt)
    MidiMapData readMidiMapFile() const;
    int writeMidiMapFile(MidiMapData *data);
    int writeVirtualControls(MidiMapData *data, const MidiMapData *previous = nullptr, bool scriptsChanged = false);
    int purgeMissingSoundMappings(MidiMapData *data);
    int listSoundboardFiles(char (*files)[MIDI_SFX_PATH_MAX], uint32_t capacity, uint32_t *count) const;

    // volumes.txt: per-thing output gain values
    int readVolumesFile(VolumeEntry *out, uint32_t *count_out, uint32_t cap) const;
    int writeVolumesFile(const VolumeEntry *entries, uint32_t count);

    RouterConfig router() const;

private:
    // Parsed copies of config.txt and midi_map.txt + scripts.txt + fx_params.txt. Callers poll these from the
    // UI, MIDI, audio and HTTP paths, so re-parsing from the SD card on each call is avoided.
    void invalidateConfigCache();
    mutable std::mutex cacheMutex;
    mutable bool configCached = false;
    mutable ConfigFileStamp configCacheStamp{};
    mutable ConfigData configCacheData{};
    mutable bool midiMapCached = false;
    mutable ConfigFileStamp midiMapCacheStamp{};
    mutable ConfigFileStamp fxParamsCacheStamp{};
    mutable ConfigFileStamp scriptsCacheStamp{};
    mutable std::unique_ptr<MidiMapData> midiMapCacheData;
};
