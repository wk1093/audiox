#include "audio/context.hpp"
#include "json.hpp"

#include "audio/alsa_pcm.h"
#include "config/context.hpp"

#include <algorithm>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

struct ProbeItem {
    uint32_t card;
    uint32_t device;
    uint8_t hasPlayback;
    uint8_t hasCapture;
    char playbackPath[128];
    char capturePath[128];
    char nodeName[64];
};

static int parsePcmName(const char *name, uint32_t *card, uint32_t *device, uint8_t *playback) {
    if (!name || !card || !device || !playback) {
        return RET_ERR;
    }

    unsigned c = 0;
    unsigned d = 0;
    char suffix = 0;
    if (sscanf(name, "pcmC%uD%u%c", &c, &d, &suffix) != 3) {
        return RET_ERR;
    }

    if (suffix != 'p' && suffix != 'c') {
        return RET_ERR;
    }

    *card = (uint32_t)c;
    *device = (uint32_t)d;
    *playback = (suffix == 'p') ? 1 : 0;
    return RET_OK;
}

static bool pathExists(const char *path) {
    struct stat st;
    return (path && stat(path, &st) == 0);
}

static bool isUsbLikeNode(const char *nodeName) {
    if (!nodeName) {
        return false;
    }

    return strstr(nodeName, "USB") != nullptr || strstr(nodeName, "usb") != nullptr;
}

static void trimAsciiSpace(char *text) {
    if (!text || !text[0]) {
        return;
    }

    char *start = text;
    while (*start && isspace((unsigned char)*start)) {
        ++start;
    }

    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }

    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[len - 1] = '\0';
        --len;
    }
}

static int readProcTextFile(const char *path, char *out, size_t outSize) {
    if (!path || !out || outSize == 0) {
        return RET_ERR;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return RET_ERR;
    }

    ssize_t got = read(fd, out, outSize - 1);
    close(fd);
    if (got <= 0) {
        out[0] = '\0';
        return RET_ERR;
    }

    out[(size_t)got] = '\0';
    trimAsciiSpace(out);
    return RET_OK;
}

static int loadCardId(uint32_t card, char *out, size_t outSize) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%u/id", (unsigned)card);
    return readProcTextFile(path, out, outSize);
}

static int hatCardChannels(uint32_t card, const char *cardId) {
    char node[128];
    snprintf(node, sizeof(node), "/sys/class/sound/card%u/device/of_node", (unsigned)card);
    struct stat actual{}, expected{};
    if (stat(node, &actual) != 0 ||
        stat("/sys/firmware/devicetree/base/audiox-sound", &expected) != 0 ||
        actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino) {
        return 0;
    }
    if (!cardId) return -1;
    if (strncasecmp(cardId, "AudioXv1Pi4", 11) == 0 &&
        (cardId[11] == '\0' || cardId[11] == '_')) return 2;
    if (strncasecmp(cardId, "AudioXv1Pi5", 11) == 0 &&
        (cardId[11] == '\0' || cardId[11] == '_')) return 8;
    return -1;
}

static void sanitizeCardIdSlug(const char *cardId, char *out, size_t outSize);

