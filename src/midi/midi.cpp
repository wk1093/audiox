#include "midi/context.hpp"
#include "midi/controls.hpp"
#include "config/scenes.hpp"

#include <dirent.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/eventfd.h>
#include <vector>

#include "audio/context.hpp"
#include "audio/processing_fx.hpp"
#include "config/context.hpp"
#include "bluetooth/context.hpp"
#include "init.hpp"

namespace {

constexpr uint64_t kMidiMapReloadIntervalMs = 1000;

enum LightStateKind : uint8_t {
    LIGHT_STATE_MAPPED = 0,
    LIGHT_STATE_PLAYING = 1,
    LIGHT_STATE_STOP_ALL = 2,
    LIGHT_STATE_ACTION = 3,
};

enum HostMidiRoute : uint8_t {
    HOST_MIDI_CONTROLLER = 1,
    HOST_MIDI_KEYBOARD = 2,
};

struct MidiCandidate {
    char path[256];
    int cardIndex;
    int isUsb;
    bool host;
};

static uint64_t monotonicMillis() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static int midiNameMatchesNode(const char *name) {
    return (name && strncmp(name, "midiC", 5) == 0) ? 1 : 0;
}

static int midiCardIndexFromName(const char *name) {
    if (!midiNameMatchesNode(name)) {
        return -1;
    }

    const char *start = name + 5;
    const char *end = strchr(start, 'D');
    if (!end || end == start) {
        return -1;
    }

    int value = 0;
    for (const char *p = start; p < end; ++p) {
        if (*p < '0' || *p > '9') {
            return -1;
        }
        value = (value * 10) + (*p - '0');
    }
    return value;
}

static int midiDeviceIsUsb(const char *nodeName) {
    if (!nodeName || !nodeName[0]) {
        return 0;
    }

    char sysfsPath[PATH_MAX];
    char resolved[PATH_MAX];
    int n = snprintf(sysfsPath, sizeof(sysfsPath), "/sys/class/sound/%s/device", nodeName);
    if (n <= 0 || (size_t)n >= sizeof(sysfsPath)) {
        return 0;
    }

    if (!realpath(sysfsPath, resolved)) {
        return 0;
    }

    return strstr(resolved, "/usb") ? 1 : 0;
}

static int midiCandidateCmp(const void *a, const void *b) {
    const MidiCandidate *ma = (const MidiCandidate *)a;
    const MidiCandidate *mb = (const MidiCandidate *)b;

    int aRank = ma->isUsb ? 0 : 1;
    int bRank = mb->isUsb ? 0 : 1;
    if (aRank != bRank) {
        return aRank - bRank;
    }
    if (ma->cardIndex != mb->cardIndex) {
        return ma->cardIndex - mb->cardIndex;
    }
    return strcmp(ma->path, mb->path);
}

static size_t midiCollectCandidates(MidiCandidate *out, size_t cap, bool includeHost) {
    DIR *dir = opendir("/dev/snd");
    if (!dir) {
        return 0;
    }

    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < cap) {
        if (!midiNameMatchesNode(entry->d_name)) {
            continue;
        }
        const bool host = midiGadgetNode(entry->d_name);
        if (host && !includeHost) continue;

        int cardIndex = midiCardIndexFromName(entry->d_name);
        if (cardIndex < 0) {
            continue;
        }

        int n = snprintf(out[count].path, sizeof(out[count].path), "/dev/snd/%s", entry->d_name);
        if (n <= 0 || (size_t)n >= sizeof(out[count].path)) {
            continue;
        }

        out[count].cardIndex = cardIndex;
        out[count].isUsb = midiDeviceIsUsb(entry->d_name);
        out[count].host = host;
        ++count;
    }

    closedir(dir);

    if (count > 1) {
        qsort(out, count, sizeof(out[0]), midiCandidateCmp);
    }

    return count;
}

static void trackHostMidi(MidiInput &input, uint8_t status, uint8_t data0, uint8_t data1, uint8_t route) {
    if (!input.host || input.keyboard) return;
    const uint8_t channel = status & 15u;
    const uint8_t kind = status & 0xf0u;
    if (kind == 0x80 || kind == 0x90) {
        if (kind == 0x90 && data1) input.hostNotes[channel][data0] |= route;
        else input.hostNotes[channel][data0] &= ~route;
    } else if (kind == 0xb0 && data0 == 64) {
        if (data1 >= 64) input.hostSustain[channel] |= route;
        else input.hostSustain[channel] &= ~route;
    }
}

static int midiStatusDataLen(uint8_t status) {
    uint8_t kind = (uint8_t)(status & 0xF0);
    if (kind == 0xC0 || kind == 0xD0) {
        return 1;
    }
    return 2;
}

static bool isInstrumentMidi(uint8_t kind) {
    return kind == 0x80 || kind == 0x90 || kind == 0xB0 || kind == 0xC0 || kind == 0xE0;
}

static bool isInstrumentVolume(uint8_t kind, uint8_t number) {
    return kind == 0xB0 && number == 7;
}

static int midiParseByte(MidiInput *midi,
                         uint8_t byte,
                         uint8_t *status,
                         uint8_t *d0,
                         uint8_t *d1) {
    if (!midi || !status || !d0 || !d1) {
        return 0;
    }

    if (byte >= 0xF8) {
        return 0;
    }

    if (byte & 0x80) {
        if (byte >= 0xF0) {
            midi->runningStatus = 0;
            midi->dataHave = 0;
            midi->dataNeed = 0;
            return 0;
        }

        midi->runningStatus = byte;
        midi->dataHave = 0;
        midi->dataNeed = midiStatusDataLen(byte);
        return 0;
    }

    if (midi->runningStatus == 0 || midi->dataNeed <= 0) {
        return 0;
    }

    if (midi->dataHave < 2) {
        midi->dataBuf[midi->dataHave++] = byte;
    }

    if (midi->dataHave >= midi->dataNeed) {
        *status = midi->runningStatus;
        *d0 = midi->dataBuf[0];
        *d1 = (midi->dataNeed > 1) ? midi->dataBuf[1] : 0;
        midi->dataHave = 0;
        return 1;
    }

    return 0;
}

static int midiPathSafe(const char *s) {
    if (!s || !s[0]) {
        return 0;
    }
    if (strstr(s, "..") != NULL) {
        return 0;
    }
    if (strchr(s, '\\') != NULL) {
        return 0;
    }
    return 1;
}

static int buildAbsoluteSfxPath(const char *configured, char *out, size_t outSz) {
    if (!configured || !out || outSz == 0 || !midiPathSafe(configured)) {
        return RET_ERR;
    }

    if (configured[0] == '/') {
        if (strncmp(configured, SFX_ROOT_DIR "/", strlen(SFX_ROOT_DIR) + 1) != 0 &&
            strcmp(configured, SFX_ROOT_DIR) != 0) {
            return RET_ERR;
        }
        int n = snprintf(out, outSz, "%s", configured);
        return (n > 0 && (size_t)n < outSz) ? RET_OK : RET_ERR;
    }

    int n = snprintf(out, outSz, "%s/%s", SFX_ROOT_DIR, configured);
    return (n > 0 && (size_t)n < outSz) ? RET_OK : RET_ERR;
}

static uint8_t resolveMappedAction(const MidiMapData &data, uint8_t note, uint8_t channel) {
    uint32_t count = data.actionMappingCount;
    if (count > MIDI_ACTION_MAPPINGS_MAX) {
        count = MIDI_ACTION_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (data.actionMappings[i].note == note &&
            (data.actionMappings[i].action != MIDI_ACTION_PASSTHROUGH_TOGGLE ||
             data.actionMappings[i].channel == channel)) {
            return data.actionMappings[i].action;
        }
    }
    return MIDI_ACTION_NONE;
}

static const char *resolveEffectToggleTarget(const MidiMapData &data, uint8_t note) {
    uint32_t count = data.effectToggleMappingCount;
    if (count > MIDI_EFFECT_TOGGLE_MAPPINGS_MAX) {
        count = MIDI_EFFECT_TOGGLE_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (data.effectToggleMappings[i].note == note && data.effectToggleMappings[i].effectId[0]) {
            return data.effectToggleMappings[i].effectId;
        }
    }
    return NULL;
}

