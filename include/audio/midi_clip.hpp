#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "defs.hpp"

struct AudioMidiClipEvent {
    uint32_t frame;
    uint8_t status;
    uint8_t data0;
    uint8_t data1;
    uint8_t pad;
};
static_assert(sizeof(AudioMidiClipEvent) == 8, "AudioMidiClipEvent must be 8 bytes");

inline constexpr size_t AUDIO_MIDI_CLIP_MAX_BYTES = 2U * 1024U * 1024U;
inline constexpr uint32_t AUDIO_MIDI_CLIP_MAX_EVENTS =
    ((SAMPLE_RATE * 8U) * 2U * sizeof(int16_t)) / sizeof(AudioMidiClipEvent);

bool isMidiSoundFilename(const char *name);

int parseStandardMidiFile(const uint8_t *bytes,
                          size_t size,
                          uint32_t sampleRate,
                          std::vector<AudioMidiClipEvent> *outEvents,
                          uint32_t *outDurationFrames,
                          char *errBuf = nullptr,
                          size_t errSz = 0);
