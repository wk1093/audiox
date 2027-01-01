#include "init.hpp"
#include "context.hpp"
#include "config/context.hpp"
#include "system.hpp"
#include "audio/gadget_volume.hpp"
#include "audio/context.hpp"
#include "midi/context.hpp"
#include "scripting/keyboard.hpp"

#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

static inline uint32_t usbAudioChannelMask(uint32_t channels) {
    if (channels == 0 || channels > 16) {
        return 0;
    }
    return (1u << channels) - 1u;
}

static inline uint32_t usbAudioChannelsFromMask(uint32_t mask) {
    if (mask == 0) {
        return 0;
    }

    uint32_t channels = 0;
    uint32_t m = mask;
    while ((m & 1u) != 0u) {
        ++channels;
        m >>= 1;
    }

    if (m != 0u || channels > 16U) {
        return 0;
    }
    return channels;
}

namespace {

static int prepareUsbGadget() {
    int fd = open(GADGET_UDC_NODE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return RET_OK;
        }
        printf("[INIT] [ERR] reading USB gadget binding failed: %s\n", strerror(errno));
        return RET_ERR;
    }

    char udc[128] = {};
    ssize_t n;
    do {
        n = read(fd, udc, sizeof(udc) - 1);
    } while (n < 0 && errno == EINTR);
    int saved_errno = errno;
    close(fd);
    if (n < 0) {
        printf("[INIT] [ERR] reading USB gadget binding failed: %s\n", strerror(saved_errno));
        return RET_ERR;
    }

    // Configfs outlives the runtime; a watchdog restart must release both
    // the controller and function references before changing their attributes.
    if (strspn(udc, " \t\r\n") < static_cast<size_t>(n)) {
        printf("[INIT] [INFO] unbinding existing USB gadget before setup\n");
        if (writeSysNode(GADGET_UDC_NODE, "\n") != RET_OK) {
            return RET_ERR;
        }
    }
    for (const char *link : {GADGET_CONFIG_LINK, GADGET_NETWORK_LINK, GADGET_MIDI_LINK, GADGET_KEYBOARD_LINK, GADGET_MEDIA_LINK}) {
        if (unlink(link) < 0 && errno != ENOENT) {
            printf("[INIT] [ERR] unlink %s before USB gadget setup failed: %s\n",
                   link, strerror(errno));
            return RET_ERR;
        }
    }
    return RET_OK;
}

static int configureMidiFunctions(const ConfigData &cfg) {
    for (const char *link : {GADGET_MIDI_LINK, GADGET_KEYBOARD_LINK, GADGET_MEDIA_LINK}) {
        if (unlink(link) < 0 && errno != ENOENT) {
            printf("[INIT] [ERR] Cannot unlink %s: %s\n", link, strerror(errno));
            return RET_ERR;
        }
    }
    if (cfg.midiPassthrough) {
        if (ensureDir(GADGET_MIDI_FUNC, 0755) != RET_OK ||
            writeSysNode(GADGET_MIDI_FUNC "/id", AUDIOX_MIDI_CARD_ID) != RET_OK ||
            writeSysNode(GADGET_MIDI_FUNC "/in_ports", "1\n") != RET_OK ||
            writeSysNode(GADGET_MIDI_FUNC "/out_ports", "1\n") != RET_OK ||
            symlink(GADGET_MIDI_FUNC, GADGET_MIDI_LINK) < 0) {
            printf("[INIT] [ERR] Cannot configure USB MIDI: %s\n", strerror(errno));
            return RET_ERR;
        }
    } else if (rmdir(GADGET_MIDI_FUNC) < 0 && errno != ENOENT) {
        printf("[INIT] [ERR] Cannot remove USB MIDI function: %s\n", strerror(errno));
        return RET_ERR;
    }
    if (cfg.keyboardMacros) {
        if (ensureDir(GADGET_KEYBOARD_FUNC, 0755) != RET_OK ||
            writeSysNode(GADGET_KEYBOARD_FUNC "/protocol", "0\n") != RET_OK ||
            writeSysNode(GADGET_KEYBOARD_FUNC "/subclass", "0\n") != RET_OK ||
            writeSysNodeU32(GADGET_KEYBOARD_FUNC "/report_length", SCRIPT_HID_REPORT_LENGTH) != RET_OK) return RET_ERR;
        int fd = open(GADGET_KEYBOARD_FUNC "/report_desc", O_WRONLY | O_CLOEXEC);
        if (fd < 0) {
            printf("[INIT] [ERR] Cannot open keyboard descriptor: %s\n", strerror(errno));
            return RET_ERR;
        }
        ssize_t n = write(fd, SCRIPT_HID_DESCRIPTOR, sizeof(SCRIPT_HID_DESCRIPTOR));
        int error = errno;
        close(fd);
        if (n != static_cast<ssize_t>(sizeof(SCRIPT_HID_DESCRIPTOR))) {
            printf("[INIT] [ERR] Cannot write keyboard/media descriptor: %s\n",
                   n < 0 ? strerror(error) : "short write");
            return RET_ERR;
        }
        if (symlink(GADGET_KEYBOARD_FUNC, GADGET_KEYBOARD_LINK) < 0) {
            printf("[INIT] [ERR] Cannot configure USB keyboard/media: %s\n", strerror(errno));
            return RET_ERR;
        }
    } else if (rmdir(GADGET_KEYBOARD_FUNC) < 0 && errno != ENOENT) {
        printf("[INIT] [ERR] Cannot remove USB keyboard function: %s\n", strerror(errno));
        return RET_ERR;
    }
    // Remove the old second HID function on upgrades/restarts. Report IDs keep
    // media keys within the original keyboard function's endpoint budget.
    if (rmdir(GADGET_MEDIA_FUNC) < 0 && errno != ENOENT) {
        printf("[INIT] [ERR] Cannot remove consumer control function: %s\n", strerror(errno));
        return RET_ERR;
    }
    return RET_OK;
}