static int loadUsbStableCardId(uint32_t card, char *out, size_t outSize) {
    if (!out || outSize == 0) {
        return RET_ERR;
    }

    char linkPath[96];
    char currentPath[PATH_MAX];
    snprintf(linkPath, sizeof(linkPath), "/sys/class/sound/card%u/device", (unsigned)card);
    if (!realpath(linkPath, currentPath)) {
        return RET_ERR;
    }

    for (unsigned depth = 0; depth < 8; ++depth) {
        char vendorPath[PATH_MAX + 16];
        char productPath[PATH_MAX + 16];
        char serialPath[PATH_MAX + 16];
        char vendor[16] = {};
        char product[16] = {};
        char serial[128] = {};
        snprintf(vendorPath, sizeof(vendorPath), "%s/idVendor", currentPath);
        snprintf(productPath, sizeof(productPath), "%s/idProduct", currentPath);
        if (readProcTextFile(vendorPath, vendor, sizeof(vendor)) == RET_OK &&
            readProcTextFile(productPath, product, sizeof(product)) == RET_OK &&
            strlen(vendor) == 4 && strlen(product) == 4) {
            bool validIds = true;
            for (size_t i = 0; i < 4; ++i) {
                if (!isxdigit((unsigned char)vendor[i]) || !isxdigit((unsigned char)product[i])) {
                    validIds = false;
                    break;
                }
                vendor[i] = (char)tolower((unsigned char)vendor[i]);
                product[i] = (char)tolower((unsigned char)product[i]);
            }
            if (!validIds) {
                return RET_ERR;
            }

            snprintf(serialPath, sizeof(serialPath), "%s/serial", currentPath);
            if (readProcTextFile(serialPath, serial, sizeof(serial)) == RET_OK && serial[0]) {
                uint64_t serialHash = 14695981039346656037ULL;
                for (const unsigned char *p = (const unsigned char *)serial; *p; ++p) {
                    serialHash ^= *p;
                    serialHash *= 1099511628211ULL;
                }
                snprintf(out, outSize, "usb-%s-%s-s%016llx", vendor, product,
                         (unsigned long long)serialHash);
            } else {
                const char *port = strrchr(currentPath, '/');
                port = port ? port + 1 : currentPath;
                char portSlug[32] = {};
                sanitizeCardIdSlug(port, portSlug, sizeof(portSlug));
                snprintf(out, outSize, "usb-%s-%s-p%s", vendor, product, portSlug);
            }
            return out[0] ? RET_OK : RET_ERR;
        }

        char *slash = strrchr(currentPath, '/');
        if (!slash || slash == currentPath) {
            break;
        }
        *slash = '\0';
    }

    return RET_ERR;
}

// Sanitize an ALSA card ID into a stable lowercase slug for routing node IDs.
// Result contains only [a-z0-9_]; adjacent/leading/trailing underscores are collapsed.
static void sanitizeCardIdSlug(const char *cardId, char *out, size_t outSize) {
    if (!out || outSize == 0) {
        return;
    }
    out[0] = '\0';
    if (!cardId || !cardId[0]) {
        return;
    }

    size_t wi = 0;
    bool lastWasUnderscore = true; // suppress leading underscore
    for (size_t ri = 0; cardId[ri] && wi < outSize - 1; ++ri) {
        unsigned char c = (unsigned char)cardId[ri];
        if (isalnum(c)) {
            out[wi++] = (char)tolower(c);
            lastWasUnderscore = false;
        } else if (!lastWasUnderscore) {
            out[wi++] = '_';
            lastWasUnderscore = true;
        }
    }
    out[wi] = '\0';

    // Strip trailing underscore
    while (wi > 0 && out[wi - 1] == '_') {
        out[--wi] = '\0';
    }
}

static int loadPcmLabel(uint32_t card, uint32_t device, char *out, size_t outSize) {
    if (!out || outSize == 0) {
        return RET_ERR;
    }

    out[0] = '\0';
    FILE *fp = fopen("/proc/asound/pcm", "r");
    if (!fp) {
        return RET_ERR;
    }

    char line[256];
    while (fgets(line, sizeof(line), fp) != nullptr) {
        unsigned lineCard = 0;
        unsigned lineDevice = 0;
        char label[128] = {0};
        if (sscanf(line, "%u-%u: %127[^:]", &lineCard, &lineDevice, label) != 3) {
            continue;
        }
        if (lineCard != card || lineDevice != device) {
            continue;
        }

        trimAsciiSpace(label);
        snprintf(out, outSize, "%s", label);
        fclose(fp);
        return out[0] ? RET_OK : RET_ERR;
    }

    fclose(fp);
    return RET_ERR;
}

