#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

constexpr unsigned VIRTUAL_CONTROLS_MAX = 64;
constexpr unsigned VIRTUAL_CONTROL_PAGES = 8;
constexpr unsigned VIRTUAL_GRID_COLUMNS = 12;
constexpr unsigned VIRTUAL_GRID_ROWS = 8;

enum class VirtualControlKind : uint8_t { Button, Slider, Knob };
enum class VirtualControlAction : uint8_t { Sound, EffectParam, EffectToggle, Volume, Script, Global, Scene };

struct VirtualControl {
    uint32_t id{};
    VirtualControlKind kind{VirtualControlKind::Button};
    VirtualControlAction action{VirtualControlAction::Sound};
    uint8_t page{}, x{}, y{}, width{4}, height{2};
    char name[64]{};
    char target[160]{};
    char param[24]{};
    uint8_t eventKind{}, channel{}, number{};
};

inline uint32_t virtualControlRevision(const VirtualControl &control) {
    uint32_t hash = 2166136261U;
    const auto add = [&](unsigned char value) { hash = (hash ^ value) * 16777619U; };
    for (const auto value : {static_cast<uint8_t>(control.kind), static_cast<uint8_t>(control.action),
                            control.eventKind, control.channel, control.number}) add(value);
    for (const auto text : {control.target, control.param}) {
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text); *p; ++p) add(*p);
        add(0);
    }
    return hash ? hash : 1;
}

inline bool validVirtualText(const char *text, size_t capacity, bool required) {
    const size_t size = strnlen(text, capacity);
    if (size == capacity || (required && !size)) return false;
    for (size_t i = 0; i < size; ++i)
        if (static_cast<unsigned char>(text[i]) < 32 || text[i] == 127) return false;
    return true;
}

inline bool validateVirtualControls(const std::vector<VirtualControl> &controls, std::string &error) {
    if (controls.size() > VIRTUAL_CONTROLS_MAX) {
        error = "At most 64 virtual controls are supported.";
        return false;
    }
    for (size_t i = 0; i < controls.size(); ++i) {
        const auto &c = controls[i];
        if (!c.id || static_cast<unsigned>(c.kind) > 2 || static_cast<unsigned>(c.action) > 6 ||
            c.page >= VIRTUAL_CONTROL_PAGES || !c.width || !c.height ||
            unsigned(c.x) + c.width > VIRTUAL_GRID_COLUMNS || unsigned(c.y) + c.height > VIRTUAL_GRID_ROWS ||
            !validVirtualText(c.name, sizeof(c.name), true) ||
            !validVirtualText(c.target, sizeof(c.target), true) ||
            !validVirtualText(c.param, sizeof(c.param), c.action == VirtualControlAction::EffectParam) ||
            c.eventKind > 2 || c.channel > 15 || c.number > 127) {
            error = "Invalid control identity, text, action, or grid position.";
            return false;
        }
        if (c.kind != VirtualControlKind::Button && c.action != VirtualControlAction::EffectParam &&
            c.action != VirtualControlAction::Volume && c.action != VirtualControlAction::Script) {
            error = "Sliders and knobs require an effect parameter, volume, or script CC action.";
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto &other = controls[j];
            if (c.id == other.id || (c.page == other.page && c.x < other.x + other.width &&
                other.x < c.x + c.width && c.y < other.y + other.height && other.y < c.y + c.height)) {
                error = "Controls must have unique IDs and cannot overlap on a page.";
                return false;
            }
        }
    }
    return true;
}