static void copyBounded(char *dst, size_t dstSz, const char *src) {
    if (!dst || dstSz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t n = strnlen(src, dstSz - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint8_t resolveLightVelocity(const MidiMapData &data,
                                    const char *sfxPath,
                                    uint8_t stateKind) {
    const MidiLightGlobal &gl = data.globalLight;
    uint8_t fallback = gl.mappedVel;
    if (stateKind == LIGHT_STATE_PLAYING) {
        fallback = gl.playingVel;
    } else if (stateKind == LIGHT_STATE_STOP_ALL || stateKind == LIGHT_STATE_ACTION) {
        fallback = gl.stopAllVel;
    }

    if (!sfxPath || !sfxPath[0]) {
        return fallback;
    }

    uint32_t count = data.soundLightCount;
    if (count > MIDI_SOUND_LIGHTS_MAX) {
        count = MIDI_SOUND_LIGHTS_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(data.soundLights[i].sfxPath, sfxPath) != 0) {
            continue;
        }
        if (stateKind == LIGHT_STATE_MAPPED && data.soundLights[i].hasMapped) {
            return data.soundLights[i].mappedVel;
        }
        if (stateKind == LIGHT_STATE_PLAYING && data.soundLights[i].hasPlaying) {
            return data.soundLights[i].playingVel;
        }
        return fallback;
    }

    return fallback;
}

static uint8_t resolveEffectLightVelocity(const MidiMapData &data,
                                          const char *effectId,
                                          uint8_t enabled) {
    uint8_t fallback = enabled ? data.globalLight.playingVel : data.globalLight.mappedVel;
    if (!effectId || !effectId[0]) {
        return fallback;
    }

    uint32_t count = data.effectLightMappingCount;
    if (count > MIDI_EFFECT_LIGHT_MAPPINGS_MAX) {
        count = MIDI_EFFECT_LIGHT_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(data.effectLightMappings[i].effectId, effectId) != 0) {
            continue;
        }
        return enabled ? data.effectLightMappings[i].enabledVel
                       : data.effectLightMappings[i].bypassedVel;
    }

    return fallback;
}

static int sfxInPlayingList(const MidiContext *midi, const char *sfxPath) {
    if (!midi || !sfxPath || !sfxPath[0]) {
        return 0;
    }
    uint32_t count = midi->cachedPlayingCount;
    if (count > MIDI_MAPPINGS_MAX) {
        count = MIDI_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(midi->cachedPlayingSfx[i], sfxPath) == 0) {
            return 1;
        }
    }
    return 0;
}

} // namespace

// Reads every device input on its own real-time thread. Keyboard-mode notes go straight to the synth from
// here; all bytes are then handed to the main loop for mappings, lights, scripts and passthrough.
class MidiInputLane {
public:
    struct Chunk {
        bool dispatched;
        std::string bytes;
    };

    explicit MidiInputLane(MidiContext &midi) : midi_(midi) {}
    ~MidiInputLane() { stop(); }

    bool start() {
        control_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        mainWake_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (control_ < 0 || mainWake_ < 0) {
            printf("[MIDI] [WARN] input thread unavailable: eventfd: %s\n", strerror(errno));
            return false;
        }
        const int rc = pthread_create(&thread_, nullptr, threadMain, this);
        if (rc != 0) {
            printf("[MIDI] [WARN] input thread unavailable: %s\n", strerror(rc));
            return false;
        }
        started_ = true;
        return true;
    }

    void stop() {
        if (started_) {
            stopping_.store(true, std::memory_order_release);
            signal(control_);
            pthread_join(thread_, nullptr);
            started_ = false;
        }
        for (auto &entry : entries_) close(entry->fd);
        entries_.clear();
        if (control_ >= 0) close(control_);
        if (mainWake_ >= 0) close(mainWake_);
        control_ = mainWake_ = -1;
    }

    int wakeFd() const { return mainWake_; }

    uint64_t add(int fd, bool keyboard, const char *path) {
        const int owned = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (owned < 0) {
            printf("[MIDI] [WARN] %s: input thread cannot share device: %s\n", path, strerror(errno));
            return 0;
        }
        auto entry = std::make_unique<Entry>();
        entry->fd = owned;
        entry->keyboard = keyboard;
        copyBounded(entry->path, sizeof(entry->path), path);
        std::lock_guard<std::mutex> lock(mutex_);
        entry->serial = nextSerial_++;
        const uint64_t serial = entry->serial;
        entries_.push_back(std::move(entry));
        signal(control_);
        return serial;
    }

    // Stops reading the device; bytes already read are returned so the main loop's note state stays complete.
    void remove(uint64_t serial, std::vector<Chunk> &rest) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (Entry *entry = find(serial)) {
            rest.swap(entry->pending);
            entry->pendingBytes = 0;
            entry->removed = true;
            signal(control_);
        }
    }

    // Returns true once the device failed or disconnected.
    bool take(uint64_t serial, std::vector<Chunk> &out) {
        std::lock_guard<std::mutex> lock(mutex_);
        Entry *entry = find(serial);
        if (!entry) return true;
        out.swap(entry->pending);
        entry->pendingBytes = 0;
        return entry->failed;
    }

    void setKeyboard(uint64_t serial, bool keyboard) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (Entry *entry = find(serial)) {
            entry->keyboard = keyboard;
            entry->parser = {};
        }
    }

    void setInstrument(const char *id) {
        std::lock_guard<std::mutex> lock(mutex_);
        copyBounded(instrument_, sizeof(instrument_), id ? id : "");
    }

private:
    struct Entry {
        uint64_t serial{};
        int fd{-1};
        bool keyboard{}, failed{}, removed{}, overflowWarned{};
        char path[256]{};
        MidiInput parser;
        std::vector<Chunk> pending;
        size_t pendingBytes{};
    };
    // Bounds memory if the main loop stops draining; normal playing stays far below this.
    static constexpr size_t kMaxPendingBytes = 64 * 1024;
    static constexpr int kRealtimePriority = 70;

    static void signal(int fd) {
        const uint64_t one = 1;
        if (fd >= 0) (void)!write(fd, &one, sizeof(one));
    }

    Entry *find(uint64_t serial) {
        for (auto &entry : entries_) {
            if (entry->serial == serial && !entry->removed) return entry.get();
        }
        return nullptr;
    }

    static void *threadMain(void *arg) {
        static_cast<MidiInputLane *>(arg)->run();
        return nullptr;
    }

    void run() {
        pthread_setname_np(pthread_self(), "audiox-midi");
        sched_param priority{};
        priority.sched_priority = kRealtimePriority;
        const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &priority);
        if (rc != 0) printf("[MIDI] [WARN] input thread runs without real-time priority: %s\n", strerror(rc));
        std::vector<pollfd> fds;
        std::vector<Entry *> polled;
        while (!stopping_.load(std::memory_order_acquire)) {
            fds.assign(1, pollfd{control_, POLLIN, 0});
            polled.clear();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto it = entries_.begin(); it != entries_.end();) {
                    if ((*it)->removed) {
                        close((*it)->fd);
                        it = entries_.erase(it);
                        continue;
                    }
                    if (!(*it)->failed) {
                        fds.push_back({(*it)->fd, POLLIN, 0});
                        polled.push_back(it->get());
                    }
                    ++it;
                }
            }
            if (::poll(fds.data(), fds.size(), -1) < 0) {
                if (errno == EINTR) continue;
                printf("[MIDI] [WARN] input thread wait failed: %s\n", strerror(errno));
                usleep(10000);
                continue;
            }
            if (fds[0].revents) {
                uint64_t count;
                (void)!read(control_, &count, sizeof(count));
            }
            bool notify = false;
            for (size_t i = 0; i < polled.size(); ++i) {
                if (!fds[i + 1].revents) continue;
                std::lock_guard<std::mutex> lock(mutex_);
                // Entries are only erased by this thread, so the pointer is still valid.
                if (!polled[i]->removed) notify |= service(*polled[i], fds[i + 1].revents);
            }
            if (notify) signal(mainWake_);
        }
    }

    bool service(Entry &entry, short revents) {
        uint8_t buf[4096];
        bool changed = false;
        for (unsigned batch = 0; batch < 64; ++batch) {
            const ssize_t n = read(entry.fd, buf, sizeof(buf));
            if (n > 0) {
                if (entry.keyboard) {
                    for (ssize_t i = 0; i < n; ++i) {
                        uint8_t status = 0, d0 = 0, d1 = 0;
                        if (!midiParseByte(&entry.parser, buf[i], &status, &d0, &d1)) continue;
                        if (isInstrumentMidi(status & 0xF0))
                            midi_.dispatchKeyboardMidi(status, d0, d1, instrument_);
                    }
                }
                changed |= append(entry, buf, static_cast<size_t>(n));
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) printf("[MIDI] [WARN] read %s failed: %s\n", entry.path, strerror(errno));
            entry.failed = true;
            return true;
        }
        if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
            entry.failed = true;
            changed = true;
        }
        return changed;
    }

    bool append(Entry &entry, const uint8_t *bytes, size_t length) {
        if (!length) return false;
        if (entry.pendingBytes + length > kMaxPendingBytes) {
            if (!entry.overflowWarned) printf("[MIDI] [WARN] %s: main loop is not draining MIDI input\n", entry.path);
            entry.overflowWarned = true;
            return true;
        }
        entry.overflowWarned = false;
        if (entry.pending.empty() || entry.pending.back().dispatched != entry.keyboard)
            entry.pending.push_back({entry.keyboard, {}});
        entry.pending.back().bytes.append(reinterpret_cast<const char *>(bytes), length);
        entry.pendingBytes += length;
        return true;
    }

    MidiContext &midi_;
    std::mutex mutex_;
    std::vector<std::unique_ptr<Entry>> entries_;
    uint64_t nextSerial_{1};
    char instrument_[sizeof(MidiContext::activeInstrumentId)]{};
    int control_{-1};
    int mainWake_{-1};
    pthread_t thread_{};
    bool started_{false};
    std::atomic<bool> stopping_{false};
};