static int loadCardStreamLabel(uint32_t card, char *out, size_t outSize) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%u/stream0", (unsigned)card);

    if (readProcTextFile(path, out, outSize) != RET_OK || !out[0]) {
        return RET_ERR;
    }

    char *colon = strstr(out, " : ");
    if (colon) {
        *colon = '\0';
    }
    trimAsciiSpace(out);
    return out[0] ? RET_OK : RET_ERR;
}

static int loadCardStreamChannelCaps(uint32_t card,
                                     uint8_t *playbackMax,
                                     uint8_t *captureMax) {
    if (!playbackMax || !captureMax) {
        return RET_ERR;
    }

    *playbackMax = 0;
    *captureMax = 0;

    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%u/stream0", (unsigned)card);

    FILE *fp = fopen(path, "r");
    if (!fp) {
        return RET_ERR;
    }

    enum {
        STREAM_DIR_NONE = 0,
        STREAM_DIR_PLAYBACK = 1,
        STREAM_DIR_CAPTURE = 2,
    } dir = STREAM_DIR_NONE;

    char line[256];
    while (fgets(line, sizeof(line), fp) != nullptr) {
        trimAsciiSpace(line);
        if (!line[0]) {
            continue;
        }

        if (strncasecmp(line, "Playback:", 9) == 0) {
            dir = STREAM_DIR_PLAYBACK;
            continue;
        }
        if (strncasecmp(line, "Capture:", 8) == 0) {
            dir = STREAM_DIR_CAPTURE;
            continue;
        }

        const char *needle = "Channels:";
        char *channelsField = strstr(line, needle);
        if (!channelsField) {
            continue;
        }

        channelsField += strlen(needle);
        while (*channelsField && isspace((unsigned char)*channelsField)) {
            ++channelsField;
        }

        char *endp = nullptr;
        long channels = strtol(channelsField, &endp, 10);
        if (endp == channelsField || channels <= 0) {
            continue;
        }

        uint8_t ch = (channels > 16) ? 16U : (uint8_t)channels;
        if (dir == STREAM_DIR_PLAYBACK || dir == STREAM_DIR_NONE) {
            if (ch > *playbackMax) {
                *playbackMax = ch;
            }
        }
        if (dir == STREAM_DIR_CAPTURE || dir == STREAM_DIR_NONE) {
            if (ch > *captureMax) {
                *captureMax = ch;
            }
        }
    }

    fclose(fp);
    return (*playbackMax > 0 || *captureMax > 0) ? RET_OK : RET_ERR;
}

static bool containsTokenNoCase(const char *text, const char *token) {
    if (!text || !token || !token[0]) {
        return false;
    }

    size_t textLen = strlen(text);
    size_t tokenLen = strlen(token);
    if (tokenLen > textLen) {
        return false;
    }

    for (size_t i = 0; i + tokenLen <= textLen; ++i) {
        size_t j = 0;
        while (j < tokenLen) {
            unsigned char a = (unsigned char)text[i + j];
            unsigned char b = (unsigned char)token[j];
            if (tolower(a) != tolower(b)) {
                break;
            }
            ++j;
        }
        if (j == tokenLen) {
            return true;
        }
    }

    return false;
}

static bool isGenericUsbLabel(const char *text) {
    if (!text || !text[0]) {
        return false;
    }

    return strcasecmp(text, "Audio") == 0 ||
           strcasecmp(text, "USB Audio") == 0 ||
           strcasecmp(text, "AudioX") == 0;
}

static bool isUsbGadgetIdentity(const char *cardId,
                                const char *pcmLabel,
                                const char *streamLabel) {
    const char *fields[] = {cardId, pcmLabel, streamLabel};
    for (size_t i = 0; i < (sizeof(fields) / sizeof(fields[0])); ++i) {
        const char *field = fields[i];
        if (!field || !field[0]) {
            continue;
        }
        if (containsTokenNoCase(field, "audiox") ||
            containsTokenNoCase(field, "uac2") ||
            containsTokenNoCase(field, "gadget")) {
            return true;
        }
    }

    return false;
}

