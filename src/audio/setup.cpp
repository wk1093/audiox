#include "audio/context.hpp"
#include "audio/plugin_registry.hpp"
#include "audio/alsa_pcm.h"
#include "audio/worker.hpp"

#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <stdint.h>
#include <algorithm>
#include <cmath>
#include <vector>

#include "config/context.hpp"
#include "midi/context.hpp"

namespace {

static uint64_t audioMonotonicMs() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void clearSfxSlot(AudioSfxClipSlot *slot) {
    if (!slot) {
        return;
    }
    if (slot->pcm) {
        free(slot->pcm);
        slot->pcm = nullptr;
    }
    slot->loaded = 0;
    slot->isMidi = 0;
    slot->name[0] = '\0';
    slot->frames = 0;
    slot->sampleRate = 0;
    slot->channels = 0;
    slot->sampleCount = 0;
    slot->eventCount = 0;
}

static int loadMidiClipFile(const char *path, const char *name, AudioSfxClipSlot *slot) {
    if (!path || !name || !slot || !name[0]) {
        return RET_ERR;
    }

    clearSfxSlot(slot);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return RET_WARN;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return RET_ERR;
    }
    const long rawSize = ftell(fp);
    if (rawSize <= 0 || static_cast<size_t>(rawSize) > AUDIO_MIDI_CLIP_MAX_BYTES ||
        fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return RET_ERR;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(rawSize));
    if (fread(raw.data(), 1, raw.size(), fp) != raw.size()) {
        fclose(fp);
        return RET_ERR;
    }
    fclose(fp);

    std::vector<AudioMidiClipEvent> events;
    uint32_t durationFrames = 0;
    char err[128]{};
    if (parseStandardMidiFile(raw.data(), raw.size(), SAMPLE_RATE, &events,
                              &durationFrames, err, sizeof(err)) != RET_OK ||
        events.empty() || events.size() > AUDIO_MIDI_CLIP_MAX_EVENTS) {
        if (err[0]) {
            printf("[AUDIO] [WARN] invalid MIDI soundboard %s: %s\n", name, err);
        }
        return RET_ERR;
    }

    const size_t bytesNeeded = events.size() * sizeof(AudioMidiClipEvent);
    int16_t *storage = static_cast<int16_t *>(malloc(bytesNeeded));
    if (!storage) {
        return RET_ERR;
    }
    memcpy(storage, events.data(), bytesNeeded);

    slot->loaded = 1U;
    slot->isMidi = 1U;
    size_t n = strnlen(name, sizeof(slot->name) - 1);
    memcpy(slot->name, name, n);
    slot->name[n] = '\0';
    slot->frames = durationFrames;
    slot->channels = 0U;
    slot->sampleRate = SAMPLE_RATE;
    slot->eventCount = static_cast<uint32_t>(events.size());
    slot->sampleCount = static_cast<uint32_t>(bytesNeeded / sizeof(int16_t));
    slot->pcm = storage;
    return RET_OK;
}

static int loadPcm16WavFile(const char *path, const char *name, AudioSfxClipSlot *slot) {
    if (!path || !name || !slot || !name[0]) {
        return RET_ERR;
    }

    clearSfxSlot(slot);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return RET_WARN;
    }

    uint8_t header[12];
    if (fread(header, 1, sizeof(header), fp) != sizeof(header)) {
        fclose(fp);
        return RET_ERR;
    }

    if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) {
        fclose(fp);
        return RET_ERR;
    }

    uint16_t fmtTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint32_t dataSize = 0;
    long dataOffset = -1;

    while (1) {
        uint8_t chunkHdr[8];
        if (fread(chunkHdr, 1, sizeof(chunkHdr), fp) != sizeof(chunkHdr)) {
            break;
        }
        uint32_t chunkSize = le32(chunkHdr + 4);

        if (memcmp(chunkHdr, "fmt ", 4) == 0) {
            uint8_t fmt[40];
            uint32_t readSize = (chunkSize > sizeof(fmt)) ? sizeof(fmt) : chunkSize;
            if (fread(fmt, 1, readSize, fp) != readSize) {
                fclose(fp);
                return RET_ERR;
            }
            if (chunkSize > readSize) {
                if (fseek(fp, (long)(chunkSize - readSize), SEEK_CUR) != 0) {
                    fclose(fp);
                    return RET_ERR;
                }
            }

            if (readSize >= 16) {
                fmtTag = le16(fmt + 0);
                channels = le16(fmt + 2);
                sampleRate = le32(fmt + 4);
                bitsPerSample = le16(fmt + 14);
            }
        } else if (memcmp(chunkHdr, "data", 4) == 0) {
            dataSize = chunkSize;
            dataOffset = ftell(fp);
            if (fseek(fp, (long)chunkSize, SEEK_CUR) != 0) {
                fclose(fp);
                return RET_ERR;
            }
        } else {
            if (fseek(fp, (long)chunkSize, SEEK_CUR) != 0) {
                fclose(fp);
                return RET_ERR;
            }
        }

        if ((chunkSize & 1U) != 0U) {
            if (fseek(fp, 1, SEEK_CUR) != 0) {
                fclose(fp);
                return RET_ERR;
            }
        }
    }

    if (fmtTag != 1 || (channels != 1 && channels != 2) || bitsPerSample != 16 || sampleRate == 0 || dataOffset < 0 || dataSize == 0) {
        fclose(fp);
        return RET_ERR;
    }

    uint32_t bytesPerFrame = (uint32_t)channels * 2U;
    uint32_t frames = dataSize / bytesPerFrame;
    if (frames > AUDIO_SFX_MAX_FRAMES) {
        frames = AUDIO_SFX_MAX_FRAMES;
    }

    if (fseek(fp, dataOffset, SEEK_SET) != 0) {
        fclose(fp);
        return RET_ERR;
    }

    uint32_t sampleCount = frames * (uint32_t)channels;
    int16_t *pcm = (int16_t *)malloc((size_t)sampleCount * sizeof(int16_t));
    if (!pcm) {
        fclose(fp);
        return RET_ERR;
    }

    if (fread(pcm, sizeof(int16_t), sampleCount, fp) != sampleCount) {
        free(pcm);
        fclose(fp);
        return RET_ERR;
    }

    fclose(fp);

    slot->loaded = 1U;
    size_t n = strnlen(name, sizeof(slot->name) - 1);
    memcpy(slot->name, name, n);
    slot->name[n] = '\0';
    slot->frames = frames;
    slot->channels = (uint8_t)channels;
    slot->sampleRate = sampleRate;
    slot->sampleCount = sampleCount;
    slot->pcm = pcm;
    return RET_OK;
}

