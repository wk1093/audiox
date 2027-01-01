#include "audio/context.hpp"
#include "audio/activity.hpp"
#include "audio/graph_native.hpp"
#include "audio/effects/pitch.hpp"
#include "audio/effects/harp.hpp"
#include "audio/effects/piano.hpp"
#include "audio/effects/primitive_synth.hpp"
#include "audio/effects/fm_synth.hpp"
#include "audio/effects/native.hpp"
#include "audio/effects/looper.hpp"
#include "audio/plugin_registry.hpp"
#include "audio/alsa_pcm.h"
#include "audio/stress_test.hpp"
#include "audio/effects/slot.hpp"
#include "audio/processing_fx.hpp"
#include "audio/pcm_convert.hpp"
#include "audio/capture_ring.hpp"
#include "audio/pcm_opener.hpp"
#include "audio/scene_fade.hpp"
#include "bluetooth/route_id.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdint.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "audio/worker.hpp"

#ifndef AUDIOX_GRAPH_COMPILER_PATH
#define AUDIOX_GRAPH_COMPILER_PATH "/sbin/audiox-graph-compiler"
#endif
#ifndef AUDIOX_DSP_BITCODE_DIR
#define AUDIOX_DSP_BITCODE_DIR "/usr/share/audiox/dsp"
#endif

namespace {

constexpr uint32_t kMaxChannelsPerThing = 16;
constexpr float kSrcRatioMin = 0.97f;
constexpr float kSrcRatioMax = 1.03f;
constexpr float kSrcP = 0.035f;
constexpr float kSrcI = 0.003f;
constexpr uint32_t kMaxCaptureStreams = 4;
constexpr uint32_t kMaxPlaybackStreams = 4;
constexpr uint32_t kPlaybackRingFrames = BUFFER_FRAMES * 32U;
constexpr uint32_t kCaptureRingFrames = BUFFER_FRAMES * 16U;
constexpr uint32_t kMaxAlsaPeriodFrames = audiox::AdaptiveAudioBuffer::kMaxPeriodFrames;
using CaptureRing = audiox::capture::PcmCaptureRing<kCaptureRingFrames, kMaxChannelsPerThing>;
constexpr float kSoundboardClipGain = 0.35f;
constexpr float kBluetoothOutputPeakLimit = 0.2511886f;
constexpr uint32_t kMaxSoundboardVoices = 64;
constexpr uint64_t kAudioIdleTimeoutMs = 5000;
constexpr float kAudioIdleNoiseFloor = audiox::kAudioActivityNoiseFloor;

struct AdaptiveSrcController {
    float ratio;
    float integral;
    float targetFill;
    float minRatio;
    float maxRatio;
    float pGain;
    float iGain;
    float baseRatio;
};

enum NodeKind {
    NODE_SOURCE = 0,
    NODE_EFFECT = 1,
    NODE_SINK = 2,
    NODE_PASS = 3,
};

struct RuntimeGraph {
    audiox::scenes::Fade sceneFade;
    struct SoundboardVoice {
        uint8_t active;
        uint8_t hold;
        uint8_t slotIndex;
        uint8_t channels;
        uint8_t isMidi;
        uint8_t followActive;
        uint8_t useSampler;
        int8_t ownerMidiVoice;
        uint32_t frames;
        uint32_t sampleRate;
        uint32_t pos;
        uint32_t eventCursor;
        uint16_t channelMask;
        uint16_t edo;
        float frac;
        float pitchRatio;
        uint64_t startedAtBlock;
        char targetId[64];
        uint8_t pluginNoteMap[128];
        float pitchHzMap[128];
    };

    struct CompiledRoute {
        uint16_t srcNode;
        uint16_t dstNode;
        uint8_t srcChannel;
        uint8_t dstChannel;
    };

    struct AlsaPlaybackStream {
        int active;
        snd_pcm_t *pcm;
        uint16_t nodeIndex;
        uint8_t channels;
        uint8_t isGadget;
        uint8_t hatChannels;
        bool hatWasEnabled;
        uint32_t card;
        uint32_t device;
        uint32_t sampleRate;
        uint32_t periodFrames;
        uint32_t bufferFrames;
        uint32_t bufferLevel;
        uint32_t openTicket;
        uint32_t pendingFrames;
        uint32_t pendingOffsetFrames;
        uint32_t sourceRead;
        uint32_t sourceCount;
        double sourcePhase;
        double sourceStep;
        double clockIntegral;
        double queueError;
        uint64_t queueOverflows;
        float sourceRing[kPlaybackRingFrames][kMaxChannelsPerThing];
        snd_pcm_format_t format;
        int mmapAccess;
        uint64_t xruns;
        uint64_t lastTransferMs;
        char path[64];
        int16_t pendingBlock[BUFFER_FRAMES * kMaxChannelsPerThing];
        int32_t pendingBlock32[BUFFER_FRAMES * kMaxChannelsPerThing];
    };

    AudioGraphState snapshot;
    uint16_t nodeKind[AUDIO_GRAPH_MAX_THINGS];
    // Packed Bluetooth address for bt_<MAC>_in/_out nodes, 0 for everything else.
    uint64_t btAddress[AUDIO_GRAPH_MAX_THINGS];
    uint16_t sourceNodes[AUDIO_GRAPH_MAX_THINGS];
    uint16_t sourceNodeCount;
    uint16_t processNodes[AUDIO_GRAPH_MAX_THINGS];
    uint16_t processNodeCount;
    uint16_t sinkNodes[AUDIO_GRAPH_MAX_THINGS];
    uint16_t sinkNodeCount;
    CompiledRoute sourceRoutes[AUDIO_GRAPH_MAX_EDGES];
    uint16_t sourceRouteCount;
    CompiledRoute processRoutes[AUDIO_GRAPH_MAX_EDGES];
    CompiledRoute processRoutesBySrc[AUDIO_GRAPH_MAX_EDGES];
    uint16_t processRouteCount;
    uint16_t processRouteStart[AUDIO_GRAPH_MAX_THINGS];
    uint16_t processRouteLen[AUDIO_GRAPH_MAX_THINGS];
    float silence[BUFFER_FRAMES]{};
    float inputStorage[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing][BUFFER_FRAMES];
    float outputStorage[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing][BUFFER_FRAMES];
    float *inputs[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing];
    float *outputs[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing];
    uint8_t inputContributionCount[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing];
    audiox::effects::SlotParams effectParamsCache[AUDIO_GRAPH_MAX_THINGS];
    uint32_t effectParamsSeq[AUDIO_GRAPH_MAX_THINGS];
    uint16_t silentEffectChannels[AUDIO_GRAPH_MAX_THINGS]{};
    uint8_t processedEffectType[AUDIO_GRAPH_MAX_THINGS]{};
    bool processedEffectEnabled[AUDIO_GRAPH_MAX_THINGS]{};
    SoundboardVoice soundboardVoices[kMaxSoundboardVoices];
    int16_t holdVoiceIndex;
    int16_t nodeToPlaybackStream[AUDIO_GRAPH_MAX_THINGS];
    int16_t soundboardNodeIndex;
    AlsaPlaybackStream playback[kMaxPlaybackStreams];
    uint16_t playbackCount;
    uint64_t blocksProcessed;
    uint64_t nextStatsBlock;
    bool sleeping;
    bool idleControlsKnown;
    uint64_t lastActivityMs;
    uint32_t idleEffectSeq;
    uint32_t idleActiveInstrumentSeq;
    uint32_t idleTuningSeq;
    char activeInstrumentId[64];
    float instrumentGain{1.0f};
    int16_t samplerSlotIndex;
    uint8_t samplerRootNote;
    struct LiveMidiNote {
        uint64_t nodeHash;
        float pitchHz;
        uint8_t channel;
        uint8_t note;
        uint8_t mappedNote;
        uint8_t active;
    };
    static constexpr uint32_t kMaxLiveMidiNotes = 256;
    audiox::tuning::TuningTable tuningTable{};
    LiveMidiNote liveMidiNotes[kMaxLiveMidiNotes]{};
    uint32_t liveMidiCursor{};
    float idleNodeGains[AUDIO_GRAPH_MAX_THINGS];
    float idleCaptureGain;
    float idlePlaybackGain;
    uint16_t demandedOutputs[AUDIO_GRAPH_MAX_THINGS];
    uint64_t dspBlocksProcessed;
    uint64_t effectChannelsProcessed;
    audiox::graph::Block nativeBlock{};
    uint32_t nativeBlockGeneration{};
    uint32_t publishedPlayingCount;
    char publishedPlayingBasenames[AUDIO_SFX_SLOT_COUNT][MIDI_SFX_PATH_MAX];
    std::atomic<float> channelLevels[AUDIO_GRAPH_MAX_THINGS][kMaxChannelsPerThing];
};

struct AlsaCaptureBackend {
    struct Stream {
        int active;
        snd_pcm_t *pcm;
        uint16_t nodeIndex;
        uint8_t channels;
        uint8_t isGadget;
        uint8_t hatChannels;
        uint32_t card;
        uint32_t device;
        uint32_t sampleRate;
        uint32_t periodFrames;
        uint32_t bufferFrames;
        uint32_t bufferLevel;
        uint32_t openTicket;
        snd_pcm_format_t format;
        int mmapAccess;
        uint64_t xruns;
        uint64_t lastTransferMs;
        AdaptiveSrcController src;
        char path[64];
        int16_t ioBlock[BUFFER_FRAMES * kMaxChannelsPerThing];
        int32_t ioBlock32[BUFFER_FRAMES * kMaxChannelsPerThing];
        CaptureRing ring;
    };

    Stream streams[kMaxCaptureStreams];
    uint16_t count;
    int16_t nodeToStream[AUDIO_GRAPH_MAX_THINGS];