static int validateAudioConfig(const ConfigData *cfg) {
    if (!cfg) {
        return RET_ERR;
    }

    uint32_t p_chmask = usbAudioChannelMask(cfg->playbackChannels);
    uint32_t c_chmask = usbAudioChannelMask(cfg->captureChannels);

    if (p_chmask == 0 || c_chmask == 0) {
        printf("[INIT] [WARN] invalid channel mask for USB audio gadget: playback=%u capture=%u\n",
               cfg->playbackChannels,
               cfg->captureChannels);
        return RET_WARN;
    }

    if (cfg->sampleRate < 8000 || cfg->sampleRate > 192000) {
        printf("[INIT] [WARN] invalid sample rate for USB audio gadget: %u\n", cfg->sampleRate);
        return RET_WARN;
    }

    if (cfg->sampleSize == 0 || cfg->sampleSize > 4) {
        printf("[INIT] [WARN] invalid sample size for USB audio gadget: %u\n", cfg->sampleSize);
        return RET_WARN;
    }

    return RET_OK;
}

// Windows keys device instances and cached audio endpoint names on the USB
// serial, so a per-board serial keeps boards distinct on one host.
static void usbSerialNumber(char *out, size_t outSize) {
    char raw[64] = {};
    int fd = open(BOARD_SERIAL_PATH, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, raw, sizeof(raw) - 1);
        close(fd);
        raw[n > 0 ? n : 0] = '\0';
    }

    char board[32] = {};
    size_t len = 0;
    for (const char *p = raw; *p && len < sizeof(board) - 1; ++p) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
            board[len++] = (*p >= 'a' && *p <= 'f') ? (char)(*p - 'a' + 'A') : *p;
        }
    }

    if (len == 0) {
        printf("[INIT] [WARN] board serial unavailable; using USB serial %s\n", AUDIOX_USB_SERIAL_FALLBACK);
        snprintf(out, outSize, "%s\n", AUDIOX_USB_SERIAL_FALLBACK);
        return;
    }
    snprintf(out, outSize, "%s%s\n", AUDIOX_USB_SERIAL_PREFIX, board);
}

