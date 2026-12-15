#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

constexpr unsigned VIRTUAL_CONTROLS_MAX = 64;
constexpr unsigned VIRTUAL_CONTROL_PAGES = 8;
constexpr unsigned VIRTUAL_GRID_COLUMNS = 12;
constexpr unsigned VIRTUAL_GRID_ROWS = 8;

enum class VirtualControlKind : uint8_t { Button, Slider, Knob, Meter };
enum class VirtualControlAction : uint8_t { Sound, EffectParam, EffectToggle, Volume, Script, Global, Scene, Meter, ScriptButton };

struct VirtualControl {
    uint32_t id{};
    VirtualControlKind kind{VirtualControlKind::Button};
    VirtualControlAction action{VirtualControlAction::Sound};
    uint8_t page{}, x{}, y{}, width{4}, height{2};
    char name[64]{};
    char target[160]{};
    char param[24]{};
    uint8_t eventKind{}, channel{}, number{};
    // Display-only: swaps the ON/OFF indicator of toggle buttons without changing the action.
    uint8_t invertState{};
};

struct VirtualControlRange {
    float min{0}, max{1};
    const char *unit{""};

    std::string format(float normalized) const {
        char text[64];
        snprintf(text, sizeof(text), "%.4f", min + normalized * (max - min));
        size_t length = strlen(text);
        while (length && text[length - 1] == '0') text[--length] = '\0';
        if (length && text[length - 1] == '.') text[--length] = '\0';
        return std::string(text) + unit;
    }
};

struct VirtualButtonStyle {
    uint32_t revision{};
    char label[64]{};
    char status[64]{};
    uint32_t color{0x234456};
    bool enabled{true};
};

inline bool virtualButtonKeyValid(const char *text) {
    const size_t size = strnlen(text, sizeof(VirtualControl::param));
    if (!size || size >= sizeof(VirtualControl::param)) return false;
    for (size_t i = 0; i < size; ++i) {
        const char c = text[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

// Simple emulated LED palette: velocity 0 is off; 1-127 cycle through 12 hues.
inline void virtualLightColor(int velocity, uint8_t &r, uint8_t &g, uint8_t &b) {
    static constexpr uint8_t palette[12][3] = {
        {230, 60, 60}, {240, 140, 40}, {235, 210, 50}, {150, 220, 50}, {60, 200, 90}, {40, 190, 160},
        {50, 190, 230}, {60, 120, 235}, {110, 90, 230}, {170, 80, 220}, {225, 70, 170}, {235, 235, 235}};
    if (velocity <= 0) { r = g = b = 0; return; }
    const auto &color = palette[(velocity - 1) % 12];
    r = color[0]; g = color[1]; b = color[2];
}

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

// Meter channel selection is "all" or a four-digit hexadecimal bit mask.
inline bool virtualMeterMask(const char *text, uint16_t &mask) {
    if (!strcmp(text, "all")) { mask = 0; return true; }
    if (strlen(text) != 4) return false;
    unsigned value = 0;
    for (const char *p = text; *p; ++p) {
        const char c = *p;
        if (c >= '0' && c <= '9') value = value * 16 + c - '0';
        else if (c >= 'a' && c <= 'f') value = value * 16 + c - 'a' + 10;
        else return false;
    }
    mask = static_cast<uint16_t>(value);
    return mask != 0;
}

inline bool validateVirtualControls(const std::vector<VirtualControl> &controls, std::string &error) {
    if (controls.size() > VIRTUAL_CONTROLS_MAX) {
        error = "At most 64 virtual controls are supported.";
        return false;
    }
    for (size_t i = 0; i < controls.size(); ++i) {
        const auto &c = controls[i];
        if (!c.id || static_cast<unsigned>(c.kind) > 3 || static_cast<unsigned>(c.action) > 8 ||
            c.page >= VIRTUAL_CONTROL_PAGES || !c.width || !c.height ||
            unsigned(c.x) + c.width > VIRTUAL_GRID_COLUMNS || unsigned(c.y) + c.height > VIRTUAL_GRID_ROWS ||
            !validVirtualText(c.name, sizeof(c.name), true) ||
            !validVirtualText(c.target, sizeof(c.target), true) ||
            !validVirtualText(c.param, sizeof(c.param), c.action == VirtualControlAction::EffectParam) ||
            c.eventKind > 2 || c.channel > 15 || c.number > 127 || c.invertState > 1) {
            error = "Invalid control identity, text, action, or grid position.";
            return false;
        }
        uint16_t mask;
        if ((c.kind == VirtualControlKind::Meter) != (c.action == VirtualControlAction::Meter) ||
            (c.kind == VirtualControlKind::Meter && !virtualMeterMask(c.param, mask))) {
            error = "Meters require a valid channel selection and meter target.";
            return false;
        }
        if (c.action == VirtualControlAction::ScriptButton &&
            (c.kind != VirtualControlKind::Button || !virtualButtonKeyValid(c.param))) {
            error = "Script buttons require a button kind and a valid key.";
            return false;
        }
        if (c.kind != VirtualControlKind::Button && c.kind != VirtualControlKind::Meter &&
            c.action != VirtualControlAction::EffectParam &&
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