static void buildDisplayName(uint32_t card,
                             uint32_t device,
                             char *out,
                             size_t outSize,
                             uint8_t *isGadgetOut,
                             uint8_t *isUsbOut) {
    if (!out || outSize == 0) {
        return;
    }

    char cardId[64] = {0};
    char pcmLabel[128] = {0};
    char streamLabel[160] = {0};
    int haveCardId = (loadCardId(card, cardId, sizeof(cardId)) == RET_OK && cardId[0]);
    int havePcmLabel = (loadPcmLabel(card, device, pcmLabel, sizeof(pcmLabel)) == RET_OK && pcmLabel[0]);
    int haveStreamLabel = (loadCardStreamLabel(card, streamLabel, sizeof(streamLabel)) == RET_OK && streamLabel[0]);
    uint8_t isGadget = isUsbGadgetIdentity(haveCardId ? cardId : nullptr,
                                           havePcmLabel ? pcmLabel : nullptr,
                                           haveStreamLabel ? streamLabel : nullptr) ? 1U : 0U;
    uint8_t isUsb = isGadget;

    if (!isUsb && havePcmLabel && isUsbLikeNode(pcmLabel)) {
        isUsb = 1;
    }
    if (!isUsb && haveCardId && isUsbLikeNode(cardId)) {
        isUsb = 1;
    }
    if (!isUsb && haveStreamLabel && isUsbLikeNode(streamLabel)) {
        isUsb = 1;
    }

    if (haveStreamLabel && (isGadget || isGenericUsbLabel(haveCardId ? cardId : nullptr) || isGenericUsbLabel(havePcmLabel ? pcmLabel : nullptr))) {
        snprintf(out, outSize, "%s", streamLabel);
    } else if (haveCardId && havePcmLabel && strcasecmp(cardId, pcmLabel) != 0) {
        snprintf(out, outSize, "%s (%s)", cardId, pcmLabel);
    } else if (havePcmLabel) {
        snprintf(out, outSize, "%s", pcmLabel);
    } else if (haveCardId) {
        snprintf(out, outSize, "%s", cardId);
    } else {
        snprintf(out, outSize, "ALSA card %u device %u", (unsigned)card, (unsigned)device);
    }

    if (isGadgetOut) {
        *isGadgetOut = isGadget;
    }
    if (isUsbOut) {
        *isUsbOut = isUsb;
    }
}

static unsigned probePcmChannels(uint32_t card, uint32_t device, int isCapture) {
    char pcmName[64];
    snprintf(pcmName, sizeof(pcmName), "hw:%u,%u", (unsigned)card, (unsigned)device);
    if (!pcmName[0]) {
        return 0;
    }

    const unsigned rates[] = {SAMPLE_RATE, AUDIO_INPUT_FALLBACK_RATE};
    const unsigned maxProbeChannels = 16;

    for (size_t rateIndex = 0; rateIndex < (sizeof(rates) / sizeof(rates[0])); ++rateIndex) {
        snd_pcm_t *pcm = nullptr;
        int openRc = snd_pcm_open(&pcm,
                                  pcmName,
                                  isCapture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK,
                                  SND_PCM_NONBLOCK);
        if (openRc < 0) {
            return 2;
        }

        snd_pcm_hw_params_t *hw = nullptr;
        int rc = snd_pcm_hw_params_malloc(&hw);
        if (rc < 0) {
            snd_pcm_close(pcm);
            continue;
        }

        rc = snd_pcm_hw_params_any(pcm, hw);
        if (rc >= 0) {
            rc = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
        }
        if (rc >= 0) {
            rc = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
        }
        if (rc >= 0) {
            unsigned int rateNear = rates[rateIndex];
            rc = snd_pcm_hw_params_set_rate_near(pcm, hw, &rateNear, nullptr);
        }

        unsigned detected = 0;
        if (rc >= 0) {
            unsigned int chMax = 0;
            if (snd_pcm_hw_params_get_channels_max(hw, &chMax) == 0 && chMax > 0) {
                unsigned int start = (chMax > maxProbeChannels) ? maxProbeChannels : chMax;
                for (unsigned int ch = start; ch >= 1; --ch) {
                    if (snd_pcm_hw_params_test_channels(pcm, hw, ch) == 0) {
                        detected = ch;
                        break;
                    }
                }
            }
        }

        snd_pcm_hw_params_free(hw);
        snd_pcm_close(pcm);
        if (detected > 0) {
            return detected;
        }
    }

    return 2;
}

} // namespace