static int applyAudioConfig(const ConfigData *cfg) {
    if (!cfg) {
        return RET_ERR;
    }

    uint32_t p_chmask = usbAudioChannelMask(cfg->playbackChannels);
    uint32_t c_chmask = usbAudioChannelMask(cfg->captureChannels);

    if (ensureDir(GADGET_ROOT, 0755) != RET_OK) return RET_ERR;

    if (writeSysNode(GADGET_ROOT "/idVendor", "0x6666\n") != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/idProduct", "0x0ad0\n") != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/bcdDevice", "0x0100\n") != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/bcdUSB", "0x0200\n") != RET_OK) return RET_ERR;

    if (ensureDir(GADGET_ROOT "/strings/0x409", 0755) != RET_OK) return RET_ERR;
    char serialNumber[64];
    usbSerialNumber(serialNumber, sizeof(serialNumber));
    if (writeSysNode(GADGET_ROOT "/strings/0x409/serialnumber", serialNumber) != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/strings/0x409/manufacturer", "AudioX\n") != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/strings/0x409/product", "AudioX\n") != RET_OK) return RET_ERR;

    if (ensureDir(GADGET_ROOT "/configs/c.1", 0755) != RET_OK) return RET_ERR;
    if (ensureDir(GADGET_ROOT "/configs/c.1/strings/0x409", 0755) != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_ROOT "/configs/c.1/strings/0x409/configuration", "UAC2 Audio Stream\n") != RET_OK) return RET_ERR;

    if (ensureDir(GADGET_UAC2_FUNC, 0755) != RET_OK) return RET_ERR;

    if (writeSysNodeU32(GADGET_UAC2_FUNC "/p_chmask", p_chmask) != RET_OK) return RET_ERR;
    if (writeSysNodeU32(GADGET_UAC2_FUNC "/c_chmask", c_chmask) != RET_OK) return RET_ERR;
    if (writeSysNodeU32(GADGET_UAC2_FUNC "/p_srate", cfg->sampleRate) != RET_OK) return RET_ERR;
    if (writeSysNodeU32(GADGET_UAC2_FUNC "/c_srate", cfg->sampleRate) != RET_OK) return RET_ERR;
    if (writeSysNodeU32(GADGET_UAC2_FUNC "/p_ssize", cfg->sampleSize) != RET_OK) return RET_ERR;
    if (writeSysNodeU32(GADGET_UAC2_FUNC "/c_ssize", cfg->sampleSize) != RET_OK) return RET_ERR;

    // Windows names the audio endpoints from these strings; the kernel default
    // function_name is "Source/Sink". p_* is device-to-host (host capture).
    struct NameSetting { const char *attr; const char *value; };
    static const NameSetting names[] = {
        {"function_name", AUDIOX_USB_AUDIO_NAME "\n"},
        {"if_ctrl_name", AUDIOX_USB_AUDIO_NAME " Control\n"},
        {"p_it_name", AUDIOX_USB_AUDIO_NAME " Capture\n"},
        {"p_ot_name", AUDIOX_USB_AUDIO_NAME " Capture\n"},
        {"p_it_ch_name", AUDIOX_USB_AUDIO_NAME " Capture Channels\n"},
        {"p_fu_vol_name", AUDIOX_USB_AUDIO_NAME " Capture Volume\n"},
        {"c_it_name", AUDIOX_USB_AUDIO_NAME " Playback\n"},
        {"c_ot_name", AUDIOX_USB_AUDIO_NAME " Playback\n"},
        {"c_it_ch_name", AUDIOX_USB_AUDIO_NAME " Playback Channels\n"},
        {"c_fu_vol_name", AUDIOX_USB_AUDIO_NAME " Playback Volume\n"},
    };
    for (const NameSetting &name : names) {
        char path[256];
        snprintf(path, sizeof(path), GADGET_UAC2_FUNC "/%s", name.attr);
        if (writeSysNode(path, name.value) != RET_OK) {
            printf("[INIT] [WARN] setting USB audio string %s failed: %s\n", path, strerror(errno));
        }
    }

    static const char *directions[] = {"p", "c"};
    for (const char *direction : directions) {
        char path[256];
        struct Setting { const char *name; int value; };
        const Setting settings[] = {
            {"mute_present", 1}, {"volume_present", 1},
            {"volume_min", audiox::usb::kVolumeMin},
            {"volume_max", audiox::usb::kVolumeMax},
            {"volume_res", audiox::usb::kVolumeResolution},
        };
        for (const Setting &setting : settings) {
            snprintf(path, sizeof(path), GADGET_UAC2_FUNC "/%s_%s", direction, setting.name);
            char value[32];
            snprintf(value, sizeof(value), "%d\n", setting.value);
            if (writeSysNode(path, value) != RET_OK) {
                printf("[INIT] [ERR] configuring USB audio control %s failed: %s\n", path, strerror(errno));
                return RET_ERR;
            }
        }
    }

    if (symlink(GADGET_UAC2_FUNC, GADGET_CONFIG_LINK) < 0 && errno != EEXIST) {
        printf("[INIT] [ERR] Symlink layout assignment failed: %s\n", strerror(errno));
        return RET_ERR;
    }

    printf("[INIT] [INFO] USB audio gadget config applied: playback=%u capture=%u rate=%u ssize=%u\n",
           cfg->playbackChannels,
           cfg->captureChannels,
           cfg->sampleRate,
           cfg->sampleSize);
    return RET_OK;
}