MidiContext::MidiContext(Audiox *context)
    : app(context),
      fd(-1),
      connected(0),
      devPath(),
      nextProbeMs(0),
      lastNoteSeq(0),
      lastNote(0),
      lastVelocity(0),
      lastCcSeq(0),
      lastCc(0),
      lastCcValue(0),
      cachedMidiMap(),
      nextMidiMapReloadMs(0),
      cachedPlayingSeq(0),
      cachedPlayingCount(0),
      cachedPlayingSfx(),
      ledStateByNote(),
      lightsDimmed(false),
    heldNote(255),
    holdActive(0),
    samplerModeActive(0),
    samplerSelectedValid(0),
    samplerSelectedSfx() {
    if (app) {
        app->midi = this;
        if (app->config) {
            cachedMidiMap = app->config->readMidiMapFile();
            if (reloadSoundboardMappings() != RET_OK) {
                printf("[MIDI] [WARN] failed to purge missing sounds at startup\n");
            }
        }
    }
    for (int i = 0; i < 128; ++i) {
        ledStateByNote[i] = 255;
    }
}

MidiContext::~MidiContext() { stopInputThread(); }

bool MidiContext::startInputThread() {
    if (lane) return true;
    auto next = std::make_unique<MidiInputLane>(*this);
    if (!next->start()) return false;
    next->setInstrument(activeInstrumentId);
    lane = std::move(next);
    for (auto &input : inputs) {
        if (input.fd >= 0 && !input.laneSerial)
            input.laneSerial = lane->add(input.fd, input.keyboard, input.path);
    }
    printf("[MIDI] [INFO] input thread started\n");
    return true;
}

void MidiContext::stopInputThread() {
    if (!lane) return;
    const uint64_t now = monotonicMillis();
    for (auto &input : inputs) {
        if (!input.laneSerial) continue;
        std::vector<MidiInputLane::Chunk> rest;
        lane->remove(input.laneSerial, rest);
        input.laneSerial = 0;
        for (const auto &chunk : rest)
            consumeInput(input, reinterpret_cast<const uint8_t *>(chunk.bytes.data()), chunk.bytes.size(), now,
                         chunk.dispatched);
    }
    lane.reset();
}

void MidiContext::addInput(MidiInput input) {
    if (lane && input.fd >= 0) input.laneSerial = lane->add(input.fd, input.keyboard, input.path);
    inputs.push_back(input);
}

void MidiContext::disconnect() {
    const bool wasConnected = connected != 0;
    char previousDevice[sizeof(devPath)]{};
    copyBounded(previousDevice, sizeof(previousDevice), devPath);
    scripts.stopMacros();
    (void)scripts.flushControllerMidi();
    scripts.controllerPendingSize = 0;
    scripts.controllerOutputFailed = false;
    scripts.usb.closeDevices();
    const bool tracked = std::any_of(inputs.begin(), inputs.end(),
        [&](const MidiInput &input) { return input.fd == fd; });
    if (fd >= 0 && !tracked) close(fd);
    for (auto &input : inputs) closeInput(input);
    inputs.clear();
    fd = -1;

    if (connected) {
        printf("[MIDI] DISCONNECTED\n");
    }
    connected = 0;
    devPath[0] = '\0';
    heldNote = 255;
    holdActive = 0;
    for (int i = 0; i < 128; ++i) {
        ledStateByNote[i] = 255;
    }
    if (wasConnected && !tracked) {
        ScriptEvent event{};
        event.kind = ScriptEventKind::DeviceDisconnect;
        event.pressed = false;
        copyBounded(event.device, sizeof(event.device), previousDevice);
        scripts.dispatchMacroEvent(event);
    }
}

void MidiContext::sendRawMidi(uint8_t b0, uint8_t b1, uint8_t b2) {
    if (fd < 0 || !connected) {
        return;
    }
    uint8_t msg[3] = {b0, b1, b2};
    if (!scripts.queueControllerMidi(msg, sizeof(msg))) printf("[MIDI] [WARN] Cannot queue controller lighting\n");
}

void MidiContext::sendLightNote(uint8_t note, uint8_t channel, uint8_t velocity) {
    if (fd < 0 || !connected) {
        return;
    }
    if (app && !app->featureEnabled(audiox::features::Feature::MidiLighting)) {
        return;
    }
    uint8_t ch = channel & 0x0Fu;
    // Note-on with velocity > 0 lights button; velocity=0 is equivalent to note-off.
    sendRawMidi((uint8_t)(0x90u | ch), note & 0x7Fu, velocity & 0x7Fu);
}

void MidiContext::refreshAllLighting() {
    if (fd < 0 || !connected) {
        return;
    }
    if (passthroughOnly) {
        for (unsigned channel = 0; channel < 16; ++channel) {
            for (unsigned note = 0; note < 128; ++note) {
                sendLightNote(note, channel, 0);
            }
        }
        memset(ledStateByNote, 0, sizeof(ledStateByNote));
        return;
    }
    for (int i = 0; i < 128; ++i) {
        ledStateByNote[i] = 255;
    }
    refreshLightingFromState();
}

void MidiContext::setLightsDimmed(bool dimmed) {
    lightsDimmed = dimmed;
    refreshAllLighting();
}

int MidiContext::reloadSoundboardMappings() {
    if (!app || !app->config) {
        return RET_ERR;
    }
    bool selectedMissing = false;
    if (samplerSelectedValid) {
        char path[256];
        if (buildAbsoluteSfxPath(samplerSelectedSfx, path, sizeof(path)) != RET_OK) {
            printf("[MIDI] [WARN] invalid selected SFX path: %s\n", samplerSelectedSfx);
            return RET_ERR;
        }
        struct stat st;
        if (stat(path, &st) < 0) {
            if (errno != ENOENT && errno != ENOTDIR) {
                printf("[MIDI] [WARN] failed to stat %s: %s\n", path, strerror(errno));
                return RET_ERR;
            }
            selectedMissing = true;
        } else {
            selectedMissing = !S_ISREG(st.st_mode);
        }
    }

    MidiMapData data = app->config->readMidiMapFile();
    if (app->config->purgeMissingSoundMappings(&data) != RET_OK) {
        return RET_ERR;
    }

    bool heldMapped = false;
    for (uint32_t i = 0; i < data.mappingCount; ++i) {
        heldMapped |= data.mappings[i].note == heldNote;
    }
    if (holdActive && !heldMapped) {
        if (app->audio) {
            app->audio->stopHeldSfx();
        }
        holdActive = 0;
        heldNote = 255;
    }
    if (selectedMissing) {
        samplerSelectedValid = 0;
        samplerSelectedSfx[0] = '\0';
    }
    if (activeInstrumentId[0] && app->audio) {
        audiox::effects::SlotParams params = {};
        if (app->audio->getEffectParams(activeInstrumentId, &params) != RET_OK) {
            activeInstrumentId[0] = '\0';
            if (lane) lane->setInstrument(activeInstrumentId);
        }
    }
    cachedMidiMap = data;
    if (app->audio) {
        app->audio->syncSoundSynths(data);
        app->audio->setActiveInstrumentTarget(activeInstrumentId);
        app->audio->setSamplerSelection(samplerSelectedValid ? samplerSelectedSfx : "", data.samplerRootNote);
    }
    scripts.syncMacros();
    refreshAllLighting();
    return RET_OK;
}

bool MidiContext::isInstrumentHooked(const char *effectId) const {
    if (!effectId || !effectId[0] || !app || !app->audio) {
        return false;
    }
    audiox::effects::SlotParams params = {};
    if (app->audio->getEffectParams(effectId, &params) != RET_OK) {
        return false;
    }
    return params.midiHook == audiox::effects::MIDI_HOOK_INSTRUMENT;
}

void MidiContext::setActiveInstrument(const char *effectId) {
    const char *next = (effectId && effectId[0]) ? effectId : "";
    if (next[0] && app && app->audio) {
        audiox::effects::SlotParams params{};
        if (app->audio->getEffectParams(next, &params) == RET_OK &&
            params.type == audiox::effects::EFFECT_LOOPER) {
            printf("[MIDI] [WARN] looper is an effect, not a MIDI instrument\n");
            return;
        }
    }
    if (strcmp(activeInstrumentId, next) == 0) {
        if (next[0] && app && app->audio) {
            (void)app->audio->setEffectEnabled(next, 1U);
        }
        samplerModeActive = 0U;
        refreshLightingFromState();
        return;
    }
    // Switch the input thread first so no new note reaches the old instrument after its notes-off.
    if (lane) lane->setInstrument(next);
    if (app && app->audio) {
        if (activeInstrumentId[0]) {
            if (sustainActive) (void)app->audio->sendMidiToEffect(activeInstrumentId, 0xB0u, 64u, 0u);
            (void)app->audio->sendMidiToEffect(activeInstrumentId, 0xB0u, 123u, 0u);
        } else if (!next[0]) {
            if (sustainActive) (void)app->audio->sendMidiToEffect("", 0xB0u, 64u, 0u);
            (void)app->audio->sendMidiToEffect("", 0xB0u, 123u, 0u);
        }
        if (next[0]) {
            (void)app->audio->setEffectEnabled(next, 1U);
            if (sustainActive) {
                (void)app->audio->sendMidiToEffect(next, 0xB0u, 64u, 127u);
            }
        }
    }
    copyBounded(activeInstrumentId, sizeof(activeInstrumentId), next);
    if (activeInstrumentId[0]) {
        samplerModeActive = 0U;
    }
    if (app && app->audio) {
        app->audio->setActiveInstrumentTarget(activeInstrumentId);
    }
    refreshLightingFromState();
}

