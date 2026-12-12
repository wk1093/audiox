#pragma once

#include "config/context.hpp"

struct MidiContext;

struct VirtualBinding {
    std::string id;
    VirtualControl control;
    unsigned source{}, index{};
};

std::vector<VirtualBinding> virtualBindings(const MidiMapData &map);
uint8_t midiSoundMode(const MidiMapData &map, const char *name);
void removeVirtualBinding(MidiMapData &map, const VirtualBinding &binding);
std::string virtualControlsJson(MidiContext &midi, const MidiMapData &map);
