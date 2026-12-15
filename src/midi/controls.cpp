#include "midi/controls.hpp"
#include "midi/context.hpp"
#include "audio/context.hpp"
#include "audio/health.hpp"
#include "config/scenes.hpp"
#include "json.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sys/stat.h>

namespace {
uint32_t scriptId(const char *text) {
    if (!text[0] || strspn(text, "0123456789") != strlen(text)) return 0;
    errno = 0;
    char *end = nullptr;
    const unsigned long id = strtoul(text, &end, 10);
    return errno || *end || !id || id > UINT32_MAX ? 0 : static_cast<uint32_t>(id);
}
template <typename T> void removeAt(T *entries, uint32_t &count, unsigned index) {
    for (unsigned i = index + 1; i < count; ++i) entries[i - 1] = entries[i];
    --count;
}
std::string controlJson(const VirtualControl &c) {
    return "{\"id\":" + std::to_string(c.id) + ",\"kind\":" + std::to_string(unsigned(c.kind)) +
        ",\"action\":" + std::to_string(unsigned(c.action)) + ",\"page\":" + std::to_string(c.page) +
        ",\"x\":" + std::to_string(c.x) + ",\"y\":" + std::to_string(c.y) +
        ",\"width\":" + std::to_string(c.width) + ",\"height\":" + std::to_string(c.height) +
        ",\"eventKind\":" + std::to_string(c.eventKind) + ",\"channel\":" + std::to_string(c.channel) +
        ",\"number\":" + std::to_string(c.number) + ",\"name\":\"" + audiox::json::escape(c.name) +
        "\",\"target\":\"" + audiox::json::escape(c.target) + "\",\"param\":\"" + audiox::json::escape(c.param) +
        "\",\"invert\":" + (c.invertState ? "true" : "false");
}
}

uint8_t midiSoundMode(const MidiMapData &data, const char *sfxPath) {
    if (!sfxPath || !sfxPath[0]) return SOUNDBOARD_MODE_PLAY;
    const auto count = std::min<uint32_t>(data.soundModeCount, MIDI_SOUND_MODES_MAX);
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(data.soundModes[i].sfxPath, sfxPath))
            return data.soundModes[i].mode == SOUNDBOARD_MODE_HOLD ? SOUNDBOARD_MODE_HOLD : SOUNDBOARD_MODE_PLAY;
    return SOUNDBOARD_MODE_PLAY;
}

std::vector<VirtualBinding> virtualBindings(const MidiMapData &map) {
    std::vector<VirtualBinding> result;
    const auto add = [&](unsigned source, unsigned index, const std::string &id, VirtualControl control,
                         const char *target, const char *param = "") {
        snprintf(control.target, sizeof(control.target), "%s", target);
        snprintf(control.param, sizeof(control.param), "%s", param);
        snprintf(control.name, sizeof(control.name), "%s", target);
        result.push_back({id, control, source, index});
    };
    for (unsigned i = 0; i < map.mappingCount; ++i) {
        const auto &m = map.mappings[i];
        VirtualControl c;
        add(0, i, "sound:" + std::to_string(m.note) + ":" + m.sfxPath, c, m.sfxPath);
    }
    const char *actions[]{"", "stop_all", "sampler_toggle", "passthrough_toggle", "sustain_toggle"};
    for (unsigned i = 0; i < map.actionMappingCount; ++i) {
        const auto &m = map.actionMappings[i];
        if (!m.action || m.action > 4) continue;
        VirtualControl c;
        c.action = VirtualControlAction::Global;
        c.channel = m.channel;
        add(1, i, "global:" + std::to_string(m.note) + ":" + actions[m.action] + ":" +
            std::to_string(m.channel), c, actions[m.action]);
    }
    for (unsigned i = 0; i < map.ccVolumeMappingCount; ++i) {
        const auto &m = map.ccVolumeMappings[i];
        VirtualControl c;
        c.kind = VirtualControlKind::Slider;
        c.action = VirtualControlAction::Volume;
        add(2, i, "volume:" + std::to_string(m.cc) + ":" + m.thingId, c, m.thingId);
    }
    for (unsigned i = 0; i < map.effectCcMappingCount; ++i) {
        const auto &m = map.effectCcMappings[i];
        VirtualControl c;
        c.kind = VirtualControlKind::Slider;
        c.action = VirtualControlAction::EffectParam;
        add(3, i, "effect_cc:" + std::to_string(m.cc) + ":" + m.effectId + ":" + m.param,
            c, m.effectId, m.param);
    }
    for (unsigned i = 0; i < map.effectToggleMappingCount; ++i) {
        const auto &m = map.effectToggleMappings[i];
        VirtualControl c;
        c.action = VirtualControlAction::EffectToggle;
        add(4, i, "effect_note:" + std::to_string(m.note) + ":" + m.effectId, c, m.effectId);
    }
    for (unsigned i = 0; i < map.chordCount; ++i) {
        const auto &m = map.chords[i];
        if (!m.midiEnabled || !(m.eventMask & 7)) continue;
        VirtualControl c;
        c.action = VirtualControlAction::Script;
        c.eventKind = m.eventMask & 3 ? 1 : 2;
        c.kind = c.eventKind == 2 ? VirtualControlKind::Slider : VirtualControlKind::Button;
        c.channel = m.channel;
        c.number = m.note;
        const auto id = std::to_string(m.id);
        add(5, i, "script:" + id + ":" + std::to_string(m.channel) + ":" + std::to_string(m.note),
            c, id.c_str());
        snprintf(result.back().control.name, sizeof(c.name), "%s", m.name);
    }
    return result;
}

