#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace audiox::features {

enum class Feature : uint8_t {
    Routing = 0,
    RoutingScenes,
    RoutingHelpers,
    RoutingMeters,
    Effects,
    EffectsPlugins,
    EffectsSynths,
    EffectsLooper,
    Volume,
    Soundboard,
    SoundboardMidiClips,
    SoundboardGrid,
    Controls,
    ControlsFramebuffer,
    Midi,
    MidiDevices,
    MidiActions,
    MidiSampler,
    MidiLighting,
    MidiTuning,
    MidiForwarding,
    Bluetooth,
    BluetoothMedia,
    Scripts,
    ScriptsUsbKeyboard,
    Desktop,
    SystemTelemetry,
    SystemLogs,
    SystemFan,
    SystemUpdates,
    Count,
};

constexpr size_t kFeatureCount = static_cast<size_t>(Feature::Count);
static_assert(kFeatureCount <= 32, "Widen FeatureFlags::disabledBits to uint64_t");

constexpr uint8_t kNoParent = 0xFF;

struct FeatureMeta {
    Feature id;
    uint8_t parent; // kNoParent for top-level
    const char *key;
    const char *label;
    const char *description;
    const char *page; // UI tab/page controlled by this feature, or nullptr
};

inline constexpr FeatureMeta kFeatures[kFeatureCount] = {
    {Feature::Routing, kNoParent, "routing", "Routing", "Audio routing graph and track configuration", "routing"},
    {Feature::RoutingScenes, uint8_t(Feature::Routing), "routing.scenes", "Scenes", "Save and recall routing/effect snapshots", nullptr},
    {Feature::RoutingHelpers, uint8_t(Feature::Routing), "routing.helpers", "Mixer / Helper Nodes", "Intermediate stereo mixer nodes in the routing graph", nullptr},
    {Feature::RoutingMeters, uint8_t(Feature::Routing), "routing.meters", "Live Meters & Spectrum", "Per-node level meters and spectrum analyzer", nullptr},

    {Feature::Effects, kNoParent, "effects", "Effects", "Audio effect slots and management page", "effects"},
    {Feature::EffectsPlugins, uint8_t(Feature::Effects), "effects.plugins", "Custom Plugins (.axm)", "Load and run native custom audio plugins", nullptr},
    {Feature::EffectsSynths, uint8_t(Feature::Effects), "effects.synths", "Built-in Synths", "Harp, Piano, Primitive, FM, and SoundFont synths", nullptr},
    {Feature::EffectsLooper, uint8_t(Feature::Effects), "effects.looper", "Looper Pedal", "Built-in MIDI-controlled audio looper effect", nullptr},

    {Feature::Volume, kNoParent, "volume", "Volume", "Dedicated per-device volume mixer page", "volume"},

    {Feature::Soundboard, kNoParent, "soundboard", "Soundboard", "Clip playback and soundboard page", "soundboard"},
    {Feature::SoundboardMidiClips, uint8_t(Feature::Soundboard), "soundboard.midi_clips", "MIDI Clip Playback", "Play .mid/.midi clips through synths or sampler", nullptr},
    {Feature::SoundboardGrid, uint8_t(Feature::Soundboard), "soundboard.grid", "Grid Layout", "Pad grid layout calibration and view", nullptr},

    {Feature::Controls, kNoParent, "controls", "Virtual Controls", "Mappable WebUI buttons, knobs, and sliders", "controls"},
    {Feature::ControlsFramebuffer, uint8_t(Feature::Controls), "controls.framebuffer", "Touchscreen Controls", "Show virtual controls on the Pi display/touchscreen", nullptr},

    {Feature::Midi, kNoParent, "midi", "MIDI", "MIDI input devices, thread, and MIDI page", "midi"},
    {Feature::MidiDevices, uint8_t(Feature::Midi), "midi.devices", "Device Modes", "Per-device Normal vs Synth / Keyboard mode", nullptr},
    {Feature::MidiActions, uint8_t(Feature::Midi), "midi.actions", "Global Actions", "MIDI note mappings for Stop All and toggles", nullptr},
    {Feature::MidiSampler, uint8_t(Feature::Midi), "midi.sampler", "Sampler & Instruments", "Pitched sampler channel, root note, and active target", nullptr},
    {Feature::MidiLighting, uint8_t(Feature::Midi), "midi.lighting", "LED Lighting", "MIDI controller LED velocity feedback", nullptr},
    {Feature::MidiTuning, uint8_t(Feature::Midi), "midi.tuning", "Microtonal Tuning", "EDO, Just Intonation, and custom Scala (.scl) tuning", nullptr},
    {Feature::MidiForwarding, uint8_t(Feature::Midi), "midi.forwarding", "USB Forwarding & Passthrough", "Forward controller MIDI to USB host and Passthrough Only mode", nullptr},

    {Feature::Bluetooth, kNoParent, "bluetooth", "Bluetooth", "Bluetooth A2DP audio worker, pairing, and page", "bluetooth"},
    {Feature::BluetoothMedia, uint8_t(Feature::Bluetooth), "bluetooth.media", "Media Controls (AVRCP)", "Play/pause/skip controls and media events", nullptr},

    {Feature::Scripts, kNoParent, "scripts", "Scripts", "Lua automation scripts and Scripts page", "scripts"},
    {Feature::ScriptsUsbKeyboard, uint8_t(Feature::Scripts), "scripts.usb_keyboard", "USB Keyboard Macros", "Allow scripts to emit USB keyboard events", nullptr},

    {Feature::Desktop, kNoParent, "desktop", "Desktop Companion", "Desktop companion pairing and app routing page", "desktop"},

    {Feature::SystemTelemetry, kNoParent, "system.telemetry", "Usage Telemetry", "Optional anonymous usage telemetry polling", nullptr},
    {Feature::SystemLogs, kNoParent, "system.logs", "Diagnostics & Logs", "Live logs viewer in the System page", nullptr},
    {Feature::SystemFan, kNoParent, "system.fan", "Fan Curve Controls", "Custom fan curve controls (safety failsafe remains active)", nullptr},
    {Feature::SystemUpdates, kNoParent, "system.updates", "Update Checks", "Firmware update panel on the System page", nullptr},
};

