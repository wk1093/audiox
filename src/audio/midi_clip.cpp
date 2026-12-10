#include "audio/midi_clip.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

void setErr(char *errBuf, size_t errSz, const char *msg) {
    if (!errBuf || errSz == 0 || !msg) return;
    snprintf(errBuf, errSz, "%s", msg);
}

uint16_t readBe16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) | p[1]);
}

uint32_t readBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24U) |
           (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) |
           static_cast<uint32_t>(p[3]);
}

bool readVlq(const uint8_t *data, size_t end, size_t *pos, uint32_t *out) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        if (*pos >= end) return false;
        const uint8_t b = data[(*pos)++];
        value = (value << 7U) | (b & 0x7FU);
        if ((b & 0x80U) == 0U) {
            *out = value;
            return true;
        }
    }
    return false;
}

struct ParsedTickEvent {
    uint64_t tick;
    uint32_t seq;
    uint8_t isTempo;
    uint32_t tempoUs;
    uint8_t status;
    uint8_t data0;
    uint8_t data1;
};

} // namespace

bool isMidiSoundFilename(const char *name) {
    if (!name || !name[0]) return false;
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    char ext[8]{};
    size_t n = strlen(dot);
    if (n >= sizeof(ext)) return false;
    for (size_t i = 0; i < n; ++i) {
        ext[i] = static_cast<char>(tolower(static_cast<unsigned char>(dot[i])));
    }
    return strcmp(ext, ".mid") == 0 || strcmp(ext, ".midi") == 0;
}