void removeVirtualBinding(MidiMapData &map, const VirtualBinding &binding) {
    switch (binding.source) {
    case 0: removeAt(map.mappings, map.mappingCount, binding.index); break;
    case 1: removeAt(map.actionMappings, map.actionMappingCount, binding.index); break;
    case 2: removeAt(map.ccVolumeMappings, map.ccVolumeMappingCount, binding.index); break;
    case 3: removeAt(map.effectCcMappings, map.effectCcMappingCount, binding.index); break;
    case 4: removeAt(map.effectToggleMappings, map.effectToggleMappingCount, binding.index); break;
    case 5: map.chords[binding.index].midiEnabled = 0; break;
    }
}

bool MidiContext::validateVirtualTarget(const VirtualControl &c, std::string &error) const {
    if (!app || !app->config) { error = "Configuration is unavailable."; return false; }
    if (c.action == VirtualControlAction::Script || c.action == VirtualControlAction::ScriptButton) {
        const uint32_t id = scriptId(c.target);
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i)
            if (scripts.compiledMacros[i].id == id && scripts.macroValid[i]) {
                if (c.action == VirtualControlAction::ScriptButton) {
                    if (scripts.macroEventMasks[i] & (1U << unsigned(ScriptEventKind::Control))) return true;
                    error = "The script does not declare a control hook.";
                    return false;
                }
                const unsigned mask = c.eventKind == 2 || c.kind != VirtualControlKind::Button ? 4
                    : c.eventKind == 1 ? 3 : 128;
                if (scripts.macroEventMasks[i] & mask) return true;
                error = "The script does not declare the required run, note, or CC hook.";
                return false;
            }
        error = "Script is missing or invalid.";
        return false;
    }
    if (c.action == VirtualControlAction::Global) {
        if (!strcmp(c.target, "stop_all") || !strcmp(c.target, "sampler_toggle") ||
            !strcmp(c.target, "passthrough_toggle") || !strcmp(c.target, "sustain_toggle")) return true;
        error = "Unknown global action.";
        return false;
    }
    if (c.action == VirtualControlAction::Scene) {
        audiox::scenes::Scene scene;
        return audiox::scenes::Store().read(c.target, scene, error);
    }
    if (!app->audio) { error = "Audio engine is unavailable."; return false; }
    if (c.action == VirtualControlAction::Meter) {
        float levels[16]; unsigned channels; uint16_t mask;
        if (!virtualMeterMask(c.param, mask)) { error = "Invalid meter channels."; return false; }
        if (!app->audio->copyGraphThingMeter(c.target, levels, channels)) {
            error = "Meter target is unavailable."; return false;
        }
        if (mask && (static_cast<unsigned>(mask) >> channels)) {
            error = "Selected meter channels are unavailable."; return false;
        }
        return true;
    }
    if (c.action == VirtualControlAction::Sound) {
        struct stat info{};
        const std::string path = std::string(SFX_ROOT_DIR) + "/" + c.target;
        if (!strchr(c.target, '/') && c.target[0] != '.' && !stat(path.c_str(), &info) && S_ISREG(info.st_mode)) return true;
        error = "Sound is missing or its filename is invalid.";
        return false;
    }
    if (c.action == VirtualControlAction::Volume) {
        std::vector<AudioGraphThingInfo> things(AUDIO_GRAPH_MAX_THINGS);
        const auto count = app->audio->copyRoutingThings(things.data(), things.size());
        for (size_t i = 0; i < count; ++i) if (!strcmp(things[i].id, c.target)) return true;
        error = "Routing volume target is unavailable.";
        return false;
    }
    audiox::effects::SlotParams slot{};
    if (app->audio->getEffectParams(c.target, &slot) != RET_OK ||
        (c.action == VirtualControlAction::EffectParam && !audiox::effects::effectParamSpecFor(slot.type, c.param))) {
        error = "Effect or parameter is unavailable.";
        return false;
    }
    return true;
}