constexpr uint32_t kAllEnabledMask = (kFeatureCount == 32) ? 0xFFFFFFFFU : ((1U << kFeatureCount) - 1U);

// Minimal beginner-friendly preset applied on fresh installs entering Easy Mode.
// Keeps Routing (with meters), Effects (basic built-in effects), Volume, Bluetooth,
// and System recovery/logs/fan/updates enabled.
inline constexpr uint32_t kEasyModeDisabledMask =
    (1U << static_cast<size_t>(Feature::RoutingScenes)) |
    (1U << static_cast<size_t>(Feature::RoutingHelpers)) |
    (1U << static_cast<size_t>(Feature::EffectsPlugins)) |
    (1U << static_cast<size_t>(Feature::EffectsSynths)) |
    (1U << static_cast<size_t>(Feature::EffectsLooper)) |
    (1U << static_cast<size_t>(Feature::Soundboard)) |
    (1U << static_cast<size_t>(Feature::SoundboardMidiClips)) |
    (1U << static_cast<size_t>(Feature::SoundboardGrid)) |
    (1U << static_cast<size_t>(Feature::Controls)) |
    (1U << static_cast<size_t>(Feature::ControlsFramebuffer)) |
    (1U << static_cast<size_t>(Feature::Midi)) |
    (1U << static_cast<size_t>(Feature::MidiDevices)) |
    (1U << static_cast<size_t>(Feature::MidiActions)) |
    (1U << static_cast<size_t>(Feature::MidiSampler)) |
    (1U << static_cast<size_t>(Feature::MidiLighting)) |
    (1U << static_cast<size_t>(Feature::MidiTuning)) |
    (1U << static_cast<size_t>(Feature::MidiForwarding)) |
    (1U << static_cast<size_t>(Feature::BluetoothMedia)) |
    (1U << static_cast<size_t>(Feature::Scripts)) |
    (1U << static_cast<size_t>(Feature::ScriptsUsbKeyboard)) |
    (1U << static_cast<size_t>(Feature::Desktop)) |
    (1U << static_cast<size_t>(Feature::SystemTelemetry));