int parseStandardMidiFile(const uint8_t *bytes,
                          size_t size,
                          uint32_t sampleRate,
                          std::vector<AudioMidiClipEvent> *outEvents,
                          uint32_t *outDurationFrames,
                          char *errBuf,
                          size_t errSz) {
    if (!bytes || !outEvents || !outDurationFrames || sampleRate == 0U) {
        setErr(errBuf, errSz, "invalid MIDI parser arguments");
        return RET_ERR;
    }
    outEvents->clear();
    *outDurationFrames = 0;

    if (size < 14 || size > AUDIO_MIDI_CLIP_MAX_BYTES) {
        setErr(errBuf, errSz, "MIDI file size out of range");
        return RET_ERR;
    }
    if (memcmp(bytes, "MThd", 4) != 0) {
        setErr(errBuf, errSz, "missing MThd header");
        return RET_ERR;
    }
    const uint32_t headerLen = readBe32(bytes + 4);
    if (headerLen < 6 || 8 + headerLen > size) {
        setErr(errBuf, errSz, "invalid MThd header length");
        return RET_ERR;
    }
    const uint16_t format = readBe16(bytes + 8);
    const uint16_t trackCount = readBe16(bytes + 10);
    const uint16_t division = readBe16(bytes + 12);
    if (format > 2 || trackCount == 0 || trackCount > 256 || division == 0) {
        setErr(errBuf, errSz, "unsupported MIDI format or timing division");
        return RET_ERR;
    }

    const bool smpteMode = (division & 0x8000U) != 0U;
    double smpteUsPerTick = 0.0;
    if (smpteMode) {
        const int8_t rawFps = static_cast<int8_t>(division >> 8U);
        const int fpsAbs = -static_cast<int>(rawFps);
        const uint8_t subframes = static_cast<uint8_t>(division & 0xFFU);
        if (fpsAbs <= 0 || subframes == 0U) {
            setErr(errBuf, errSz, "invalid SMPTE timing division");
            return RET_ERR;
        }
        const double fps = (fpsAbs == 29) ? (30000.0 / 1001.0) : static_cast<double>(fpsAbs);
        smpteUsPerTick = 1000000.0 / (fps * static_cast<double>(subframes));
    }

    size_t pos = 8 + headerLen;
    std::vector<ParsedTickEvent> raw;
    uint32_t seq = 0;
    uint64_t trackBaseTick = 0;
    uint64_t maxEndTick = 0;
    uint16_t parsedTracks = 0;

    while (pos + 8 <= size && parsedTracks < trackCount) {
        const uint32_t chunkLen = readBe32(bytes + pos + 4);
        const size_t chunkStart = pos + 8;
        if (chunkLen > size - chunkStart) {
            setErr(errBuf, errSz, "truncated MIDI chunk");
            return RET_ERR;
        }
        const size_t chunkEnd = chunkStart + chunkLen;
        if (memcmp(bytes + pos, "MTrk", 4) != 0) {
            pos = chunkEnd;
            continue;
        }
        ++parsedTracks;

        size_t tp = chunkStart;
        uint64_t tick = trackBaseTick;
        uint8_t runningStatus = 0;
        bool trackEnded = false;

        while (tp < chunkEnd && !trackEnded) {
            uint32_t delta = 0;
            if (!readVlq(bytes, chunkEnd, &tp, &delta)) {
                setErr(errBuf, errSz, "corrupt MIDI delta time");
                return RET_ERR;
            }
            tick += delta;
            if (tick > maxEndTick) maxEndTick = tick;

            if (tp >= chunkEnd) {
                setErr(errBuf, errSz, "unexpected end of MIDI track");
                return RET_ERR;
            }

            uint8_t status = bytes[tp];
            if (status & 0x80U) {
                ++tp;
                if (status < 0xF0U) {
                    runningStatus = status;
                } else {
                    runningStatus = 0;
                }
            } else {
                if (runningStatus == 0) {
                    setErr(errBuf, errSz, "missing MIDI status byte");
                    return RET_ERR;
                }
                status = runningStatus;
            }

            if (status == 0xFFU) {
                if (tp >= chunkEnd) {
                    setErr(errBuf, errSz, "truncated MIDI meta event");
                    return RET_ERR;
                }
                const uint8_t metaType = bytes[tp++];
                uint32_t metaLen = 0;
                if (!readVlq(bytes, chunkEnd, &tp, &metaLen) || metaLen > chunkEnd - tp) {
                    setErr(errBuf, errSz, "corrupt MIDI meta event");
                    return RET_ERR;
                }
                if (metaType == 0x51U && metaLen == 3U) {
                    uint32_t tempoUs = (static_cast<uint32_t>(bytes[tp]) << 16U) |
                                       (static_cast<uint32_t>(bytes[tp + 1]) << 8U) |
                                       static_cast<uint32_t>(bytes[tp + 2]);
                    if (tempoUs < 1000U) tempoUs = 1000U;
                    raw.push_back({tick, seq++, 1U, tempoUs, 0, 0, 0});
                } else if (metaType == 0x2FU) {
                    trackEnded = true;
                }
                tp += metaLen;
            } else if (status == 0xF0U || status == 0xF7U) {
                uint32_t sysexLen = 0;
                if (!readVlq(bytes, chunkEnd, &tp, &sysexLen) || sysexLen > chunkEnd - tp) {
                    setErr(errBuf, errSz, "corrupt MIDI sysex event");
                    return RET_ERR;
                }
                tp += sysexLen;
            } else if (status < 0xF0U) {
                const uint8_t kind = status & 0xF0U;
                if (tp >= chunkEnd) {
                    setErr(errBuf, errSz, "truncated MIDI channel event");
                    return RET_ERR;
                }
                const uint8_t d0 = bytes[tp++] & 0x7FU;
                uint8_t d1 = 0;
                if (kind != 0xC0U && kind != 0xD0U) {
                    if (tp >= chunkEnd) {
                        setErr(errBuf, errSz, "truncated MIDI channel event data");
                        return RET_ERR;
                    }
                    d1 = bytes[tp++] & 0x7FU;
                }
                uint8_t normalizedStatus = status;
                if (kind == 0x90U && d1 == 0U) {
                    normalizedStatus = static_cast<uint8_t>(0x80U | (status & 0x0FU));
                }
                if (raw.size() >= AUDIO_MIDI_CLIP_MAX_EVENTS + 4096U) {
                    setErr(errBuf, errSz, "MIDI file exceeds event limit");
                    return RET_ERR;
                }
                raw.push_back({tick, seq++, 0U, 0U, normalizedStatus, d0, d1});
            } else {
                setErr(errBuf, errSz, "unsupported system common event in MIDI file");
                return RET_ERR;
            }
        }

        if (format == 2U) {
            trackBaseTick = tick;
            if (trackBaseTick > maxEndTick) maxEndTick = trackBaseTick;
        }
        pos = chunkEnd;
    }

    if (parsedTracks == 0) {
        setErr(errBuf, errSz, "MIDI file contains no MTrk tracks");
        return RET_ERR;
    }

    std::stable_sort(raw.begin(), raw.end(), [](const ParsedTickEvent &a, const ParsedTickEvent &b) {
        if (a.tick != b.tick) return a.tick < b.tick;
        if (a.isTempo != b.isTempo) return a.isTempo > b.isTempo;
        return a.seq < b.seq;
    });

    uint32_t tempoUs = 500000U;
    double curUs = 0.0;
    uint64_t curTick = 0;
    bool hasNoteOn = false;

    auto advanceToTick = [&](uint64_t nextTick) {
        if (nextTick <= curTick) return;
        const double deltaTicks = static_cast<double>(nextTick - curTick);
        const double usPerTick = smpteMode ? smpteUsPerTick : (static_cast<double>(tempoUs) / division);
        curUs += deltaTicks * usPerTick;
        curTick = nextTick;
    };

    outEvents->reserve(std::min<size_t>(raw.size(), AUDIO_MIDI_CLIP_MAX_EVENTS));
    for (const auto &ev : raw) {
        advanceToTick(ev.tick);
        if (ev.isTempo) {
            tempoUs = ev.tempoUs;
            continue;
        }
        if (outEvents->size() >= AUDIO_MIDI_CLIP_MAX_EVENTS) {
            setErr(errBuf, errSz, "MIDI file exceeds event limit");
            return RET_ERR;
        }
        const double rawFrame = (curUs * static_cast<double>(sampleRate)) / 1000000.0;
        const double roundedFrame = std::round(rawFrame);
        const uint32_t frame = static_cast<uint32_t>(std::min<double>(std::max<double>(0.0, roundedFrame),
                                                                      static_cast<double>(UINT32_MAX - 1024U)));
        if ((ev.status & 0xF0U) == 0x90U && ev.data1 > 0U) {
            hasNoteOn = true;
        }
        outEvents->push_back({frame, ev.status, ev.data0, ev.data1, 0U});
    }

    if (!hasNoteOn || outEvents->empty()) {
        setErr(errBuf, errSz, "MIDI file contains no playable notes");
        outEvents->clear();
        return RET_ERR;
    }

    advanceToTick(maxEndTick);
    const double endRawFrame = (curUs * static_cast<double>(sampleRate)) / 1000000.0;
    uint32_t durationFrames = static_cast<uint32_t>(std::min<double>(std::max(1.0, std::ceil(endRawFrame)),
                                                                     static_cast<double>(UINT32_MAX - 1024U)));
    const uint32_t lastEventFrame = outEvents->back().frame;
    if (durationFrames <= lastEventFrame) {
        durationFrames = lastEventFrame + 1U;
    }
    *outDurationFrames = durationFrames;
    return RET_OK;
}