static int readCurrentAudioConfig(ConfigData *cfg) {
    if (!cfg) {
        return RET_ERR;
    }

    *cfg = ConfigData{};
    cfg->sampleRate = SAMPLE_RATE;
    cfg->playbackChannels = 2;
    cfg->captureChannels = 2;
    cfg->sampleSize = 2;

    uint32_t value = 0;
    if (readSysNodeU32(GADGET_UAC2_FUNC "/p_chmask", &value) == RET_OK) {
        uint32_t channels = usbAudioChannelsFromMask(value);
        if (channels > 0) {
            cfg->playbackChannels = channels;
        }
    }
    if (readSysNodeU32(GADGET_UAC2_FUNC "/c_chmask", &value) == RET_OK) {
        uint32_t channels = usbAudioChannelsFromMask(value);
        if (channels > 0) {
            cfg->captureChannels = channels;
        }
    }
    if (readSysNodeU32(GADGET_UAC2_FUNC "/c_srate", &value) == RET_OK && value > 0) {
        cfg->sampleRate = value;
    } else if (readSysNodeU32(GADGET_UAC2_FUNC "/p_srate", &value) == RET_OK && value > 0) {
        cfg->sampleRate = value;
    }
    if (readSysNodeU32(GADGET_UAC2_FUNC "/c_ssize", &value) == RET_OK && value > 0) {
        cfg->sampleSize = value;
    } else if (readSysNodeU32(GADGET_UAC2_FUNC "/p_ssize", &value) == RET_OK && value > 0) {
        cfg->sampleSize = value;
    }

    return RET_OK;
}

} // namespace

int setupAudioGadget(void *_context) {
    Audiox *context = (Audiox *)_context;
    if (!context) {
        return RET_ERR;
    }

    if (!context->config) {
        printf("[INIT] [WARN] config store unavailable during USB audio gadget setup\n");
        return RET_WARN;
    }

    ConfigData cfg = context->config->readConfigFile();
    int valid = validateAudioConfig(&cfg);
    if (valid != RET_OK) {
        return valid;
    }

    if (prepareUsbGadget() != RET_OK) {
        return RET_ERR;
    }
    if (applyAudioConfig(&cfg) != RET_OK) return RET_ERR;
    return configureMidiFunctions(cfg);
}