static int buildSfxBasename(const char *sfxPath, char *out, size_t outSz) {
    if (!sfxPath || !out || outSz == 0) {
        return RET_ERR;
    }
    if (strncmp(sfxPath, SFX_ROOT_DIR "/", strlen(SFX_ROOT_DIR) + 1) != 0) {
        return RET_ERR;
    }

    const char *slash = strrchr(sfxPath, '/');
    const char *basename = slash ? slash + 1 : sfxPath;
    if (!basename[0]) {
        return RET_ERR;
    }

    size_t n = strnlen(basename, outSz - 1);
    memcpy(out, basename, n);
    out[n] = '\0';
    return RET_OK;
}

static int findLoadedSfxSlot(const AudioContext *ctx, const char *basename) {
    if (!ctx || !basename || !basename[0]) {
        return -1;
    }

    for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
        const AudioSfxClipSlot &slot = ctx->sfxSlots[i];
        if (!slot.loaded || !slot.name[0]) {
            continue;
        }
        if (strcmp(slot.name, basename) == 0) {
            return (int)i;
        }
    }

    return -1;
}

static int enqueueSfxEvent(AudioContext *ctx,
                           uint8_t slotIndex,
                           int holdStart,
                           float pitchRatio,
                           const char *targetId = nullptr,
                           bool followActive = false,
                           uint16_t edo = MIDI_EDO_DEFAULT) {
    if (!ctx || slotIndex >= AUDIO_SFX_SLOT_COUNT) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(ctx->sfxQueueMutex);
    uint32_t write = ctx->sfxQueueWrite.load(std::memory_order_relaxed);
    uint32_t read = ctx->sfxQueueRead.load(std::memory_order_acquire);
    if ((write - read) >= AUDIO_SFX_QUEUE_CAP) {
        ctx->sfxQueueDropped.fetch_add(1U, std::memory_order_relaxed);
        return RET_WARN;
    }

    uint32_t idx = write % AUDIO_SFX_QUEUE_CAP;
    ctx->sfxQueue[idx] = {};
    ctx->sfxQueue[idx].slotIndex = slotIndex;
    ctx->sfxQueue[idx].holdStart = holdStart ? 1U : 0U;
    ctx->sfxQueue[idx].followActive = followActive ? 1U : 0U;
    ctx->sfxQueue[idx].edo = (edo >= MIDI_EDO_MIN && edo <= MIDI_EDO_MAX) ? edo : MIDI_EDO_DEFAULT;
    ctx->sfxQueue[idx].pitchRatio = pitchRatio;
    if (targetId && targetId[0]) {
        const size_t n = strnlen(targetId, sizeof(ctx->sfxQueue[idx].targetId) - 1);
        memcpy(ctx->sfxQueue[idx].targetId, targetId, n);
        ctx->sfxQueue[idx].targetId[n] = '\0';
    }
    ctx->sfxQueueWrite.store(write + 1U, std::memory_order_release);
    return RET_OK;
}

static int queueSfxByPath(AudioContext *ctx, const char *sfxPath, int holdStart, float pitchRatio,
                          bool loadIfMissing = true) {
    if (!ctx || !sfxPath || !sfxPath[0]) {
        return RET_ERR;
    }
    std::lock_guard<std::mutex> lifecycle(ctx->workerStateMutex);

    char basename[MIDI_SFX_PATH_MAX];
    if (buildSfxBasename(sfxPath, basename, sizeof(basename)) != RET_OK) {
        printf("[AUDIO] [WARN] refusing SFX outside %s: %s\n", SFX_ROOT_DIR, sfxPath);
        return RET_ERR;
    }

    int slotIndex = -1;
    uint8_t slotIsMidi = 0;
    {
        std::lock_guard<std::mutex> lock(ctx->sfxBankMutex);
        slotIndex = findLoadedSfxSlot(ctx, basename);
        if (slotIndex >= 0) {
            slotIsMidi = ctx->sfxSlots[slotIndex].isMidi;
            ctx->sfxSlotRefs[(uint32_t)slotIndex].fetch_add(1U, std::memory_order_acq_rel);
        }
    }

    if (slotIndex < 0) {
        if (!loadIfMissing) {
            printf("[AUDIO] [WARN] macro sound is not preloaded: %s\n", basename);
            return RET_ERR;
        }
        int reloadRc = ctx->reloadSfxBank();
        if (reloadRc == RET_ERR) {
            return RET_ERR;
        }
        std::lock_guard<std::mutex> lock(ctx->sfxBankMutex);
        slotIndex = findLoadedSfxSlot(ctx, basename);
        if (slotIndex < 0) {
            printf("[AUDIO] [WARN] SFX not preloaded: %s\n", basename);
            return RET_WARN;
        }
        slotIsMidi = ctx->sfxSlots[slotIndex].isMidi;
        ctx->sfxSlotRefs[(uint32_t)slotIndex].fetch_add(1U, std::memory_order_acq_rel);
    }

    char targetId[64]{};
    bool followActive = false;
    bool useSampler = false;
    uint16_t midiEdo = MIDI_EDO_DEFAULT;
    if (slotIsMidi) {
        if (ctx->app && !ctx->app->featureEnabled(audiox::features::Feature::SoundboardMidiClips)) {
            printf("[AUDIO] [WARN] MIDI clip playback feature is disabled: %s\n", basename);
            ctx->sfxSlotRefs[(uint32_t)slotIndex].fetch_sub(1U, std::memory_order_acq_rel);
            return RET_WARN;
        }
        bool targetEnabled = false;
        if (!ctx->resolveMidiSoundTarget(sfxPath, targetId, sizeof(targetId), &targetEnabled,
                                         &followActive, &useSampler)) {
            printf("[AUDIO] [WARN] MIDI soundboard %s has no synth effect or sampler WAV available\n", basename);
            ctx->sfxSlotRefs[(uint32_t)slotIndex].fetch_sub(1U, std::memory_order_acq_rel);
            return RET_WARN;
        }
        if (!useSampler && targetId[0] && !targetEnabled) {
            (void)ctx->setEffectEnabled(targetId, 1U);
        }
        midiEdo = ctx->resolveMidiSoundEdo(sfxPath);
    }

    {
        std::lock_guard<std::mutex> lock(ctx->sfxNameMutex);
        size_t n = strnlen(basename, sizeof(ctx->sfxLastTriggeredBasename) - 1);
        memcpy(ctx->sfxLastTriggeredBasename, basename, n);
        ctx->sfxLastTriggeredBasename[n] = '\0';
    }
    ctx->sfxTriggerSeq.fetch_add(1U, std::memory_order_release);

    int queueRc = enqueueSfxEvent(ctx, (uint8_t)slotIndex, holdStart, pitchRatio, targetId, followActive, midiEdo);
    if (queueRc != RET_OK) {
        ctx->sfxSlotRefs[(uint32_t)slotIndex].fetch_sub(1U, std::memory_order_acq_rel);
        if (queueRc == RET_WARN) {
            printf("[AUDIO] [WARN] soundboard trigger queue full, dropping %s\n", sfxPath);
            return RET_WARN;
        }
        return RET_ERR;
    }

    return RET_OK;
}

}