bool MidiContext::dispatchVirtualControl(const VirtualControl &c, float value, bool released, std::string &error) {
    if (c.action == VirtualControlAction::EffectParam) {
        if (app->audio && app->audio->setEffectParamNormalized(c.target, c.param, released ? 0 : value) == RET_OK) return true;
    } else if (c.action == VirtualControlAction::Volume) {
        if (app->audio) { app->audio->setThingGain(c.target, value * 2); return true; }
    } else if (c.action == VirtualControlAction::ScriptButton) {
        const auto id = scriptId(c.target);
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i) if (scripts.compiledMacros[i].id == id) {
            ScriptEvent event{};
            event.kind = ScriptEventKind::Control;
            event.pressed = !released;
            event.fromWeb = true;
            event.virtualMomentary = true;
            event.controlId = c.id;
            snprintf(event.key, sizeof(event.key), "%s", c.param);
            if (!scripts.queueMacroEvent(i, event)) { error = "Cannot queue script button event."; return false; }
            return true;
        }
    } else if (c.action == VirtualControlAction::Script) {
        const auto id = scriptId(c.target);
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i) if (scripts.compiledMacros[i].id == id) {
            if (!c.eventKind && c.kind == VirtualControlKind::Button) {
                if (released || scripts.triggerMacro(i, 127, true)) return true;
                error = "Cannot queue script run.";
                return false;
            }
            ScriptEvent event{c.channel, c.number, static_cast<uint8_t>(std::lround(value * 127)), !released};
            event.fromWeb = true;
            event.virtualMomentary = c.kind == VirtualControlKind::Button;
            event.kind = c.eventKind == 2 || c.kind != VirtualControlKind::Button ? ScriptEventKind::ControlChange
                : released ? ScriptEventKind::NoteOff : ScriptEventKind::NoteOn;
            const auto releaseKind = c.eventKind == 2 ? ScriptEventKind::ControlChange : ScriptEventKind::NoteOff;
            if (!released && event.virtualMomentary && (scripts.macroEventMasks[i] & (1U << unsigned(releaseKind))) &&
                scripts.macroQueueCount + virtualScriptReleasesPending() + 1 +
                    ((scripts.macroEventMasks[i] & (1U << unsigned(event.kind))) ? 1 : 0) > SCRIPTS_MAX) {
                error = "Script queue has no room for this button's press and release.";
                return false;
            }
            if (!(scripts.macroEventMasks[i] & (1U << unsigned(event.kind)))) return true;
            if (!scripts.queueMacroEvent(i, event)) { error = "Cannot queue script event."; return false; }
            scripts.macroPressed[i] = !released && c.kind == VirtualControlKind::Button;
            virtualValues[c.id] = released ? 0 : value;
            return true;
        }
    } else if (released) {
        if (c.action == VirtualControlAction::Sound && app->audio) app->audio->stopHeldSfx();
        return true;
    } else if (c.action == VirtualControlAction::Sound) {
        if (samplerModeActive) {
            selectSamplerSound(c.target);
            return true;
        }
        const std::string path = std::string(SFX_ROOT_DIR) + "/" + c.target;
        if ((midiSoundMode(cachedMidiMap, c.target) == SOUNDBOARD_MODE_HOLD ? app->audio->startHeldSfx(path.c_str()) :
             app->audio->triggerSfx(path.c_str())) == RET_OK) return true;
    } else if (c.action == VirtualControlAction::EffectToggle) {
        if (isInstrumentHooked(c.target)) { toggleInstrument(c.target); return true; }
        if (app->audio->toggleEffectEnabled(c.target) == RET_OK && app->audio->persistEffectBypass(c.target) == RET_OK) {
            refreshLightingFromState();
            return true;
        }
    } else if (c.action == VirtualControlAction::Scene) {
        audiox::scenes::Scene scene;
        return audiox::scenes::Store().read(c.target, scene, error) && audiox::scenes::recall(app, scene, error);
    } else if (c.action == VirtualControlAction::Global) {
        if (!strcmp(c.target, "stop_all")) {
            if (!app->audio) { error = "Audio engine is unavailable."; return false; }
            app->audio->stopAllSfx();
            holdActive = 0;
            heldNote = 255;
            virtualHolds.erase(std::remove_if(virtualHolds.begin(), virtualHolds.end(),
                [](const auto &hold) { return hold.soundHeld; }), virtualHolds.end());
        } else if (!strcmp(c.target, "sampler_toggle")) toggleSamplerMode();
        else if (!strcmp(c.target, "sustain_toggle")) toggleSustain();
        else if (setPassthroughOnly(!passthroughOnly) != RET_OK) { error = "MIDI passthrough is unavailable."; return false; }
        refreshLightingFromState();
        return true;
    }
    error = "Could not execute virtual control: " + std::string(c.name);
    return false;
}