    void reset();
    void mapGraphSources(AudioContext *ctx, const RuntimeGraph *runtime);
    bool attachSource(AudioContext *ctx, const RuntimeGraph *runtime, uint16_t nodeIndex);
};

using AlsaCaptureStream = AlsaCaptureBackend::Stream;

static void resetPlaybackSrc(RuntimeGraph::AlsaPlaybackStream &s) {
    s.pendingFrames = s.pendingOffsetFrames = 0;
    s.sourceRead = s.sourceCount = 0;
    s.sourcePhase = 0.0;
    s.sourceStep = static_cast<double>(SAMPLE_RATE) / (s.sampleRate ? s.sampleRate : SAMPLE_RATE);
    s.clockIntegral = s.queueError = 0.0;
}

static uint64_t monotonicMs() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static timespec monotonicNow() {
    timespec ts = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts;
}

static void addNs(timespec *ts, uint64_t ns) {
    if (!ts) {
        return;
    }
    uint64_t nsec = (uint64_t)ts->tv_nsec + ns;
    ts->tv_sec += (time_t)(nsec / 1000000000ULL);
    ts->tv_nsec = (long)(nsec % 1000000000ULL);
}

static int cmpTimespec(const timespec &a, const timespec &b) {
    if (a.tv_sec < b.tv_sec) {
        return -1;
    }
    if (a.tv_sec > b.tv_sec) {
        return 1;
    }
    if (a.tv_nsec < b.tv_nsec) {
        return -1;
    }
    if (a.tv_nsec > b.tv_nsec) {
        return 1;
    }
    return 0;
}

static uint64_t blockPeriodNs() {
    return (1000000000ULL * (uint64_t)BUFFER_FRAMES) / (uint64_t)SAMPLE_RATE;
}

struct PcmTimingProfile {
    unsigned periodFrames;
    unsigned periods;
    int configureTiming;
};

static size_t buildPcmTimingProfiles(uint32_t preferredPeriod, PcmTimingProfile *out,
                                    size_t capacity) {
    if (!out || !capacity) return 0;
    size_t count = 0;
    auto add = [&](uint32_t frames, unsigned periods, int configureTiming) {
        if (frames == 0 || frames > kMaxAlsaPeriodFrames) return;
        for (size_t i = 0; i < count; ++i) {
            if (out[i].periodFrames == frames && out[i].periods == periods &&
                out[i].configureTiming == configureTiming) return;
        }
        if (count < capacity) out[count++] = {frames, periods, configureTiming};
    };

    uint32_t frames = std::min(preferredPeriod, kMaxAlsaPeriodFrames);
    add(frames, 4U, 1);
    while (frames < kMaxAlsaPeriodFrames && count < capacity) {
        frames = frames > kMaxAlsaPeriodFrames / 2
            ? kMaxAlsaPeriodFrames : frames * 2;
        add(frames, 4U, 1);
    }
    add(BUFFER_FRAMES, 2U, 1);
    add(BUFFER_FRAMES, 2U, 0);
    return count;
}

static void waitUntilBlockDeadline(timespec *deadline) {
    if (!deadline) {
        return;
    }

    (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, deadline, nullptr);
    timespec now = monotonicNow();

    long halfBlockNs = (long)(blockPeriodNs() / 2ULL);
    timespec thresh = *deadline;
    addNs(&thresh, halfBlockNs);
    if (cmpTimespec(now, thresh) > 0) {
        *deadline = now;
        addNs(deadline, blockPeriodNs());
    } else {
        addNs(deadline, blockPeriodNs());
    }

}

static void initAdaptiveSrc(AdaptiveSrcController *src, float initialFill, float baseRatio) {
    if (!src) {
        return;
    }
    if (baseRatio < 0.25f) {
        baseRatio = 1.0f;
    }

    src->ratio = baseRatio;
    src->integral = 0.0f;
    src->targetFill = initialFill;
    src->baseRatio = baseRatio;
    src->minRatio = baseRatio * kSrcRatioMin;
    src->maxRatio = baseRatio * kSrcRatioMax;
    src->pGain = kSrcP;
    src->iGain = kSrcI;
}

static float adaptiveSrcStep(AdaptiveSrcController *src, float fillNow) {
    if (!src) {
        return 1.0f;
    }

    // Positive error means ring is healthier than target, so we can read a bit faster.
    // Negative error means ring is low, so we must read slower to avoid underruns.
    float error = fillNow - src->targetFill;
    src->integral += error;
    if (src->integral > 1.0f) {
        src->integral = 1.0f;
    }
    if (src->integral < -1.0f) {
        src->integral = -1.0f;
    }

    float ratio = src->baseRatio + (src->pGain * error) + (src->iGain * src->integral);
    if (ratio < src->minRatio) {
        ratio = src->minRatio;
    }
    if (ratio > src->maxRatio) {
        ratio = src->maxRatio;
    }

    src->ratio = ratio;
    return ratio;
}

static bool parseThingCardDevice(const char *id,
                                 const char *pattern,
                                 char *canonical,
                                 size_t canonicalSize,
                                 uint32_t *card,
                                 uint32_t *device) {
    if (!id || !pattern || !card || !device || !canonical || canonicalSize == 0) {
        return false;
    }

    unsigned c = 0;
    unsigned d = 0;
    if (sscanf(id, pattern, &c, &d) != 2) {
        return false;
    }

    int n = snprintf(canonical, canonicalSize, pattern, c, d);
    if (n <= 0 || (size_t)n >= canonicalSize) {
        return false;
    }

    if (strcmp(canonical, id) != 0) {
        return false;
    }

    *card = (uint32_t)c;
    *device = (uint32_t)d;
    return true;
}

static bool parseCaptureThing(const char *id, uint32_t *card, uint32_t *device) {
    char canonical[64];
    return parseThingCardDevice(id,
                                "alsa_card%u_dev%u_in",
                                canonical,
                                sizeof(canonical),
                                card,
                                device);
}

static bool parsePlaybackThing(const char *id, uint32_t *card, uint32_t *device) {
    char canonical[64];
    return parseThingCardDevice(id,
                                "alsa_card%u_dev%u_out",
                                canonical,
                                sizeof(canonical),
                                card,
                                device);
}

static bool parseStableThing(const char *id,
                             char *stableCardId,
                             size_t stableCardIdSize,
                             uint32_t *device) {
    if (!id || !stableCardId || stableCardIdSize == 0 || !device) {
        return false;
    }

    const char *prefix = "alsa_";
    if (strncmp(id, prefix, strlen(prefix)) != 0) {
        return false;
    }

    // Find _dev{digit} — the device-index separator.
    // Must check for a trailing digit to avoid matching _dev inside a stableCardId
    // that starts with "dev" (e.g. "device").
    const char *devTag = nullptr;
    const char *p = id;
    while (*p) {
        const char *found = strstr(p, "_dev");
        if (!found) {
            break;
        }
        if (isdigit((unsigned char)found[4])) {
            devTag = found;
            break;
        }
        p = found + 1;
    }

    if (!devTag) {
        return false;
    }

    size_t slugLen = (size_t)(devTag - (id + strlen(prefix)));
    if (slugLen == 0 || slugLen >= stableCardIdSize) {
        return false;
    }

    memcpy(stableCardId, id + strlen(prefix), slugLen);
    stableCardId[slugLen] = '\0';

    unsigned parsedDevice = 0;
    if (sscanf(devTag, "_dev%u", &parsedDevice) != 1) {
        return false;
    }
    *device = (uint32_t)parsedDevice;
    return true;
}

static bool resolveThingCardDevice(AudioContext *ctx,
                                   const char *thingId,
                                   bool isCapture,
                                   uint32_t *card,
                                   uint32_t *device) {
    if (!ctx || !thingId || !card || !device) {
        return false;
    }

    if (isCapture) {
        if (parseCaptureThing(thingId, card, device)) {
            return true;
        }
    } else {
        if (parsePlaybackThing(thingId, card, device)) {
            return true;
        }
    }

    char stableCardId[64] = {};
    if (!parseStableThing(thingId, stableCardId, sizeof(stableCardId), device)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(ctx->devicesMutex);
    for (const auto &entry : ctx->devices) {
        const AudioDeviceInfo &info = entry.second;
        if (strcmp(info.stableCardId, stableCardId) != 0) {
            continue;
        }
        if (info.deviceIndex != *device) {
            continue;
        }
        if (isCapture && !info.hasCapture) {
            continue;
        }
        if (!isCapture && !info.hasPlayback) {
            continue;
        }
        *card = info.cardIndex;
        *device = info.deviceIndex;
        return true;
    }

    return false;
}

static bool isGadgetDevice(AudioContext *ctx, uint32_t card, uint32_t device) {
    if (!ctx) {
        return false;
    }
    std::lock_guard<std::mutex> lock(ctx->devicesMutex);
    for (const auto& entry : ctx->devices) {
        const AudioDeviceInfo& info = entry.second;
        if (info.cardIndex == card && info.deviceIndex == device) {
            return info.isGadget != 0;
        }
    }
    return false;
}

static uint8_t hatDeviceChannels(AudioContext *ctx, uint32_t card, uint32_t device) {
    if (!ctx) return 0;
    std::lock_guard<std::mutex> lock(ctx->devicesMutex);
    for (const auto &entry : ctx->devices) {
        const AudioDeviceInfo &info = entry.second;
        if (info.cardIndex == card && info.deviceIndex == device) return info.hatChannels;
    }
    return 0;
}

static void captureRingReset(AlsaCaptureStream *s) {
    if (!s) {
        return;
    }
    s->ring.reset();
}

static void captureRingPush(AlsaCaptureStream *s, const int16_t *in, uint32_t frames) {
    if (!s || !in || s->channels == 0 || s->channels > kMaxChannelsPerThing) {
        return;
    }

    s->ring.push(in, s->channels, frames);
}

static inline int16_t captureRingSample(const AlsaCaptureStream &s,
                                        uint32_t frameIndex,
                                        uint8_t channel) {
    return s.ring.sample(frameIndex, channel);
}

static void closeCaptureStream(AlsaCaptureStream *s) {
    if (!s) {
        return;
    }
    if (s->pcm) {
        audio_pcm_close(s->pcm, s->path, "capture");
        s->pcm = nullptr;
    }
    s->periodFrames = 0;
    s->bufferFrames = 0;
    s->lastTransferMs = 0;
}

static void closePlaybackStream(RuntimeGraph::AlsaPlaybackStream *s) {
    if (!s) {
        return;
    }
    if (s->pcm) {
        audio_pcm_close(s->pcm, s->path, "playback");
        s->pcm = nullptr;
    }
    s->periodFrames = 0;
    s->bufferFrames = 0;
    s->lastTransferMs = 0;
    s->hatWasEnabled = false;
    resetPlaybackSrc(*s);
}

static audiox::PcmOpener *gPcmOpener = nullptr;
static audiox::PcmRetryRegistry gPcmRetry;

// Runs on the PCM opener thread (or inline when no opener is running).
static void performPcmOpen(const audiox::PcmOpenRequest &request, audiox::PcmOpenResult *out) {
    const snd_pcm_stream_t direction = request.capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK;

    if (request.hatChannels && request.hatChannels != 2 && request.hatChannels != 8) {
        out->err = -EINVAL;
        return;
    }

    // A device that refuses to open at all (e.g. HDMI without a sink) fails the
    // same way for every format/rate, so skip the negotiation sweep.
    snd_pcm_t *probe = nullptr;
    int probeRc = snd_pcm_open(&probe, request.path, direction, SND_PCM_NONBLOCK);
    if (probeRc < 0 || !probe) {
        out->err = probeRc < 0 ? probeRc : -ENODEV;
        return;
    }
    audio_pcm_close(probe, request.path, request.capture ? "capture probe" : "playback probe");

    PcmTimingProfile profiles[8]{};
    const size_t profileCount = buildPcmTimingProfiles(request.targetPeriod, profiles,
                                                        sizeof(profiles) / sizeof(profiles[0]));

    const unsigned rates[] = {request.hatChannels ? 48000U : SAMPLE_RATE, AUDIO_INPUT_FALLBACK_RATE};
    uint8_t chAttempts[3] = {};
    size_t chCount = 0;
    if (request.hatChannels == 2 || request.hatChannels == 8) {
        chAttempts[chCount++] = request.hatChannels;
    } else if (request.channels > 0 && request.channels <= kMaxChannelsPerThing) {
        chAttempts[chCount++] = request.channels;
    }
    if (!request.hatChannels && (chCount == 0 || chAttempts[0] != 2)) {
        chAttempts[chCount++] = 2;
    }
    if (!request.hatChannels && chAttempts[0] != 1 && (chCount < 2 || chAttempts[1] != 1)) {
        chAttempts[chCount++] = 1;
    }

    static const snd_pcm_format_t captureFormats[] = {SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S32_LE};
    static const snd_pcm_format_t playbackFormats[] = {SND_PCM_FORMAT_S32_LE, SND_PCM_FORMAT_S16_LE};
    const snd_pcm_format_t *formats = request.capture ? captureFormats : playbackFormats;

    int lastErr = 0;
    for (size_t r = 0; r < (sizeof(rates) / sizeof(rates[0])); ++r) {
        if (request.hatChannels && r != 0) break;
        for (size_t c = 0; c < chCount; ++c) {
            const uint8_t ch = chAttempts[c];
            if (ch == 0 || ch > kMaxChannelsPerThing) {
                continue;
            }
            for (size_t f = 0; f < 2; ++f) {
                if (request.hatChannels && f != 0) break;
                const snd_pcm_format_t format = request.hatChannels ? SND_PCM_FORMAT_S32_LE : formats[f];
                for (size_t p = 0; p < profileCount; ++p) {
                    snd_pcm_t *pcm = nullptr;
                    snd_pcm_uframes_t period = 0;
                    snd_pcm_uframes_t buffer = 0;
                    size_t frameBytes = 0;
                    unsigned int negotiatedRate = 0;
                    snd_pcm_access_t access = SND_PCM_ACCESS_MMAP_INTERLEAVED;
                    int openRc = audio_pcm_open_configured(&pcm,
                                                           request.path,
                                                           direction,
                                                           rates[r],
                                                           ch,
                                                           format,
                                                           &access,
                                                           profiles[p].periodFrames,
                                                           profiles[p].periods,
                                                           &period,
                                                           &buffer,
                                                           &frameBytes,
                                                           profiles[p].configureTiming,
                                                           0,
                                                           &negotiatedRate);
                    if (openRc != 0 || !pcm) {
                        lastErr = openRc;
                        out->format = format;
                        continue;
                    }
                    if (request.hatChannels && negotiatedRate != 48000U) {
                        audio_pcm_close(pcm, request.path, "HAT rate mismatch");
                        lastErr = -EINVAL;
                        continue;
                    }
                    out->err = 0;
                    out->pcm = pcm;
                    out->format = format;
                    out->channels = ch;
                    out->sampleRate = negotiatedRate;
                    out->periodFrames = static_cast<uint32_t>(period);
                    out->bufferFrames = static_cast<uint32_t>(buffer);
                    out->bufferLevel = request.bufferLevel;
                    out->mmap = (access == SND_PCM_ACCESS_MMAP_INTERLEAVED);
                    return;
                }
            }
        }
    }
    out->err = lastErr ? lastErr : -EINVAL;
}

static void discardPcmOpen(audiox::PcmOpenResult &result) {
    if (result.pcm) {
        audio_pcm_close(result.pcm, result.path, result.capture ? "capture" : "playback");
        result.pcm = nullptr;
    }
}

static void installOpenedStream(AlsaCaptureStream &s, const audiox::PcmOpenResult &r) {
    s.pcm = r.pcm;
    s.format = r.format;
    s.channels = r.channels;
    s.sampleRate = r.sampleRate;
    s.periodFrames = r.periodFrames;
    s.bufferFrames = r.bufferFrames;
    s.bufferLevel = r.bufferLevel;
    s.mmapAccess = r.mmap ? 1 : 0;
    captureRingReset(&s);
    initAdaptiveSrc(&s.src, 0.50f, (float)s.sampleRate / (float)SAMPLE_RATE);
    if (snd_pcm_start(s.pcm) < 0) {
        // Capture may auto-start on first read depending on driver.
    }
}

static void installOpenedStream(RuntimeGraph::AlsaPlaybackStream &s, const audiox::PcmOpenResult &r) {
    s.pcm = r.pcm;
    s.format = r.format;
    s.channels = r.channels;
    s.sampleRate = r.sampleRate;
    s.periodFrames = r.periodFrames;
    s.bufferFrames = r.bufferFrames;
    s.bufferLevel = r.bufferLevel;
    s.mmapAccess = r.mmap ? 1 : 0;
    s.pendingFrames = 0;
    s.pendingOffsetFrames = 0;
    resetPlaybackSrc(s);
    printf("[AUDIO] [INFO] playback stream opened %s (%uch, %u Hz, fmt=%s, period=%u, buffer=%u frames)\n",
           s.path,
           (unsigned)s.channels,
           (unsigned)s.sampleRate,
           snd_pcm_format_name(s.format),
           s.periodFrames,
           s.bufferFrames);
}

template <typename Stream>
static void completeStreamOpen(Stream &s, const audiox::PcmOpenResult &r, bool capture) {
    s.openTicket = 0;
    if (r.pcm) {
        installOpenedStream(s, r);
        gPcmRetry.recordSuccess(s.path, capture);
        audiox::adaptiveAudioBuffer.bufferChanged();
        audiox::audioHealth.bufferChanged();
        return;
    }
    const uint64_t delayMs = gPcmRetry.recordFailure(s.path, capture, monotonicMs());
    const uint32_t failures = gPcmRetry.failures(s.path, capture);
    // Log while backing off, then only every tenth attempt once at the cap.
    if (delayMs < audiox::PcmRetryRegistry::kMaxDelayMs || failures % 10 == 0) {
        printf("[AUDIO] [WARN] %s stream open failed: %s fmt=%s (%s); retry in %llus\n",
               capture ? "capture" : "playback",
               s.path,
               snd_pcm_format_name(r.format),
               snd_strerror(r.err),
               (unsigned long long)(delayMs / 1000ULL));
    }
}

// Starts (or, without an opener thread, performs) an open for an offline stream
// once its device is out of retry backoff.
template <typename Stream>
static void maybeReopenStream(Stream *s, bool capture) {
    if (!s || !s->active || s->pcm || s->openTicket) {
        return;
    }
    if (!gPcmRetry.shouldAttempt(s->path, capture, monotonicMs())) {
        return;
    }
    audiox::PcmOpenRequest request{};
    request.capture = capture;
    request.channels = s->channels;
    request.hatChannels = s->hatChannels;
    request.bufferLevel = audiox::adaptiveAudioBuffer.level();
    request.targetPeriod = audiox::adaptiveAudioBuffer.targetPeriodFrames(BUFFER_FRAMES);
    snprintf(request.path, sizeof(request.path), "%s", s->path);
    if (gPcmOpener) {
        s->openTicket = gPcmOpener->submit(request);
        return;
    }
    audiox::PcmOpenResult result{};
    result.capture = capture;
    snprintf(result.path, sizeof(result.path), "%s", s->path);
    performPcmOpen(request, &result);
    completeStreamOpen(*s, result, capture);
}

template <typename Stream>
static Stream *findOpenOwner(Stream *streams, uint16_t count, const audiox::PcmOpenResult &r) {
    const auto compatible = [&](const Stream &stream) {
        return !r.pcm || !stream.hatChannels ||
            (r.channels == stream.hatChannels && r.sampleRate == 48000U &&
             r.format == SND_PCM_FORMAT_S32_LE);
    };
    for (uint16_t i = 0; i < count; ++i) {
        if (streams[i].active && streams[i].openTicket == r.ticket) {
            if (compatible(streams[i])) return &streams[i];
            streams[i].openTicket = 0;
        }
    }
    // The stream was rebuilt while the open was in flight: let an offline stream
    // for the same device adopt the handle instead of failing on EBUSY.
    if (!r.pcm) return nullptr;
    for (uint16_t i = 0; i < count; ++i) {
        if (streams[i].active && !streams[i].pcm && strcmp(streams[i].path, r.path) == 0 &&
            compatible(streams[i])) return &streams[i];
    }
    return nullptr;
}

static void collectPcmOpens(RuntimeGraph *rt, AlsaCaptureBackend *capture) {
    if (!gPcmOpener) return;
    audiox::PcmOpenResult result{};
    while (gPcmOpener->poll(&result)) {
        if (result.capture && capture) {
            if (AlsaCaptureStream *s = findOpenOwner(capture->streams, capture->count, result)) {
                completeStreamOpen(*s, result, true);
                continue;
            }
        } else if (!result.capture && rt) {
            if (auto *s = findOpenOwner(rt->playback, rt->playbackCount, result)) {
                completeStreamOpen(*s, result, false);
                continue;
            }
        }
        discardPcmOpen(result);
    }
}

void AlsaCaptureBackend::reset() {
    for (uint16_t index = 0; index < count; ++index) {
        closeCaptureStream(&streams[index]);
        streams[index].active = 0;
    }
    count = 0;
    for (uint16_t node = 0; node < AUDIO_GRAPH_MAX_THINGS; ++node) {
        nodeToStream[node] = -1;
    }
}

bool AlsaCaptureBackend::attachSource(AudioContext *ctx,
                                     const RuntimeGraph *runtime,
                                     uint16_t nodeIndex) {
    if (!ctx || !runtime || nodeIndex >= runtime->snapshot.thingCount || count >= kMaxCaptureStreams) {
        return false;
    }
    const AudioGraphThingInfo &thing = runtime->snapshot.things[nodeIndex];
    uint32_t card = 0;
    uint32_t device = 0;
    if (!resolveThingCardDevice(ctx, thing.id, true, &card, &device)) {
        return false;
    }

    for (uint16_t index = 0; index < count; ++index) {
        if (streams[index].active && streams[index].card == card && streams[index].device == device) {
            streams[index].nodeIndex = nodeIndex;
            nodeToStream[nodeIndex] = static_cast<int16_t>(index);
            return true;
        }
    }

    AlsaCaptureStream &stream = streams[count];
    stream = AlsaCaptureStream{};
    stream.active = 1;
    stream.nodeIndex = nodeIndex;
    stream.card = card;
    stream.device = device;
    stream.isGadget = isGadgetDevice(ctx, card, device) ? 1U : 0U;
    stream.hatChannels = hatDeviceChannels(ctx, card, device);
    stream.sampleRate = SAMPLE_RATE;
    stream.channels = static_cast<uint8_t>(thing.outputs == 0
        ? 1U : (thing.outputs > kMaxChannelsPerThing ? kMaxChannelsPerThing : thing.outputs));
    if (stream.hatChannels) stream.channels = stream.hatChannels;
    snprintf(stream.path, sizeof(stream.path), "hw:%u,%u", static_cast<unsigned>(card), static_cast<unsigned>(device));
    initAdaptiveSrc(&stream.src, 0.50f, 1.0f);
    captureRingReset(&stream);
    maybeReopenStream(&stream, true);
    nodeToStream[nodeIndex] = static_cast<int16_t>(count);
    ++count;
    return true;
}

void AlsaCaptureBackend::mapGraphSources(AudioContext *ctx, const RuntimeGraph *runtime) {
    if (!ctx || !runtime) {
        return;
    }
    for (uint16_t node = 0; node < AUDIO_GRAPH_MAX_THINGS; ++node) {
        nodeToStream[node] = -1;
    }
    for (uint16_t node = 0; node < runtime->snapshot.thingCount; ++node) {
        if (runtime->nodeKind[node] != NODE_SOURCE) {
            continue;
        }
        uint32_t card = 0;
        uint32_t device = 0;
        if (!resolveThingCardDevice(ctx, runtime->snapshot.things[node].id, true, &card, &device)) {
            continue;
        }
        for (uint16_t index = 0; index < count; ++index) {
            AlsaCaptureStream &stream = streams[index];
            if (stream.active && stream.card == card && stream.device == device) {
                stream.nodeIndex = node;
                nodeToStream[node] = static_cast<int16_t>(index);
                break;
            }
        }
    }
}

static void syncCaptureBuffer(AlsaCaptureStream *s) {
    if (!s || !s->active) return;
    const uint32_t targetLevel = audiox::adaptiveAudioBuffer.level();
    if (s->pcm && s->bufferLevel != targetLevel) {
        closeCaptureStream(s);
        captureRingReset(s);
    }
    maybeReopenStream(s, true);
}

static void syncPlaybackBuffer(RuntimeGraph::AlsaPlaybackStream *s) {
    if (!s || !s->active) return;
    const uint32_t targetLevel = audiox::adaptiveAudioBuffer.level();
    if (s->pcm && s->bufferLevel != targetLevel) {
        closePlaybackStream(s);
        s->pendingFrames = 0;
        s->pendingOffsetFrames = 0;
    }
    maybeReopenStream(s, false);
}

static const char *mmapSampleAddress(const snd_pcm_channel_area_t *area,
                                    snd_pcm_uframes_t offset,
                                    snd_pcm_uframes_t frame) {
    uint64_t bitOffset = (uint64_t)area->first +
                         (uint64_t)area->step * ((uint64_t)offset + frame);
    return static_cast<const char *>(area->addr) + (bitOffset / 8U);
}

static snd_pcm_sframes_t captureMmapRead(AlsaCaptureStream *s,
                                         snd_pcm_uframes_t requestedFrames) {
    snd_pcm_sframes_t available = snd_pcm_avail_update(s->pcm);
    if (available <= 0) {
        return available;
    }

    const snd_pcm_channel_area_t *areas = nullptr;
    snd_pcm_uframes_t offset = 0;
    snd_pcm_uframes_t frames = requestedFrames;
    int rc = snd_pcm_mmap_begin(s->pcm, &areas, &offset, &frames);
    if (rc < 0) {
        return rc;
    }
    if (frames == 0) {
        return snd_pcm_mmap_commit(s->pcm, offset, 0);
    }
    if (!areas) {
        (void)snd_pcm_mmap_commit(s->pcm, offset, 0);
        return -EIO;
    }
    for (uint8_t channel = 0; channel < s->channels; ++channel) {
        if (!areas[channel].addr) {
            (void)snd_pcm_mmap_commit(s->pcm, offset, 0);
            return -EIO;
        }
    }

    for (uint32_t frame = 0; frame < (uint32_t)frames; ++frame) {
        int16_t *dst = s->ring.writableFrame(frame);
        for (uint8_t channel = 0; channel < s->channels; ++channel) {
            const char *src = mmapSampleAddress(&areas[channel], offset, frame);
            if (s->format == SND_PCM_FORMAT_S32_LE) {
                int32_t sample = 0;
                memcpy(&sample, src, sizeof(sample));
                dst[channel] = (int16_t)(sample >> 16);
            } else {
                memcpy(&dst[channel], src, sizeof(dst[channel]));
            }
        }
        for (uint8_t channel = s->channels; channel < kMaxChannelsPerThing; ++channel) {
            dst[channel] = 0;
        }
    }

    snd_pcm_sframes_t committed = snd_pcm_mmap_commit(s->pcm, offset, frames);
    if (committed > 0) {
        s->ring.advanceWritten(static_cast<uint32_t>(committed));
    }
    return committed;
}

static snd_pcm_sframes_t playbackMmapWrite(RuntimeGraph::AlsaPlaybackStream *s,
                                           snd_pcm_uframes_t requestedFrames) {
    snd_pcm_sframes_t available = snd_pcm_avail_update(s->pcm);
    if (available <= 0) {
        return available;
    }

    const snd_pcm_channel_area_t *areas = nullptr;
    snd_pcm_uframes_t offset = 0;
    snd_pcm_uframes_t frames = std::min<snd_pcm_uframes_t>(requestedFrames, available);
    int rc = snd_pcm_mmap_begin(s->pcm, &areas, &offset, &frames);
    if (rc < 0) {
        return rc;
    }
    if (frames == 0) {
        return snd_pcm_mmap_commit(s->pcm, offset, 0);
    }
    if (!areas) {
        (void)snd_pcm_mmap_commit(s->pcm, offset, 0);
        return -EIO;
    }
    for (uint8_t channel = 0; channel < s->channels; ++channel) {
        if (!areas[channel].addr) {
            (void)snd_pcm_mmap_commit(s->pcm, offset, 0);
            return -EIO;
        }
    }

    for (uint32_t frame = 0; frame < (uint32_t)frames; ++frame) {
        uint32_t srcFrame = s->pendingOffsetFrames + frame;
        for (uint8_t channel = 0; channel < s->channels; ++channel) {
            char *dst = const_cast<char *>(mmapSampleAddress(&areas[channel], offset, frame));
            if (s->format == SND_PCM_FORMAT_S32_LE) {
                const int32_t *src = &s->pendingBlock32[srcFrame * s->channels + channel];
                memcpy(dst, src, sizeof(*src));
            } else {
                const int16_t *src = &s->pendingBlock[srcFrame * s->channels + channel];
                memcpy(dst, src, sizeof(*src));
            }
        }
    }

    return snd_pcm_mmap_commit(s->pcm, offset, frames);
}

static void serviceCaptureIo(AlsaCaptureBackend *backend) {
    if (!backend) {
        return;
    }

    for (uint16_t i = 0; i < backend->count; ++i) {
        AlsaCaptureStream &s = backend->streams[i];
        syncCaptureBuffer(&s);
        if (!s.pcm) {
            continue;
        }

        while (s.ring.count() < kCaptureRingFrames) {
            uint32_t freeFrames = kCaptureRingFrames - s.ring.count();
            uint32_t reqFrames = (freeFrames > BUFFER_FRAMES) ? BUFFER_FRAMES : freeFrames;
            if (reqFrames == 0) {
                break;
            }

            snd_pcm_sframes_t framesRead;
            if (s.mmapAccess) {
                framesRead = captureMmapRead(&s, reqFrames);
            } else {
                void *readBuf = (s.format == SND_PCM_FORMAT_S32_LE)
                                    ? static_cast<void *>(s.ioBlock32)
                                    : static_cast<void *>(s.ioBlock);
                framesRead = snd_pcm_readi(s.pcm, readBuf, reqFrames);
            }

            if (framesRead > 0) {
                if (s.hatChannels) s.lastTransferMs = monotonicMs();
                if (!s.mmapAccess) {
                    if (s.format == SND_PCM_FORMAT_S32_LE) {
                        int16_t converted[BUFFER_FRAMES * kMaxChannelsPerThing];
                        uint32_t sampleCount = (uint32_t)framesRead * s.channels;
                        for (uint32_t j = 0; j < sampleCount; ++j) {
                            int32_t v32 = s.ioBlock32[j] >> 16;
                            if (v32 > 32767) {
                                v32 = 32767;
                            }
                            if (v32 < -32768) {
                                v32 = -32768;
                            }
                            converted[j] = (int16_t)v32;
                        }
                        captureRingPush(&s, converted, (uint32_t)framesRead);
                    } else {
                        captureRingPush(&s, s.ioBlock, (uint32_t)framesRead);
                    }
                }
                if ((uint32_t)framesRead < reqFrames) {
                    break;
                }
                continue;
            }

            if (framesRead == 0 || framesRead == -EAGAIN) {
                break;
            }

            int err = (framesRead < 0) ? (int)(-framesRead) : EIO;
            if (s.hatChannels) s.lastTransferMs = 0;
            if (err == EPIPE) ++s.xruns;
            if (err == EPIPE || err == ESTRPIPE || err == EIO) {
                if (audio_pcm_recover_capture(s.pcm, -err, s.path) < 0) {
                    closeCaptureStream(&s);
                }
                break;
            }

            if (err == ENODEV || err == ENXIO || err == ENOENT || err == EBADFD) {
                closeCaptureStream(&s);
                break;
            }

            break;
        }
    }
}

static void preparePlaybackBlock(RuntimeGraph::AlsaPlaybackStream &stream,
                                 float *const *inputs, uint8_t inputChannels, float gain) {
    for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
        float *destination = stream.sourceRing[(stream.sourceRead + stream.sourceCount) %
                                               kPlaybackRingFrames];
        for (uint8_t channel = 0; channel < stream.channels; ++channel) {
            uint8_t sourceChannel = channel < inputChannels ? channel : inputChannels - 1;
            destination[channel] = inputs[sourceChannel][frame] * gain;
        }
        ++stream.sourceCount;
    }
}

static void resamplePlaybackBlock(RuntimeGraph::AlsaPlaybackStream &stream) {
    stream.pendingFrames = stream.pendingOffsetFrames = 0;
    while (stream.pendingFrames < BUFFER_FRAMES &&
           stream.sourcePhase + 1.0 < stream.sourceCount) {
        const uint32_t first = static_cast<uint32_t>(stream.sourcePhase);
        const double fraction = stream.sourcePhase - first;
        const float *a = stream.sourceRing[(stream.sourceRead + first) % kPlaybackRingFrames];
        const float *b = stream.sourceRing[(stream.sourceRead + first + 1U) % kPlaybackRingFrames];
        const uint32_t frame = stream.pendingFrames++;
        for (uint8_t channel = 0; channel < stream.channels; ++channel) {
            const float sample = static_cast<float>(a[channel] + (b[channel] - a[channel]) * fraction);
            const size_t index = static_cast<size_t>(frame) * stream.channels + channel;
            if (stream.format == SND_PCM_FORMAT_S32_LE) {
                stream.pendingBlock32[index] = audiox::pcm::toS32(sample);
            } else {
                stream.pendingBlock[index] = audiox::pcm::toS16(sample);
            }
        }
        stream.sourcePhase += stream.sourceStep;
    }
    // Keep interpolation history and fractional phase across graph blocks and short writes.
    const uint32_t consumed = std::min(static_cast<uint32_t>(stream.sourcePhase), stream.sourceCount);
    stream.sourceRead = (stream.sourceRead + consumed) % kPlaybackRingFrames;
    stream.sourceCount -= consumed;
    stream.sourcePhase -= consumed;
}

static void updatePlaybackClock(RuntimeGraph::AlsaPlaybackStream &s,
                                snd_pcm_sframes_t available) {
    const double base = static_cast<double>(SAMPLE_RATE) / (s.sampleRate ? s.sampleRate : SAMPLE_RATE);
    if (s.bufferFrames == 0 || snd_pcm_state(s.pcm) != SND_PCM_STATE_RUNNING) {
        s.sourceStep = base;
        s.clockIntegral = s.queueError = 0.0;
        return;
    }
    const double block = BUFFER_FRAMES / base;
    const double target = audio_pcm_playback_start_frames(s.periodFrames, s.bufferFrames) +
        s.periodFrames * 0.5;
    const double queued = s.bufferFrames - std::min<double>(s.bufferFrames, available) +
        s.pendingFrames - s.pendingOffsetFrames + (s.sourceCount - s.sourcePhase) / base;
    const double error = (queued - target) / std::max(block, target);
    s.queueError += (error - s.queueError) / 32.0;
    // Slow integral action tracks oscillator drift; proportional action restores reserve.
    const double tickSeconds = static_cast<double>(BUFFER_FRAMES) / SAMPLE_RATE;
    s.clockIntegral = std::clamp(s.clockIntegral + s.queueError * tickSeconds * 0.00075,
                               -0.01, 0.01);
    s.sourceStep = base * (1.0 + std::clamp(s.queueError * 0.005 + s.clockIntegral, -0.03, 0.03));
}

static void servicePlaybackIo(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return;
    }