void MidiContext::toggleInstrument(const char *effectId) {
    if (!effectId || !effectId[0]) {
        setActiveInstrument("");
        return;
    }
    if (strcmp(activeInstrumentId, effectId) == 0) {
        setActiveInstrument("");
    } else {
        setActiveInstrument(effectId);
    }
}

void MidiContext::toggleSamplerMode() {
    if (activeInstrumentId[0]) {
        setActiveInstrument("");
        samplerModeActive = 1U;
        refreshLightingFromState();
        return;
    }
    samplerModeActive = samplerModeActive ? 0U : 1U;
    refreshLightingFromState();
}

void MidiContext::selectSamplerSound(const char *sfxPath) {
    copyBounded(samplerSelectedSfx, sizeof(samplerSelectedSfx), sfxPath);
    samplerSelectedValid = samplerSelectedSfx[0] ? 1U : 0U;
    if (app && app->audio) {
        app->audio->setSamplerSelection(samplerSelectedSfx, cachedMidiMap.samplerRootNote);
    }
    refreshLightingFromState();
}

void MidiContext::dispatchKeyboardMidi(uint8_t msgStatus, uint8_t msgD0, uint8_t msgD1, const char *instrument) {
    if (!app || !app->audio) return;
    if (isInstrumentVolume(msgStatus & 0xF0, msgD0)) {
        app->audio->instrumentVolume.store(msgD1, std::memory_order_relaxed);
        return;
    }
    const char *active = instrument ? instrument : activeInstrumentId;
    const uint8_t msgCh = (uint8_t)(msgStatus & 0x0Fu);
    if (active[0]) {
        (void)app->audio->sendMidiToEffect(active, msgStatus, msgD0, msgD1, msgCh);
    }
    dispatchAlwaysMidi(msgStatus, msgD0, msgD1, false, active);
}

void MidiContext::dispatchAlwaysMidi(uint8_t msgStatus, uint8_t msgD0, uint8_t msgD1, bool controllerOnly,
                                     const char *instrument) {
    if (!app || !app->audio) return;
    const char *active = instrument ? instrument : activeInstrumentId;
    const uint8_t msgCh = msgStatus & 15u;
    AudioEffectSlotState fxList[AUDIO_GRAPH_MAX_THINGS] = {};
    const int fxCount = app->audio->listEffects(fxList, AUDIO_GRAPH_MAX_THINGS);
    for (int fi = 0; fi < fxCount; ++fi) {
        if (strcmp(fxList[fi].thingId, active) == 0) continue;
        audiox::effects::SlotParams p = {};
        if (app->audio->getEffectParams(fxList[fi].thingId, &p) == RET_OK &&
            p.enabled &&
            (p.midiHook == audiox::effects::MIDI_HOOK_CONTROLLER ||
             (!controllerOnly && p.midiHook == audiox::effects::MIDI_HOOK_ALWAYS))) {
            (void)app->audio->sendMidiToEffect(fxList[fi].thingId, msgStatus, msgD0, msgD1, msgCh);
        }
    }
}

void MidiContext::setSustain(bool enabled) {
    sustainActive = enabled ? 1U : 0U;
    const uint8_t kbCh = cachedMidiMap.samplerKeyboardEnabled
        ? (uint8_t)(cachedMidiMap.samplerKeyboardChannel & 0x0Fu)
        : 0U;
    dispatchKeyboardMidi((uint8_t)(0xB0u | kbCh), 64u, enabled ? 127u : 0u);
    refreshLightingFromState();
    printf("[MIDI] sustain %s\n", sustainActive ? "on" : "off");
}

void MidiContext::toggleSustain() {
    setSustain(!sustainActive);
}

int MidiContext::setPassthroughOnly(bool enabled) {
    if (enabled && (!app || !app->config || !app->config->readConfigFile().midiPassthrough)) {
        printf("[MIDI] [WARN] Passthrough-only requires USB MIDI passthrough enabled\n");
        return RET_ERR;
    }
    if (enabled == passthroughOnly) return RET_OK;
    passthroughOnly = enabled;
    if (enabled) {
        for (auto &input : inputs) {
            if (input.host && !input.keyboard) releaseKeyboardNotes(input);
        }
        scripts.controllerPendingSize = 0;
        scripts.stopMacros();
        if (app && app->audio) {
            (void)app->audio->sendMidiToEffect("", 0xB0u, 123u, 0u);
        }
        if (holdActive && app && app->audio) app->audio->stopHeldSfx();
        holdActive = 0;
        heldNote = 255;
    }
    refreshAllLighting();
    printf("[MIDI] passthrough-only %s\n", enabled ? "enabled" : "disabled");
    return RET_OK;
}

void MidiContext::refreshLightingFromState() {
    if (fd < 0 || !connected || passthroughOnly) {
        return;
    }
    if (app && !app->featureEnabled(audiox::features::Feature::MidiLighting)) {
        return;
    }

    const MidiLightGlobal &gl = cachedMidiMap.globalLight;
    uint8_t desired[128];
    memset(desired, 0, sizeof(desired));

    uint32_t count = cachedMidiMap.mappingCount;
    if (count > MIDI_MAPPINGS_MAX) {
        count = MIDI_MAPPINGS_MAX;
    }

    for (uint32_t i = 0; i < count; ++i) {
        const MidiMapData::MidiMapping &m = cachedMidiMap.mappings[i];
        if (!m.sfxPath[0]) {
            continue;
        }
        uint8_t note = m.note & 0x7Fu;

        if (samplerModeActive) {
            desired[note] = resolveLightVelocity(cachedMidiMap, m.sfxPath, LIGHT_STATE_PLAYING);
            continue;
        }

        uint8_t stateKind = LIGHT_STATE_MAPPED;
        uint8_t mode = midiSoundMode(cachedMidiMap, m.sfxPath);
        if (mode == SOUNDBOARD_MODE_HOLD && holdActive && heldNote == note) {
            stateKind = LIGHT_STATE_PLAYING;
        } else if (sfxInPlayingList(this, m.sfxPath)) {
            stateKind = LIGHT_STATE_PLAYING;
        }

        desired[note] = resolveLightVelocity(cachedMidiMap, m.sfxPath, stateKind);
    }

    uint32_t actionCount = cachedMidiMap.actionMappingCount;
    if (actionCount > MIDI_ACTION_MAPPINGS_MAX) {
        actionCount = MIDI_ACTION_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < actionCount; ++i) {
        const MidiActionMapping &a = cachedMidiMap.actionMappings[i];
        if (a.action != MIDI_ACTION_STOP_ALL && a.action != MIDI_ACTION_SAMPLER_TOGGLE &&
            a.action != MIDI_ACTION_PASSTHROUGH_TOGGLE && a.action != MIDI_ACTION_SUSTAIN_TOGGLE) {
            continue;
        }
        uint8_t note = a.note & 0x7Fu;
        if (a.action == MIDI_ACTION_STOP_ALL) {
            desired[note] = resolveLightVelocity(cachedMidiMap, NULL, LIGHT_STATE_STOP_ALL);
        } else if (a.action == MIDI_ACTION_SAMPLER_TOGGLE) {
            if (activeInstrumentId[0]) {
                desired[note] = gl.mappedVel;
            } else if (samplerModeActive) {
                desired[note] = gl.playingVel ? gl.playingVel : gl.stopAllVel;
            } else {
                desired[note] = resolveLightVelocity(cachedMidiMap, NULL, LIGHT_STATE_ACTION);
            }
        } else if (a.action == MIDI_ACTION_SUSTAIN_TOGGLE) {
            if (sustainActive) {
                desired[note] = gl.playingVel ? gl.playingVel : gl.stopAllVel;
            } else {
                desired[note] = resolveLightVelocity(cachedMidiMap, NULL, LIGHT_STATE_ACTION);
            }
        } else {
            desired[note] = resolveLightVelocity(cachedMidiMap, NULL, LIGHT_STATE_ACTION);
        }
    }

    uint32_t fxToggleCount = cachedMidiMap.effectToggleMappingCount;
    if (fxToggleCount > MIDI_EFFECT_TOGGLE_MAPPINGS_MAX) {
        fxToggleCount = MIDI_EFFECT_TOGGLE_MAPPINGS_MAX;
    }
    for (uint32_t i = 0; i < fxToggleCount; ++i) {
        const MidiEffectToggleMapping &m = cachedMidiMap.effectToggleMappings[i];
        if (!m.effectId[0]) {
            continue;
        }

        uint8_t enabled = 1U;
        if (app && app->audio) {
            audiox::effects::SlotParams params = {};
            if (app->audio->getEffectParams(m.effectId, &params) == RET_OK) {
                if (params.midiHook == audiox::effects::MIDI_HOOK_INSTRUMENT) {
                    enabled = (params.enabled && strcmp(activeInstrumentId, m.effectId) == 0) ? 1U : 0U;
                } else {
                    enabled = params.enabled ? 1U : 0U;
                }
            }
        }
        desired[m.note & 0x7Fu] = resolveEffectLightVelocity(cachedMidiMap, m.effectId, enabled);
    }

    {
        for (unsigned i = 0; i < scripts.compiledMacroCount; ++i) {
            const auto &macro = scripts.compiledMacros[i];
            if (!scripts.macroValid[i] || !macro.midiEnabled) continue;
            desired[macro.note] = scripts.macroLight[i] >= 0 ? scripts.macroLight[i] :
                (scripts.macroPressed[i] ? macro.pressedVelocity : macro.idleVelocity);
        }
    }

    for (int note = 0; note < 128; ++note) {
        uint8_t target = lightsDimmed ? 0 : desired[note];
        if (ledStateByNote[note] == target) {
            continue;
        }
        sendLightNote((uint8_t)note, gl.channel, target);
        ledStateByNote[note] = target;
    }
}