size_t AudioContext::copyDeviceInfos(AudioDeviceInfo *out, size_t cap) const {
    if (!out || cap == 0) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(devicesMutex);
    
    // Collect devices into a vector for deterministic sorting
    std::vector<AudioDeviceInfo> collected;
    for (const auto &it : devices) {
        collected.push_back(it.second);
    }
    
    // Sort by card/device index for deterministic order
    std::sort(collected.begin(), collected.end(),
        [](const AudioDeviceInfo &a, const AudioDeviceInfo &b) {
            if (a.cardIndex != b.cardIndex) {
                return a.cardIndex < b.cardIndex;
            }
            return a.deviceIndex < b.deviceIndex;
        });
    
    size_t copied = 0;
    for (const auto &info : collected) {
        if (copied >= cap) {
            break;
        }
        out[copied++] = info;
    }

    return copied;
}

int AudioContext::buildDevicesJson(char *out, size_t out_sz) const {
    if (!out || out_sz == 0) {
        return RET_ERR;
    }

    size_t used = 0;
    int n = snprintf(out + used, out_sz - used, "{\"ok\":true,\"devices\":[");
    if (n < 0 || (size_t)n >= out_sz - used) {
        return RET_ERR;
    }
    used += (size_t)n;

    std::lock_guard<std::mutex> lock(devicesMutex);
    
    // Collect and sort devices for deterministic JSON output
    std::vector<AudioDeviceInfo> sorted;
    for (const auto &it : devices) {
        sorted.push_back(it.second);
    }
    std::sort(sorted.begin(), sorted.end(),
        [](const AudioDeviceInfo &a, const AudioDeviceInfo &b) {
            if (a.cardIndex != b.cardIndex) {
                return a.cardIndex < b.cardIndex;
            }
            return a.deviceIndex < b.deviceIndex;
        });
    
    size_t idx = 0;
    for (const auto &d : sorted) {
        n = snprintf(
            out + used,
            out_sz - used,
            "%s{\"handle\":%u,\"generation\":%u,\"card\":%u,\"device\":%u,\"playback\":%u,\"capture\":%u,\"playbackChannels\":%u,\"captureChannels\":%u,\"usb\":%u,\"gadget\":%u,\"node\":\"%s\",\"path\":\"%s\",\"name\":\"%s\",\"stableCardId\":\"%s\"}",
            (idx == 0) ? "" : ",",
            (unsigned)d.handle,
            (unsigned)d.generation,
            (unsigned)d.cardIndex,
            (unsigned)d.deviceIndex,
            (unsigned)d.hasPlayback,
            (unsigned)d.hasCapture,
            (unsigned)d.playbackChannels,
            (unsigned)d.captureChannels,
            (unsigned)d.isUsb,
            (unsigned)d.isGadget,
            audiox::json::escape(d.nodeName).c_str(),
            audiox::json::escape(d.devPath).c_str(),
            audiox::json::escape(d.displayName).c_str(),
            audiox::json::escape(d.stableCardId).c_str());
        if (n < 0 || (size_t)n >= out_sz - used) {
            return RET_ERR;
        }
        used += (size_t)n;
        idx++;
    }

    n = snprintf(out + used, out_sz - used, "]}");
    if (n < 0 || (size_t)n >= out_sz - used) {
        return RET_ERR;
    }

    return RET_OK;
}