    const bool muted = ctx->sceneMuted.load(std::memory_order_acquire);
    if (muted || rt->sceneFade.gain < 1.0f) {
        float envelope[BUFFER_FRAMES];
        for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame)
            envelope[frame] = rt->sceneFade.next(muted, SAMPLE_RATE);
        for (uint16_t i = 0; i < rt->sinkNodeCount; ++i) {
            const uint16_t node = rt->sinkNodes[i];
            const uint8_t channels = std::min<uint8_t>(rt->snapshot.things[node].inputs, kMaxChannelsPerThing);
            for (uint8_t channel = 0; channel < channels; ++channel) {
                const float *source = rt->inputs[node][channel];
                float *output = rt->inputStorage[node][channel];
                for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame)
                    output[frame] = source[frame] * envelope[frame];
                rt->inputs[node][channel] = output;
            }
        }
    }
    ctx->sceneSilent.store(muted && rt->sceneFade.gain == 0.0f, std::memory_order_release);

    uint32_t bluetoothSlotsServiced = 0;
    for (uint16_t i = 0; i < rt->sinkNodeCount; ++i) {
        const uint16_t node = rt->sinkNodes[i];
        if (rt->btAddress[node] == 0) {
            continue;
        }
        BluetoothOutputStream *stream = nullptr;
        uint32_t slot = 0;
        for (; slot < AUDIO_BT_MAX_LINKS; ++slot) {
            if (ctx->bluetoothOutputs[slot].peer.load(std::memory_order_acquire) == rt->btAddress[node]) {
                stream = &ctx->bluetoothOutputs[slot];
                break;
            }
        }
        if (!stream) {
            continue;
        }
        bluetoothSlotsServiced |= 1U << slot;
        int16_t block[BUFFER_FRAMES * 2U];
        float gain = ctx->nodeGainAtomics[node].load(std::memory_order_relaxed);
        int32_t peak = 0;
        for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
            for (uint32_t channel = 0; channel < 2; ++channel) {
                float sample = rt->inputs[node][channel][frame];
                sample *= gain * kBluetoothOutputPeakLimit;
                block[frame * 2U + channel] = audiox::pcm::toS16(sample);
                const int32_t magnitude = block[frame * 2U + channel] < 0
                    ? -(int32_t)block[frame * 2U + channel]
                    : (int32_t)block[frame * 2U + channel];
                if (magnitude > peak) {
                    peak = magnitude;
                }
            }
        }
        stream->signalActive.store(peak >= 80, std::memory_order_release);
        if (!stream->active.load(std::memory_order_acquire)) {
            continue;
        }
        (void)stream->push(block, BUFFER_FRAMES);
    }
    for (uint32_t slot = 0; slot < AUDIO_BT_MAX_LINKS; ++slot) {
        if (!(bluetoothSlotsServiced & (1U << slot))) {
            ctx->bluetoothOutputs[slot].signalActive.store(0, std::memory_order_release);
        }
    }

    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
        RuntimeGraph::AlsaPlaybackStream &s = rt->playback[i];
        syncPlaybackBuffer(&s);
        if (!s.pcm) {
            continue;
        }

        const bool hatEnabled = ctx->hatAudioEnabled.load(std::memory_order_acquire);
        if (s.hatChannels && s.hatWasEnabled && !hatEnabled) {
            int rc = snd_pcm_drop(s.pcm);
            if (rc >= 0) rc = snd_pcm_prepare(s.pcm);
            resetPlaybackSrc(s);
            s.lastTransferMs = 0;
            if (rc < 0) {
                printf("[AUDIO] [ERR] cannot silence HAT playback: %s\n", snd_strerror(rc));
                closePlaybackStream(&s);
                s.hatWasEnabled = false;
                continue;
            }
        }
        s.hatWasEnabled = s.hatChannels && hatEnabled;
        snd_pcm_sframes_t available = snd_pcm_avail_update(s.pcm);
        if (available == -EAGAIN || available == -EINTR) available = 0;
        if (available >= 0) {
            const uint8_t inChannels = rt->snapshot.things[s.nodeIndex].inputs;
            if (inChannels == 0 || inChannels > kMaxChannelsPerThing) continue;
            if (s.sourceCount + BUFFER_FRAMES > kPlaybackRingFrames) {
                // A device stalled beyond the bounded backlog: discard stale audio explicitly.
                ++s.queueOverflows;
                resetPlaybackSrc(s);
            }
            if (s.sourceStep == 0.0) resetPlaybackSrc(s);
            const float gain = s.isGadget
                ? ctx->gadgetVolume.playbackGain.load(std::memory_order_relaxed) : 1.0f;
            float *silent[kMaxChannelsPerThing];
            for (float *&channel : silent) channel = rt->silence;
            preparePlaybackBlock(s, s.hatChannels && !hatEnabled ? silent : rt->inputs[s.nodeIndex],
                                 inChannels, gain);
            if (s.hatChannels && !hatEnabled)
                ctx->hatSilenceAck.store(ctx->hatSilenceRequest.load(std::memory_order_acquire),
                                         std::memory_order_release);
            updatePlaybackClock(s, available);
        }

        // Bound syscall work, but drain multiple short writes without losing this graph block.
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            snd_pcm_sframes_t written = available;
            if (available >= 0) {
                if (s.pendingFrames == 0) resamplePlaybackBlock(s);
                if (s.pendingFrames == 0 || available == 0) break;
                const uint32_t request = std::min<uint32_t>(
                    s.pendingFrames - s.pendingOffsetFrames, static_cast<uint32_t>(available));
                const void *buffer = s.format == SND_PCM_FORMAT_S32_LE
                    ? static_cast<const void *>(&s.pendingBlock32[s.pendingOffsetFrames * s.channels])
                    : static_cast<const void *>(&s.pendingBlock[s.pendingOffsetFrames * s.channels]);
                written = s.mmapAccess ? playbackMmapWrite(&s, request)
                                      : snd_pcm_writei(s.pcm, buffer, request);
            }
            if (written > 0) {
                if (s.hatChannels) s.lastTransferMs = monotonicMs();
                s.pendingOffsetFrames += static_cast<uint32_t>(written);
                if (s.pendingOffsetFrames == s.pendingFrames)
                    s.pendingFrames = s.pendingOffsetFrames = 0;
                const int start = audio_pcm_start_playback_if_ready(s.pcm, s.periodFrames,
                                                                    s.bufferFrames, s.path);
                available = start < 0 ? start : snd_pcm_avail_update(s.pcm);
                continue;
            }
            if (written == 0 || written == -EAGAIN || written == -EINTR) break;
            const int err = static_cast<int>(-written);
            if (s.hatChannels) s.lastTransferMs = 0;
            if (err == EPIPE) ++s.xruns;
            if (err == EPIPE || err == ESTRPIPE || err == EIO) {
                if (audio_pcm_recover_playback(s.pcm, -err, s.path) < 0) {
                    closePlaybackStream(&s);
                }
                resetPlaybackSrc(s);
            } else if (err == ENODEV || err == ENXIO || err == ENOENT || err == EBADFD) {
                closePlaybackStream(&s);
            }
            break;
        }
    }
}

static void closeAllStreams(RuntimeGraph *rt, AlsaCaptureBackend *captureBackend) {
    if (!rt) {
        return;
    }
    if (captureBackend) {
        captureBackend->reset();
    }
    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
        closePlaybackStream(&rt->playback[i]);
        rt->playback[i].active = 0;
    }
    rt->playbackCount = 0;
}

static void releaseSfxSlotRef(AudioContext *ctx, uint8_t slotIndex) {
    if (!ctx || slotIndex >= AUDIO_SFX_SLOT_COUNT) {
        return;
    }

    while (1) {
        uint32_t current = ctx->sfxSlotRefs[slotIndex].load(std::memory_order_acquire);
        if (current == 0U) {
            return;
        }
        if (ctx->sfxSlotRefs[slotIndex].compare_exchange_weak(current,
                                                              current - 1U,
                                                              std::memory_order_acq_rel,
                                                              std::memory_order_acquire)) {
            return;
        }
    }
}

static float resolveMidiPitchHz(const RuntimeGraph *rt, uint8_t note, uint16_t edoOverride) {
    if (edoOverride >= MIDI_EDO_MIN && edoOverride <= MIDI_EDO_MAX && edoOverride != MIDI_EDO_DEFAULT) {
        return audiox::tuning::edoFreqHz(edoOverride, note);
    }
    if (rt && rt->tuningTable.noteHz[note & 0x7FU] > 0.0f) {
        return rt->tuningTable.freqHz(note);
    }
    return audiox::tuning::edoFreqHz(MIDI_EDO_DEFAULT, note);
}