AudioContext::AudioContext(Audiox *context) : AudioContext(context, true) {}

AudioContext::AudioContext(Audiox *context, bool initializeState) : app(context) {
    audio_pcm_install_error_handler();

    if (app) {
        app->audio = this;
    }

    processingThread = (pthread_t)0;
    processingThreadStarted = 0;
    processingThreadRun.store(0, std::memory_order_relaxed);

    nextHotplugScanMs = 0;
    nextHandle = 1;
    deviceGeneration = 0;
    pendingSfxHoldStops.store(0, std::memory_order_relaxed);
    pendingSfxStopAll.store(0, std::memory_order_relaxed);
    memset(&sfxSlots, 0, sizeof(sfxSlots));
    for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
        sfxSlotRefs[i].store(0U, std::memory_order_relaxed);
    }
    memset(&sfxQueue, 0, sizeof(sfxQueue));
    sfxQueueWrite.store(0U, std::memory_order_relaxed);
    sfxQueueRead.store(0U, std::memory_order_relaxed);
    sfxQueueDropped.store(0U, std::memory_order_relaxed);
    soundboardMode.store(SOUNDBOARD_MODE_PLAY, std::memory_order_relaxed);
    sfxIsPlaying.store(0, std::memory_order_relaxed);
    sfxTriggerSeq.store(0, std::memory_order_relaxed);
    sfxLastTriggeredBasename[0] = '\0';
    sfxPlayingSeq.store(0, std::memory_order_relaxed);
    sfxPlayingCount = 0;
    memset(&sfxPlayingBasenames, 0, sizeof(sfxPlayingBasenames));
    memset(&routingGraph, 0, sizeof(routingGraph));
    memset(&routingGraphPublished, 0, sizeof(routingGraphPublished));
    effectStatesSeq.store(1U, std::memory_order_relaxed);
    memset(&nodeChannelLevels, 0, sizeof(nodeChannelLevels));

    for (uint32_t i = 0; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
        nodeGainAtomics[i].store(1.0f, std::memory_order_relaxed);
    }
    nextEffectId = 1;
    tuningConfig = audiox::tuning::defaultTuningConfig();
    audiox::tuning::buildTuningTable(tuningConfig, tuningTable);
    if (!initializeState) return;
    std::string pluginError;
    if (!audiox::plugin::loadCatalog(pluginError))
        printf("[PLUGIN] [WARN] %s\n", pluginError.c_str());

    if (app && app->config) {
        ConfigData cfg = app->config->readConfigFile();
        soundboardMode.store(cfg.soundboardMode, std::memory_order_relaxed);
        loadVolumesFromConfig();
        loadEffectsFromConfig();
    }

    int preloadRc = reloadSfxBank();
    if (preloadRc == RET_ERR) {
        printf("[AUDIO] [WARN] failed to preload soundboard bank at startup\n");
    }
}

AudioContext::~AudioContext() {
    stopAudioWorker();
    processingThreadRun.store(0, std::memory_order_release);
    if (processingThreadStarted) {
        pthread_join(processingThread, nullptr);
        processingThreadStarted = 0;
    }

    std::lock_guard<std::mutex> lock(sfxBankMutex);
    for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
        clearSfxSlot(&sfxSlots[i]);
        sfxSlotRefs[i].store(0U, std::memory_order_relaxed);
    }
}

int AudioContext::triggerSfx(const char *sfxPath) {
    return queueSfxByPath(this, sfxPath, 0, 1.0f);
}

int AudioContext::triggerSfxPitch(const char *sfxPath, float pitchRatio) {
    if (!(pitchRatio > 0.0f)) {
        pitchRatio = 1.0f;
    }
    return queueSfxByPath(this, sfxPath, 0, pitchRatio);
}

int AudioContext::triggerPreloadedSfxPitch(const char *basename, float pitchRatio) {
    if (!basename || !basename[0] || strnlen(basename, MIDI_SFX_PATH_MAX) >= MIDI_SFX_PATH_MAX ||
        strchr(basename, '/') || strchr(basename, '\\')) {
        printf("[AUDIO] [WARN] invalid preloaded macro sound basename\n");
        return RET_ERR;
    }
    char path[sizeof(SFX_ROOT_DIR) + MIDI_SFX_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", SFX_ROOT_DIR, basename);
    return queueSfxByPath(this, path, 0, pitchRatio, false);
}

int AudioContext::startHeldSfx(const char *sfxPath) {
    const int rc = queueSfxByPath(this, sfxPath, 1, 1.0f);
    if (rc == RET_OK) heldSfxGeneration.fetch_add(1, std::memory_order_relaxed);
    return rc;
}

int AudioContext::reloadSfxBank() {
    DIR *dir = opendir(SFX_ROOT_DIR);
    if (!dir) {
        return RET_WARN;
    }

    uint8_t seen[AUDIO_SFX_SLOT_COUNT];
    memset(seen, 0, sizeof(seen));
    int rcOverall = RET_OK;

    std::lock_guard<std::mutex> lock(sfxBankMutex);

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }

        size_t len = strlen(name);
        const bool isWav = len >= 5 && strcasecmp(name + (len - 4), ".wav") == 0;
        const bool isMidi = isMidiSoundFilename(name);
        if (!isWav && !isMidi) {
            continue;
        }

        int existing = findLoadedSfxSlot(this, name);
        uint32_t targetSlot = AUDIO_SFX_SLOT_COUNT;
        if (existing >= 0) {
            targetSlot = (uint32_t)existing;
            if (sfxSlotRefs[targetSlot].load(std::memory_order_acquire) > 0U) {
                seen[targetSlot] = 1U;
                continue;
            }
            clearSfxSlot(&sfxSlots[targetSlot]);
        } else {
            for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
                if (!sfxSlots[i].loaded && sfxSlotRefs[i].load(std::memory_order_acquire) == 0U) {
                    targetSlot = i;
                    break;
                }
            }
        }

        if (targetSlot >= AUDIO_SFX_SLOT_COUNT) {
            rcOverall = RET_WARN;
            continue;
        }

        char path[256];
        int pn = snprintf(path, sizeof(path), "%s/%s", SFX_ROOT_DIR, name);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            rcOverall = RET_WARN;
            continue;
        }

        AudioSfxClipSlot loaded = {};
        int loadRc = isMidi ? loadMidiClipFile(path, name, &loaded)
                            : loadPcm16WavFile(path, name, &loaded);
        if (loadRc != RET_OK) {
            clearSfxSlot(&loaded);
            if (loadRc == RET_WARN) {
                rcOverall = RET_WARN;
            } else {
                rcOverall = RET_ERR;
            }
            continue;
        }

        sfxSlots[targetSlot] = loaded;
        ++sfxBankRevision[targetSlot];
        seen[targetSlot] = 1U;
    }

    closedir(dir);

    for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
        if (!sfxSlots[i].loaded) {
            continue;
        }
        if (seen[i]) {
            continue;
        }
        if (sfxSlotRefs[i].load(std::memory_order_acquire) > 0U) {
            continue;
        }
        clearSfxSlot(&sfxSlots[i]);
    }

    int16_t picked = -1;
    std::string selectedName;
    {
        std::lock_guard<std::mutex> synthsLock(soundSynthsMutex);
        selectedName = samplerSelectedName;
    }
    if (!selectedName.empty()) {
        int slot = findLoadedSfxSlot(this, selectedName.c_str());
        if (slot >= 0 && !sfxSlots[slot].isMidi) picked = static_cast<int16_t>(slot);
    }
    if (picked < 0) {
        for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
            if (sfxSlots[i].loaded && !sfxSlots[i].isMidi) {
                picked = static_cast<int16_t>(i);
                break;
            }
        }
    }
    samplerSlotIndex.store(picked, std::memory_order_release);
    activeInstrumentSeq.fetch_add(1U, std::memory_order_release);

    return rcOverall;
}