inline uint32_t featureBit(Feature feature) {
    const size_t idx = static_cast<size_t>(feature);
    return idx < kFeatureCount ? (1U << idx) : 0U;
}

inline const FeatureMeta *metaFor(Feature feature) {
    const size_t idx = static_cast<size_t>(feature);
    return idx < kFeatureCount ? &kFeatures[idx] : nullptr;
}

inline bool fromKey(const char *key, Feature &out) {
    if (!key || !key[0]) return false;
    for (size_t i = 0; i < kFeatureCount; ++i) {
        if (std::strcmp(kFeatures[i].key, key) == 0) {
            out = kFeatures[i].id;
            return true;
        }
    }
    return false;
}

inline bool isRawEnabled(uint32_t disabledBits, Feature feature) {
    return (disabledBits & featureBit(feature)) == 0U;
}

inline bool isEffective(uint32_t disabledBits, Feature feature) {
    const FeatureMeta *meta = metaFor(feature);
    if (!meta || !isRawEnabled(disabledBits, feature)) return false;
    if (meta->parent != kNoParent) {
        return isRawEnabled(disabledBits, static_cast<Feature>(meta->parent));
    }
    return true;
}

struct FeatureFlags {
    uint32_t disabledBits{0};

    bool rawEnabled(Feature f) const { return isRawEnabled(disabledBits, f); }
    bool enabled(Feature f) const { return isEffective(disabledBits, f); }
    void set(Feature f, bool on) {
        const uint32_t bit = featureBit(f);
        if (on) disabledBits &= ~bit;
        else disabledBits |= bit;
    }
    void normalize() { disabledBits &= kAllEnabledMask; }
};

inline void parseDisabledList(const char *csv, FeatureFlags &flags) {
    flags.disabledBits = 0;
    if (!csv || !csv[0]) return;
    const char *p = csv;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        const size_t len = static_cast<size_t>(p - start);
        if (len > 0 && len < 64) {
            char key[64];
            std::memcpy(key, start, len);
            key[len] = '\0';
            Feature f{};
            if (fromKey(key, f)) {
                flags.set(f, false);
            }
        }
    }
    flags.normalize();
}

inline std::string formatDisabledList(const FeatureFlags &flags) {
    std::string out;
    for (size_t i = 0; i < kFeatureCount; ++i) {
        if (!isRawEnabled(flags.disabledBits, kFeatures[i].id)) {
            if (!out.empty()) out += ',';
            out += kFeatures[i].key;
        }
    }
    return out;
}

inline std::string buildJson(const FeatureFlags &flags, bool includeOk = false) {
    std::string out = includeOk ? "{\"ok\":true,\"features\":[" : "{\"features\":[";
    for (size_t i = 0; i < kFeatureCount; ++i) {
        const auto &m = kFeatures[i];
        if (i) out += ',';
        out += "{\"id\":\"";
        out += m.key;
        out += "\",\"parent\":";
        if (m.parent == kNoParent) {
            out += "null";
        } else {
            out += "\"";
            out += kFeatures[m.parent].key;
            out += "\"";
        }
        out += ",\"label\":\"";
        out += m.label;
        out += "\",\"description\":\"";
        out += m.description;
        out += "\",\"page\":";
        if (m.page) {
            out += "\"";
            out += m.page;
            out += "\"";
        } else {
            out += "null";
        }
        out += ",\"enabled\":";
        out += isRawEnabled(flags.disabledBits, m.id) ? "true" : "false";
        out += ",\"effective\":";
        out += isEffective(flags.disabledBits, m.id) ? "true" : "false";
        out += "}";
    }
    out += "]}\n";
    return out;
}

} // namespace audiox::features