int AudioContext::rescanDevices() {
    std::lock_guard<std::mutex> scanLock(rescanMutex);
    DIR *dir = opendir("/dev/snd");
    if (!dir) {
        if (errno != ENOENT) {
            printf("[AUDIO] [WARN] cannot scan /dev/snd: %s\n", strerror(errno));
            return RET_ERR;
        }
        std::lock_guard<std::mutex> lock(devicesMutex);
        if (!devices.empty()) {
            audiox::audioHealth.devicesChanged();
            deviceGeneration.fetch_add(1, std::memory_order_release);
        }
        devices.clear();
        pathToHandle.clear();
        return RET_WARN;
    }

    std::unordered_map<uint64_t, ProbeItem> grouped;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        uint32_t card = 0;
        uint32_t device = 0;
        uint8_t playback = 0;
        if (parsePcmName(ent->d_name, &card, &device, &playback) != RET_OK) {
            continue;
        }

        uint64_t key = ((uint64_t)card << 32ULL) | (uint64_t)device;
        auto found = grouped.find(key);
        if (found == grouped.end()) {
            ProbeItem p{};
            p.card = card;
            p.device = device;
            snprintf(p.nodeName, sizeof(p.nodeName), "card%u-device%u", (unsigned)card, (unsigned)device);
            if (playback) {
                p.hasPlayback = 1;
                snprintf(p.playbackPath,
                         sizeof(p.playbackPath),
                         "/dev/snd/pcmC%uD%up",
                         (unsigned)card,
                         (unsigned)device);
            } else {
                p.hasCapture = 1;
                snprintf(p.capturePath,
                         sizeof(p.capturePath),
                         "/dev/snd/pcmC%uD%uc",
                         (unsigned)card,
                         (unsigned)device);
            }
            grouped.emplace(key, p);
        } else {
            if (playback) {
                found->second.hasPlayback = 1;
                snprintf(found->second.playbackPath,
                         sizeof(found->second.playbackPath),
                         "/dev/snd/pcmC%uD%up",
                         (unsigned)card,
                         (unsigned)device);
            } else {
                found->second.hasCapture = 1;
                snprintf(found->second.capturePath,
                         sizeof(found->second.capturePath),
                         "/dev/snd/pcmC%uD%uc",
                         (unsigned)card,
                         (unsigned)device);
            }
        }
    }
    closedir(dir);

    ConfigData gadgetConfig = {};
    int haveGadgetConfig = 0;
    if (app && app->config) {
        gadgetConfig = app->config->readConfigFile();
        haveGadgetConfig = 1;
    }

    std::unordered_map<AudioHandle, AudioDeviceInfo> next;
    std::unordered_map<std::string, AudioHandle> nextPath;

    // Sort devices deterministically by card/device index to ensure
    // consistent enumeration order regardless of ALSA hotplug timing
    std::vector<std::pair<uint64_t, ProbeItem>> sortedDevices;
    for (const auto &it : grouped) {
        sortedDevices.emplace_back(it.first, it.second);
    }
    std::sort(sortedDevices.begin(), sortedDevices.end(),
        [](const auto &a, const auto &b) { return a.first < b.first; });

    for (const auto &it : sortedDevices) {
        const ProbeItem &p = it.second;
        const char *preferredPath = p.hasPlayback ? p.playbackPath : p.capturePath;

        AudioHandle handle = 0;
        auto oldPath = pathToHandle.find(std::string(preferredPath));
        if (oldPath != pathToHandle.end()) {
            handle = oldPath->second;
        } else {
            handle = nextHandle++;
            if (nextHandle == 0) {
                nextHandle = 1;
            }
        }

        AudioDeviceInfo info{};
        info.handle = handle;
        info.generation = deviceGeneration.load(std::memory_order_relaxed);
        info.cardIndex = p.card;
        info.deviceIndex = p.device;
        info.hasPlayback = p.hasPlayback;
        info.hasCapture = p.hasCapture;
        info.isUsb = 0;
        info.isGadget = 0;
        char rawCardId[64] = {};
        (void)loadCardId(p.card, rawCardId, sizeof(rawCardId));
        const int hatChannels = hatCardChannels(p.card, rawCardId);
        if (hatChannels < 0) {
            printf("[AUDIO] [ERR] AudioX HAT card %u has an unrecognized ALSA ID; ignoring it\n",
                   (unsigned)p.card);
            continue;
        }
        info.hatChannels = static_cast<uint8_t>(hatChannels);
        info.playbackChannels = (uint8_t)(p.hasPlayback ?
            (info.hatChannels ? info.hatChannels : probePcmChannels(p.card, p.device, 0)) : 0);
        info.captureChannels = (uint8_t)(p.hasCapture ?
            (info.hatChannels ? info.hatChannels : probePcmChannels(p.card, p.device, 1)) : 0);
        uint8_t streamPlaybackMax = 0;
        uint8_t streamCaptureMax = 0;
        if (!info.hatChannels &&
            loadCardStreamChannelCaps(p.card, &streamPlaybackMax, &streamCaptureMax) == RET_OK) {
            if (info.hasPlayback && streamPlaybackMax > info.playbackChannels) {
                info.playbackChannels = streamPlaybackMax;
            }
            if (info.hasCapture && streamCaptureMax > info.captureChannels) {
                info.captureChannels = streamCaptureMax;
            }
        }
        snprintf(info.nodeName, sizeof(info.nodeName), "%s", p.nodeName);
        snprintf(info.devPath, sizeof(info.devPath), "%s", preferredPath);
        buildDisplayName(p.card,
                         p.device,
                         info.displayName,
                         sizeof(info.displayName),
                         &info.isGadget,
                         &info.isUsb);
        if (info.hatChannels) {
            info.isGadget = 0;
            info.isUsb = 0;
        }

        // Preserve the ALSA ID as an alias while preferring physical USB identity.
        {
            if (rawCardId[0]) {
                sanitizeCardIdSlug(rawCardId, info.legacyCardId, sizeof(info.legacyCardId));
            }
            snprintf(info.stableCardId, sizeof(info.stableCardId), "%s", info.legacyCardId);
            if (loadUsbStableCardId(p.card, info.stableCardId, sizeof(info.stableCardId)) == RET_OK) {
                info.isUsb = 1;
            }
            if (!info.stableCardId[0]) {
                // Fallback: use card index so the field is never empty.
                snprintf(info.stableCardId, sizeof(info.stableCardId), "card%u", (unsigned)p.card);
            }
        }
        if (info.isGadget && haveGadgetConfig) {
            if (info.hasPlayback) {
                info.playbackChannels = (uint8_t)gadgetConfig.playbackChannels;
            }
            if (info.hasCapture) {
                info.captureChannels = (uint8_t)gadgetConfig.captureChannels;
            }
        }

        if (!pathExists(info.devPath)) {
            continue;
        }

        next.emplace(handle, info);
        nextPath.emplace(std::string(info.devPath), handle);
    }

    {
        std::lock_guard<std::mutex> lock(devicesMutex);
        bool changed = next.size() != devices.size();
        for (const auto &entry : next) {
            const auto previous = devices.find(entry.first);
            if (previous == devices.end() ||
                strcmp(entry.second.devPath, previous->second.devPath) != 0 ||
                strcmp(entry.second.stableCardId, previous->second.stableCardId) != 0 ||
                strcmp(entry.second.displayName, previous->second.displayName) != 0 ||
                entry.second.isGadget != previous->second.isGadget ||
                entry.second.hatChannels != previous->second.hatChannels ||
                entry.second.playbackChannels != previous->second.playbackChannels ||
                entry.second.captureChannels != previous->second.captureChannels ||
                entry.second.hasPlayback != previous->second.hasPlayback ||
                entry.second.hasCapture != previous->second.hasCapture) {
                changed = true;
                break;
            }
        }
        if (changed) {
            audiox::audioHealth.devicesChanged();
            deviceGeneration.fetch_add(1, std::memory_order_release);
        }
        for (auto &entry : next) {
            entry.second.generation = deviceGeneration.load(std::memory_order_relaxed);
        }
        devices.swap(next);
        pathToHandle.swap(nextPath);
    }

    return RET_OK;
}