void MidiContext::poll() {
    if (!app || !app->config) {
        return;
    }

    uint64_t now = monotonicMillis();
    if (app->featureEnabled(audiox::features::Feature::Controls)) pollVirtualControls(now);
    if (now >= nextUsbConfigMs) {
        ConfigData cfg = app->config->readConfigFile();
        passthroughMode = cfg.midiPassthrough;
        if (!passthroughMode && passthroughOnly) setPassthroughOnly(false);
        bool enabled = cfg.keyboardMacros != 0;
        if (keyboardEnabled != enabled) {
            keyboardEnabled = enabled;
            refreshLightingFromState();
        }
        nextUsbConfigMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
    }
    scripts.usb.poll(now, passthroughMode, keyboardEnabled);
    if (now >= nextMidiMapReloadMs) {
        cachedMidiMap = app->config->readMidiMapFile();
        nextMidiMapReloadMs = now + kMidiMapReloadIntervalMs;
        scripts.syncMacros();
        refreshLightingFromState();
    }
    scripts.pollBluetoothMediaEvents();
    scripts.pollMacros(now);
    scripts.usb.poll(now, passthroughMode, keyboardEnabled);

    if (app->audio) {
        AudioContext::ScriptSoundEvent soundEvent{};
        for (unsigned i = 0; i < 128 && app->audio->popScriptSoundEvent(&soundEvent); ++i) {
            ScriptEvent event{};
            event.kind = soundEvent.started ? ScriptEventKind::SoundStart : ScriptEventKind::SoundFinish;
            event.pressed = soundEvent.started;
            copyBounded(event.sound, sizeof(event.sound), soundEvent.sound);
            scripts.dispatchMacroEvent(event);
        }
        unsigned dropped = app->audio->scriptSoundDropped.exchange(0, std::memory_order_relaxed);
        if (dropped) printf("[MIDI] [WARN] Dropped %u audio Lua events: event queue full\n", dropped);
        uint32_t playingSeq = app->audio->sfxPlayingSeq.load(std::memory_order_acquire);
        if (playingSeq != cachedPlayingSeq) {
            cachedPlayingSeq = playingSeq;
            {
                std::lock_guard<std::mutex> lock(app->audio->sfxPlayingMutex);
                cachedPlayingCount = app->audio->sfxPlayingCount;
                if (cachedPlayingCount > MIDI_MAPPINGS_MAX) {
                    cachedPlayingCount = MIDI_MAPPINGS_MAX;
                }
                memset(cachedPlayingSfx, 0, sizeof(cachedPlayingSfx));
                for (uint32_t i = 0; i < cachedPlayingCount; ++i) {
                    size_t n = strnlen(app->audio->sfxPlayingBasenames[i], MIDI_SFX_PATH_MAX - 1);
                    memcpy(cachedPlayingSfx[i], app->audio->sfxPlayingBasenames[i], n);
                    cachedPlayingSfx[i][n] = '\0';
                }
            }
            refreshLightingFromState();
        }
    }

    if (now >= nextProbeMs) {
        nextProbeMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
        const bool hostReady = passthroughMode && usbHostConfigured();
        for (auto &input : inputs) {
            if (input.fd >= 0 && ((input.host && !hostReady) || access(input.path, F_OK) != 0))
                closeInput(input);
        }
        inputs.erase(std::remove_if(inputs.begin(), inputs.end(),
            [](const MidiInput &input) { return input.fd < 0; }), inputs.end());
        MidiCandidate candidates[32];
        size_t count = midiCollectCandidates(candidates, 32, hostReady);
        for (size_t i = 0; i < count; ++i) {
            if (std::any_of(inputs.begin(), inputs.end(), [&](const MidiInput &input) {
                return strcmp(input.path, candidates[i].path) == 0;
            })) continue;
            int maybeFd = open(candidates[i].path,
                               (candidates[i].host ? O_RDONLY : O_RDWR) | O_NONBLOCK | O_CLOEXEC);
            if (maybeFd < 0) {
                // Fall back to read-only if the device doesn't support write.
                if (candidates[i].host) {
                    printf("[MIDI] [WARN] Cannot open USB MIDI input: %s\n", strerror(errno));
                    continue;
                }
                maybeFd = open(candidates[i].path, O_RDONLY | O_NONBLOCK);
                if (maybeFd < 0) {
                    continue;
                }
            }

            MidiInput input;
            input.fd = maybeFd;
            input.host = candidates[i].host;
            copyBounded(input.path, sizeof(input.path), candidates[i].path);
            char sysfs[PATH_MAX], resolved[PATH_MAX];
            const char *node = strrchr(input.path, '/') + 1;
            snprintf(sysfs, sizeof(sysfs), "/sys/class/sound/%s/device", node);
            if (input.host) {
                copyBounded(input.id, sizeof(input.id), AUDIOX_MIDI_HOST_ID);
            } else if (realpath(sysfs, resolved)) {
                char *sound = strstr(resolved, "/sound/");
                if (sound) *sound = '\0';
                const char *port = strchr(node, 'D');
                int length = snprintf(input.id, sizeof(input.id), "%s:%s", resolved, port ? port : node);
                if (length < 0 || static_cast<size_t>(length) >= sizeof(input.id)) {
                    printf("[MIDI] [WARN] device identity too long: %s\n", input.path);
                    close(maybeFd);
                    continue;
                }
            } else {
                printf("[MIDI] [WARN] cannot identify %s: %s\n", input.path, strerror(errno));
                close(maybeFd);
                continue;
            }
            if (input.host) {
                copyBounded(input.name, sizeof(input.name), "USB computer");
            } else {
                snprintf(sysfs, sizeof(sysfs), "/sys/class/sound/card%d/id", candidates[i].cardIndex);
                FILE *name = fopen(sysfs, "r");
                if (name) {
                    if (fgets(input.name, sizeof(input.name), name)) input.name[strcspn(input.name, "\r\n")] = '\0';
                    fclose(name);
                }
            }
            if (!input.name[0]) copyBounded(input.name, sizeof(input.name), node);
            for (const auto &mode : cachedMidiMap.deviceModes) {
                if (strcmp(input.id, mode.id) == 0) input.keyboard = mode.keyboard;
            }
            addInput(input);
            printf("[MIDI] CONNECTED %s%s (mappings=%u, mapped_vel=%u play_vel=%u)\n",
                   candidates[i].path,
                   candidates[i].isUsb ? " (USB)" : "",
                   (unsigned)cachedMidiMap.mappingCount,
                   (unsigned)cachedMidiMap.globalLight.mappedVel,
                   (unsigned)cachedMidiMap.globalLight.playingVel);
            ScriptEvent event{};
            event.kind = ScriptEventKind::DeviceConnect;
            copyBounded(event.device, sizeof(event.device), input.path);
            scripts.dispatchMacroEvent(event);
        }
    }
    connected = std::any_of(inputs.begin(), inputs.end(), [](const MidiInput &input) { return input.fd >= 0; });
    if (fd < 0) {
        for (const auto &input : inputs) {
            if (input.fd >= 0 && !input.keyboard && !input.host) {
                fd = input.fd;
                copyBounded(devPath, sizeof(devPath), input.path);
                refreshAllLighting();
                break;
            }
        }
    }
    for (auto &input : inputs) if (input.fd >= 0) pollInput(input, now);
}