static audiox::tuning::SynthEvent midiToSynthEvent(uint8_t status,
                                                   uint8_t data0,
                                                   uint8_t data1,
                                                   float pitchHz) {
    audiox::tuning::SynthEvent ev{};
    ev.channel = status & 0x0Fu;
    const uint8_t kind = status & 0xF0u;
    if (kind == 0x90u && data1 > 0u) {
        ev.kind = audiox::tuning::SynthEventKind::NoteOn;
        ev.pitchHz = pitchHz;
        ev.velocity = data1 & 0x7Fu;
    } else if (kind == 0x80u || (kind == 0x90u && data1 == 0u)) {
        ev.kind = audiox::tuning::SynthEventKind::NoteOff;
        ev.pitchHz = pitchHz;
    } else if (kind == 0xB0u) {
        if (data0 == 64u) {
            ev.kind = audiox::tuning::SynthEventKind::Sustain;
            ev.value = data1 & 0x7Fu;
        } else if (data0 == 120u) {
            ev.kind = audiox::tuning::SynthEventKind::AllSoundOff;
        } else if (data0 == 123u) {
            ev.kind = audiox::tuning::SynthEventKind::AllNotesOff;
        } else {
            ev.kind = audiox::tuning::SynthEventKind::ControlChange;
            ev.control = data0 & 0x7Fu;
            ev.value = data1 & 0x7Fu;
        }
    } else if (kind == 0xC0u) {
        ev.kind = audiox::tuning::SynthEventKind::ProgramChange;
        ev.control = data0 & 0x7Fu;
    } else if (kind == 0xE0u) {
        ev.kind = audiox::tuning::SynthEventKind::PitchBend;
        const int bend = (static_cast<int>(data1) << 7) | static_cast<int>(data0);
        ev.pitchBendSemis = (static_cast<float>(bend - 8192) / 8192.0f) * 2.0f;
    } else {
        ev.kind = audiox::tuning::SynthEventKind::ControlChange;
        ev.control = data0 & 0x7Fu;
        ev.value = data1 & 0x7Fu;
    }
    return ev;
}

static uint64_t hashNodeId(const char *id) {
    uint64_t hash = 14695981039346656037ULL;
    if (!id) return hash;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(id); *p; ++p) {
        hash ^= static_cast<uint64_t>(*p);
        hash *= 1099511628211ULL;
    }
    return hash;
}

static RuntimeGraph::LiveMidiNote *findLiveMidiNote(RuntimeGraph *rt,
                                                    uint64_t nodeHash,
                                                    uint8_t channel,
                                                    uint8_t note) {
    for (auto &entry : rt->liveMidiNotes) {
        if (entry.active && entry.nodeHash == nodeHash &&
            entry.channel == channel && entry.note == note) {
            return &entry;
        }
    }
    return nullptr;
}

static void recordLiveMidiNote(RuntimeGraph *rt,
                               uint64_t nodeHash,
                               uint8_t channel,
                               uint8_t note,
                               float pitchHz,
                               uint8_t mappedNote) {
    RuntimeGraph::LiveMidiNote *slot = findLiveMidiNote(rt, nodeHash, channel, note);
    if (!slot) {
        for (auto &entry : rt->liveMidiNotes) {
            if (!entry.active) {
                slot = &entry;
                break;
            }
        }
    }
    if (!slot) {
        slot = &rt->liveMidiNotes[rt->liveMidiCursor % RuntimeGraph::kMaxLiveMidiNotes];
        ++rt->liveMidiCursor;
    }
    slot->nodeHash = nodeHash;
    slot->channel = channel;
    slot->note = note;
    slot->pitchHz = pitchHz;
    slot->mappedNote = mappedNote;
    slot->active = 1U;
}

static bool dispatchMidiToGraph(RuntimeGraph *rt,
                                uint8_t status,
                                uint8_t data0,
                                uint8_t data1,
                                const char *targetId,
                                bool respectMidiHook,
                                uint16_t edo = MIDI_EDO_DEFAULT,
                                uint8_t *pluginNoteMap = nullptr,
                                float *pitchHzMap = nullptr) {
    if (!rt) return false;
    bool delivered = false;
    const uint16_t effectiveEdo = (edo >= MIDI_EDO_MIN && edo <= MIDI_EDO_MAX) ? edo : MIDI_EDO_DEFAULT;
    const uint8_t kind = status & 0xF0u;
    const uint8_t ch = status & 0x0Fu;
    const uint8_t note = data0 & 0x7Fu;
    const bool isNoteOn = kind == 0x90u && data1 > 0u;
    const bool isNoteOff = kind == 0x80u || (kind == 0x90u && data1 == 0u);
    const bool isAllNotesOff = kind == 0xB0u && (data0 == 120u || data0 == 123u);
    const char *explicitTarget = (targetId && targetId[0]) ? targetId : nullptr;

    float clipPitchHz = 0.0f;
    if (pitchHzMap) {
        if (isNoteOn) {
            clipPitchHz = resolveMidiPitchHz(rt, note, effectiveEdo);
            pitchHzMap[note] = clipPitchHz;
        } else if (isNoteOff) {
            clipPitchHz = pitchHzMap[note] > 0.0f
                ? pitchHzMap[note]
                : resolveMidiPitchHz(rt, note, effectiveEdo);
            pitchHzMap[note] = 0.0f;
        } else if (isAllNotesOff) {
            for (uint32_t ni = 0; ni < 128U; ++ni) pitchHzMap[ni] = 0.0f;
        }
    }

    for (uint16_t node = 0; node < rt->snapshot.thingCount; ++node) {
        if (rt->nodeKind[node] != NODE_EFFECT) {
            continue;
        }
        const char *id = rt->snapshot.things[node].id;
        if (explicitTarget && strcmp(id, explicitTarget) != 0) {
            continue;
        }
        const auto &params = rt->effectParamsCache[node];
        if (!params.enabled && !isAllNotesOff) {
            continue;
        }
        if (respectMidiHook && !explicitTarget && params.midiHook == audiox::effects::MIDI_HOOK_OFF) {
            continue;
        }
        if (params.enabled) {
            for (uint8_t c = 0; c < 2 && c < rt->snapshot.things[node].outputs; ++c) {
                audiox::effects::prepareSlotAudio(id, c, params);
            }
        }

        const bool isDrumKey = params.type == audiox::effects::EFFECT_SOUNDFONT &&
            ch == 9u && (isNoteOn || isNoteOff);
        const uint64_t nodeHash = hashNodeId(id);
        float pitchHz = 0.0f;
        uint8_t trackedMappedNote = note;
        if (isDrumKey) {
            // Preserve GM percussion key numbers on SoundFont channel 9 under non-12 tunings.
            pitchHz = audiox::tuning::midiToFreq12(static_cast<float>(note));
        } else if (pitchHzMap) {
            pitchHz = clipPitchHz;
        } else if (isNoteOn) {
            pitchHz = resolveMidiPitchHz(rt, note, effectiveEdo);
        } else if (isNoteOff) {
            if (auto *entry = findLiveMidiNote(rt, nodeHash, ch, note)) {
                pitchHz = entry->pitchHz;
                trackedMappedNote = entry->mappedNote;
                entry->active = 0U;
            } else {
                pitchHz = resolveMidiPitchHz(rt, note, effectiveEdo);
            }
        } else if (isAllNotesOff) {
            for (auto &entry : rt->liveMidiNotes) {
                if (entry.active && entry.nodeHash == nodeHash && entry.channel == ch) {
                    entry.active = 0U;
                }
            }
        }
        const audiox::tuning::SynthEvent synthEv = midiToSynthEvent(status, data0, data1, pitchHz);

        if (audiox::plugin::isPluginType(params.type)) {
            if (params.pluginHost && params.pluginHost->supportsMidi()) {
                if (isNoteOn) {
                    const float eff12 = audiox::tuning::freqToMidi(pitchHz);
                    const int mapped = std::clamp(static_cast<int>(std::llround(eff12)), 0, 127);
                    const float fracSemis = std::clamp(eff12 - static_cast<float>(mapped), -2.0f, 2.0f);
                    if (std::fabs(fracSemis) > 1.0e-3f || mapped != static_cast<int>(note)) {
                        const int bendVal = std::clamp(
                            static_cast<int>(std::llround(8192.0f + (fracSemis / 2.0f) * 8192.0f)),
                            0, 16383);
                        params.pluginHost->enqueueMidi(
                            static_cast<uint8_t>(0xE0u | ch),
                            static_cast<uint8_t>(bendVal & 0x7Fu),
                            static_cast<uint8_t>((bendVal >> 7) & 0x7Fu));
                        params.pluginHost->enqueueMidi(status, static_cast<uint8_t>(mapped), data1);
                        if (pluginNoteMap) {
                            pluginNoteMap[note] = static_cast<uint8_t>(mapped);
                        } else {
                            recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, static_cast<uint8_t>(mapped));
                        }
                    } else {
                        params.pluginHost->enqueueMidi(status, data0, data1);
                        if (pluginNoteMap) {
                            pluginNoteMap[note] = note;
                        } else {
                            recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
                        }
                    }
                } else if (isNoteOff) {
                    const uint8_t mapped = pluginNoteMap ? pluginNoteMap[note] : trackedMappedNote;
                    params.pluginHost->enqueueMidi(status, mapped, data1);
                } else {
                    params.pluginHost->enqueueMidi(status, data0, data1);
                }
                rt->silentEffectChannels[node] = 0;
                delivered = true;
            }
        } else if (params.type == audiox::effects::EFFECT_LOOPER) {
            audiox::effects::looperMidiEvent(params.looperState, status, data0, data1);
            rt->silentEffectChannels[node] = 0;
            delivered = params.looperState != nullptr;
        } else if (params.type == audiox::effects::EFFECT_HARP) {
            if (!pitchHzMap && isNoteOn) recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
            auto *state = static_cast<audiox::effects::HarpState *>(
                audiox::effects::compiledStateFor(id, 0, params.type, true));
            audiox::effects::harpEvent(state, synthEv);
            rt->silentEffectChannels[node] = 0;
            delivered = true;
        } else if (params.type == audiox::effects::EFFECT_PIANO) {
            if (!pitchHzMap && isNoteOn) recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
            auto *state = static_cast<audiox::effects::PianoState *>(
                audiox::effects::compiledStateFor(id, 0, params.type, true));
            audiox::effects::pianoEvent(state, synthEv);
            rt->silentEffectChannels[node] = 0;
            delivered = true;
        } else if (params.type == audiox::effects::EFFECT_PRIMITIVE_SYNTH) {
            if (!pitchHzMap && isNoteOn) recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
            auto *state = static_cast<audiox::effects::PrimitiveSynthState *>(
                audiox::effects::compiledStateFor(id, 0, params.type, true));
            audiox::effects::primitiveSynthEvent(state, synthEv);
            rt->silentEffectChannels[node] = 0;
            delivered = true;
        } else if (params.type == audiox::effects::EFFECT_FM_SYNTH) {
            if (!pitchHzMap && isNoteOn) recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
            auto *state = static_cast<audiox::effects::FmSynthState *>(
                audiox::effects::compiledStateFor(id, 0, params.type, true));
            audiox::effects::fmSynthEvent(state, synthEv);
            rt->silentEffectChannels[node] = 0;
            delivered = true;
        } else if (params.type == audiox::effects::EFFECT_SOUNDFONT) {
            if (!pitchHzMap && isNoteOn && !isDrumKey) recordLiveMidiNote(rt, nodeHash, ch, note, pitchHz, note);
            audiox::effects::soundFontEvent(params.soundfontState, params.values, synthEv);
            rt->silentEffectChannels[node] = 0;
            delivered = params.soundfontState != nullptr;
        }
    }
    return delivered;
}

static void releaseMidiVoiceTarget(RuntimeGraph *rt, const RuntimeGraph::SoundboardVoice &voice) {
    if (!rt || !voice.isMidi || !voice.targetId[0]) return;
    const uint16_t mask = voice.channelMask ? voice.channelMask : 1U;
    for (uint8_t ch = 0; ch < 16; ++ch) {
        if ((mask & (1U << ch)) == 0U) continue;
        (void)dispatchMidiToGraph(rt, static_cast<uint8_t>(0xE0U | ch), 0x00U, 0x40U, voice.targetId, false);
        (void)dispatchMidiToGraph(rt, static_cast<uint8_t>(0xB0U | ch), 64U, 0U, voice.targetId, false);
        (void)dispatchMidiToGraph(rt, static_cast<uint8_t>(0xB0U | ch), 123U, 0U, voice.targetId, false);
    }
}

static void stopVoiceCore(AudioContext *ctx, RuntimeGraph *rt, uint32_t voiceIndex) {
    if (!ctx || !rt || voiceIndex >= kMaxSoundboardVoices) {
        return;
    }

    RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[voiceIndex];
    if (!voice.active) {
        return;
    }

    if (voice.slotIndex < AUDIO_SFX_SLOT_COUNT)
        ctx->publishScriptSoundEvent(ctx->sfxSlots[voice.slotIndex].name, false);
    releaseSfxSlotRef(ctx, voice.slotIndex);
    voice.active = 0;
    voice.hold = 0;
    voice.isMidi = 0;
    voice.followActive = 0;
    voice.useSampler = 0;
    voice.ownerMidiVoice = -1;
    voice.channelMask = 0;
    voice.targetId[0] = '\0';
    if (rt->holdVoiceIndex == (int16_t)voiceIndex) {
        rt->holdVoiceIndex = -1;
    }
}

static void stopOwnedSamplerVoices(AudioContext *ctx, RuntimeGraph *rt, uint32_t midiVoiceIndex) {
    if (!ctx || !rt || midiVoiceIndex >= kMaxSoundboardVoices) return;
    const int8_t owner = static_cast<int8_t>(midiVoiceIndex);
    for (uint32_t vi = 0; vi < kMaxSoundboardVoices; ++vi) {
        RuntimeGraph::SoundboardVoice &v = rt->soundboardVoices[vi];
        if (v.active && !v.isMidi && v.ownerMidiVoice == owner) {
            stopVoiceCore(ctx, rt, vi);
        }
    }
}

static void stopVoice(AudioContext *ctx, RuntimeGraph *rt, uint32_t voiceIndex) {
    if (!ctx || !rt || voiceIndex >= kMaxSoundboardVoices) {
        return;
    }

    RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[voiceIndex];
    if (!voice.active) {
        return;
    }

    if (voice.isMidi) {
        if (voice.useSampler) {
            stopOwnedSamplerVoices(ctx, rt, voiceIndex);
        } else {
            releaseMidiVoiceTarget(rt, voice);
        }
    }
    stopVoiceCore(ctx, rt, voiceIndex);
}

static void stopAllVoices(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return;
    }
    for (uint32_t i = 0; i < kMaxSoundboardVoices; ++i) {
        stopVoice(ctx, rt, i);
    }
    rt->holdVoiceIndex = -1;
}

static void drainQueuedSfxEvents(AudioContext *ctx) {
    if (!ctx) {
        return;
    }

    uint32_t read = ctx->sfxQueueRead.load(std::memory_order_relaxed);
    uint32_t write = ctx->sfxQueueWrite.load(std::memory_order_acquire);
    while (read < write) {
        const AudioSfxTriggerEvent &ev = ctx->sfxQueue[read % AUDIO_SFX_QUEUE_CAP];
        releaseSfxSlotRef(ctx, ev.slotIndex);
        ++read;
    }
    ctx->sfxQueueRead.store(read, std::memory_order_release);
}

static int pickVoiceForStart(const RuntimeGraph *rt, bool forHold, bool forSamplerNote = false) {
    if (!rt) {
        return -1;
    }

    for (uint32_t i = 0; i < kMaxSoundboardVoices; ++i) {
        if (!rt->soundboardVoices[i].active) {
            return (int)i;
        }
    }

    int selected = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < kMaxSoundboardVoices; ++i) {
        const RuntimeGraph::SoundboardVoice &v = rt->soundboardVoices[i];
        if (!v.active) {
            continue;
        }
        if (forSamplerNote && v.isMidi) {
            continue;
        }
        if (!forHold && v.hold) {
            continue;
        }
        if (v.startedAtBlock < oldest) {
            oldest = v.startedAtBlock;
            selected = (int)i;
        }
    }

    if (selected >= 0) {
        return selected;
    }

    oldest = UINT64_MAX;
    for (uint32_t i = 0; i < kMaxSoundboardVoices; ++i) {
        const RuntimeGraph::SoundboardVoice &v = rt->soundboardVoices[i];
        if (forSamplerNote && v.isMidi) {
            continue;
        }
        if (v.active && v.startedAtBlock < oldest) {
            oldest = v.startedAtBlock;
            selected = (int)i;
        }
    }

    return selected;
}

static void startSamplerNoteVoice(AudioContext *ctx,
                                  RuntimeGraph *rt,
                                  int16_t samplerSlot,
                                  float pitchRatio,
                                  uint32_t midiVoiceIndex) {
    if (!ctx || !rt || samplerSlot < 0 || samplerSlot >= AUDIO_SFX_SLOT_COUNT) return;
    const AudioSfxClipSlot &clip = ctx->sfxSlots[samplerSlot];
    if (!clip.loaded || clip.isMidi || !clip.pcm || clip.frames == 0U || clip.sampleRate == 0U ||
        (clip.channels != 1U && clip.channels != 2U)) {
        return;
    }
    const int voiceIndex = pickVoiceForStart(rt, false, true);
    if (voiceIndex < 0) return;

    stopVoice(ctx, rt, static_cast<uint32_t>(voiceIndex));
    ctx->sfxSlotRefs[static_cast<uint32_t>(samplerSlot)].fetch_add(1U, std::memory_order_acq_rel);
    RuntimeGraph::SoundboardVoice &v = rt->soundboardVoices[static_cast<uint32_t>(voiceIndex)];
    v = {};
    v.active = 1U;
    v.hold = 0U;
    v.slotIndex = static_cast<uint8_t>(samplerSlot);
    v.channels = clip.channels;
    v.isMidi = 0U;
    v.followActive = 0U;
    v.useSampler = 0U;
    v.ownerMidiVoice = static_cast<int8_t>(midiVoiceIndex);
    v.frames = clip.frames;
    v.sampleRate = clip.sampleRate;
    v.pos = 0U;
    v.frac = 0.0f;
    v.pitchRatio = audiox::processing::clampPitchRatio(pitchRatio);
    v.startedAtBlock = rt->blocksProcessed;
}