uint32_t AudioContext::loadedSfxCount() const {
    std::lock_guard<std::mutex> lock(sfxBankMutex);
    uint32_t count = 0;
    for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
        if (sfxSlots[i].loaded) {
            ++count;
        }
    }
    return count;
}

void AudioContext::stopHeldSfx() {
    heldSfxGeneration.fetch_add(1, std::memory_order_relaxed);
    pendingSfxHoldStops.fetch_add(1U, std::memory_order_relaxed);
}

void AudioContext::stopAllSfx() {
    heldSfxGeneration.fetch_add(1, std::memory_order_relaxed);
    pendingSfxStopAll.fetch_add(1U, std::memory_order_relaxed);
}

void AudioContext::syncSoundSynths(const MidiMapData &map) {
    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        soundSynthLinks.clear();
        uint32_t count = map.soundSynthCount;
        if (count > MIDI_SOUND_SYNTHS_MAX) count = MIDI_SOUND_SYNTHS_MAX;
        for (uint32_t i = 0; i < count; ++i) {
            if (map.soundSynths[i].sfxPath[0] && map.soundSynths[i].effectId[0]) {
                soundSynthLinks[map.soundSynths[i].sfxPath] = map.soundSynths[i].effectId;
            }
        }
        soundEdoLinks.clear();
        uint32_t edoCount = map.soundEdoCount;
        if (edoCount > MIDI_SOUND_EDOS_MAX) edoCount = MIDI_SOUND_EDOS_MAX;
        for (uint32_t i = 0; i < edoCount; ++i) {
            if (map.soundEdos[i].sfxPath[0] &&
                map.soundEdos[i].edo >= MIDI_EDO_MIN &&
                map.soundEdos[i].edo <= MIDI_EDO_MAX) {
                soundEdoLinks[map.soundEdos[i].sfxPath] = map.soundEdos[i].edo;
            }
        }
    }
    if (!app || app->featureEnabled(audiox::features::Feature::MidiTuning)) {
        setTuningConfig(map.tuning);
    } else {
        setTuningConfig(audiox::tuning::defaultTuningConfig());
    }
}

void AudioContext::setTuningConfig(const audiox::tuning::TuningConfig &cfg, uint32_t explicitSeq) {
    audiox::tuning::TuningConfig normalized = cfg;
    audiox::tuning::normalizeTuningConfig(normalized);
    audiox::tuning::TuningTable table{};
    audiox::tuning::buildTuningTable(normalized, table);
    {
        std::lock_guard<std::mutex> lock(tuningMutex);
        tuningConfig = normalized;
        tuningTable = table;
    }
    if (explicitSeq != 0U) {
        tuningSeq.store(explicitSeq, std::memory_order_release);
    } else {
        tuningSeq.fetch_add(1U, std::memory_order_release);
    }
}

audiox::tuning::TuningConfig AudioContext::getTuningConfig() const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningConfig;
}

audiox::tuning::TuningTable AudioContext::getTuningTable() const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningTable;
}

float AudioContext::notePitchRatio(uint8_t note, uint8_t rootNote) const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningTable.pitchRatio(note, rootNote);
}

void AudioContext::setActiveInstrumentTarget(const char *effectId) {
    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        activeInstrumentTarget = (effectId && effectId[0]) ? effectId : "";
    }
    activeInstrumentSeq.fetch_add(1U, std::memory_order_release);
}

void AudioContext::setSamplerSelection(const char *sfxBasename, uint8_t rootNote) {
    const char *raw = (sfxBasename && sfxBasename[0]) ? sfxBasename : "";
    if (strncmp(raw, SFX_ROOT_DIR "/", strlen(SFX_ROOT_DIR) + 1) == 0) {
        raw += strlen(SFX_ROOT_DIR) + 1;
    } else if (const char *slash = strrchr(raw, '/')) {
        raw = slash + 1;
    }
    {
        std::lock_guard<std::mutex> bankLock(sfxBankMutex);
        {
            std::lock_guard<std::mutex> synthsLock(soundSynthsMutex);
            samplerSelectedName = raw;
        }
        int16_t picked = -1;
        if (raw[0]) {
            int slot = findLoadedSfxSlot(this, raw);
            if (slot >= 0 && !sfxSlots[slot].isMidi) picked = static_cast<int16_t>(slot);
        }
        if (picked < 0) {
            for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
                if (sfxSlots[i].loaded && !sfxSlots[i].isMidi) {
                    picked = static_cast<int16_t>(i);
                    break;
                }
            }
        }
        samplerSlotIndex.store(picked, std::memory_order_release);
    }
    samplerRootNote.store(rootNote, std::memory_order_release);
    activeInstrumentSeq.fetch_add(1U, std::memory_order_release);
}