bool MidiContext::releaseVirtualControl(uint32_t id, std::string &error) {
    const auto found = std::find_if(virtualHolds.begin(), virtualHolds.end(),
        [id](const auto &hold) { return hold.control.id == id; });
    if (found == virtualHolds.end()) return true;
    const auto hold = *found;
    if ((hold.control.action == VirtualControlAction::Script || hold.control.action == VirtualControlAction::ScriptButton) && passthroughOnly) {
        printf("[CONTROLS] [WARN] Script control released after passthrough stopped scripts\n");
        virtualHolds.erase(found);
        return true;
    }
    bool needsRelease = hold.control.action != VirtualControlAction::Sound ||
        (hold.soundHeld && app->audio && hold.soundGeneration == app->audio->heldSfxGeneration.load(std::memory_order_relaxed));
    if (hold.control.action == VirtualControlAction::EffectParam) {
        audiox::effects::SlotParams params{};
        if (!app->audio || app->audio->getEffectParams(hold.control.target, &params) != RET_OK) {
            printf("[CONTROLS] [WARN] Released control after its effect was removed\n");
            needsRelease = false;
        }
    }
    if ((hold.control.action == VirtualControlAction::Script || hold.control.action == VirtualControlAction::ScriptButton) &&
        std::none_of(scripts.compiledMacros, scripts.compiledMacros + scripts.compiledMacroCount,
            [&](const auto &script) { return script.id == scriptId(hold.control.target); })) {
        printf("[CONTROLS] [WARN] Released control after its script was removed\n");
        needsRelease = false;
    }
    if (needsRelease &&
        !dispatchVirtualControl(hold.control, 0, true, error)) return false;
    virtualHolds.erase(std::remove_if(virtualHolds.begin(), virtualHolds.end(),
        [id](const auto &entry) { return entry.control.id == id; }), virtualHolds.end());
    return true;
}

unsigned MidiContext::virtualScriptReleasesPending() const {
    unsigned count = 0;
    for (const auto &hold : virtualHolds) {
        const auto &c = hold.control;
        if (c.kind != VirtualControlKind::Button ||
            (c.action != VirtualControlAction::ScriptButton &&
             (c.action != VirtualControlAction::Script || !c.eventKind))) continue;
        const auto id = scriptId(c.target);
        const auto kind = c.action == VirtualControlAction::ScriptButton ? ScriptEventKind::Control :
            c.eventKind == 2 ? ScriptEventKind::ControlChange : ScriptEventKind::NoteOff;
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i)
            if (scripts.compiledMacros[i].id == id && (scripts.macroEventMasks[i] & (1U << unsigned(kind)))) ++count;
    }
    return count;
}