static void consumeSoundboardTriggers(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return;
    }

    uint32_t stopAll = ctx->pendingSfxStopAll.exchange(0U, std::memory_order_acq_rel);
    if (stopAll > 0U) {
        ctx->pendingSfxHoldStops.exchange(0U, std::memory_order_acq_rel);
        stopAllVoices(ctx, rt);
        drainQueuedSfxEvents(ctx);
        ctx->sfxIsPlaying.store(0, std::memory_order_release);
        return;
    }

    uint32_t holdStops = ctx->pendingSfxHoldStops.exchange(0U, std::memory_order_acq_rel);
    if (holdStops > 0U) {
        if (rt->holdVoiceIndex >= 0) {
            stopVoice(ctx, rt, (uint32_t)rt->holdVoiceIndex);
        }
        rt->holdVoiceIndex = -1;
    }

    uint32_t read = ctx->sfxQueueRead.load(std::memory_order_relaxed);
    uint32_t write = ctx->sfxQueueWrite.load(std::memory_order_acquire);
    while (read < write) {
        const AudioSfxTriggerEvent ev = ctx->sfxQueue[read % AUDIO_SFX_QUEUE_CAP];
        ++read;

        if (ev.slotIndex >= AUDIO_SFX_SLOT_COUNT) {
            continue;
        }

        const AudioSfxClipSlot &clip = ctx->sfxSlots[ev.slotIndex];
        const bool isMidi = clip.isMidi != 0U;
        const bool followActive = isMidi && (ev.followActive != 0U);
        const bool useSampler = followActive && !ev.targetId[0];
        if (!clip.loaded || !clip.pcm || clip.frames == 0U || clip.sampleRate == 0U ||
            (isMidi && (clip.eventCount == 0U || (!followActive && !ev.targetId[0]))) ||
            (!isMidi && clip.channels != 1U && clip.channels != 2U)) {
            releaseSfxSlotRef(ctx, ev.slotIndex);
            continue;
        }

        bool startAsHold = (ev.holdStart != 0U);
        if (startAsHold && rt->holdVoiceIndex >= 0) {
            stopVoice(ctx, rt, (uint32_t)rt->holdVoiceIndex);
        }
        if (isMidi) {
            for (uint32_t vi = 0; vi < kMaxSoundboardVoices; ++vi) {
                const auto &existing = rt->soundboardVoices[vi];
                if (!existing.active || !existing.isMidi) continue;
                const bool sameFixed = !followActive && !existing.followActive &&
                    strcmp(existing.targetId, ev.targetId) == 0;
                const bool sameFollow = followActive && existing.followActive;
                if (sameFixed || sameFollow) {
                    stopVoice(ctx, rt, vi);
                }
            }
        }

        int voiceIndex = pickVoiceForStart(rt, startAsHold);
        if (voiceIndex < 0) {
            releaseSfxSlotRef(ctx, ev.slotIndex);
            continue;
        }

        stopVoice(ctx, rt, (uint32_t)voiceIndex);
        RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[(uint32_t)voiceIndex];
        voice = {};
        voice.active = 1U;
        voice.hold = startAsHold ? 1U : 0U;
        voice.slotIndex = ev.slotIndex;
        voice.channels = clip.channels;
        voice.isMidi = isMidi ? 1U : 0U;
        voice.followActive = followActive ? 1U : 0U;
        voice.useSampler = useSampler ? 1U : 0U;
        voice.ownerMidiVoice = -1;
        voice.frames = clip.frames;
        voice.sampleRate = clip.sampleRate;
        voice.pos = 0U;
        voice.eventCursor = 0U;
        voice.channelMask = 0U;
        voice.edo = (ev.edo >= MIDI_EDO_MIN && ev.edo <= MIDI_EDO_MAX) ? ev.edo : MIDI_EDO_DEFAULT;
        for (uint32_t ni = 0; ni < 128U; ++ni) {
            voice.pluginNoteMap[ni] = static_cast<uint8_t>(ni);
            voice.pitchHzMap[ni] = 0.0f;
        }
        voice.frac = 0.0f;
        voice.pitchRatio = audiox::processing::clampPitchRatio(ev.pitchRatio);
        voice.startedAtBlock = rt->blocksProcessed;
        if (isMidi && ev.targetId[0]) {
            const size_t n = strnlen(ev.targetId, sizeof(voice.targetId) - 1);
            memcpy(voice.targetId, ev.targetId, n);
            voice.targetId[n] = '\0';
        }
        ctx->publishScriptSoundEvent(ctx->sfxSlots[voice.slotIndex].name, true);

        if (startAsHold) {
            rt->holdVoiceIndex = (int16_t)voiceIndex;
        }
    }

    ctx->sfxQueueRead.store(read, std::memory_order_release);
}

static bool advanceMidiSoundboardVoices(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) return false;
    bool active = false;
    for (uint32_t voiceIndex = 0; voiceIndex < kMaxSoundboardVoices; ++voiceIndex) {
        RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[voiceIndex];
        if (!voice.active || !voice.isMidi) continue;
        if (voice.followActive) {
            const bool wantSampler = (rt->activeInstrumentId[0] == '\0');
            if (wantSampler) {
                if (!voice.useSampler) {
                    if (voice.targetId[0]) releaseMidiVoiceTarget(rt, voice);
                    voice.useSampler = 1U;
                    voice.targetId[0] = '\0';
                    voice.channelMask = 0U;
                }
            } else if (voice.useSampler || strcmp(voice.targetId, rt->activeInstrumentId) != 0) {
                if (voice.useSampler) {
                    stopOwnedSamplerVoices(ctx, rt, voiceIndex);
                } else if (voice.targetId[0]) {
                    releaseMidiVoiceTarget(rt, voice);
                }
                voice.useSampler = 0U;
                const size_t n = strnlen(rt->activeInstrumentId, sizeof(voice.targetId) - 1);
                memcpy(voice.targetId, rt->activeInstrumentId, n);
                voice.targetId[n] = '\0';
                voice.channelMask = 0U;
            }
        }
        if (voice.slotIndex >= AUDIO_SFX_SLOT_COUNT || (!voice.useSampler && !voice.targetId[0])) {
            stopVoice(ctx, rt, voiceIndex);
            continue;
        }
        const AudioSfxClipSlot &clip = ctx->sfxSlots[voice.slotIndex];
        if (!clip.loaded || !clip.isMidi || !clip.pcm || clip.eventCount == 0U) {
            stopVoice(ctx, rt, voiceIndex);
            continue;
        }
        const auto *events = reinterpret_cast<const AudioMidiClipEvent *>(clip.pcm);
        const uint32_t blockEnd = (voice.pos <= UINT32_MAX - BUFFER_FRAMES) ? (voice.pos + BUFFER_FRAMES) : UINT32_MAX;
        while (voice.eventCursor < clip.eventCount && events[voice.eventCursor].frame < blockEnd) {
            const AudioMidiClipEvent &ev = events[voice.eventCursor++];
            const uint16_t edo = (voice.edo >= MIDI_EDO_MIN && voice.edo <= MIDI_EDO_MAX)
                ? voice.edo : MIDI_EDO_DEFAULT;
            if (voice.useSampler) {
                if ((ev.status & 0xF0U) == 0x90U && ev.data1 > 0U) {
                    const float pitchRatio = (edo != MIDI_EDO_DEFAULT)
                        ? std::pow(
                              2.0f,
                              static_cast<float>(static_cast<int>(ev.data0) -
                                                 static_cast<int>(rt->samplerRootNote)) /
                                  static_cast<float>(edo))
                        : rt->tuningTable.pitchRatio(ev.data0, rt->samplerRootNote);
                    startSamplerNoteVoice(ctx, rt, rt->samplerSlotIndex, pitchRatio, voiceIndex);
                }
            } else {
                voice.channelMask |= static_cast<uint16_t>(1U << (ev.status & 0x0FU));
                (void)dispatchMidiToGraph(rt, ev.status, ev.data0, ev.data1, voice.targetId, false, edo,
                                          voice.pluginNoteMap, voice.pitchHzMap);
            }
        }
        voice.pos = blockEnd;
        active = true;
        if (voice.eventCursor >= clip.eventCount && voice.pos >= voice.frames) {
            stopVoice(ctx, rt, voiceIndex);
        }
    }
    return active;
}

static bool consumeMidiEvents(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return false;
    }
    uint32_t read = ctx->midiRingRead->load(std::memory_order_relaxed);
    const uint32_t write = ctx->midiRingWrite->load(std::memory_order_acquire);
    if (read == write) {
        return false;
    }
    bool delivered = false;
    while (read != write) {
        const AudioMidiEvent ev = ctx->midiRing[read % AudioContext::kMidiQueueCap];
        ++read;
        if (ev.queuedAtMs != 0) {
            const uint64_t now = audiox::healthMonotonicMs();
            if (now >= ev.queuedAtMs) {
                const uint64_t delay = now - ev.queuedAtMs;
                if (delay > ctx->midiPeakQueueMs.load(std::memory_order_relaxed))
                    ctx->midiPeakQueueMs.store(delay, std::memory_order_relaxed);
                ctx->midiTimedNoteOns.fetch_add(1, std::memory_order_release);
            }
        }
        delivered |= dispatchMidiToGraph(rt, ev.status, ev.data0, ev.data1, ev.targetId, true);
    }
    ctx->midiRingRead->store(read, std::memory_order_release);
    return delivered;
}

static bool tryReadPublishedGraph(AudioContext *ctx, AudioGraphState *out, bool includeCurrent) {
    if (!ctx || !out) {
        return false;
    }

    return ctx->routingGraphMailbox.consume(out, includeCurrent);
}

static bool waitForAlsaDeviceReady(AudioContext *ctx, uint64_t timeoutMs) {
    if (!ctx) {
        return false;
    }

    const uint64_t start = monotonicMs();
    uint64_t lastLogMs = 0U;
    uint32_t pollMs = 50U;

    while (true) {
        int rescanRc = ctx->forceRescan();
        {
            std::lock_guard<std::mutex> lock(ctx->devicesMutex);
            if (!ctx->devices.empty()) {
                return true;
            }
        }

        const uint64_t now = monotonicMs();
        if ((now - start) >= timeoutMs) {
            break;
        }

        if (lastLogMs == 0U || (now - lastLogMs) >= 500U) {
            const uint64_t remaining = (timeoutMs > (now - start)) ? (timeoutMs - (now - start)) : 0U;
            printf("[AUDIO] [INFO] waiting for ALSA devices to settle before starting processing thread (%ums remaining)\n",
                   (unsigned)remaining);
            lastLogMs = now;
        }

        if (rescanRc == RET_ERR) {
            break;
        }

        usleep((useconds_t)pollMs * 1000U);
    }

    printf("[AUDIO] [WARN] ALSA device readiness timeout after %ums; continuing with startup without waiting further\n",
           (unsigned)timeoutMs);
    return false;
}

static void configureRealtimeScheduling() {
    sched_param param = {};
    param.sched_priority = 99;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0) {
        printf("[AUDIO] [WARN] failed to set SCHED_FIFO priority 99: %s\n", strerror(rc));
        return;
    }

    int policy = 0;
    sched_param active = {};
    if (pthread_getschedparam(pthread_self(), &policy, &active) == 0) {
        printf("[AUDIO] [INFO] processing thread scheduler policy=%d priority=%d\n",
               policy,
               active.sched_priority);
    }
}

static bool thingIdEquals(const AudioGraphThingInfo &thing, const char *id) {
    return id && thing.id[0] && strcmp(thing.id, id) == 0;
}

static bool thingIdEndsWith(const AudioGraphThingInfo &thing, const char *suffix) {
    if (!suffix || !thing.id[0]) {
        return false;
    }
    size_t idLen = strlen(thing.id);
    size_t suffixLen = strlen(suffix);
    if (suffixLen > idLen) {
        return false;
    }
    return strcmp(thing.id + (idLen - suffixLen), suffix) == 0;
}

static int findThingIndex(const AudioGraphState &graph, const char *id) {
    if (!id || !id[0]) {
        return -1;
    }
    for (uint16_t i = 0; i < graph.thingCount; ++i) {
        if (strcmp(graph.things[i].id, id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool sameThingLayout(const AudioGraphState &a, const AudioGraphState &b) {
    if (a.thingCount != b.thingCount) {
        return false;
    }

    for (uint16_t i = 0; i < a.thingCount; ++i) {
        const AudioGraphThingInfo &ta = a.things[i];
        int j = findThingIndex(b, ta.id);
        if (j < 0) {
            return false;
        }

        const AudioGraphThingInfo &tb = b.things[(uint16_t)j];
        if (ta.inputs != tb.inputs || ta.outputs != tb.outputs) {
            return false;
        }
    }

    return true;
}

static bool compileRoute(RuntimeGraph *rt,
                         const AudioGraphEdgeInfo &edge,
                         RuntimeGraph::CompiledRoute *out) {
    if (!rt || !out) {
        return false;
    }

    int srcIndex = findThingIndex(rt->snapshot, edge.src);
    int dstIndex = findThingIndex(rt->snapshot, edge.dst);
    if (srcIndex < 0 || dstIndex < 0) {
        return false;
    }

    const AudioGraphThingInfo &srcThing = rt->snapshot.things[(uint16_t)srcIndex];
    const AudioGraphThingInfo &dstThing = rt->snapshot.things[(uint16_t)dstIndex];
    if (edge.srcChannel >= srcThing.outputs || edge.dstChannel >= dstThing.inputs) {
        return false;
    }
    if (edge.srcChannel >= kMaxChannelsPerThing || edge.dstChannel >= kMaxChannelsPerThing) {
        return false;
    }

    out->srcNode = (uint16_t)srcIndex;
    out->dstNode = (uint16_t)dstIndex;
    out->srcChannel = edge.srcChannel;
    out->dstChannel = edge.dstChannel;
    return true;
}

static uint16_t classifyNode(AudioContext *ctx, const AudioGraphThingInfo &thing) {
    if (thing.outputs == 0) {
        return NODE_SINK;
    }

    if (ctx) {
        audiox::effects::SlotParams fxParams = {};
        if (ctx->getEffectParams(thing.id, &fxParams) == RET_OK) {
            return NODE_EFFECT;
        }
    }

    if (thing.inputs == 0 ||
        thingIdEquals(thing, "soundboard_out") ||
        thingIdEquals(thing, "usb_gadget_in") ||
        thingIdEndsWith(thing, "_in")) {
        return NODE_SOURCE;
    }

    return NODE_PASS;
}

static void clearRuntimeBuffers(RuntimeGraph *rt) {
    if (!rt) {
        return;
    }

    for (uint16_t node = 0; node < rt->snapshot.thingCount; ++node) {
        const uint8_t outputChannels = std::min<uint8_t>(
            rt->snapshot.things[node].outputs, kMaxChannelsPerThing);
        const bool source = rt->nodeKind[node] == NODE_SOURCE;
        for (uint8_t ch = 0; ch < kMaxChannelsPerThing; ++ch) {
            rt->inputs[node][ch] = rt->silence;
            const bool activeSourceChannel = source && ch < outputChannels;
            rt->outputs[node][ch] = activeSourceChannel ?
                rt->outputStorage[node][ch] : rt->silence;
            rt->inputContributionCount[node][ch] = 0;
            if (activeSourceChannel)
                memset(rt->outputStorage[node][ch], 0, sizeof(rt->outputStorage[node][ch]));
        }
    }
}

static void updateChannelLevels(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return;
    }

    for (uint16_t node = 0; node < rt->snapshot.thingCount; ++node) {
        uint8_t channels = rt->snapshot.things[node].outputs;
        if (channels > kMaxChannelsPerThing) {
            channels = kMaxChannelsPerThing;
        }

        if (channels == 0) {
            channels = rt->snapshot.things[node].inputs;
            if (channels > kMaxChannelsPerThing) {
                channels = kMaxChannelsPerThing;
            }
            for (uint8_t ch = 0; ch < channels; ++ch) {
                float peak = 0.0f;
                for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
                    float sample = fabsf(rt->inputs[node][ch][frame]);
                    if (sample > peak) {
                        peak = sample;
                    }
                }
                rt->channelLevels[node][ch].store(peak, std::memory_order_relaxed);
                ctx->nodeChannelLevels[node][ch].store(peak, std::memory_order_relaxed);
            }
        } else {
            for (uint8_t ch = 0; ch < channels; ++ch) {
                float peak = 0.0f;
                for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
                    float sample = fabsf(rt->outputs[node][ch][frame]);
                    if (sample > peak) {
                        peak = sample;
                    }
                }
                rt->channelLevels[node][ch].store(peak, std::memory_order_relaxed);
                ctx->nodeChannelLevels[node][ch].store(peak, std::memory_order_relaxed);
            }
        }
    }
}

static void captureSpectrum(AudioContext *ctx, RuntimeGraph *rt) {
    const int32_t node = ctx->spectrumNode.load(std::memory_order_relaxed);
    if (node < 0 || node >= rt->snapshot.thingCount) {
        if (ctx->spectrumCaptureNode.load(std::memory_order_relaxed) != -1)
            ctx->spectrumCaptureNode.store(-1, std::memory_order_release);
        return;
    }
    uint32_t write = ctx->spectrumWrite.load(std::memory_order_relaxed);
    if (ctx->spectrumCaptureNode.load(std::memory_order_relaxed) != node) {
        write = 0;
        ctx->spectrumWrite.store(0, std::memory_order_relaxed);
        ctx->spectrumCaptureNode.store(node, std::memory_order_release);
    }
    const auto &thing = rt->snapshot.things[node];
    const bool useOutputs = thing.outputs > 0;
    const uint8_t channels = std::min<uint8_t>(useOutputs ? thing.outputs : thing.inputs, kMaxChannelsPerThing);
    if (!channels) return;
    const float scale = 1.0f / channels;
    for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
        float sum = 0;
        for (uint8_t ch = 0; ch < channels; ++ch)
            sum += useOutputs ? rt->outputs[node][ch][frame] : rt->inputs[node][ch][frame];
        ctx->spectrumRing[(write + frame) % AudioContext::kSpectrumRing].store(sum * scale, std::memory_order_relaxed);
    }
    ctx->spectrumWrite.store(write + BUFFER_FRAMES, std::memory_order_release);
}

static bool nodeBlocksInput(const RuntimeGraph *rt, uint16_t node) {
    const auto &params = rt->effectParamsCache[node];
    return rt->nodeKind[node] == NODE_EFFECT && params.enabled &&
        (params.type == audiox::effects::EFFECT_CUT ||
         (params.type == audiox::effects::EFFECT_GAIN && params.values[0] == 0.0f));
}