bool AudioContext::resolveMidiSoundTarget(const char *sfxPath,
                                          char *outEffectId,
                                          size_t outSz,
                                          bool *outEnabled,
                                          bool *outFollowActive,
                                          bool *outUseSampler) const {
    if (outEffectId && outSz > 0) outEffectId[0] = '\0';
    if (outEnabled) *outEnabled = false;
    if (outFollowActive) *outFollowActive = false;
    if (outUseSampler) *outUseSampler = false;
    if (!sfxPath || !sfxPath[0]) return false;

    const char *base = sfxPath;
    if (strncmp(sfxPath, SFX_ROOT_DIR "/", strlen(SFX_ROOT_DIR) + 1) == 0) {
        base = sfxPath + strlen(SFX_ROOT_DIR) + 1;
    } else if (const char *slash = strrchr(sfxPath, '/')) {
        base = slash + 1;
    }
    if (!base[0]) return false;

    std::string effectId;
    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        auto it = soundSynthLinks.find(base);
        if (it != soundSynthLinks.end()) effectId = it->second;
    }
    if (effectId.empty() && app && app->config) {
        const MidiMapData map = app->config->readMidiMapFile();
        uint32_t count = map.soundSynthCount;
        if (count > MIDI_SOUND_SYNTHS_MAX) count = MIDI_SOUND_SYNTHS_MAX;
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(map.soundSynths[i].sfxPath, base) == 0 && map.soundSynths[i].effectId[0]) {
                effectId = map.soundSynths[i].effectId;
                break;
            }
        }
    }

    if (!effectId.empty()) {
        audiox::effects::SlotParams params = {};
        if (getEffectParams(effectId.c_str(), &params) != RET_OK ||
            !audiox::effects::isMidiCapableSlot(params) || params.type == audiox::effects::EFFECT_LOOPER) {
            return false;
        }
        if (outEffectId && outSz > 0) snprintf(outEffectId, outSz, "%s", effectId.c_str());
        if (outEnabled) *outEnabled = params.enabled != 0U;
        return true;
    }

    if (outFollowActive) *outFollowActive = true;

    std::string active;
    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        active = activeInstrumentTarget;
    }
    if (active.empty() && app && app->midi && app->midi->activeInstrumentId[0]) {
        active = app->midi->activeInstrumentId;
    }
    if (!active.empty()) {
        audiox::effects::SlotParams params = {};
        if (getEffectParams(active.c_str(), &params) == RET_OK &&
            audiox::effects::isMidiCapableSlot(params) && params.type != audiox::effects::EFFECT_LOOPER) {
            if (outEffectId && outSz > 0) snprintf(outEffectId, outSz, "%s", active.c_str());
            if (outEnabled) *outEnabled = params.enabled != 0U;
            return true;
        }
    }

    if (samplerSlotIndex.load(std::memory_order_acquire) >= 0) {
        if (outUseSampler) *outUseSampler = true;
        return true;
    }
    return false;
}

uint16_t AudioContext::resolveMidiSoundEdo(const char *sfxPath) const {
    if (!sfxPath || !sfxPath[0]) return MIDI_EDO_DEFAULT;
    const char *base = sfxPath;
    if (strncmp(sfxPath, SFX_ROOT_DIR "/", strlen(SFX_ROOT_DIR) + 1) == 0) {
        base = sfxPath + strlen(SFX_ROOT_DIR) + 1;
    } else if (const char *slash = strrchr(sfxPath, '/')) {
        base = slash + 1;
    }
    if (!base[0]) return MIDI_EDO_DEFAULT;

    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        auto it = soundEdoLinks.find(base);
        if (it != soundEdoLinks.end() &&
            it->second >= MIDI_EDO_MIN &&
            it->second <= MIDI_EDO_MAX) {
            return it->second;
        }
    }
    if (app && app->config) {
        const MidiMapData map = app->config->readMidiMapFile();
        uint32_t count = map.soundEdoCount;
        if (count > MIDI_SOUND_EDOS_MAX) count = MIDI_SOUND_EDOS_MAX;
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(map.soundEdos[i].sfxPath, base) == 0 &&
                map.soundEdos[i].edo >= MIDI_EDO_MIN &&
                map.soundEdos[i].edo <= MIDI_EDO_MAX) {
                return map.soundEdos[i].edo;
            }
        }
    }
    return MIDI_EDO_DEFAULT;
}

void AudioContext::setSoundboardMode(uint8_t mode) {
    uint8_t normalized = (mode == SOUNDBOARD_MODE_HOLD) ? SOUNDBOARD_MODE_HOLD : SOUNDBOARD_MODE_PLAY;
    soundboardMode.store(normalized, std::memory_order_release);
}

uint8_t AudioContext::getSoundboardMode() const {
    return soundboardMode.load(std::memory_order_acquire);
}

void AudioContext::poll() {
    pollPlugins();
    uint64_t now = audioMonotonicMs();
    if (now >= nextHotplugScanMs) {
        nextHotplugScanMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
        const int scanRc = rescanDevices();
        bool topologyChanged = false;
        {
            std::lock_guard<std::mutex> lock(routingGraphMutex);
            topologyChanged = routingGraph.topologyGeneration != deviceGeneration.load(std::memory_order_acquire);
        }
        if (scanRc != RET_ERR && topologyChanged && reloadRoutingGraph() == RET_ERR) {
            printf("[AUDIO] [WARN] graph refresh after device hotplug failed; retrying next scan\n");
        }
    }
    int card = -1;
    unsigned device = 0;
    {
        std::lock_guard<std::mutex> lock(devicesMutex);
        for (const auto &entry : devices) {
            if (entry.second.isGadget) {
                card = static_cast<int>(entry.second.cardIndex);
                device = entry.second.deviceIndex;
                break;
            }
        }
    }
    gadgetVolume.poll(card, device, now);
}

int AudioContext::forceRescan() {
    nextHotplugScanMs = 0;
    int rc = rescanDevices();
    int graphRc = reloadRoutingGraph();
    if (rc == RET_ERR || graphRc == RET_ERR) {
        return RET_ERR;
    }
    if (rc == RET_WARN || graphRc == RET_WARN) {
        return RET_WARN;
    }
    return RET_OK;
}