void MidiContext::serviceInputWhileIdle(int idleMs) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(idleMs);
    std::vector<pollfd> ready;
    std::vector<size_t> owner;
    while (true) {
        const auto remaining = ceil<milliseconds>(deadline - steady_clock::now()).count();
        if (remaining <= 0) return;
        ready.clear();
        owner.clear();
        if (lane) {
            ready.push_back({lane->wakeFd(), POLLIN, 0});
            owner.push_back(SIZE_MAX);
        }
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].fd < 0 || (inputs[i].laneSerial && lane)) continue;
            ready.push_back({inputs[i].fd, POLLIN, 0});
            owner.push_back(i);
        }
        if (ready.empty()) {
            usleep(static_cast<useconds_t>(remaining) * 1000U);
            return;
        }
        const int rc = ::poll(ready.data(), ready.size(), static_cast<int>(remaining));
        if (rc == 0) return;
        if (rc < 0) {
            if (errno == EINTR) continue;
            printf("[MIDI] [WARN] input wait failed: %s\n", strerror(errno));
            usleep(static_cast<useconds_t>(remaining) * 1000U);
            return;
        }
        const uint64_t now = monotonicMillis();
        for (size_t i = 0; i < ready.size(); ++i) {
            if (ready[i].revents == 0) continue;
            if (owner[i] != SIZE_MAX) {
                if (owner[i] < inputs.size()) processInput(inputs[owner[i]], now, ready[i].revents);
                continue;
            }
            uint64_t count;
            (void)!read(ready[i].fd, &count, sizeof(count));
            for (auto &input : inputs) {
                if (input.fd >= 0 && input.laneSerial && lane) processInput(input, now, 0);
            }
        }
    }
}

void MidiContext::pollInput(MidiInput &input, uint64_t now) {
    if (input.laneSerial && lane) {
        processInput(input, now, 0);
        return;
    }
    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd = input.fd;
    pfd.events = POLLIN | POLLERR | POLLHUP;
    int prc = ::poll(&pfd, 1, 0);
    processInput(input, now, prc > 0 ? pfd.revents : 0);
}