static void routeCompiledEdge(AudioContext *ctx,
                              RuntimeGraph *rt,
                              const RuntimeGraph::CompiledRoute &route) {
    const float gain = ctx->nodeGainAtomics[route.srcNode].load(std::memory_order_relaxed);
    const float *src = rt->outputs[route.srcNode][route.srcChannel];
    if (gain == 0.0f || src == rt->silence || nodeBlocksInput(rt, route.dstNode))
        return;
    float *dstStorage = rt->inputStorage[route.dstNode][route.dstChannel];
    float *dst = rt->inputs[route.dstNode][route.dstChannel];
    uint8_t &contribCount = rt->inputContributionCount[route.dstNode][route.dstChannel];

    if (contribCount == 0U) {
        if (gain == 1.0f) {
            rt->inputs[route.dstNode][route.dstChannel] = const_cast<float *>(src);
        } else {
            for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
                dstStorage[frame] = src[frame] * gain;
            }
            rt->inputs[route.dstNode][route.dstChannel] = dstStorage;
        }
        contribCount = 1U;
        return;
    }

    if (dst != dstStorage) {
        memcpy(dstStorage, dst, sizeof(float) * BUFFER_FRAMES);
        dst = dstStorage;
        rt->inputs[route.dstNode][route.dstChannel] = dstStorage;
    }
    if (gain == 1.0f) {
        for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
            dst[frame] += src[frame];
        }
    } else {
        for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
            dst[frame] += src[frame] * gain;
        }
    }
    if (contribCount < 255U) {
        ++contribCount;
    }
}

static bool channelIsSilent(const RuntimeGraph *rt, uint16_t node, uint8_t channel) {
    const float *input = rt->inputs[node][channel];
    if (input == rt->silence) return true;
    for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame)
        if (input[frame] != 0.0f) return false;
    return true;
}

static float activeInstrumentGain(const RuntimeGraph &rt, const char *id,
                                  const audiox::effects::SlotParams &params) {
    if (rt.instrumentGain == 1.0f || !params.enabled || strcmp(rt.activeInstrumentId, id) != 0)
        return 1.0f;
    return audiox::effects::isBuiltinMidiInstrument(params.type) ||
           (params.pluginHost && params.pluginHost->supportsMidi()) ? rt.instrumentGain : 1.0f;
}

static void processNode(AudioContext *ctx, RuntimeGraph *rt, uint16_t nodeIndex) {
    if (!ctx || !rt || nodeIndex >= rt->snapshot.thingCount) {
        return;
    }
    const AudioGraphThingInfo &thing = rt->snapshot.things[nodeIndex];
    const uint8_t inputChannels = std::min<uint8_t>(thing.inputs, kMaxChannelsPerThing);
    const uint8_t outputChannels = std::min<uint8_t>(thing.outputs, kMaxChannelsPerThing);
    const uint8_t channels = std::min(inputChannels, outputChannels);
    if (channels == 0 || outputChannels == 0) {
        return;
    }

    if (rt->nodeKind[nodeIndex] == NODE_EFFECT) {
        const auto &params = rt->effectParamsCache[nodeIndex];
        const bool controlsChanged = rt->processedEffectType[nodeIndex] != params.type ||
            rt->processedEffectEnabled[nodeIndex] != bool(params.enabled);
        if (controlsChanged) {
            for (uint8_t channel = 0; channel < channels; ++channel)
                audiox::effects::prepareSlotAudio(thing.id, channel, params);
            if (!params.enabled && params.pluginHost && rt->processedEffectEnabled[nodeIndex])
                params.pluginHost->reset();
            rt->silentEffectChannels[nodeIndex] = 0;
            rt->processedEffectType[nodeIndex] = params.type;
            rt->processedEffectEnabled[nodeIndex] = params.enabled;
        }
        if (nodeBlocksInput(rt, nodeIndex)) {
            for (uint8_t channel = 0; channel < outputChannels; ++channel)
                rt->outputs[nodeIndex][channel] = rt->silence;
            return;
        }
        if (!params.enabled) {
            for (uint8_t channel = 0; channel < channels; ++channel)
                rt->outputs[nodeIndex][channel] = rt->inputs[nodeIndex][channel];
            for (uint8_t channel = channels; channel < outputChannels; ++channel)
                rt->outputs[nodeIndex][channel] = rt->silence;
            return;
        }
        const float instrumentGain = activeInstrumentGain(*rt, thing.id, params);
        if (audiox::plugin::isPluginType(params.type)) {
            if (params.pluginHost) {
                const float *inputs[kMaxChannelsPerThing]{};
                for (uint8_t channel = 0; channel < channels; ++channel) {
                    inputs[channel] = rt->inputs[nodeIndex][channel];
                    rt->outputs[nodeIndex][channel] = rt->outputStorage[nodeIndex][channel];
                }
                params.pluginHost->process(inputs, rt->outputs[nodeIndex], BUFFER_FRAMES, params.values);
                for (uint8_t channel = 0; channel < channels; ++channel)
                    audiox::graph::scaleInstrumentOutput(rt->outputs[nodeIndex][channel], nullptr,
                                                        BUFFER_FRAMES, instrumentGain);
                rt->effectChannelsProcessed += channels;
            } else {
                for (uint8_t channel = 0; channel < channels; ++channel)
                    rt->outputs[nodeIndex][channel] = rt->inputs[nodeIndex][channel];
            }
            return;
        }
        if (channels >= 2 && audiox::effects::isStereoLinkedType(params.type)) {
            constexpr uint16_t bits = 3;
            if (channelIsSilent(rt, nodeIndex, 0) && channelIsSilent(rt, nodeIndex, 1) &&
                ((params.type != audiox::effects::EFFECT_LOOPER &&
                  (rt->silentEffectChannels[nodeIndex] & bits) == bits) ||
                 !audiox::effects::slotNeedsSilentProcessing(thing.id, 0, params))) {
                rt->outputs[nodeIndex][0] = rt->outputs[nodeIndex][1] = rt->silence;
                rt->silentEffectChannels[nodeIndex] |= bits;
            } else {
                rt->silentEffectChannels[nodeIndex] &= ~bits;
                const float *const in[2] = {rt->inputs[nodeIndex][0], rt->inputs[nodeIndex][1]};
                float *const out[2] = {rt->outputStorage[nodeIndex][0], rt->outputStorage[nodeIndex][1]};
                rt->outputs[nodeIndex][0] = out[0];
                rt->outputs[nodeIndex][1] = out[1];
                audiox::effects::processStereoSlot(thing.id, params, in, out, BUFFER_FRAMES);
                for (uint8_t channel = 0; channel < 2; ++channel)
                    audiox::graph::scaleInstrumentOutput(out[channel], in[channel], BUFFER_FRAMES, instrumentGain);
                rt->effectChannelsProcessed += 2;
            }
            for (uint8_t channel = 2; channel < channels; ++channel)
                rt->outputs[nodeIndex][channel] = rt->inputs[nodeIndex][channel];
            for (uint8_t channel = channels; channel < outputChannels; ++channel)
                rt->outputs[nodeIndex][channel] = rt->silence;
            return;
        }
        for (uint8_t channel = 0; channel < channels; ++channel) {
            const uint16_t bit = 1U << channel;
            if (channelIsSilent(rt, nodeIndex, channel) &&
                ((params.type != audiox::effects::EFFECT_LOOPER &&
                  (rt->silentEffectChannels[nodeIndex] & bit)) ||
                 !audiox::effects::slotNeedsSilentProcessing(thing.id, channel, params))) {
                rt->outputs[nodeIndex][channel] = rt->silence;
                rt->silentEffectChannels[nodeIndex] |= bit;
                continue;
            }
            rt->silentEffectChannels[nodeIndex] &= ~bit;
            rt->outputs[nodeIndex][channel] = rt->outputStorage[nodeIndex][channel];
            audiox::effects::processSlot(thing.id, channel, params,
                                         rt->inputs[nodeIndex][channel],
                                         rt->outputs[nodeIndex][channel], BUFFER_FRAMES);
            audiox::graph::scaleInstrumentOutput(rt->outputs[nodeIndex][channel], rt->inputs[nodeIndex][channel],
                                                BUFFER_FRAMES, instrumentGain);
            ++rt->effectChannelsProcessed;
        }
    } else {
        for (uint8_t channel = 0; channel < channels; ++channel)
            rt->outputs[nodeIndex][channel] = rt->inputs[nodeIndex][channel];
    }
    for (uint8_t channel = channels; channel < outputChannels; ++channel) {
        rt->outputs[nodeIndex][channel] = rt->silence;
    }
}
static void renderCaptureSource(AlsaCaptureStream &stream, float *const *outputs,
                                uint8_t outChannels, float gain) {
    const float fillRatio = static_cast<float>(stream.ring.count()) / kCaptureRingFrames;
    const float srcRatio = adaptiveSrcStep(&stream.src, fillRatio);
    for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
        if (stream.ring.count() == 0) {
            for (uint8_t channel = 0; channel < outChannels; ++channel) {
                const uint8_t sourceChannel = channel < stream.channels ? channel : 0;
                outputs[channel][frame] = stream.ring.lastSample(sourceChannel) * gain;
            }
        } else {
            const uint32_t aFrame = stream.ring.tail();
            const uint32_t bFrame = stream.ring.count() > 1
                ? stream.ring.readFrameIndex(1U) : aFrame;
            for (uint8_t channel = 0; channel < outChannels; ++channel) {
                const uint8_t sourceChannel = channel < stream.channels ? channel : stream.channels - 1U;
                const float a = static_cast<float>(captureRingSample(stream, aFrame, sourceChannel)) / 32768.0f;
                const float b = static_cast<float>(captureRingSample(stream, bFrame, sourceChannel)) / 32768.0f;
                const float sample = a + (b - a) * stream.ring.readFraction();
                outputs[channel][frame] = sample * gain;
                // Retain the unscaled sample so underruns cannot compound host gain.
                stream.ring.setLastSample(sourceChannel, sample);
            }
            stream.ring.consume(srcRatio);
        }
    }
}

static void renderSourceNode(AudioContext *ctx,
                             RuntimeGraph *rt,
                             AlsaCaptureBackend *captureBackend,
                             uint16_t nodeIndex) {
    if (!ctx || !rt || nodeIndex >= rt->snapshot.thingCount) {
        return;
    }

    const AudioGraphThingInfo &thing = rt->snapshot.things[nodeIndex];
    uint8_t outChannels = (thing.outputs > kMaxChannelsPerThing) ? kMaxChannelsPerThing : thing.outputs;
    if (outChannels == 0) {
        return;
    }

    if (rt->btAddress[nodeIndex] != 0) {
        BluetoothInputStream *stream = nullptr;
        for (uint32_t slot = 0; slot < AUDIO_BT_MAX_LINKS; ++slot) {
            if (ctx->bluetoothInputs[slot].peer.load(std::memory_order_acquire) == rt->btAddress[nodeIndex]) {
                stream = &ctx->bluetoothInputs[slot];
                break;
            }
        }
        if (!stream) {
            for (uint8_t channel = 0; channel < outChannels; ++channel) {
                memset(rt->outputs[nodeIndex][channel], 0, BUFFER_FRAMES * sizeof(float));
            }
            return;
        }
        float left[BUFFER_FRAMES];
        float right[BUFFER_FRAMES];
        stream->render(left, right, BUFFER_FRAMES);
        for (uint8_t channel = 0; channel < outChannels; ++channel) {
            memcpy(rt->outputs[nodeIndex][channel], channel == 0 ? left : right, BUFFER_FRAMES * sizeof(float));
        }
        return;
    }

    const int16_t captureIdx = captureBackend ? captureBackend->nodeToStream[nodeIndex] : -1;
    if (captureBackend && captureIdx >= 0 && (uint16_t)captureIdx < captureBackend->count) {
        AlsaCaptureStream &s = captureBackend->streams[(uint16_t)captureIdx];
        const float gain = s.isGadget
            ? ctx->gadgetVolume.captureGain.load(std::memory_order_relaxed) : 1.0f;
        renderCaptureSource(s, rt->outputs[nodeIndex], outChannels, gain);
        return;
    }

    if (thingIdEquals(thing, "soundboard_out")) {
        for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
            float s = 0.0f;

            for (uint32_t voiceIndex = 0; voiceIndex < kMaxSoundboardVoices; ++voiceIndex) {
                RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[voiceIndex];
                if (!voice.active || voice.isMidi) {
                    continue;
                }

                if (voice.slotIndex >= AUDIO_SFX_SLOT_COUNT ||
                    voice.frames == 0U ||
                    voice.sampleRate == 0U ||
                    (voice.channels != 1U && voice.channels != 2U) ||
                    voice.pos >= voice.frames) {
                    stopVoiceCore(ctx, rt, voiceIndex);
                    continue;
                }

                const AudioSfxClipSlot &clip = ctx->sfxSlots[voice.slotIndex];
                if (!clip.loaded || !clip.pcm) {
                    stopVoiceCore(ctx, rt, voiceIndex);
                    continue;
                }
                uint32_t posA = voice.pos;
                uint32_t posB = (posA + 1U < voice.frames) ? (posA + 1U) : posA;
                float a = (float)clip.pcm[posA * voice.channels] / 32768.0f;
                float b = (float)clip.pcm[posB * voice.channels] / 32768.0f;
                s += (a + ((b - a) * voice.frac)) * kSoundboardClipGain;

                float clipStep = audiox::processing::computePlaybackStep(voice.sampleRate,
                                                                         SAMPLE_RATE,
                                                                         voice.pitchRatio);
                voice.frac += clipStep;
                while (voice.frac >= 1.0f && voice.pos < voice.frames) {
                    ++voice.pos;
                    voice.frac -= 1.0f;
                }

                if (voice.pos >= voice.frames) {
                    stopVoiceCore(ctx, rt, voiceIndex);
                }
            }

            if (s > 0.98f) {
                s = 0.98f;
            }
            if (s < -0.98f) {
                s = -0.98f;
            }

            for (uint8_t ch = 0; ch < outChannels; ++ch) {
                rt->outputs[nodeIndex][ch][frame] = s;
            }
        }
        return;
    }

    // Placeholder for live capture sources. They currently produce silence.
    for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
        for (uint8_t ch = 0; ch < outChannels; ++ch) {
            rt->outputs[nodeIndex][ch][frame] = 0.0f;
        }
    }
}

static void buildProcessRouteIndex(RuntimeGraph *rt) {
    if (!rt) {
        return;
    }

    uint16_t nodeCount = rt->snapshot.thingCount;
    if (nodeCount > AUDIO_GRAPH_MAX_THINGS) {
        nodeCount = AUDIO_GRAPH_MAX_THINGS;
    }

    for (uint16_t node = 0; node < nodeCount; ++node) {
        rt->processRouteStart[node] = 0;
        rt->processRouteLen[node] = 0;
    }

    for (uint16_t i = 0; i < rt->processRouteCount; ++i) {
        const RuntimeGraph::CompiledRoute &route = rt->processRoutes[i];
        if (route.srcNode < nodeCount && rt->processRouteLen[route.srcNode] < AUDIO_GRAPH_MAX_EDGES) {
            ++rt->processRouteLen[route.srcNode];
        }
    }

    uint16_t cursor[AUDIO_GRAPH_MAX_THINGS] = {};
    uint16_t offset = 0;
    for (uint16_t node = 0; node < nodeCount; ++node) {
        rt->processRouteStart[node] = offset;
        cursor[node] = offset;
        offset += rt->processRouteLen[node];
    }

    for (uint16_t i = 0; i < rt->processRouteCount; ++i) {
        const RuntimeGraph::CompiledRoute &route = rt->processRoutes[i];
        if (route.srcNode >= nodeCount) {
            continue;
        }
        uint16_t &write = cursor[route.srcNode];
        if (write < AUDIO_GRAPH_MAX_EDGES) {
            rt->processRoutesBySrc[write++] = route;
        }
    }
}

static void publishPlayingSfxSet(AudioContext *ctx, RuntimeGraph *rt) {
    if (!ctx || !rt) {
        return;
    }

    char names[AUDIO_SFX_SLOT_COUNT][MIDI_SFX_PATH_MAX];
    uint32_t count = 0;
    memset(names, 0, sizeof(names));

    for (uint32_t i = 0; i < kMaxSoundboardVoices && count < AUDIO_SFX_SLOT_COUNT; ++i) {
        const RuntimeGraph::SoundboardVoice &voice = rt->soundboardVoices[i];
        if (!voice.active || voice.hold || voice.slotIndex >= AUDIO_SFX_SLOT_COUNT) {
            continue;
        }

        const AudioSfxClipSlot &slot = ctx->sfxSlots[voice.slotIndex];
        if (!slot.loaded || !slot.name[0]) {
            continue;
        }

        bool exists = false;
        for (uint32_t j = 0; j < count; ++j) {
            if (strcmp(names[j], slot.name) == 0) {
                exists = true;
                break;
            }
        }
        if (exists) {
            continue;
        }

        size_t n = strnlen(slot.name, MIDI_SFX_PATH_MAX - 1);
        memcpy(names[count], slot.name, n);
        names[count][n] = '\0';
        ++count;
    }

    bool changed = (count != rt->publishedPlayingCount);
    if (!changed) {
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(rt->publishedPlayingBasenames[i], names[i]) != 0) {
                changed = true;
                break;
            }
        }
    }

    if (!changed) {
        return;
    }

    rt->publishedPlayingCount = count;
    memset(rt->publishedPlayingBasenames, 0, sizeof(rt->publishedPlayingBasenames));
    for (uint32_t i = 0; i < count; ++i) {
        size_t n = strnlen(names[i], MIDI_SFX_PATH_MAX - 1);
        memcpy(rt->publishedPlayingBasenames[i], names[i], n);
        rt->publishedPlayingBasenames[i][n] = '\0';
    }

    {
        std::lock_guard<std::mutex> lock(ctx->sfxPlayingMutex);
        ctx->sfxPlayingCount = count;
        memset(ctx->sfxPlayingBasenames, 0, sizeof(ctx->sfxPlayingBasenames));
        for (uint32_t i = 0; i < count; ++i) {
            size_t n = strnlen(names[i], MIDI_SFX_PATH_MAX - 1);
            memcpy(ctx->sfxPlayingBasenames[i], names[i], n);
            ctx->sfxPlayingBasenames[i][n] = '\0';
        }
    }
    ctx->sfxPlayingSeq.fetch_add(1U, std::memory_order_release);
}