float AudioContext::getChannelLevel(AudioHandle handle, int channelIndex, bool isCapture) const {
    std::lock_guard<std::mutex> lock(devicesMutex);
    
    auto it = devices.find(handle);
    if (it == devices.end()) {
        return 0.0f;
    }
    
    const AudioDeviceInfo &info = it->second;
    
    char thingId[64];
    if (isCapture) {
        if (info.stableCardId[0]) {
            snprintf(thingId, sizeof(thingId), "alsa_%s_dev%u_in",
                     info.stableCardId, (unsigned)info.deviceIndex);
        } else {
            snprintf(thingId, sizeof(thingId), "alsa_card%u_dev%u_in",
                     (unsigned)info.cardIndex, (unsigned)info.deviceIndex);
        }
    } else {
        if (info.stableCardId[0]) {
            snprintf(thingId, sizeof(thingId), "alsa_%s_dev%u_out",
                     info.stableCardId, (unsigned)info.deviceIndex);
        } else {
            snprintf(thingId, sizeof(thingId), "alsa_card%u_dev%u_out",
                     (unsigned)info.cardIndex, (unsigned)info.deviceIndex);
        }
    }
    
    std::lock_guard<std::mutex> graphLock(routingGraphMutex);
    
    for (uint16_t i = 0; i < routingGraphPublished.thingCount; ++i) {
        if (strcmp(routingGraphPublished.things[i].id, thingId) == 0) {
            if (channelIndex >= 0 && channelIndex < 16) {
                return nodeChannelLevels[i][channelIndex].load(std::memory_order_relaxed);
            }
            break;
        }
    }
    
    return 0.0f;
}

float AudioContext::getGraphThingChannelLevel(const char *thingId, int channelIndex) const {
    if (!thingId || channelIndex < 0 || channelIndex >= 16) {
        return 0.0f;
    }
    std::lock_guard<std::mutex> graphLock(routingGraphMutex);
    for (uint16_t i = 0; i < routingGraphPublished.thingCount; ++i) {
        if (strcmp(routingGraphPublished.things[i].id, thingId) == 0) {
            return nodeChannelLevels[i][channelIndex].load(std::memory_order_relaxed);
        }
    }
    return 0.0f;
}

void AudioContext::loadVolumesFromConfig() {
    if (!app || !app->config) {
        return;
    }

    VolumeEntry entries[VOLUME_ENTRIES_MAX];
    uint32_t count = 0;
    int rc = app->config->readVolumesFile(entries, &count, VOLUME_ENTRIES_MAX);
    if (rc == RET_ERR) {
        return;
    }

    std::lock_guard<std::mutex> lock(gainsMutex);
    for (uint32_t i = 0; i < count; ++i) {
        if (entries[i].thingId[0]) {
            thingGains[entries[i].thingId] = entries[i].gain;
        }
    }
}

void AudioContext::setThingGain(const char *thingId, float gain) {
    if (!thingId || !thingId[0]) {
        return;
    }
    if (!std::isfinite(gain)) {
        printf("[AUDIO] [WARN] rejected non-finite gain for %s\n", thingId);
        return;
    }
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 2.0f) gain = 2.0f;

    {
        std::lock_guard<std::mutex> lock(gainsMutex);
        thingGains[thingId] = gain;
    }

    // Update the atomic for the node's current index so the change takes effect immediately.
    std::lock_guard<std::mutex> graphLock(routingGraphMutex);
    for (uint16_t i = 0; i < routingGraphPublished.thingCount; ++i) {
        if (strcmp(routingGraphPublished.things[i].id, thingId) == 0) {
            nodeGainAtomics[i].store(gain, std::memory_order_relaxed);
            break;
        }
    }
}

float AudioContext::getThingGain(const char *thingId) const {
    if (!thingId || !thingId[0]) {
        return 1.0f;
    }
    std::lock_guard<std::mutex> lock(gainsMutex);
    auto it = thingGains.find(thingId);
    if (it != thingGains.end()) {
        return it->second;
    }
    return 1.0f;
}

void AudioContext::snapshotGainsForGraph(const AudioGraphState &graph) {
    // Reset all to 1.0, then apply known gains indexed by the new snapshot.
    for (uint32_t i = 0; i < AUDIO_GRAPH_MAX_THINGS; ++i) {
        nodeGainAtomics[i].store(1.0f, std::memory_order_relaxed);
    }

    std::lock_guard<std::mutex> lock(gainsMutex);
    for (uint16_t i = 0; i < graph.thingCount; ++i) {
        auto it = thingGains.find(graph.things[i].id);
        if (it != thingGains.end()) {
            nodeGainAtomics[i].store(it->second, std::memory_order_relaxed);
        }
    }
}