bool MidiContext::virtualEvent(uint32_t id, const std::string &owner, bool pressed, float value, std::string &error,
                               uint32_t revision) {
    if (!app || !app->config) { error = "Configuration is unavailable."; return false; }
    if (!id || owner.empty() || owner.size() > 64 || owner.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
        !std::isfinite(value) || value < 0 || value > 1) {
        error = "Invalid virtual control event.";
        return false;
    }
    const auto found = std::find_if(virtualHolds.begin(), virtualHolds.end(),
        [id](const auto &hold) { return hold.control.id == id; });
    const uint64_t now = audiox::healthMonotonicMs();
    if (pressed && revision) {
        auto current = std::make_unique<MidiMapData>(app->config->readMidiMapFile());
        const auto control = std::find_if(current->virtualControls.begin(), current->virtualControls.end(),
            [id](const auto &c) { return c.id == id; });
        if (control == current->virtualControls.end() || virtualControlRevision(*control) != revision) {
            if (found != virtualHolds.end() && found->owner == owner && !releaseVirtualControl(id, error)) return false;
            error = "Control binding changed. Release and press again.";
            return false;
        }
    }
    if (found != virtualHolds.end()) {
        if (found->owner != owner) { error = "This control is held by another screen."; return false; }
        if (pressed) { found->expires = now + 1500; return true; }
        return releaseVirtualControl(id, error);
    }
    auto map = std::make_unique<MidiMapData>(app->config->readMidiMapFile());
    const auto control = std::find_if(map->virtualControls.begin(), map->virtualControls.end(),
        [id](const auto &c) { return c.id == id; });
    if (control == map->virtualControls.end()) { error = "Virtual control not found."; return false; }
    if (control->kind == VirtualControlKind::Meter) { error = "Meters are read-only."; return false; }
    cachedMidiMap = *map;
    scripts.syncMacros();
    if (control->kind == VirtualControlKind::Button && !pressed) return true;
    if (!validateVirtualTarget(*control, error)) return false;
    if (control->action == VirtualControlAction::ScriptButton) {
        const auto *style = virtualButtonStyle(*control);
        if (style && !style->enabled) { error = "Script button is disabled."; return false; }
    }
    const bool soundHeld = control->action == VirtualControlAction::Sound && !samplerModeActive &&
        midiSoundMode(*map, control->target) == SOUNDBOARD_MODE_HOLD;
    if (soundHeld && (holdActive || std::any_of(virtualHolds.begin(), virtualHolds.end(),
        [](const auto &hold) { return hold.soundHeld; }))) {
        error = "Another held sound is already active.";
        return false;
    }
    if (!dispatchVirtualControl(*control, value, false, error)) return false;
    if (control->kind == VirtualControlKind::Button) virtualHolds.push_back({*control, owner, now + 1500, soundHeld, 0,
        soundHeld ? app->audio->heldSfxGeneration.load(std::memory_order_relaxed) : 0});
    return true;
}