static void rebuildRuntimeGraph(AudioContext *ctx,
                                RuntimeGraph *rt,
                                AlsaCaptureBackend *captureBackend,
                                const AudioGraphState &graph) {
    if (!ctx || !rt || !captureBackend) {
        return;
    }

    rt->sleeping = false;
    rt->idleControlsKnown = false;

    bool topologyChanged =
        (graph.topologyGeneration != rt->snapshot.topologyGeneration) ||
        !sameThingLayout(graph, rt->snapshot);

    rt->snapshot = graph;
    rt->sourceNodeCount = 0;
    rt->processNodeCount = 0;
    rt->sinkNodeCount = 0;
    rt->sourceRouteCount = 0;
    rt->processRouteCount = 0;
    rt->soundboardNodeIndex = -1;
    for (uint16_t i = 0; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
        rt->effectParamsSeq[i] = 0;
        rt->silentEffectChannels[i] = 0;
        rt->processRouteStart[i] = 0;
        rt->processRouteLen[i] = 0;
    }

    if (topologyChanged) {
        closeAllStreams(rt, captureBackend);
        rt->playbackCount = 0;
        // Device changes may have fixed (or replaced) a device that failed to open.
        gPcmRetry.clear();

        for (uint16_t i = 0; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
            rt->nodeToPlaybackStream[i] = -1;
        }
    }

    for (uint16_t i = 0; i < rt->snapshot.thingCount; ++i) {
        rt->nodeKind[i] = classifyNode(ctx, rt->snapshot.things[i]);
        rt->btAddress[i] = bt::parseRouteId(rt->snapshot.things[i].id, nullptr);
        if (thingIdEquals(rt->snapshot.things[i], "soundboard_out")) {
            rt->soundboardNodeIndex = (int16_t)i;
        }
        if (rt->nodeKind[i] == NODE_SOURCE && rt->sourceNodeCount < AUDIO_GRAPH_MAX_THINGS) {
            rt->sourceNodes[rt->sourceNodeCount++] = i;
        }
        if ((rt->nodeKind[i] == NODE_EFFECT || rt->nodeKind[i] == NODE_PASS) &&
            !isRoutingHelperId(rt->snapshot.things[i].id) &&
            rt->processNodeCount < AUDIO_GRAPH_MAX_THINGS) {
            rt->processNodes[rt->processNodeCount++] = i;
        }
        if (rt->nodeKind[i] == NODE_SINK && rt->sinkNodeCount < AUDIO_GRAPH_MAX_THINGS) {
            rt->sinkNodes[rt->sinkNodeCount++] = i;
        }
    }

    if (topologyChanged) {
        for (uint16_t i = 0; i < rt->snapshot.thingCount; ++i) {
            const AudioGraphThingInfo &thing = rt->snapshot.things[i];

            if (rt->nodeKind[i] == NODE_SOURCE) {
                (void)captureBackend->attachSource(ctx, rt, i);
            }

            if (rt->nodeKind[i] == NODE_SINK && rt->playbackCount < kMaxPlaybackStreams) {
                uint32_t card = 0;
                uint32_t device = 0;
                if (resolveThingCardDevice(ctx, thing.id, false, &card, &device)) {
                    RuntimeGraph::AlsaPlaybackStream &s = rt->playback[rt->playbackCount];
                    memset(&s, 0, sizeof(s));
                    s.active = 1;
                    s.pcm = nullptr;
                    s.nodeIndex = i;
                    s.card = card;
                    s.device = device;
                    s.isGadget = isGadgetDevice(ctx, card, device) ? 1U : 0U;
                    s.hatChannels = hatDeviceChannels(ctx, card, device);
                    s.sampleRate = SAMPLE_RATE;
                    s.channels = (thing.inputs == 0) ? 1U : ((thing.inputs > kMaxChannelsPerThing) ? kMaxChannelsPerThing : thing.inputs);
                    if (s.hatChannels) s.channels = s.hatChannels;
                    snprintf(s.path, sizeof(s.path), "hw:%u,%u", (unsigned)card, (unsigned)device);
                    maybeReopenStream(&s, false);
                    rt->nodeToPlaybackStream[i] = (int16_t)rt->playbackCount;
                    ++rt->playbackCount;
                }
            }
        }
    } else {
        for (uint16_t i = 0; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
            rt->nodeToPlaybackStream[i] = -1;
        }
        captureBackend->mapGraphSources(ctx, rt);
        for (uint16_t node = 0; node < rt->snapshot.thingCount; ++node) {
            const AudioGraphThingInfo &thing = rt->snapshot.things[node];
            if (rt->nodeKind[node] == NODE_SINK) {
                uint32_t card = 0;
                uint32_t device = 0;
                if (resolveThingCardDevice(ctx, thing.id, false, &card, &device)) {
                    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
                        RuntimeGraph::AlsaPlaybackStream &s = rt->playback[i];
                        if (s.active && s.card == card && s.device == device) {
                            s.nodeIndex = node;
                            rt->nodeToPlaybackStream[node] = (int16_t)i;
                            break;
                        }
                    }
                }
            }
        }
    }

    for (uint16_t edgeIndex = 0; edgeIndex < rt->snapshot.edgeCount; ++edgeIndex) {
        const AudioGraphEdgeInfo &edge = rt->snapshot.edges[edgeIndex];
        RuntimeGraph::CompiledRoute route = {};
        if (!compileRoute(rt, edge, &route)) {
            continue;
        }

        uint16_t srcKind = rt->nodeKind[route.srcNode];
        if (srcKind == NODE_SOURCE && rt->sourceRouteCount < AUDIO_GRAPH_MAX_EDGES) {
            rt->sourceRoutes[rt->sourceRouteCount++] = route;
        } else if ((srcKind == NODE_EFFECT || srcKind == NODE_PASS) &&
                   rt->processRouteCount < AUDIO_GRAPH_MAX_EDGES) {
            rt->processRoutes[rt->processRouteCount++] = route;
        }
    }

    // Topologically sort processNodes so chained effects are always processed
    // in data-flow order regardless of effect ID / thing-list order.
    {
        const uint16_t n = rt->processNodeCount;
        if (n > 1) {
            uint16_t inDegree[AUDIO_GRAPH_MAX_THINGS] = {};
            for (uint16_t r = 0; r < rt->processRouteCount; ++r) {
                const RuntimeGraph::CompiledRoute &route = rt->processRoutes[r];
                bool srcIsProcess = false;
                bool dstIsProcess = false;
                for (uint16_t i = 0; i < n; ++i) {
                    if (rt->processNodes[i] == route.srcNode) srcIsProcess = true;
                    if (rt->processNodes[i] == route.dstNode) dstIsProcess = true;
                }
                if (srcIsProcess && dstIsProcess) {
                    inDegree[route.dstNode]++;
                }
            }

            uint16_t sorted[AUDIO_GRAPH_MAX_THINGS];
            uint16_t sortedCount = 0;
            bool visited[AUDIO_GRAPH_MAX_THINGS] = {};

            for (uint16_t pass = 0; pass < n; ++pass) {
                int picked = -1;
                for (uint16_t i = 0; i < n; ++i) {
                    uint16_t node = rt->processNodes[i];
                    if (!visited[node] && inDegree[node] == 0) {
                        picked = (int)node;
                        visited[node] = true;
                        break;
                    }
                }
                if (picked < 0) {
                    break;
                }
                sorted[sortedCount++] = (uint16_t)picked;
                for (uint16_t r = 0; r < rt->processRouteCount; ++r) {
                    if (rt->processRoutes[r].srcNode == (uint16_t)picked &&
                        inDegree[rt->processRoutes[r].dstNode] > 0) {
                        --inDegree[rt->processRoutes[r].dstNode];
                    }
                }
            }

            if (sortedCount == n) {
                memcpy(rt->processNodes, sorted, n * sizeof(uint16_t));
            }
        }
    }

    buildProcessRouteIndex(rt);

    clearRuntimeBuffers(rt);
}

static audiox::graph::Schedule nativeSchedule(const RuntimeGraph &rt) {
    static_assert(audiox::graph::kMaxOperations == 2 * AUDIO_GRAPH_MAX_EDGES + AUDIO_GRAPH_MAX_THINGS);
    audiox::graph::Schedule schedule{};
    schedule.generation = rt.snapshot.generation;
    schedule.frames = BUFFER_FRAMES;
    schedule.sampleRate = SAMPLE_RATE;
    schedule.direct = 1;
    const auto addRoute = [&](unsigned index, const RuntimeGraph::CompiledRoute &route) {
        schedule.routes[index] = {route.srcNode, route.dstNode, route.srcChannel, route.dstChannel};
    };
    for (unsigned i = 0; i < rt.sourceRouteCount; ++i) addRoute(i, rt.sourceRoutes[i]);
    for (unsigned i = 0; i < rt.processRouteCount; ++i)
        addRoute(AUDIO_GRAPH_MAX_EDGES + i, rt.processRoutesBySrc[i]);
    for (uint16_t i = 0; i < rt.sourceRouteCount; ++i)
        schedule.operations[schedule.count++] = {audiox::graph::OperationKind::Route, i};
    for (uint16_t i = 0; i < rt.processNodeCount; ++i) {
        const uint16_t node = rt.processNodes[i];
        schedule.operations[schedule.count++] = {audiox::graph::OperationKind::Node, node};
        for (uint16_t r = 0; r < rt.processRouteLen[node]; ++r)
            schedule.operations[schedule.count++] = {audiox::graph::OperationKind::Route,
                static_cast<uint32_t>(AUDIO_GRAPH_MAX_EDGES + rt.processRouteStart[node] + r)};
    }
    return schedule;
}

struct NativeBlockContext {
    AudioContext *context;
    RuntimeGraph *runtime;
};
static void nativeNode(void *opaque, uint32_t index) {
    auto &block = *static_cast<NativeBlockContext *>(opaque);
    processNode(block.context, block.runtime, static_cast<uint16_t>(index));
}

static void prepareNativeBlock(AudioContext *ctx, RuntimeGraph *rt, audiox::graph::Block &block) {
    const bool initialize = rt->nativeBlockGeneration != rt->snapshot.generation;
    rt->nativeBlockGeneration = rt->snapshot.generation;
    block.silence = rt->silence;
    block.processedChannels = &rt->effectChannelsProcessed;
    for (unsigned index = 0; index < rt->snapshot.thingCount; ++index) {
        auto &node = block.nodes[index];
        const auto &thing = rt->snapshot.things[index];
        node.inputs = rt->inputs[index];
        node.outputs = rt->outputs[index];
        node.contributions = rt->inputContributionCount[index];
        node.silentChannels = &rt->silentEffectChannels[index];
        node.gain = ctx->nodeGainAtomics[index].load(std::memory_order_relaxed);
        node.outputChannels = std::min<uint8_t>(thing.outputs, kMaxChannelsPerThing);
        node.channels = std::min<uint8_t>(thing.inputs, node.outputChannels);
        node.effect = rt->nodeKind[index] == NODE_EFFECT;
        if (initialize) {
            for (unsigned channel = 0; channel < kMaxChannelsPerThing; ++channel) {
                node.inputStorage[channel] = rt->inputStorage[index][channel];
                node.outputStorage[channel] = rt->outputStorage[index][channel];
            }
        }
        node.blocked = nodeBlocksInput(rt, index);
    }
    for (unsigned i = 0; i < rt->processNodeCount; ++i) {
        const unsigned index = rt->processNodes[i];
        auto &node = block.nodes[index];
        const auto &thing = rt->snapshot.things[index];
        if (!node.effect || !node.channels) continue;
        const auto &params = rt->effectParamsCache[index];
        node.params = params;
        node.plugin = audiox::plugin::isPluginType(params.type);
        node.instrumentGain = activeInstrumentGain(*rt, thing.id, params);
        const bool changed = rt->processedEffectType[index] != params.type ||
            rt->processedEffectEnabled[index] != bool(params.enabled);
        if (changed) {
            for (unsigned channel = 0; channel < node.channels; ++channel)
                audiox::effects::prepareSlotAudio(thing.id, channel, params);
            if (!params.enabled && params.pluginHost && rt->processedEffectEnabled[index])
                params.pluginHost->reset();
            rt->silentEffectChannels[index] = 0;
            rt->processedEffectType[index] = params.type;
            rt->processedEffectEnabled[index] = params.enabled;
            if (!params.enabled && params.type == audiox::effects::EFFECT_SOUNDFONT)
                audiox::effects::resetSoundFont(params.soundfontState);
        }
        if (node.plugin || !params.enabled || node.blocked) continue;
        audiox::effects::clampSlotParams(&node.params);
        for (unsigned channel = 0; channel < node.channels; ++channel) {
            if (initialize || changed || params.type == audiox::effects::EFFECT_SOUNDFONT ||
                params.type == audiox::effects::EFFECT_LOOPER)
                node.states[channel] = audiox::effects::slotStateFor(thing.id, channel, params);
        }
        if (params.type == audiox::effects::EFFECT_PITCH)
            node.plan = &audiox::effects::getPitchPlan();
    }
}

static bool executeNativeBlock(audiox::graph::NativeGraph &native, AudioContext *ctx, RuntimeGraph *rt) {
    if (!native.ready(rt->snapshot.generation)) {
        audiox::effects::setCompiledDsp(nullptr);
        return false;
    }
    auto &block = rt->nativeBlock;
    prepareNativeBlock(ctx, rt, block);
    NativeBlockContext plugin{ctx, rt};
    block.pluginContext = &plugin;
    block.processPlugin = nativeNode;
    return native.execute(rt->snapshot.generation, &block, nullptr, nullptr,
                          audiox::effects::setCompiledDsp);
}

static uint16_t channelMask(uint8_t channels) {
    return static_cast<uint16_t>((1U << std::min<uint8_t>(channels, kMaxChannelsPerThing)) - 1U);
}

static void buildIdleDemand(RuntimeGraph *rt) {
    uint16_t demandedInputs[AUDIO_GRAPH_MAX_THINGS] = {};
    memset(rt->demandedOutputs, 0, sizeof(rt->demandedOutputs));
    for (uint16_t i = 0; i < rt->sinkNodeCount; ++i) {
        const uint16_t node = rt->sinkNodes[i];
        demandedInputs[node] = channelMask(rt->snapshot.things[node].inputs);
    }

    // A fixed point handles fan-out, channel-specific routes and cycles conservatively.
    bool changed;
    do {
        changed = false;
        const auto propagate = [&](const RuntimeGraph::CompiledRoute &route) {
            if ((demandedInputs[route.dstNode] & (1U << route.dstChannel)) &&
                rt->idleNodeGains[route.srcNode] != 0.0f) {
                const uint16_t previous = rt->demandedOutputs[route.srcNode];
                rt->demandedOutputs[route.srcNode] |= 1U << route.srcChannel;
                changed |= previous != rt->demandedOutputs[route.srcNode];
            }
        };
        for (uint16_t i = 0; i < rt->sourceRouteCount; ++i) propagate(rt->sourceRoutes[i]);
        for (uint16_t i = 0; i < rt->processRouteCount; ++i) propagate(rt->processRoutes[i]);
        for (uint16_t i = 0; i < rt->processNodeCount; ++i) {
            const uint16_t node = rt->processNodes[i];
            const bool blocksInput = nodeBlocksInput(rt, node);
            if (!blocksInput) {
                const uint16_t previous = demandedInputs[node];
                demandedInputs[node] |= rt->demandedOutputs[node] &
                    channelMask(rt->snapshot.things[node].inputs);
                changed |= previous != demandedInputs[node];
            }
        }
    } while (changed);
}

static void wakeAudio(RuntimeGraph *rt, uint64_t nowMs) {
    rt->sleeping = false;
    rt->lastActivityMs = nowMs;
}

static bool updateIdleControls(AudioContext *ctx, RuntimeGraph *rt) {
    const uint32_t effectSeq = ctx->effectStatesSeq.load(std::memory_order_acquire);
    const uint32_t activeInstrumentSeq = ctx->activeInstrumentSeq.load(std::memory_order_acquire);
    const uint32_t tuningSeq = ctx->tuningSeq.load(std::memory_order_acquire);
    const float captureGain = ctx->gadgetVolume.captureGain.load(std::memory_order_relaxed);
    const float playbackGain = ctx->gadgetVolume.playbackGain.load(std::memory_order_relaxed);
    const float instrumentGain = ctx->instrumentVolume.load(std::memory_order_relaxed) / 127.0f;
    bool changed = !rt->idleControlsKnown || effectSeq != rt->idleEffectSeq ||
        activeInstrumentSeq != rt->idleActiveInstrumentSeq ||
        tuningSeq != rt->idleTuningSeq ||
        captureGain != rt->idleCaptureGain || playbackGain != rt->idlePlaybackGain ||
        instrumentGain != rt->instrumentGain;
    rt->instrumentGain = instrumentGain;
    if (!rt->idleControlsKnown || tuningSeq != rt->idleTuningSeq) {
        rt->tuningTable = ctx->getTuningTable();
        rt->idleTuningSeq = tuningSeq;
    }
    if (!rt->idleControlsKnown || activeInstrumentSeq != rt->idleActiveInstrumentSeq) {
        {
            std::lock_guard<std::mutex> lock(ctx->soundSynthsMutex);
            snprintf(rt->activeInstrumentId, sizeof(rt->activeInstrumentId), "%s",
                     ctx->activeInstrumentTarget.c_str());
        }
        rt->samplerSlotIndex = ctx->samplerSlotIndex.load(std::memory_order_acquire);
        rt->samplerRootNote = ctx->samplerRootNote.load(std::memory_order_acquire);
        rt->idleActiveInstrumentSeq = activeInstrumentSeq;
    }
    for (uint16_t node = 0; node < rt->snapshot.thingCount; ++node) {
        const float gain = ctx->nodeGainAtomics[node].load(std::memory_order_relaxed);
        changed |= gain != rt->idleNodeGains[node];
        rt->idleNodeGains[node] = gain;
    }
    for (uint16_t i = 0; i < rt->processNodeCount; ++i) {
        const uint16_t node = rt->processNodes[i];
        if (rt->nodeKind[node] == NODE_EFFECT &&
            (!rt->idleControlsKnown || rt->effectParamsSeq[node] != effectSeq)) {
            auto &params = rt->effectParamsCache[node];
            if (ctx->getEffectParams(rt->snapshot.things[node].id, &params) != RET_OK) {
                params = {};
                params.enabled = 1U;
                params.type = audiox::effects::EFFECT_GAIN;
                audiox::effects::setSlotDefaultsForType(&params, params.type);
            }
            rt->effectParamsSeq[node] = effectSeq;
            rt->silentEffectChannels[node] = 0;
        }
    }
    rt->idleControlsKnown = true;
    ctx->pluginObservedSeq.store(effectSeq, std::memory_order_release);
    rt->idleEffectSeq = effectSeq;
    rt->idleCaptureGain = captureGain;
    rt->idlePlaybackGain = playbackGain;
    if (changed) buildIdleDemand(rt);
    return changed;
}