// Applies one block of device bytes on the main loop. synthDispatched means the input thread already sent
// keyboard-mode MIDI to the synth, so it must not be dispatched again here.
void MidiContext::consumeInput(MidiInput &input, const uint8_t *buf, size_t n, uint64_t now, bool synthDispatched) {
    for (size_t i = 0; i < n; ++i) {
        bool capturedToggle = false;
        input.stream.feed(buf[i], [&](const uint8_t *message, size_t length) {
            if (input.keyboard) {
                // Keyboard notes must not overwrite normal controllers' filtering state.
                if (!input.host) scripts.usb.forward(message, length, false, true, false);
                return;
            }
            uint8_t kind = message[0] & 0xf0;
            uint8_t channel = message[0] & 15;
            uint8_t number = length > 1 ? message[1] : 0;
            const bool noteEvent = length == 3 && (kind == 0x80 || kind == 0x90);
            if ((kind == 0x80 || kind == 0x90 || kind == 0xa0) &&
                (resolveMappedAction(cachedMidiMap, number, channel) == MIDI_ACTION_PASSTHROUGH_TOGGLE ||
                 input.toggleDown[channel][number])) {
                capturedToggle = true;
                if (noteEvent) {
                    const bool pressed = kind == 0x90 && message[2] != 0;
                    const bool wasDown = input.toggleDown[channel][number];
                    input.toggleDown[channel][number] = pressed;
                    if (pressed && !wasDown) setPassthroughOnly(!passthroughOnly);
                }
                return;
            }
            if (passthroughOnly) {
                if (!input.host) scripts.usb.forward(message, length, false, true);
                return;
            }
            bool mapped = false;
            if (kind == 0x80 || kind == 0x90 || kind == 0xa0) {
                mapped = resolveMappedAction(cachedMidiMap, number, channel) != MIDI_ACTION_NONE ||
                         resolveEffectToggleTarget(cachedMidiMap, number) != nullptr ||
                         (cachedMidiMap.samplerKeyboardEnabled &&
                          channel == cachedMidiMap.samplerKeyboardChannel);
                for (uint32_t j = 0; j < cachedMidiMap.mappingCount; ++j) {
                    if (cachedMidiMap.mappings[j].note == number) mapped = true;
                }
                for (uint32_t j = 0; j < cachedMidiMap.chordCount; ++j) {
                    const auto &chord = cachedMidiMap.chords[j];
                    if (!chord.midiEnabled || chord.channel != channel || chord.note != number ||
                        j >= scripts.compiledMacroCount || !scripts.macroValid[j]) continue;
                    mapped = true;
                    if (length == 3 && (kind == 0x80 || kind == 0x90)) {
                        bool pressed = kind == 0x90 && message[2] != 0;
                        scripts.macroPressed[j] = pressed;
                        const auto eventKind = pressed ? ScriptEventKind::NoteOn : ScriptEventKind::NoteOff;
                        if (scripts.macroEventMasks[j] & (1U << static_cast<unsigned>(eventKind))) {
                            ScriptEvent event{channel, number, message[2], pressed};
                            event.kind = eventKind;
                            scripts.queueMacroEvent(j, event);
                        }
                        refreshLightingFromState();
                    }
                }
            } else if (isInstrumentMidi(kind)) {
                if (cachedMidiMap.samplerKeyboardEnabled &&
                    channel == (cachedMidiMap.samplerKeyboardChannel & 0x0Fu) &&
                    (activeInstrumentId[0] || isInstrumentVolume(kind, number))) {
                    mapped = true;
                }
                if (kind == 0xb0) {
                    for (unsigned j = 0; j < scripts.compiledMacroCount; ++j) {
                        const auto &macro = scripts.compiledMacros[j];
                        if (macro.midiEnabled && macro.channel == channel && macro.note == number &&
                            (scripts.macroEventMasks[j] & 4)) mapped = true;
                    }
                    for (uint32_t j = 0; j < cachedMidiMap.ccVolumeMappingCount; ++j) {
                        if (cachedMidiMap.ccVolumeMappings[j].cc == number) mapped = true;
                    }
                    for (uint32_t j = 0; j < cachedMidiMap.effectCcMappingCount; ++j) {
                        if (cachedMidiMap.effectCcMappings[j].cc == number) mapped = true;
                    }
                }
            }
            if (!input.host && (!app || app->featureEnabled(audiox::features::Feature::MidiForwarding)))
                scripts.usb.forward(message, length, mapped);
        });
        uint8_t status = 0;
        uint8_t d0 = 0;
        uint8_t d1 = 0;
        if (!midiParseByte(&input, buf[i], &status, &d0, &d1)) {
            continue;
        }
        if (!input.keyboard && (capturedToggle || passthroughOnly)) continue;

        const uint8_t kind = (uint8_t)(status & 0xF0);
        const uint8_t channel = (uint8_t)(status & 0x0F);
        int isNoteOn = (kind == 0x90 && d1 > 0);
        int isNoteOff = (kind == 0x80) || (kind == 0x90 && d1 == 0);
        int isCc = (kind == 0xB0);

        if (!input.keyboard && (!cachedMidiMap.samplerKeyboardEnabled ||
            channel != (cachedMidiMap.samplerKeyboardChannel & 15u)) &&
            isInstrumentMidi(kind)) {
            trackHostMidi(input, status, d0, d1, HOST_MIDI_CONTROLLER);
            dispatchAlwaysMidi(status, d0, d1, true);
        }

        if (input.keyboard) {
            if (isNoteOn || isNoteOff) input.toggleDown[channel][d0] = isNoteOn;
            if (isCc && d0 == 64) input.sustain[channel] = d1 >= 64;
            if (isNoteOn) {
                ++lastNoteSeq;
                lastNote = d0;
                lastVelocity = d1;
                lastChannel = channel;
            }
            if (!synthDispatched && isInstrumentMidi(kind))
                dispatchKeyboardMidi(status, d0, d1);
            if (isNoteOn && !activeInstrumentId[0] && samplerSelectedValid && app->audio &&
                app->featureEnabled(audiox::features::Feature::MidiSampler)) {
                char path[256];
                if (buildAbsoluteSfxPath(samplerSelectedSfx, path, sizeof(path)) != RET_OK ||
                    app->audio->triggerSfxPitch(
                        path, app->audio->notePitchRatio(d0, cachedMidiMap.samplerRootNote)) != RET_OK) {
                    printf("[MIDI] [WARN] keyboard sample trigger failed: %s note=%u\n", input.path, d0);
                }
            }
            continue;
        }

        auto dispatchKeyboardChannelMidi = [&](uint8_t msgStatus, uint8_t msgD0, uint8_t msgD1) {
            if (!app->audio || !cachedMidiMap.samplerKeyboardEnabled ||
                channel != (cachedMidiMap.samplerKeyboardChannel & 0x0Fu)) {
                return;
            }
            trackHostMidi(input, msgStatus, msgD0, msgD1, HOST_MIDI_KEYBOARD);
            dispatchKeyboardMidi(msgStatus, msgD0, msgD1);
        };

        if (kind == 0xC0 || kind == 0xE0) {
            dispatchKeyboardChannelMidi(status, d0, d1);
            continue;
        }

        if (isCc) {
            if (d0 == 64u && cachedMidiMap.samplerKeyboardEnabled &&
                channel == (cachedMidiMap.samplerKeyboardChannel & 0x0Fu)) {
                sustainActive = (d1 >= 64u) ? 1U : 0U;
                refreshLightingFromState();
            }
            dispatchKeyboardChannelMidi(status, d0, d1);
            ScriptEvent event{channel, d0, d1, false};
            event.kind = ScriptEventKind::ControlChange;
            scripts.dispatchMacroEvent(event);
            ++lastCcSeq;
            lastCc = d0;
            lastCcValue = d1;

            float gain = ((float)d1 / 127.0f) * 2.0f;
            uint32_t cvCount = cachedMidiMap.ccVolumeMappingCount;
            if (cvCount > MIDI_CC_VOLUME_MAPPINGS_MAX) {
                cvCount = MIDI_CC_VOLUME_MAPPINGS_MAX;
            }
            for (uint32_t cvi = 0; cvi < cvCount; ++cvi) {
                if (cachedMidiMap.ccVolumeMappings[cvi].cc == d0 &&
                    cachedMidiMap.ccVolumeMappings[cvi].thingId[0] &&
                    app->audio) {
                    app->audio->setThingGain(cachedMidiMap.ccVolumeMappings[cvi].thingId, gain);
                    printf("[MIDI] CC ch=%u n=%u v=%u -> volume %s=%.3f\n",
                           (unsigned)channel,
                           (unsigned)d0,
                           (unsigned)d1,
                           cachedMidiMap.ccVolumeMappings[cvi].thingId,
                           (double)gain);
                }
            }

            uint32_t fxCcCount = cachedMidiMap.effectCcMappingCount;
            if (fxCcCount > MIDI_EFFECT_CC_MAPPINGS_MAX) {
                fxCcCount = MIDI_EFFECT_CC_MAPPINGS_MAX;
            }
            for (uint32_t fxi = 0; fxi < fxCcCount; ++fxi) {
                const MidiEffectCcMapping &fxMap = cachedMidiMap.effectCcMappings[fxi];
                if (fxMap.cc != d0 || !fxMap.effectId[0] || !fxMap.param[0] || !app->audio) {
                    continue;
                }

                float normalized = (float)d1 / 127.0f;
                if (app->audio->setEffectParamNormalized(fxMap.effectId,
                                                          fxMap.param,
                                                          normalized) == RET_OK) {
                    printf("[MIDI] CC ch=%u n=%u v=%u -> effect %s.%s=%.3f\n",
                           (unsigned)channel,
                           (unsigned)d0,
                           (unsigned)d1,
                           fxMap.effectId,
                           fxMap.param,
                           (double)normalized);
                }
            }
            continue;
        }

        if (!isNoteOn && !isNoteOff) {
            continue;
        }

        if (isNoteOff) {
            const bool onKeyboardCh = cachedMidiMap.samplerKeyboardEnabled &&
                channel == (cachedMidiMap.samplerKeyboardChannel & 0x0Fu);
            if (onKeyboardCh) {
                dispatchKeyboardChannelMidi(status, d0, d1);
                if (activeInstrumentId[0]) {
                    continue;
                }
            }
            // Some controllers send true NOTE OFF (0x80), others NOTE ON vel=0.
            // Treat both as release and do not depend on mapping lookup.
            // Stop on any NOTE OFF while hold is active, because some controllers
            // emit inconsistent note numbers/channels on release.
            if (holdActive && app->audio) {
                app->audio->stopHeldSfx();
                holdActive = 0;
                heldNote = 255;
                refreshLightingFromState();
                printf("[MIDI] NOTE OFF status=0x%02X n=%u v=%u -> hold release\n",
                       (unsigned)status,
                       (unsigned)d0,
                       (unsigned)d1);
            } else {
                printf("[MIDI] NOTE OFF status=0x%02X n=%u v=%u\n",
                       (unsigned)status,
                       (unsigned)d0,
                       (unsigned)d1);
            }
            continue;
        }

        if (isNoteOn) {
            ++lastNoteSeq;
            lastNote = d0;
            lastVelocity = d1;
            lastChannel = channel;
            if (audiox::scenes::recallMidi(app, channel, d0)) continue;
        }

        int samplerKeyboardChannel = -1;
        uint8_t samplerRootNote = cachedMidiMap.samplerRootNote;
        if (cachedMidiMap.samplerKeyboardEnabled) {
            samplerKeyboardChannel = (int)(cachedMidiMap.samplerKeyboardChannel & 0x0Fu);
        }

        if (isNoteOn && samplerKeyboardChannel >= 0 &&
            channel == (uint8_t)samplerKeyboardChannel &&
            app->audio) {
            dispatchKeyboardChannelMidi(status, d0, d1);
            if (activeInstrumentId[0]) {
                printf("[MIDI] NOTE ON ch=%u n=%u v=%u -> synth %s\n",
                       (unsigned)channel,
                       (unsigned)d0,
                       (unsigned)d1,
                       activeInstrumentId);
                continue;
            }
            if (samplerSelectedValid && app->featureEnabled(audiox::features::Feature::MidiSampler)) {
                char samplerSfxPath[256];
                if (buildAbsoluteSfxPath(samplerSelectedSfx, samplerSfxPath, sizeof(samplerSfxPath)) == RET_OK) {
                    float pitchRatio = app->audio->notePitchRatio(d0, samplerRootNote);
                    int samplerRc = app->audio->triggerSfxPitch(samplerSfxPath, pitchRatio);
                    if (samplerRc == RET_OK) {
                        printf("[MIDI] NOTE ON ch=%u n=%u v=%u -> sampler %s ratio=%.3f\n",
                               (unsigned)channel,
                               (unsigned)d0,
                               (unsigned)d1,
                               samplerSfxPath,
                               (double)pitchRatio);
                    } else {
                        printf("[MIDI] [WARN] sampler trigger failed ch=%u n=%u sfx=%s rc=%d\n",
                               (unsigned)channel,
                               (unsigned)d0,
                               samplerSfxPath,
                               samplerRc);
                    }
                }
            }
            continue;
        }

        uint8_t mappedAction = resolveMappedAction(cachedMidiMap, d0, channel);
        if (mappedAction == MIDI_ACTION_STOP_ALL) {
            if (app->audio) {
                app->audio->stopAllSfx();
            }
            holdActive = 0;
            heldNote = 255;
            refreshLightingFromState();
            printf("[MIDI] NOTE ON n=%u v=%u -> action stop_all\n", (unsigned)d0, (unsigned)d1);
            continue;
        }

        const char *effectToggleId = resolveEffectToggleTarget(cachedMidiMap, d0);
        if (effectToggleId && app->audio) {
            if (isInstrumentHooked(effectToggleId)) {
                toggleInstrument(effectToggleId);
                printf("[MIDI] NOTE ON n=%u v=%u -> instrument %s (%s)\n",
                       (unsigned)d0,
                       (unsigned)d1,
                       effectToggleId,
                       strcmp(activeInstrumentId, effectToggleId) == 0 ? "active" : "off");
            } else {
                int toggleRc = app->audio->toggleEffectEnabled(effectToggleId);
                if (toggleRc == RET_OK) {
                    app->audio->persistEffectBypass(effectToggleId);
                    refreshLightingFromState();
                    printf("[MIDI] NOTE ON n=%u v=%u -> toggled bypass %s\n",
                           (unsigned)d0,
                           (unsigned)d1,
                           effectToggleId);
                } else {
                    printf("[MIDI] [WARN] NOTE ON n=%u -> effect toggle failed for %s\n",
                           (unsigned)d0,
                           effectToggleId);
                }
            }
            continue;
        }
        if (mappedAction == MIDI_ACTION_SAMPLER_TOGGLE) {
            toggleSamplerMode();
            printf("[MIDI] NOTE ON n=%u v=%u -> action sampler_toggle (%s)\n",
                   (unsigned)d0,
                   (unsigned)d1,
                   samplerModeActive ? "on" : "off");
            continue;
        }
        if (mappedAction == MIDI_ACTION_SUSTAIN_TOGGLE) {
            toggleSustain();
            printf("[MIDI] NOTE ON n=%u v=%u -> action sustain_toggle (%s)\n",
                   (unsigned)d0,
                   (unsigned)d1,
                   sustainActive ? "on" : "off");
            continue;
        }

        // Look up note in midi_map.txt.
        const MidiMapData::MidiMapping *mapping = NULL;
        uint32_t mmCount = cachedMidiMap.mappingCount;
        if (mmCount > MIDI_MAPPINGS_MAX) {
            mmCount = MIDI_MAPPINGS_MAX;
        }
        for (uint32_t mi = 0; mi < mmCount; ++mi) {
            if (cachedMidiMap.mappings[mi].note == d0 &&
                cachedMidiMap.mappings[mi].sfxPath[0]) {
                mapping = &cachedMidiMap.mappings[mi];
                break;
            }
        }
        if (!mapping) {
            continue;
        }

        if (samplerModeActive) {
            selectSamplerSound(mapping->sfxPath);
            printf("[MIDI] NOTE ON n=%u v=%u -> sampler selected %s\n",
                   (unsigned)d0,
                   (unsigned)d1,
                   samplerSelectedSfx);
            continue;
        }

        char sfxPath[256];
        if (buildAbsoluteSfxPath(mapping->sfxPath, sfxPath, sizeof(sfxPath)) != RET_OK) {
            printf("[MIDI] [WARN] invalid mapped SFX path for note %u: %s\n",
                   (unsigned)d0,
                   mapping->sfxPath);
            continue;
        }

        if (!app->audio) {
            printf("[MIDI] [WARN] note %u mapped to %s, but audio subsystem is unavailable\n",
                   (unsigned)d0,
                   sfxPath);
            continue;
        }

        uint8_t mode = midiSoundMode(cachedMidiMap, mapping->sfxPath);
        int holdMode = (mode == SOUNDBOARD_MODE_HOLD) ? 1 : 0;

        int triggerRc = RET_ERR;
        if (holdMode) {
            if (holdActive && heldNote != d0) {
                app->audio->stopHeldSfx();
            }
            triggerRc = app->audio->startHeldSfx(sfxPath);
            if (triggerRc == RET_OK) {
                holdActive = 1;
                heldNote = d0;
                refreshLightingFromState();
                printf("[MIDI] NOTE ON n=%u v=%u -> hold %s\n", (unsigned)d0, (unsigned)d1, sfxPath);
            }
        } else {
            triggerRc = app->audio->triggerSfx(sfxPath);
            if (triggerRc == RET_OK) {
                printf("[MIDI] NOTE ON n=%u v=%u -> %s\n", (unsigned)d0, (unsigned)d1, sfxPath);
            }
        }

        if (triggerRc != RET_OK) {
            printf("[MIDI] [WARN] note %u mapped to %s but trigger failed (%d)\n",
                   (unsigned)d0,
                   sfxPath,
                   triggerRc);
        }
    }
    scripts.pollMacros(now);
    scripts.usb.poll(now, passthroughMode, keyboardEnabled);
}