void MidiContext::pollVirtualControls(uint64_t now) {
    scripts.syncVirtualLights();
    std::vector<uint32_t> expired;
    for (const auto &hold : virtualHolds) {
        if (now < hold.retryAfter) continue;
        const auto current = std::find_if(cachedMidiMap.virtualControls.begin(), cachedMidiMap.virtualControls.end(),
            [&](const auto &control) { return control.id == hold.control.id; });
        if (now >= hold.expires || current == cachedMidiMap.virtualControls.end() ||
            current->action != hold.control.action || strcmp(current->target, hold.control.target) ||
            strcmp(current->param, hold.control.param)) expired.push_back(hold.control.id);
    }
    for (const auto id : expired) {
        std::string error;
        if (!releaseVirtualControl(id, error)) {
            printf("[CONTROLS] [WARN] Release failed: %s\n", error.c_str());
            for (auto &hold : virtualHolds) if (hold.control.id == id) hold.retryAfter = now + 500;
        }
    }
    for (auto it = virtualValues.begin(); it != virtualValues.end();) {
        if (std::none_of(cachedMidiMap.virtualControls.begin(), cachedMidiMap.virtualControls.end(),
            [&](const auto &control) { return control.id == it->first; })) it = virtualValues.erase(it);
        else ++it;
    }
    for (auto it = virtualButtonStyles.begin(); it != virtualButtonStyles.end();) {
        const auto current = std::find_if(cachedMidiMap.virtualControls.begin(), cachedMidiMap.virtualControls.end(),
            [&](const auto &control) { return control.id == it->first && control.action == VirtualControlAction::ScriptButton &&
                virtualControlRevision(control) == it->second.revision; });
        if (current == cachedMidiMap.virtualControls.end()) it = virtualButtonStyles.erase(it);
        else ++it;
    }
    for (auto it = virtualButtonRefreshes.begin(); it != virtualButtonRefreshes.end();) {
        const auto current = std::find_if(cachedMidiMap.virtualControls.begin(), cachedMidiMap.virtualControls.end(),
            [&](const auto &control) { return control.id == it->first && control.action == VirtualControlAction::ScriptButton &&
                virtualControlRevision(control) == it->second.revision; });
        if (current == cachedMidiMap.virtualControls.end()) it = virtualButtonRefreshes.erase(it);
        else ++it;
    }
    if (passthroughOnly) return;
    for (const auto &control : cachedMidiMap.virtualControls) {
        if (control.action != VirtualControlAction::ScriptButton) continue;
        const auto refresh = virtualButtonRefreshes.find(control.id);
        if (refresh != virtualButtonRefreshes.end() && now < refresh->second.nextMs) continue;
        const auto id = scriptId(control.target);
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i) {
            if (scripts.compiledMacros[i].id != id || !scripts.macroValid[i]) continue;
            if (!(scripts.macroEventMasks[i] & (1U << unsigned(ScriptEventKind::ControlRefresh)))) {
                virtualButtonRefreshes[control.id] = {virtualControlRevision(control), UINT64_MAX};
                break;
            }
            bool pending = false;
            for (unsigned j = 0; j < scripts.macroQueueCount; ++j)
                if (scripts.macroQueue[j].event.kind == ScriptEventKind::ControlRefresh &&
                    scripts.macroQueue[j].event.controlId == control.id &&
                    scripts.macroQueue[j].index == i && !strcmp(scripts.macroQueue[j].event.key, control.param))
                    pending = true;
            if (pending) break;
            if (scripts.macroQueueCount + virtualScriptReleasesPending() >= SCRIPTS_MAX / 2) break;
            ScriptEvent event{};
            event.kind = ScriptEventKind::ControlRefresh;
            event.pressed = false;
            event.controlId = control.id;
            event.fromWeb = true;
            snprintf(event.key, sizeof(event.key), "%s", control.param);
            if (scripts.queueMacroEvent(i, event)) virtualButtonRefreshes[control.id] = {virtualControlRevision(control), now + 1000};
            break;
        }
    }
}

float MidiContext::virtualValue(const VirtualControl &c, bool &available) const {
    available = app != nullptr;
    if (!available) return 0;
    if (c.action == VirtualControlAction::EffectParam || c.action == VirtualControlAction::EffectToggle) {
        audiox::effects::SlotParams slot{};
        available = app->audio && app->audio->getEffectParams(c.target, &slot) == RET_OK;
        if (!available) return 0;
        if (c.action == VirtualControlAction::EffectToggle)
            return isInstrumentHooked(c.target) ? !strcmp(activeInstrumentId, c.target) : slot.enabled != 0;
        uint8_t index{};
        const auto *spec = audiox::effects::effectParamSpecFor(slot.type, c.param, &index);
        available = spec != nullptr;
        return spec && spec->maxValue > spec->minValue
            ? std::clamp((slot.values[index] - spec->minValue) / (spec->maxValue - spec->minValue), 0.0f, 1.0f) : 0;
    }
    std::string error;
    available = validateVirtualTarget(c, error);
    if (c.action == VirtualControlAction::ScriptButton && passthroughOnly) available = false;
    if (!available) return 0;
    if (c.action == VirtualControlAction::Volume) {
        return available ? std::clamp(app->audio->getThingGain(c.target) / 2, 0.0f, 1.0f) : 0;
    }
    if (c.action == VirtualControlAction::Global) {
        if (!strcmp(c.target, "sampler_toggle")) return samplerModeActive != 0;
        if (!strcmp(c.target, "sustain_toggle")) return sustainActive != 0;
        if (!strcmp(c.target, "passthrough_toggle")) return passthroughOnly;
    }
    if (c.action == VirtualControlAction::Script) {
        const auto found = virtualValues.find(c.id);
        return found == virtualValues.end() ? 0 : found->second;
    }
    return std::any_of(virtualHolds.begin(), virtualHolds.end(),
        [&](const auto &hold) { return hold.control.id == c.id; }) ? 1 : 0;
}