static bool idleSourcesActive(const RuntimeGraph *rt) {
    for (uint16_t i = 0; i < rt->sourceNodeCount; ++i) {
        const uint16_t node = rt->sourceNodes[i];
        const uint8_t channels = std::min<uint8_t>(rt->snapshot.things[node].outputs, kMaxChannelsPerThing);
        for (uint8_t channel = 0; channel < channels; ++channel) {
            if (!(rt->demandedOutputs[node] & (1U << channel))) continue;
            float peak = 0.0f;
            for (float sample : rt->outputStorage[node][channel]) {
                if (!std::isfinite(sample)) {
                    peak = INFINITY;
                    break;
                }
                peak = std::max(peak, fabsf(sample));
            }
            if (peak > kAudioIdleNoiseFloor) {
                return true;
            }
        }
    }
    return false;
}

static bool idleEffectsPending(const RuntimeGraph *rt) {
    for (uint16_t i = 0; i < rt->processNodeCount; ++i) {
        const uint16_t node = rt->processNodes[i];
        if (rt->nodeKind[node] != NODE_EFFECT) continue;
        const uint8_t channels = std::min<uint8_t>(rt->snapshot.things[node].outputs, kMaxChannelsPerThing);
        for (uint8_t channel = 0; channel < channels; ++channel) {
            if ((rt->demandedOutputs[node] & (1U << channel)) &&
                audiox::effects::slotHasPendingAudio(rt->snapshot.things[node].id, channel,
                                                     rt->effectParamsCache[node], kAudioIdleNoiseFloor)) {
                return true;
            }
        }
    }
    return false;
}

static void beginAudioSleep(RuntimeGraph *rt) {
    // Discard inaudible residuals and muted/disconnected tails, never freeze them for unmute.
    for (uint16_t i = 0; i < rt->processNodeCount; ++i) {
        const uint16_t node = rt->processNodes[i];
        if (rt->nodeKind[node] != NODE_EFFECT) continue;
        if (rt->effectParamsCache[node].pluginHost) rt->effectParamsCache[node].pluginHost->reset();
        const uint8_t channels = std::min<uint8_t>(rt->snapshot.things[node].outputs, kMaxChannelsPerThing);
        for (uint8_t channel = 0; channel < channels; ++channel) {
            audiox::effects::resetSlotAudio(rt->snapshot.things[node].id, channel);
        }
    }
    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
        resetPlaybackSrc(rt->playback[i]);
    }
    rt->sleeping = true;
}

static void processGraphBlock(AudioContext *ctx, RuntimeGraph *rt, AlsaCaptureBackend *captureBackend,
                              uint64_t nowMs = monotonicMs(),
                              audiox::graph::NativeGraph *native = nullptr) {
    if (!ctx || !rt || !captureBackend) {
        return;
    }

    (void)audiox::adaptiveAudioBuffer.tick(nowMs);
    collectPcmOpens(rt, captureBackend);
    const bool triggered = ctx->sfxQueueRead.load(std::memory_order_relaxed) !=
        ctx->sfxQueueWrite.load(std::memory_order_acquire);
    consumeSoundboardTriggers(ctx, rt);
    clearRuntimeBuffers(rt);

    serviceCaptureIo(captureBackend);
    const bool controlsChanged = updateIdleControls(ctx, rt);
    const bool midiTriggered = consumeMidiEvents(ctx, rt);
    const bool midiVoiceTriggered = advanceMidiSoundboardVoices(ctx, rt);
    for (uint16_t i = 0; i < rt->sourceNodeCount; ++i) {
        renderSourceNode(ctx, rt, captureBackend, rt->sourceNodes[i]);
    }

    if (controlsChanged || triggered || midiTriggered || midiVoiceTriggered) {
        wakeAudio(rt, nowMs);
    } else if (idleSourcesActive(rt)) {
        wakeAudio(rt, nowMs);
    } else if (!rt->sleeping && nowMs - rt->lastActivityMs >= kAudioIdleTimeoutMs &&
               !idleEffectsPending(rt)) {
        beginAudioSleep(rt);
    }

    if (rt->sleeping) {
        servicePlaybackIo(ctx, rt);
    } else {
        ++rt->dspBlocksProcessed;
        if (!native || !executeNativeBlock(*native, ctx, rt)) {
            for (uint16_t i = 0; i < rt->sourceRouteCount; ++i) {
                routeCompiledEdge(ctx, rt, rt->sourceRoutes[i]);
            }
            for (uint16_t i = 0; i < rt->processNodeCount; ++i) {
                const uint16_t nodeIndex = rt->processNodes[i];
                processNode(ctx, rt, nodeIndex);
                const uint16_t routeStart = rt->processRouteStart[nodeIndex];
                const uint16_t routeLength = rt->processRouteLen[nodeIndex];
                for (uint16_t routeIndex = 0; routeIndex < routeLength; ++routeIndex) {
                    routeCompiledEdge(ctx, rt, rt->processRoutesBySrc[routeStart + routeIndex]);
                }
            }
        }
        servicePlaybackIo(ctx, rt);
        for (uint16_t i = 0; i < rt->sinkNodeCount; ++i) {
            const uint16_t node = rt->sinkNodes[i];
            const uint8_t channels = std::min<uint8_t>(rt->snapshot.things[node].inputs, kMaxChannelsPerThing);
            for (uint8_t channel = 0; channel < channels; ++channel) {
                for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
                    const float peak = fabsf(rt->inputs[node][channel][frame]);
                    if (!(peak <= kAudioIdleNoiseFloor)) {
                        rt->lastActivityMs = nowMs;
                        break;
                    }
                }
            }
        }
    }

    rt->blocksProcessed++;
    updateChannelLevels(ctx, rt);
    captureSpectrum(ctx, rt);

    publishPlayingSfxSet(ctx, rt);

    bool clipActive = false;
    for (uint32_t i = 0; i < kMaxSoundboardVoices; ++i) {
        if (rt->soundboardVoices[i].active) {
            clipActive = true;
            break;
        }
    }

    if (clipActive && !ctx->sfxIsPlaying.load(std::memory_order_relaxed)) {
        ctx->sfxIsPlaying.store(1, std::memory_order_release);
    }
    if (!clipActive && ctx->sfxIsPlaying.load(std::memory_order_relaxed)) {
        ctx->sfxIsPlaying.store(0, std::memory_order_release);
    }

    uint32_t activeStreams = 0;
    uint32_t largestPeriodFrames = 0;
    uint32_t largestBufferFrames = 0;
    for (uint16_t i = 0; i < captureBackend->count; ++i) {
        const AlsaCaptureStream &stream = captureBackend->streams[i];
        if (!stream.pcm) continue;
        ++activeStreams;
        largestPeriodFrames = std::max(largestPeriodFrames, stream.periodFrames);
        largestBufferFrames = std::max(largestBufferFrames, stream.bufferFrames);
    }
    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
        const RuntimeGraph::AlsaPlaybackStream &stream = rt->playback[i];
        if (!stream.pcm) continue;
        ++activeStreams;
        largestPeriodFrames = std::max(largestPeriodFrames, stream.periodFrames);
        largestBufferFrames = std::max(largestBufferFrames, stream.bufferFrames);
    }
    audiox::adaptiveAudioBuffer.publishObserved(activeStreams, largestPeriodFrames,
                                                 largestBufferFrames);
    uint64_t captureProgress = 0, playbackProgress = 0;
    for (uint16_t i = 0; i < captureBackend->count; ++i) {
        const auto &s = captureBackend->streams[i];
        if (s.hatChannels && s.channels == s.hatChannels && s.pcm && s.sampleRate == 48000 &&
            s.format == SND_PCM_FORMAT_S32_LE && snd_pcm_state(s.pcm) == SND_PCM_STATE_RUNNING)
            captureProgress = s.lastTransferMs;
    }
    for (uint16_t i = 0; i < rt->playbackCount; ++i) {
        const auto &s = rt->playback[i];
        if (s.hatChannels && s.channels == s.hatChannels && s.pcm && s.sampleRate == 48000 &&
            s.format == SND_PCM_FORMAT_S32_LE && snd_pcm_state(s.pcm) == SND_PCM_STATE_RUNNING)
            playbackProgress = s.lastTransferMs;
    }
    const uint64_t oldCapture = ctx->hatCaptureProgressAtMs.exchange(captureProgress, std::memory_order_acq_rel);
    const uint64_t oldPlayback = ctx->hatPlaybackProgressAtMs.exchange(playbackProgress, std::memory_order_acq_rel);
    if ((oldCapture && !captureProgress) || (oldPlayback && !playbackProgress))
        ctx->hatStreamFaultSequence.fetch_add(1, std::memory_order_release);
#if AUDIOX_ENABLE_STRESS_TEST
    audiox::audioStressTest.processAudioBlock();
#endif
}

static void maybeLogStats(RuntimeGraph *rt, const AlsaCaptureBackend *captureBackend) {
    if (!rt || !captureBackend) {
        return;
    }

    uint64_t now = monotonicMs();
    if (now < rt->nextStatsBlock) {
        return;
    }

    rt->nextStatsBlock = now + 1000ULL;

    float peak = 0.0f;
    for (uint16_t i = 0; i < rt->sinkNodeCount; ++i) {
        uint16_t node = rt->sinkNodes[i];
        const AudioGraphThingInfo &thing = rt->snapshot.things[node];
        uint8_t channels = (thing.inputs > kMaxChannelsPerThing) ? kMaxChannelsPerThing : thing.inputs;
        for (uint8_t ch = 0; ch < channels; ++ch) {
            for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame) {
                float a = fabsf(rt->inputs[node][ch][frame]);
                if (a > peak) {
                    peak = a;
                }
            }
        }
    }

    // VERBOSE
    // printf("[AUDIO] [INFO] graph block=%llu generation=%u sink_peak=%.3f\n",
    //        (unsigned long long)rt->blocksProcessed,
    //        (unsigned)rt->snapshot.generation,
    //        peak);

    // VERBOSE
    // for (uint16_t i = 0; i < captureBackend->count; ++i) {
    //     const AlsaCaptureStream &s = captureBackend->streams[i];
    //     printf("[AUDIO] [INFO] capture[%u] ratio=%.5f ring_fill=%u/%u path=%s\n",
    //            (unsigned)i, s.src.ratio, (unsigned)s.ring.count(),
    //            (unsigned)kCaptureRingFrames, s.path);
    // }
    // Offline streams are reported when an open attempt fails (with its retry backoff).
}

static void publishDeviceHealth(AudioContext *ctx, const RuntimeGraph &runtime,
                                const AlsaCaptureBackend &capture, uint64_t now) {
    audiox::DeviceHealthSnapshot snapshot{};
    snapshot.sampledAt = now;
    const auto add = [&](const auto &stream, bool isCapture) {
        if (snapshot.count >= audiox::DeviceHealthSnapshot::kMaxStreams ||
            stream.nodeIndex >= runtime.snapshot.thingCount) return;
        auto &row = snapshot.streams[snapshot.count++];
        memcpy(row.id, runtime.snapshot.things[stream.nodeIndex].id, sizeof(row.id));
        row.id[sizeof(row.id) - 1] = '\0';
        row.capture = isCapture;
        row.active = stream.pcm != nullptr;
        row.rate = row.active ? stream.sampleRate : 0;
        row.period = row.active ? stream.periodFrames : 0;
        row.buffer = row.active ? stream.bufferFrames : 0;
        row.mmap = row.active && stream.mmapAccess;
        row.xruns = stream.xruns;
    };
    for (uint16_t i = 0; i < capture.count; ++i) add(capture.streams[i], true);
    for (uint16_t i = 0; i < runtime.playbackCount; ++i) add(runtime.playback[i], false);
    ctx->deviceHealth.publish(snapshot);
}

static void *audioProcessingThreadMain(void *arg) {
    AudioContext *ctx = reinterpret_cast<AudioContext *>(arg);
    if (!ctx) {
        return nullptr;
    }

    RuntimeGraph runtime = {};
    AlsaCaptureBackend captureBackend = {};
    runtime.holdVoiceIndex = -1;
    runtime.effectParamsSeq[0] = 0;
    for (uint16_t i = 1; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
        runtime.effectParamsSeq[i] = 0;
    }
    uint32_t lastGraphGeneration = 0;
    uint64_t lastHealthAt = 0;
    timespec nextDeadline = monotonicNow();
    addNs(&nextDeadline, blockPeriodNs());

    audiox::graph::NativeGraph native(AUDIOX_GRAPH_COMPILER_PATH, AUDIOX_DSP_BITCODE_DIR);
    // Created before realtime scheduling so the opener thread stays normal priority.
    audiox::PcmOpener pcmOpener(performPcmOpen, discardPcmOpen);
    if (pcmOpener.started()) {
        gPcmOpener = &pcmOpener;
    } else {
        printf("[AUDIO] [WARN] PCM opener thread unavailable; opening devices on the audio thread\n");
    }
    configureRealtimeScheduling();
    while (ctx->processingThreadRun.load(std::memory_order_acquire)) {
        const uint64_t sceneEpoch = ctx->sceneMuteEpoch.load(std::memory_order_acquire);
        AudioGraphState graphSnapshot = runtime.snapshot;
        if (tryReadPublishedGraph(ctx, &graphSnapshot, runtime.snapshot.generation == 0)) {
            if (graphSnapshot.generation != lastGraphGeneration) {
                lastGraphGeneration = graphSnapshot.generation;
                if (lastGraphGeneration > 0) {
                    printf("[AUDIO] [INFO] processing thread observed graph generation %u (%u thing(s), %u edge(s))\n",
                           (unsigned)lastGraphGeneration,
                           (unsigned)graphSnapshot.thingCount,
                           (unsigned)graphSnapshot.edgeCount);
                }
            }
        }

        if (graphSnapshot.generation != runtime.snapshot.generation) {
            rebuildRuntimeGraph(ctx, &runtime, &captureBackend, graphSnapshot);
            ctx->snapshotGainsForGraph(graphSnapshot);
            native.request(nativeSchedule(runtime));
        }

        const uint32_t release = ctx->sceneReleaseGeneration.load(std::memory_order_acquire);
        if (release && runtime.snapshot.generation >= release) {
            ctx->sceneMuted.store(false, std::memory_order_release);
            ctx->sceneReleaseGeneration.store(0, std::memory_order_release);
            ctx->releasedSceneEpoch.store(sceneEpoch, std::memory_order_release);
        }

        if (runtime.snapshot.generation > 0 && runtime.snapshot.thingCount > 0) {
            processGraphBlock(ctx, &runtime, &captureBackend, monotonicMs(), &native);
            maybeLogStats(&runtime, &captureBackend);
        }
        native.ready(runtime.snapshot.generation);
        const auto &compile = native.status();
        ctx->nativeCompileStatus.requestedGeneration.store(
            compile.requestedGeneration.load(std::memory_order_acquire), std::memory_order_release);
        ctx->nativeCompileStatus.readyGeneration.store(
            compile.readyGeneration.load(std::memory_order_acquire), std::memory_order_release);
        const uint32_t failed = compile.failedGeneration.load(std::memory_order_acquire);
        ctx->nativeCompileStatus.error.store(compile.error.load(std::memory_order_relaxed),
                                             std::memory_order_relaxed);
        ctx->nativeCompileStatus.failedGeneration.store(failed, std::memory_order_release);
        ctx->processingGraphGeneration.store(runtime.snapshot.generation, std::memory_order_release);
        ctx->processedSceneEpoch.store(sceneEpoch, std::memory_order_release);
        ctx->processingProgressAtMs.store(monotonicMs(), std::memory_order_release);

        const uint64_t healthAt = monotonicMs();
        if (healthAt - lastHealthAt >= 500) {
            publishDeviceHealth(ctx, runtime, captureBackend, healthAt);
            lastHealthAt = healthAt;
        }
        waitUntilBlockDeadline(&nextDeadline);
    }

    closeAllStreams(&runtime, &captureBackend);
    ctx->hatCaptureProgressAtMs.store(0, std::memory_order_release);
    ctx->hatPlaybackProgressAtMs.store(0, std::memory_order_release);
    gPcmOpener = nullptr;
    publishDeviceHealth(ctx, runtime, captureBackend, monotonicMs());

    return nullptr;
}

} // namespace

int AudioContext::setupThreads() {
    if (processingThreadStarted) {
        return RET_OK;
    }

    const uint64_t alsaReadyTimeoutMs = 2000U;
    (void)waitForAlsaDeviceReady(this, alsaReadyTimeoutMs);

    int initGraphRc = forceRescan();
    if (initGraphRc == RET_ERR) {
        return RET_ERR;
    }

    workerSupervisor = new AudioWorkerSupervisor(*this);
    if (!workerSupervisor->start()) {
        stopAudioWorker();
        return RET_ERR;
    }
    processingThreadRun.store(1, std::memory_order_release);
    processingThreadStarted = 1;
    return initGraphRc;
}

int AudioContext::startProcessingThread() {
    if (processingThreadStarted) return RET_OK;
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        printf("[AUDIO] [WARN] failed to lock process memory: %s\n", strerror(errno));
    }

    processingThreadRun.store(1, std::memory_order_release);
    processingProgressAtMs.store(0, std::memory_order_release);
    if (pthread_create(&processingThread, nullptr, audioProcessingThreadMain, this) != 0) {
        processingThreadRun.store(0, std::memory_order_release);
        return RET_ERR;
    }

    processingThreadStarted = 1;
    return RET_OK;
}