int reloadAudioGadget(void *_context) {
    Audiox *context = (Audiox *)_context;
    if (!context) {
        return RET_ERR;
    }
    if (!context->config) {
        printf("[INIT] [WARN] config store unavailable during USB audio gadget reload\n");
        return RET_WARN;
    }

    ConfigData nextCfg = {};
    int configSourceIsStaging = 0;
    int stagedRc = context->config->readStagingConfigFile(&nextCfg);
    if (stagedRc == RET_OK) {
        configSourceIsStaging = 1;
    } else if (stagedRc == RET_ERR) {
        printf("[INIT] [ERR] Cannot read staged USB configuration\n");
        return RET_ERR;
    } else {
        nextCfg = context->config->readConfigFile();
    }
    int valid = validateAudioConfig(&nextCfg);
    if (valid != RET_OK) {
        return valid;
    }
    if (context->audio) {
        context->audio->gadgetVolume.reset();
    }
    if (context->midi) context->midi->scripts.usb.closeDevices();

    ConfigData prevCfg;
    (void)readCurrentAudioConfig(&prevCfg);
    ConfigData saved = context->config->readConfigFile();
    prevCfg.midiPassthrough = saved.midiPassthrough;
    prevCfg.keyboardMacros = saved.keyboardMacros;
    auto restore = [&]() {
        if (writeSysNode(GADGET_UDC_NODE, "\n") != RET_OK ||
            (unlink(GADGET_CONFIG_LINK) < 0 && errno != ENOENT) ||
            applyAudioConfig(&prevCfg) != RET_OK ||
            configureMidiFunctions(prevCfg) != RET_OK ||
            bindUsbGadget(context) != RET_OK) {
            printf("[INIT] [ERR] USB configuration rollback failed\n");
        }
    };

    int unbound = 0;
    if (writeSysNode(GADGET_UDC_NODE, "\n") == RET_OK) {
        unbound = 1;
    } else if (writeSysNode(GADGET_UDC_NODE, "") == RET_OK) {
        unbound = 1;
    }
    if (unbound) {
        usleep(20000);
    } else {
        printf("[INIT] [ERR] USB gadget unbind failed before reload\n");
        return RET_ERR;
    }

    if (unlink(GADGET_CONFIG_LINK) < 0 && errno != ENOENT) {
        printf("[INIT] [WARN] failed to unlink audio gadget config link: %s\n", strerror(errno));
    }

    int ret = applyAudioConfig(&nextCfg);
    if (ret == RET_OK) ret = configureMidiFunctions(nextCfg);
    if (ret != RET_OK) {
        printf("[INIT] [WARN] USB audio gadget reload failed; restoring previous config\n");
        restore();
        return ret;
    }

    ret = bindUsbGadget(context);
    if (ret != RET_OK) {
        printf("[INIT] [WARN] USB gadget rebind failed after reload; restoring previous config\n");
        restore();
        return ret;
    }

    if (configSourceIsStaging) {
        // The staged file only carries USB settings; keep the live WebUI preferences.
        nextCfg.updateNotificationsOff = saved.updateNotificationsOff;
        nextCfg.updateChannel = saved.updateChannel;
        nextCfg.hatV1Confirmed = saved.hatV1Confirmed;
        nextCfg.hatFanCurve = saved.hatFanCurve;
        nextCfg.easyMode = saved.easyMode;
        nextCfg.features = saved.features;
        nextCfg.easyModePrevFeatures = saved.easyModePrevFeatures;
        if (context->config->writeConfigFile(&nextCfg) < 0) {
            printf("[INIT] [WARN] gadget reload succeeded but failed to commit staged config\n");
            restore();
            return RET_ERR;
        }
        if (unlink(CONFIG_STAGING_FILE_PATH) < 0 && errno != ENOENT) {
            printf("[INIT] [WARN] failed to remove %s after successful reload: %s\n",
                   CONFIG_STAGING_FILE_PATH,
                   strerror(errno));
        }
    }

    return RET_OK;
}

int setupNetworkGadget(void *_context) {
    Audiox *context = (Audiox *)_context;
    if (!context) {
        return RET_ERR;
    }

    if (ensureDir(GADGET_ROOT, 0755) != RET_OK) return RET_ERR;
    if (ensureDir(GADGET_ROOT "/configs", 0755) != RET_OK) return RET_ERR;
    if (ensureDir(GADGET_ROOT "/configs/c.1", 0755) != RET_OK) return RET_ERR;
    if (ensureDir(GADGET_NETWORK_FUNC, 0755) != RET_OK) return RET_ERR;

    if (writeSysNode(GADGET_NETWORK_FUNC "/dev_addr", "02:00:00:00:00:02\n") != RET_OK) return RET_ERR;
    if (writeSysNode(GADGET_NETWORK_FUNC "/host_addr", "02:00:00:00:00:01\n") != RET_OK) return RET_ERR;

    if (symlink(GADGET_NETWORK_FUNC, GADGET_NETWORK_LINK) < 0 && errno != EEXIST) {
        printf("[INIT] [ERR] Symlink layout assignment failed: %s\n", strerror(errno));
        return RET_ERR;
    }

    return RET_OK;
}

int bindUsbGadget(void *_context) {
    Audiox *context = (Audiox *)_context;
    if (!context) {
        return RET_ERR;
    }

    if (writeSysNode(GADGET_UDC_NODE, GADGET_UDC_NAME) != RET_OK) {
        printf("[INIT] [ERR] failed to bind USB gadget to UDC '%s': %s\n", GADGET_UDC_NAME, strerror(errno));
        return RET_ERR;
    }

    return RET_OK;
}