void MidiContext::processInput(MidiInput &input, uint64_t now, short revents) {
    if (input.laneSerial && lane) {
        std::vector<MidiInputLane::Chunk> chunks;
        const bool failed = lane->take(input.laneSerial, chunks);
        for (const auto &chunk : chunks)
            consumeInput(input, reinterpret_cast<const uint8_t *>(chunk.bytes.data()), chunk.bytes.size(), now,
                         chunk.dispatched);
        if (failed || (revents & (POLLERR | POLLHUP | POLLNVAL))) {
            closeInput(input);
            nextProbeMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
        }
        return;
    }
    if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        closeInput(input);
        nextProbeMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
        return;
    }

    uint8_t buf[128];
    for (unsigned batch = 0; batch < 16; ++batch) {
        const ssize_t n = read(input.fd, buf, sizeof(buf));
        if (n > 0) {
            consumeInput(input, buf, static_cast<size_t>(n), now, false);
            continue;
        }

        if (n == 0) {
            closeInput(input);
            nextProbeMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
            return;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }

        if (errno == EINTR) continue;
        printf("[MIDI] [WARN] read %s failed: %s\n", input.path, strerror(errno));
        closeInput(input);
        nextProbeMs = now + AUDIOX_DEVICE_POLL_INTERVAL_MS;
        return;
    }
}

void MidiContext::releaseKeyboardNotes(MidiInput &input) {
    if (input.host && !input.keyboard) {
        bool releaseSustain = false;
        for (unsigned ch = 0; ch < 16; ++ch) {
            if (input.hostSustain[ch] & HOST_MIDI_CONTROLLER) dispatchAlwaysMidi(0xB0u | ch, 64, 0, true);
            if (input.hostSustain[ch] & HOST_MIDI_KEYBOARD) {
                dispatchKeyboardMidi(0xB0u | ch, 64, 0);
                releaseSustain = true;
            }
            for (unsigned note = 0; note < 128; ++note) {
                if (input.hostNotes[ch][note] & HOST_MIDI_CONTROLLER) dispatchAlwaysMidi(0x80u | ch, note, 0, true);
                if (input.hostNotes[ch][note] & HOST_MIDI_KEYBOARD) dispatchKeyboardMidi(0x80u | ch, note, 0);
            }
        }
        memset(input.hostSustain, 0, sizeof(input.hostSustain));
        memset(input.hostNotes, 0, sizeof(input.hostNotes));
        if (releaseSustain) {
            sustainActive = 0;
            refreshLightingFromState();
        }
        return;
    }
    if (!input.keyboard) return;
    for (unsigned ch = 0; ch < 16; ++ch) {
        if (input.sustain[ch]) dispatchKeyboardMidi(0xB0u | ch, 64, 0);
        for (unsigned note = 0; note < 128; ++note) {
            if (input.toggleDown[ch][note]) dispatchKeyboardMidi(0x80u | ch, note, 0);
        }
    }
    memset(input.sustain, 0, sizeof(input.sustain));
    memset(input.toggleDown, 0, sizeof(input.toggleDown));
}

void MidiContext::closeInput(MidiInput &input) {
    if (input.fd < 0) return;
    if (input.laneSerial && lane) {
        // Apply what the thread already read so every note it started is known before release.
        std::vector<MidiInputLane::Chunk> rest;
        lane->remove(input.laneSerial, rest);
        input.laneSerial = 0;
        const uint64_t now = monotonicMillis();
        for (const auto &chunk : rest)
            consumeInput(input, reinterpret_cast<const uint8_t *>(chunk.bytes.data()), chunk.bytes.size(), now,
                         chunk.dispatched);
    }
    input.laneSerial = 0;
    releaseKeyboardNotes(input);
    if (input.fd == fd) {
        scripts.stopMacros();
        (void)scripts.flushControllerMidi();
        scripts.controllerPendingSize = 0;
        scripts.controllerOutputFailed = false;
        fd = -1;
        devPath[0] = '\0';
        if (holdActive && app && app->audio) app->audio->stopHeldSfx();
        holdActive = 0;
    }
    close(input.fd);
    input.fd = -1;
    connected = std::any_of(inputs.begin(), inputs.end(), [](const MidiInput &device) { return device.fd >= 0; });
    if (!connected) scripts.usb.closeDevices();
    printf("[MIDI] DISCONNECTED %s\n", input.path);
    ScriptEvent event{};
    event.kind = ScriptEventKind::DeviceDisconnect;
    event.pressed = false;
    copyBounded(event.device, sizeof(event.device), input.path);
    scripts.dispatchMacroEvent(event);
}

int MidiContext::setDeviceMode(const char *id, bool keyboard) {
    if (!app || !app->config || !id || !id[0]) return RET_ERR;
    auto found = std::find_if(inputs.begin(), inputs.end(), [&](const MidiInput &input) {
        return input.fd >= 0 && strcmp(input.id, id) == 0;
    });
    if (found == inputs.end()) return RET_ERR;
    auto map = app->config->readMidiMapFile();
    size_t index = 0;
    while (index < map.deviceModes.size() && strcmp(map.deviceModes[index].id, id) != 0) ++index;
    if (index >= 32) return RET_ERR;
    if (index == map.deviceModes.size()) map.deviceModes.emplace_back();
    copyBounded(map.deviceModes[index].id, sizeof(map.deviceModes[index].id), id);
    map.deviceModes[index].keyboard = keyboard;
    if (app->config->writeMidiMapFile(&map) != RET_OK) return RET_ERR;
    cachedMidiMap = map;
    if (found->keyboard != keyboard) {
        if (found->laneSerial && lane) {
            lane->setKeyboard(found->laneSerial, keyboard);
            processInput(*found, monotonicMillis(), 0);
            if (found->fd < 0) return RET_OK;
        }
        releaseKeyboardNotes(*found);
        if (found->fd == fd) {
            scripts.stopMacros();
            if (holdActive && app->audio) app->audio->stopHeldSfx();
            holdActive = 0;
            for (unsigned note = 0; note < 128; ++note)
                sendLightNote(note, cachedMidiMap.globalLight.channel, 0);
            (void)scripts.flushControllerMidi();
            scripts.controllerPendingSize = 0;
            scripts.controllerOutputFailed = false;
            fd = -1;
            devPath[0] = '\0';
        }
        found->keyboard = keyboard;
        found->stream = {};
        found->runningStatus = 0;
        found->dataHave = 0;
        memset(found->toggleDown, 0, sizeof(found->toggleDown));
    }
    return RET_OK;
}