void AudioContext::loadEffectsFromConfig() {
    if (!app || !app->config) {
        return;
    }

    MidiMapData data = app->config->readMidiMapFile();

    std::unordered_map<std::string, audiox::effects::SlotParams> states;
    std::unordered_map<std::string, std::unique_ptr<audiox::plugin::PluginHost>> hosts;
    std::unordered_map<std::string, std::shared_ptr<audiox::effects::SoundFontState>> fonts;

    uint32_t maxId = 0;
    uint32_t count = data.effectStateCount;
    if (count > MIDI_EFFECT_STATES_MAX) {
        count = MIDI_EFFECT_STATES_MAX;
    }

    for (uint32_t i = 0; i < count; ++i) {
        const MidiEffectState &cfg = data.effectStates[i];
        if (!cfg.effectId[0]) {
            continue;
        }

        audiox::effects::SlotParams params = {};
        params.enabled = cfg.enabled ? 1U : 0U;
        params.type = audiox::effects::effectTypeFromString(cfg.type);
        params.midiHook = cfg.hasMidiHook
            ? cfg.midiHook
            : audiox::effects::defaultMidiHookForType(params.type);
        audiox::effects::setSlotDefaultsForType(&params, params.type);
        (void)audiox::effects::setSlotParamValue(&params, "gain", cfg.gain);
        (void)audiox::effects::setSlotParamValue(&params, "drive", cfg.drive);
        (void)audiox::effects::setSlotParamValue(&params, "clip", cfg.clip);
        (void)audiox::effects::setSlotParamValue(&params, "output", cfg.output);
        audiox::effects::clampSlotParams(&params);

        if (audiox::plugin::isPluginType(params.type)) {
            auto host = preparePlugin(cfg.effectId, params.type);
            params.pluginHost = host.get();
            if (host) hosts[cfg.effectId] = std::move(host);
        }
        if (params.type == audiox::effects::EFFECT_SOUNDFONT && cfg.soundfont[0]) {
            std::string error;
            auto font = audiox::effects::loadSoundFont(cfg.soundfont, error);
            snprintf(params.soundfont, sizeof(params.soundfont), "%s", cfg.soundfont);
            params.soundfontState = font.get();
            if (font) fonts[cfg.effectId] = std::move(font);
            else printf("[SOUNDFONT] [WARN] Effect %s: %s\n", cfg.effectId, error.c_str());
        }
        states[cfg.effectId] = params;

        unsigned parsedId = 0;
        if (sscanf(cfg.effectId, "fx_%u", &parsedId) == 1 && parsedId > maxId) {
            maxId = parsedId;
        }
    }

    uint32_t paramCount = data.effectParamCount;
    if (paramCount > MIDI_EFFECT_PARAMS_MAX) {
        paramCount = MIDI_EFFECT_PARAMS_MAX;
    }
    for (uint32_t i = 0; i < paramCount; ++i) {
        const MidiEffectParam &cfg = data.effectParams[i];
        if (!cfg.effectId[0] || !cfg.param[0]) {
            continue;
        }
        auto it = states.find(cfg.effectId);
        if (it == states.end()) {
            continue;
        }
        (void)audiox::effects::setSlotParamValue(&it->second, cfg.param, cfg.value);
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    while (!pluginHosts.empty()) retirePlugin(pluginHosts.begin()->first.c_str());
    while (!soundfontHosts.empty()) retirePlugin(soundfontHosts.begin()->first.c_str());
    effectStates.swap(states);
    pluginHosts.swap(hosts);
    soundfontHosts.swap(fonts);
    pluginFaultReported.clear();
    nextEffectId = maxId + 1U;
    if (nextEffectId == 0) {
        nextEffectId = 1;
    }

    syncSoundSynths(data);
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
}

int AudioContext::listEffects(AudioEffectSlotState *out, size_t cap) const {
    if (!out || cap == 0) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    std::vector<std::string> ids;
    ids.reserve(effectStates.size());
    for (const auto &it : effectStates) {
        ids.push_back(it.first);
    }
    std::sort(ids.begin(), ids.end());

    size_t i = 0;
    for (const std::string &id : ids) {
        if (i >= cap) {
            break;
        }
        auto it = effectStates.find(id);
        if (it == effectStates.end()) {
            continue;
        }
        snprintf(out[i].thingId, sizeof(out[i].thingId), "%s", it->first.c_str());
        out[i].enabled = it->second.enabled;
        out[i].type = it->second.type;

        const audiox::effects::EffectTypeSpec *spec = audiox::effects::effectTypeSpecFor(it->second.type);
        uint8_t paramCount = spec ? spec->paramCount : 0;
        if (paramCount > audiox::effects::EFFECT_PARAM_MAX) {
            paramCount = audiox::effects::EFFECT_PARAM_MAX;
        }
        out[i].paramCount = paramCount;

        for (uint8_t p = 0; p < audiox::effects::EFFECT_PARAM_MAX; ++p) {
            out[i].paramNames[p][0] = '\0';
            out[i].paramValues[p] = 0.0f;
        }
        for (uint8_t p = 0; p < paramCount; ++p) {
            snprintf(out[i].paramNames[p], sizeof(out[i].paramNames[p]), "%s", spec->params[p].name);
            out[i].paramValues[p] = it->second.values[p];
        }
        ++i;
    }
    return (int)i;
}

int AudioContext::getEffectParams(const char *thingId, audiox::effects::SlotParams *out) const {
    if (!thingId || !thingId[0] || !out) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    *out = it->second;
    audiox::effects::clampSlotParams(out);
    return RET_OK;
}

int AudioContext::setEffectType(const char *thingId, uint8_t type) {
    if (!thingId || !thingId[0]) {
        return RET_ERR;
    }

    audiox::effects::SlotParams params{};
    if (getEffectParams(thingId, &params) != RET_OK) return RET_ERR;
    if (!audiox::effects::isBuiltinEffectType(type) && !audiox::plugin::available(type)) {
        return RET_ERR;
    }
    const uint8_t previousType = params.type;
    params.type = type;
    params.midiHook = audiox::effects::defaultMidiHookForType(type);
    params.pluginHost = nullptr;
    params.soundfontState = nullptr;
    params.looperState = nullptr;
    params.soundfont[0] = '\0';
    audiox::effects::setSlotDefaultsForType(&params, type);
    std::unique_ptr<audiox::plugin::PluginHost> host;
    if (audiox::plugin::isPluginType(type)) {
        host = preparePlugin(thingId, type);
        if (!host) return RET_ERR;
    }
    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end() || it->second.type != previousType) return RET_ERR;
    params.enabled = it->second.enabled;
    attachPlugin(thingId, params, std::move(host));
    it->second = params;
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::setEffectSoundFont(const char *thingId, const char *name, int preset, std::string &error) {
    audiox::effects::SlotParams params{};
    if (getEffectParams(thingId, &params) != RET_OK || params.type != audiox::effects::EFFECT_SOUNDFONT) {
        error = "SoundFont effect not found";
        return RET_ERR;
    }
    auto font = audiox::effects::loadSoundFont(name, error);
    if (!font) return RET_ERR;
    std::vector<audiox::effects::SoundFontPreset> presets;
    if (!audiox::effects::soundFontPresets(name, presets, error)) return RET_ERR;
    if (preset < 0 || size_t(preset) >= presets.size()) {
        error = "SoundFont preset does not exist";
        return RET_ERR;
    }
    std::lock_guard<std::mutex> lock(effectsMutex);
    auto found = effectStates.find(thingId);
    if (found == effectStates.end() || found->second.type != audiox::effects::EFFECT_SOUNDFONT) {
        error = "SoundFont effect changed while loading";
        return RET_ERR;
    }
    retirePlugin(thingId);
    auto &updated = found->second;
    snprintf(updated.soundfont, sizeof(updated.soundfont), "%s", name);
    updated.soundfontState = font.get();
    updated.values[1] = float(preset);
    soundfontHosts[thingId] = std::move(font);
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::setEffectEnabled(const char *thingId, uint8_t enabled) {
    if (!thingId || !thingId[0]) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    it->second.enabled = enabled ? 1U : 0U;
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::toggleEffectEnabled(const char *thingId) {
    if (!thingId || !thingId[0]) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    it->second.enabled = it->second.enabled ? 0U : 1U;
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::persistEffectBypass(const char *effectId) {
    if (!effectId || !effectId[0] || !app || !app->config) {
        return RET_ERR;
    }

    audiox::effects::SlotParams params = {};
    if (getEffectParams(effectId, &params) != RET_OK) {
        return RET_ERR;
    }

    MidiMapData map = app->config->readMidiMapFile();
    uint32_t count = map.effectStateCount;
    if (count > MIDI_EFFECT_STATES_MAX) {
        count = MIDI_EFFECT_STATES_MAX;
    }

    int idx = -1;
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(map.effectStates[i].effectId, effectId) == 0) {
            idx = (int)i;
            break;
        }
    }

    if (idx < 0) {
        if (count >= MIDI_EFFECT_STATES_MAX) {
            return RET_WARN;
        }
        idx = (int)count;
        MidiEffectState &s = map.effectStates[idx];
        memset(&s, 0, sizeof(s));
        size_t n = strnlen(effectId, sizeof(s.effectId) - 1);
        memcpy(s.effectId, effectId, n);
        s.effectId[n] = '\0';
        const char *typeStr = audiox::effects::effectTypeToString(params.type);
        n = strnlen(typeStr, sizeof(s.type) - 1);
        memcpy(s.type, typeStr, n);
        s.type[n] = '\0';
        float v = 0.0f;
        s.gain   = (audiox::effects::getSlotParamValue(params, "gain",   &v) == RET_OK) ? v : 1.0f;
        s.drive  = (audiox::effects::getSlotParamValue(params, "drive",  &v) == RET_OK) ? v : 1.0f;
        s.clip   = (audiox::effects::getSlotParamValue(params, "clip",   &v) == RET_OK) ? v : 1.0f;
        s.output = (audiox::effects::getSlotParamValue(params, "output", &v) == RET_OK) ? v : 1.0f;
        map.effectStateCount = count + 1U;
    }

    map.effectStates[(uint32_t)idx].enabled = params.enabled ? 1U : 0U;
    return app->config->writeMidiMapFile(&map);
}

int AudioContext::setEffectMidiHook(const char *thingId, uint8_t midiHook) {
    if (!thingId || !thingId[0] || midiHook > audiox::effects::MIDI_HOOK_CONTROLLER) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    if (it->second.type == audiox::effects::EFFECT_LOOPER &&
        midiHook == audiox::effects::MIDI_HOOK_INSTRUMENT) {
        printf("[LOOPER] [WARN] looper cannot be selected as a MIDI instrument\n");
        return RET_ERR;
    }
    it->second.midiHook = midiHook;
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::sendMidiToEffect(const char *effectId, uint8_t status, uint8_t data0, uint8_t data1, uint8_t channel) {
    const uint64_t queuedAtMs = midiTimingEnabled && (status & 0xf0u) == 0x90u && data1 != 0
        ? audiox::healthMonotonicMs() : 0;
    std::lock_guard<std::mutex> lock(midiQueueMutex);
    const uint32_t write = midiRingWrite->load(std::memory_order_relaxed);
    const uint32_t read = midiRingRead->load(std::memory_order_acquire);
    if ((write - read) >= kMidiQueueCap) {
        midiQueueDropped.fetch_add(1U, std::memory_order_relaxed);
        return RET_WARN;
    }
    AudioMidiEvent &ev = midiRing[write % kMidiQueueCap];
    ev = {};
    ev.status = status;
    ev.data0 = data0;
    ev.data1 = data1;
    ev.channel = channel;
    ev.queuedAtMs = queuedAtMs;
    if (effectId && effectId[0]) {
        const size_t n = strnlen(effectId, sizeof(ev.targetId) - 1);
        memcpy(ev.targetId, effectId, n);
        ev.targetId[n] = '\0';
    }
    midiRingWrite->store(write + 1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::setEffectParam(const char *thingId, const char *paramName, float value) {
    if (!thingId || !thingId[0] || !paramName || !paramName[0]) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }

    int rc = audiox::effects::setSlotParamValue(&it->second, paramName, value);
    if (rc == RET_OK) {
        effectStatesSeq.fetch_add(1U, std::memory_order_release);
    }
    return rc;
}

int AudioContext::setEffectValues(const char *thingId, uint8_t type, const float *values, uint8_t count) {
    if (!thingId || !thingId[0] || !values || count > audiox::effects::EFFECT_PARAM_MAX) {
        return RET_ERR;
    }
    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end() || it->second.type != type) {
        return RET_ERR;
    }
    std::copy_n(values, count, it->second.values);
    audiox::effects::clampSlotParams(&it->second);
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}

int AudioContext::setEffectParamNormalized(const char *thingId, const char *paramName, float normalized) {
    if (!thingId || !thingId[0] || !paramName || !paramName[0]) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    int rc = audiox::effects::setSlotParamNormalized(&it->second, paramName, normalized);
    if (rc == RET_OK) {
        effectStatesSeq.fetch_add(1U, std::memory_order_release);
    }
    return rc;
}

int AudioContext::createEffect(const char *type, char *outId, size_t outIdSize) {
    if (!outId || outIdSize == 0) {
        return RET_ERR;
    }

    uint8_t effectType = audiox::effects::effectTypeFromString(type ? type : "gain");
    if (type && !strncmp(type, "plugin_", 7) && !audiox::plugin::available(effectType)) return RET_ERR;
    audiox::effects::SlotParams params = {};
    params.enabled = (effectType == audiox::effects::EFFECT_CUT) ? 0U : 1U;
    params.type = effectType;
    params.midiHook = audiox::effects::defaultMidiHookForType(effectType);
    audiox::effects::setSlotDefaultsForType(&params, effectType);
    audiox::effects::clampSlotParams(&params);

    char idBuf[64];
    {
        std::lock_guard<std::mutex> lock(effectsMutex);
        if (effectStates.size() >= MIDI_EFFECT_STATES_MAX) {
            printf("[AUDIO] [WARN] effect capacity (%u) reached\n", MIDI_EFFECT_STATES_MAX);
            return RET_WARN;
        }
        for (;;) {
            unsigned id = nextEffectId++;
            if (nextEffectId == 0) {
                nextEffectId = 1;
            }
            snprintf(idBuf, sizeof(idBuf), "fx_%u", id);
            if (effectStates.find(idBuf) == effectStates.end()) {
                break;
            }
        }
    }

    std::unique_ptr<audiox::plugin::PluginHost> host;
    if (audiox::plugin::isPluginType(effectType)) {
        host = preparePlugin(idBuf, effectType);
        if (!host) return RET_ERR;
    }
    std::lock_guard<std::mutex> lock(effectsMutex);
    if (effectStates.size() >= MIDI_EFFECT_STATES_MAX) {
        printf("[AUDIO] [WARN] effect capacity (%u) reached\n", MIDI_EFFECT_STATES_MAX);
        return RET_WARN;
    }
    attachPlugin(idBuf, params, std::move(host));
    effectStates[idBuf] = params;
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    size_t n = strnlen(idBuf, outIdSize - 1);
    memcpy(outId, idBuf, n);
    outId[n] = '\0';
    return RET_OK;
}

int AudioContext::deleteEffect(const char *thingId) {
    if (!thingId || !thingId[0]) {
        return RET_ERR;
    }

    std::lock_guard<std::mutex> lock(effectsMutex);
    auto it = effectStates.find(thingId);
    if (it == effectStates.end()) {
        return RET_ERR;
    }
    retirePlugin(thingId);
    effectStates.erase(it);
    effectStatesSeq.fetch_add(1U, std::memory_order_release);
    return RET_OK;
}