VirtualControlRange MidiContext::virtualRange(const VirtualControl &c) const {
    if (c.action == VirtualControlAction::EffectParam) {
        audiox::effects::SlotParams slot{};
        if (app && app->audio && app->audio->getEffectParams(c.target, &slot) == RET_OK) {
            if (const auto *spec = audiox::effects::effectParamSpecFor(slot.type, c.param))
                return {spec->minValue, spec->maxValue, ""};
        }
    } else if (c.action == VirtualControlAction::Volume) {
        return {0, 200, "% gain"};
    } else if (c.action == VirtualControlAction::Script) {
        return {0, 127, " CC"};
    }
    return {};
}

bool MidiContext::hasVirtualScriptControl(uint32_t id) const {
    return id && std::any_of(cachedMidiMap.virtualControls.begin(), cachedMidiMap.virtualControls.end(),
        [id](const auto &c) { return c.action == VirtualControlAction::Script && scriptId(c.target) == id; });
}

int MidiContext::virtualLight(const VirtualControl &c) const {
    if (c.action != VirtualControlAction::Script || c.kind != VirtualControlKind::Button) return -1;
    const uint32_t id = scriptId(c.target);
    for (unsigned i = 0; i < scripts.compiledMacroCount; ++i) {
        const auto &macro = scripts.compiledMacros[i];
        if (macro.id != id || !scripts.macroValid[i]) continue;
        const int velocity = scripts.scriptLightVelocity(i);
        if (!scripts.virtualMidiLights) return velocity;
        const unsigned table = c.eventKind == 2;
        const unsigned channel = (c.eventKind ? c.channel : macro.channel) & 15;
        const unsigned number = (c.eventKind ? c.number : macro.note) & 127;
        return scripts.virtualMidiLights->order[table][channel][number] > scripts.scriptLightOrder[i]
            ? scripts.virtualMidiLights->value[table][channel][number] : velocity;
    }
    return -1;
}

const VirtualButtonStyle *MidiContext::virtualButtonStyle(const VirtualControl &c) const {
    if (c.action != VirtualControlAction::ScriptButton) return nullptr;
    const auto found = virtualButtonStyles.find(c.id);
    return found != virtualButtonStyles.end() && found->second.revision == virtualControlRevision(c)
        ? &found->second : nullptr;
}

std::string virtualControlsJson(MidiContext &midi, const MidiMapData &map) {
    midi.scripts.syncVirtualLights();
    std::string json = "{\"controls\":[";
    bool first = true;
    for (const auto &control : map.virtualControls) {
        bool available;
        const float value = midi.virtualValue(control, available);
        const auto range = midi.virtualRange(control);
        if (!first) json += ',';
        first = false;
        json += controlJson(control) + ",\"revision\":" + std::to_string(virtualControlRevision(control)) +
            ",\"value\":" + std::to_string(value) + ",\"light\":" + std::to_string(midi.virtualLight(control)) +
            ",\"min\":" + std::to_string(range.min) + ",\"max\":" + std::to_string(range.max) +
            ",\"unit\":\"" + audiox::json::escape(range.unit) + "\"" +
            ",\"available\":" + (available ? "true" : "false");
        if (const auto *style = midi.virtualButtonStyle(control)) {
            char color[8]; snprintf(color, sizeof(color), "#%06x", style->color);
            json += ",\"appearance\":{\"label\":\"" + audiox::json::escape(style->label) +
                "\",\"status\":\"" + audiox::json::escape(style->status) + "\",\"color\":\"" + color +
                "\",\"enabled\":" + (style->enabled ? "true" : "false") + "}";
        }
        json += "}";
    }
    json += "],\"bindings\":[";
    first = true;
    for (const auto &binding : virtualBindings(map)) {
        if (!first) json += ',';
        first = false;
        json += controlJson(binding.control) + ",\"source\":\"" + audiox::json::escape(binding.id.c_str()) + "\"}";
    }
    return json + "]}";
}
