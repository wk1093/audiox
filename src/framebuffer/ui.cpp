#include "framebuffer/context.hpp"

#include "audio/context.hpp"
#include "bluetooth/context.hpp"
#include "bluetooth/route_id.hpp"
#include "config/context.hpp"
#include "midi/context.hpp"
#include "touch/context.hpp"
#include "system_history.hpp"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <cmath>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/reboot.h>

static uint8_t* boot_logo_data = nullptr;
static constexpr int kButtonDragThresholdPx = 12;
static constexpr int kMaxUiDevices = 32 + BT_MAX_DEVICES;
static constexpr uint64_t kBluetoothMeterKey = 1ULL << 63;
static constexpr int kChannelMeterMax = 16;
static constexpr int kMeterSmoothingSlots = kMaxUiDevices * kChannelMeterMax * 2;
static constexpr float kMeterAttackTauMs = 45.0f;
static constexpr float kMeterReleaseTauMs = 180.0f;
static constexpr int kMeterLabelH = 8;
static constexpr int kMeterBarH = 2;
static constexpr int kMeterGap = 2;
static constexpr int kMeterLabelToBarsGap = 3;
static constexpr int kMeterTopPad = 3;

struct SystemMetricsState {
    uint64_t lastUpdateMs{0};
    audiox::system::CpuTimes previousCpu;
    uint64_t memTotalKb{0};
    uint64_t memUsedKb{0};
    float cpuUsage{0.0f};
    float ramUsage{0.0f};
    bool hasCpuSample{false};
};

struct ScrollAreaState {
    bool wasTouchDown{false};
    bool tracking{false};
    bool dragged{false};
    int startX{0};
    int startY{0};
    int lastX{0};
    int lastY{0};
    int startOffset{0};
    int offset{0};
};

struct MeterSmoothingState {
    uint64_t handle{0};
    uint8_t channelIndex{0};
    uint8_t isCapture{0};
    float level{0.0f};
    uint64_t lastUpdateMs{0};
    uint64_t lastSeenMs{0};
    bool active{false};
};

static SystemMetricsState systemMetricsState;
static ScrollAreaState deviceListScrollState;
static MeterSmoothingState meterSmoothingState[kMeterSmoothingSlots];
static int _calculatedLogoHeight = 0;
static bool uiSleepEnabled = false;
static bool uiSleepFrameDrawn = false;
static bool uiSleepLastTouchDown = false;

struct SoundboardUiState {
    char files[AUDIO_SFX_SLOT_COUNT + 2][MIDI_SFX_PATH_MAX]{};
    uint8_t modes[AUDIO_SFX_SLOT_COUNT + 2]{};
    uint8_t cellRows[AUDIO_SFX_SLOT_COUNT + 2]{};
    uint8_t cellColumns[AUDIO_SFX_SLOT_COUNT + 2]{};
    int count{0};
    int page{0};
    uint8_t gridRows{4};
    uint8_t gridColumns{4};
    bool gridMode{false};
    int pressedPad{-1};
    int startX{0};
    int startY{0};
    bool wasDown{false};
    bool held{false};
    bool selectingSample{false};
    bool visible{false};
    bool localVisible{false};
    uint64_t lastConfigMs{0};
    uint64_t lastFilesMs{0};
};

static SoundboardUiState soundboardUi;

struct ControlsUiState {
    bool visible{}, editing{}, wasDown{};
    uint8_t page{};
    uint32_t selected{}, active{};
    int startX{}, startY{}, lastX{}, lastY{};
    float startValue{};
    uint64_t lastEventMs{};
    VirtualControl control;
    char message[128]{};
};
static ControlsUiState controlsUi;

static void controlsError(const std::string &error) {
    snprintf(controlsUi.message, sizeof(controlsUi.message), "%s", error.c_str());
    printf("[FBUI] [WARN] Controls: %s\n", error.c_str());
}

static void releaseControlsTouch(FramebufferContext *fb) {
    if (controlsUi.active && fb->app && fb->app->midi) {
        std::string error;
        if (!fb->app->midi->releaseVirtualControl(controlsUi.active, error)) controlsError(error);
    }
    controlsUi.active = 0;
}

static inline int requestRebootCommand(int cmd) {
    sync();
    return (int)syscall(SYS_reboot,
                        (long)LINUX_REBOOT_MAGIC1,
                        (long)LINUX_REBOOT_MAGIC2,
                        (long)cmd,
                        0L);
}

static inline void requestSystemReboot() {
    if (requestRebootCommand(LINUX_REBOOT_CMD_RESTART) != 0) {
        printf("[FBUI] [WARN] Reboot syscall failed: %s\n", strerror(errno));
    }
}

static inline void requestSystemPoweroff() {
    if (requestRebootCommand(LINUX_REBOOT_CMD_POWER_OFF) != 0) {
        printf("[FBUI] [WARN] Shutdown syscall failed: %s\n", strerror(errno));
    }
}

static inline int calculateLogoY(int screenHeight, int logoHeight) {
    const int textHeight = 8;
    return (screenHeight - (logoHeight + textHeight + 16)) / 2;
}

static inline int calculateTextY(int screenHeight, int textHeight, int logoHeight) {
    (void)textHeight;
    return calculateLogoY(screenHeight, logoHeight) + logoHeight + 16;
}

static inline bool pointInRect(int px, int py, int x, int y, int w, int h) {
    return px >= x && px < x + w && py >= y && py < y + h;
}

static inline int clampInt(int value, int minValue, int maxValue) {
    if (value < minValue) {
        return minValue;
    }
    if (value > maxValue) {
        return maxValue;
    }
    return value;
}

static inline float clampFloat(float value, float minValue, float maxValue) {
    if (value < minValue) {
        return minValue;
    }
    if (value > maxValue) {
        return maxValue;
    }
    return value;
}

static inline uint64_t uiMonotonicMs() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }

    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static inline void drawLine(FramebufferContext *fb,
                            int x1,
                            int y1,
                            int x2,
                            int y2,
                            unsigned char r,
                            unsigned char g,
                            unsigned char b) {
    int dx = x2 - x1;
    int dy = y2 - y1;
    int absDx = dx < 0 ? -dx : dx;
    int absDy = dy < 0 ? -dy : dy;
    int steps = absDx > absDy ? absDx : absDy;
    if (steps < 1) {
        steps = 1;
    }

    for (int i = 0; i <= steps; ++i) {
        int x = x1 + (dx * i) / steps;
        int y = y1 + (dy * i) / steps;
        fb->drawPixel(x, y, r, g, b);
    }
}

static inline void drawRectBorder(FramebufferContext *fb,
                                  int x,
                                  int y,
                                  int w,
                                  int h,
                                  unsigned char r,
                                  unsigned char g,
                                  unsigned char b,
                                  int thickness = 1) {
    for (int i = 0; i < thickness; ++i) {
        drawLine(fb, x + i, y + i, x + w - i, y + i, r, g, b);
        drawLine(fb, x + i, y + h - i - 1, x + w - i, y + h - i - 1, r, g, b);
        drawLine(fb, x + i, y + i, x + i, y + h - i, r, g, b);
        drawLine(fb, x + w - i - 1, y + i, x + w - i - 1, y + h - i, r, g, b);
    }
}

static inline void drawMeterFill(FramebufferContext *fb, int x, int y, int w, int h, float level) {
    float clamped = clampFloat(level, 0.0f, 1.0f);
    int fillW = (int)((float)w * clamped);
    if (fillW <= 0) {
        return;
    }

    unsigned char r = 64;
    unsigned char g = 190;
    unsigned char b = 80;
    if (clamped >= 0.80f) {
        r = 235;
        g = 72;
        b = 60;
    } else if (clamped >= 0.60f) {
        r = 220;
        g = 174;
        b = 44;
    }

    fb->drawRect(x, y, fillW, h, r, g, b);
}

static inline void drawMeterFillColor(FramebufferContext *fb,
                                      int x,
                                      int y,
                                      int w,
                                      int h,
                                      float level,
                                      unsigned char r,
                                      unsigned char g,
                                      unsigned char b) {
    float clamped = clampFloat(level, 0.0f, 1.0f);
    int fillW = (int)((float)w * clamped);
    if (fillW <= 0) {
        return;
    }

    fb->drawRect(x, y, fillW, h, r, g, b);
}

static inline void trimLabelToWidth(const char *src, char *dst, size_t dstSize, int maxChars) {
    if (!dst || dstSize == 0) {
        return;
    }

    dst[0] = '\0';
    if (!src || maxChars <= 0) {
        return;
    }

    int srcLen = (int)strnlen(src, dstSize - 1);
    if (srcLen <= maxChars) {
        snprintf(dst, dstSize, "%s", src);
        return;
    }

    int copyChars = maxChars;
    if (copyChars > (int)dstSize - 1) {
        copyChars = (int)dstSize - 1;
    }
    if (copyChars <= 3) {
        copyChars = 0;
    } else {
        copyChars -= 3;
    }

    if (copyChars > 0) {
        memcpy(dst, src, (size_t)copyChars);
    }
    dst[copyChars] = '\0';
    snprintf(dst + copyChars, dstSize - (size_t)copyChars, "...");
}

static inline void sortDeviceInfos(AudioDeviceInfo *infos, size_t count) {
    for (size_t i = 1; i < count; ++i) {
        AudioDeviceInfo key = infos[i];
        size_t j = i;
        while (j > 0) {
            const AudioDeviceInfo &prev = infos[j - 1];
            bool shouldSwap = false;
            if (prev.cardIndex > key.cardIndex) {
                shouldSwap = true;
            } else if (prev.cardIndex == key.cardIndex && prev.deviceIndex > key.deviceIndex) {
                shouldSwap = true;
            }
            if (!shouldSwap) {
                break;
            }
            infos[j] = infos[j - 1];
            --j;
        }
        infos[j] = key;
    }
}

static inline int channelCountForUi(uint8_t channels, uint8_t hasDirection) {
    if (!hasDirection) {
        return 0;
    }
    int count = channels > 0 ? (int)channels : 2;
    if (count > kChannelMeterMax) {
        count = kChannelMeterMax;
    }
    return count;
}

static inline int deviceRowHeight(const AudioDeviceInfo &info) {
    int playbackCount = channelCountForUi(info.playbackChannels, info.hasPlayback);
    int captureCount = channelCountForUi(info.captureChannels, info.hasCapture);
    int maxChannels = playbackCount > captureCount ? playbackCount : captureCount;
    int meterHeight = 0;
    if (maxChannels > 0) {
        meterHeight = kMeterTopPad +
                      kMeterLabelH +
                      kMeterLabelToBarsGap +
                      (maxChannels * kMeterBarH) +
                      ((maxChannels - 1) * kMeterGap);
    }
    int textHeight = 24;
    int innerHeight = meterHeight > textHeight ? meterHeight : textHeight;
    return innerHeight + 8;
}

static inline float getAudioChannelLevel(FramebufferContext *fb,
                                         uint64_t handle,
                                         int channelIndex,
                                         int isCapture) {
    if (!fb || !fb->app || !fb->app->audio) {
        return 0.0f;
    }
    if (handle & kBluetoothMeterKey) {
        const uint64_t peer = handle & ~kBluetoothMeterKey;
        char id[BT_ROUTE_ID_MAX];
        if (!bt::formatRouteIdFromPacked(peer, isCapture != 0, id, sizeof(id))) {
            return 0.0f;
        }
        return fb->app->audio->getGraphThingChannelLevel(id, channelIndex);
    }
    return fb->app->audio->getChannelLevel(static_cast<AudioHandle>(handle), channelIndex, isCapture);
}

static inline MeterSmoothingState *findMeterSmoothingState(uint64_t handle,
                                                           int channelIndex,
                                                           int isCapture,
                                                           uint64_t nowMs) {
    MeterSmoothingState *reuse = nullptr;

    for (int i = 0; i < kMeterSmoothingSlots; ++i) {
        MeterSmoothingState *state = &meterSmoothingState[i];
        if (state->active &&
            state->handle == handle &&
            state->channelIndex == (uint8_t)channelIndex &&
            state->isCapture == (uint8_t)(isCapture ? 1 : 0)) {
            return state;
        }

        if (!reuse || (!state->active && reuse->active) ||
            (state->active == reuse->active && state->lastSeenMs < reuse->lastSeenMs)) {
            reuse = state;
        }
    }

    if (!reuse) {
        return nullptr;
    }

    reuse->handle = handle;
    reuse->channelIndex = (uint8_t)channelIndex;
    reuse->isCapture = (uint8_t)(isCapture ? 1 : 0);
    reuse->level = 0.0f;
    reuse->lastUpdateMs = 0;
    reuse->lastSeenMs = nowMs;
    reuse->active = true;
    return reuse;
}

static inline float smoothMeterLevel(uint64_t handle,
                                     int channelIndex,
                                     int isCapture,
                                     float targetLevel,
                                     uint64_t nowMs) {
    MeterSmoothingState *state = findMeterSmoothingState(handle, channelIndex, isCapture, nowMs);
    float clampedTarget = std::isfinite(targetLevel) ? clampFloat(targetLevel, 0.0f, 1.0f) : 0.0f;
    if (!state) {
        return clampedTarget;
    }

    if (state->lastUpdateMs == 0 || nowMs <= state->lastUpdateMs) {
        state->level = clampedTarget;
    } else {
        float dtMs = (float)(nowMs - state->lastUpdateMs);
        float tauMs = clampedTarget >= state->level ? kMeterAttackTauMs : kMeterReleaseTauMs;
        float alpha = 1.0f - expf(-dtMs / tauMs);
        state->level += (clampedTarget - state->level) * alpha;
    }

    state->level = clampFloat(state->level, 0.0f, 1.0f);
    state->lastUpdateMs = nowMs;
    state->lastSeenMs = nowMs;
    return state->level;
}

static inline float audioMeterFraction(float level) {
    if (!std::isfinite(level) || level <= 0.001f) {
        return 0.0f;
    }
    return clampFloat((20.0f * log10f(level) + 60.0f) / 60.0f, 0.0f, 1.0f);
}

static inline void drawChannelMeterGroup(FramebufferContext *fb,
                                         int x,
                                         int y,
                                         int w,
                                         int channelCount,
                                         const char *label,
                                         uint64_t handle,
                                         int isCapture,
                                         uint64_t nowMs,
                                         unsigned char fillR,
                                         unsigned char fillG,
                                         unsigned char fillB) {
    if (channelCount <= 0) {
        return;
    }

    fb->drawText(x, y, label, 150, 188, 228, 1);
    int barsY = y + kMeterLabelH + kMeterLabelToBarsGap;
    for (int ch = 0; ch < channelCount; ++ch) {
        int barY = barsY + (ch * (kMeterBarH + kMeterGap));
        fb->drawRect(x, barY, w, kMeterBarH, 42, 52, 68);
        float level = getAudioChannelLevel(fb, handle, ch, isCapture);
        level = smoothMeterLevel(handle, ch, isCapture, level, nowMs);
        drawMeterFillColor(fb, x, barY, w, kMeterBarH, audioMeterFraction(level), fillR, fillG, fillB);
    }
}

static inline void refreshSystemMetrics() {
    uint64_t nowMs = uiMonotonicMs();
    if (systemMetricsState.lastUpdateMs != 0 && (nowMs - systemMetricsState.lastUpdateMs) < 250ULL) {
        return;
    }
    systemMetricsState.lastUpdateMs = nowMs;

    audiox::system::CpuTimes cpu;
    if (audiox::system::readCpuTimes(cpu)) {
        if (systemMetricsState.hasCpuSample) {
            const double utilization = audiox::system::cpuUtilization(systemMetricsState.previousCpu, cpu);
            if (std::isfinite(utilization)) systemMetricsState.cpuUsage = utilization / 100.0;
        }
        systemMetricsState.previousCpu = cpu;
        systemMetricsState.hasCpuSample = true;
    } else {
        systemMetricsState.hasCpuSample = false;
        static bool warned = false;
        if (!warned) printf("[SYSTEM] [WARN] display CPU counters unavailable\n");
        warned = true;
    }

    FILE *memFile = fopen("/proc/meminfo", "r");
    if (memFile) {
        char line[256];
        uint64_t memTotalKb = 0;
        uint64_t memAvailableKb = 0;
        uint64_t memFreeKb = 0;
        while (fgets(line, sizeof(line), memFile)) {
            unsigned long long value = 0;
            if (sscanf(line, "MemTotal: %llu kB", &value) == 1) {
                memTotalKb = value;
            } else if (sscanf(line, "MemAvailable: %llu kB", &value) == 1) {
                memAvailableKb = value;
            } else if (sscanf(line, "MemFree: %llu kB", &value) == 1) {
                memFreeKb = value;
            }
        }
        fclose(memFile);

        if (memTotalKb > 0) {
            uint64_t availableKb = memAvailableKb > 0 ? memAvailableKb : memFreeKb;
            if (availableKb > memTotalKb) {
                availableKb = memTotalKb;
            }
            systemMetricsState.memTotalKb = memTotalKb;
            systemMetricsState.memUsedKb = memTotalKb - availableKb;
            systemMetricsState.ramUsage = clampFloat((float)systemMetricsState.memUsedKb / (float)memTotalKb, 0.0f, 1.0f);
        }
    }
}

static inline void updateScrollArea(ScrollAreaState &state, TouchState *touch, int x, int y, int w, int h, int maxOffset) {
    const bool touchDown = touch && touch->is_pressed;
    const int touchX = touch ? touch->x : state.lastX;
    const int touchY = touch ? touch->y : state.lastY;

    if (touchDown) {
        state.lastX = touchX;
        state.lastY = touchY;
    }

    if (touchDown && !state.wasTouchDown && pointInRect(touchX, touchY, x, y, w, h)) {
        state.tracking = true;
        state.dragged = false;
        state.startX = touchX;
        state.startY = touchY;
        state.startOffset = state.offset;
    } else if (touchDown && state.tracking) {
        int dy = touchY - state.startY;
        if (dy > 4 || dy < -4) {
            state.dragged = true;
        }
        state.offset = clampInt(state.startOffset - dy, 0, maxOffset);
    } else if (!touchDown && state.wasTouchDown) {
        state.tracking = false;
        state.dragged = false;
    }

    state.wasTouchDown = touchDown;
    state.offset = clampInt(state.offset, 0, maxOffset);
}

static void refreshSoundboardFiles(ConfigStore *config, uint64_t nowMs) {
    SoundboardUiState &ui = soundboardUi;
    if (ui.lastFilesMs && nowMs - ui.lastFilesMs < 2000) return;
    ui.lastFilesMs = nowMs;

    char files[AUDIO_SFX_SLOT_COUNT][MIDI_SFX_PATH_MAX] = {};
    uint32_t count = 0;
    if (config->listSoundboardFiles(files, AUDIO_SFX_SLOT_COUNT, &count) != RET_OK) return;

    if (ui.wasDown) return;
    ui.count = count;
    memcpy(ui.files, files, sizeof(files));
    MidiMapData map = config->readMidiMapFile();
    ui.gridMode = map.soundboardLayout == SOUNDBOARD_LAYOUT_GRID;
    if (ui.gridMode) {
        snprintf(ui.files[count++], MIDI_SFX_PATH_MAX, "%s", SOUNDBOARD_GRID_STOP_ALL_ID);
        snprintf(ui.files[count++], MIDI_SFX_PATH_MAX, "%s", SOUNDBOARD_GRID_SAMPLER_TOGGLE_ID);
        ui.count = count;
    }
    ui.gridRows = map.gridRows >= 1 && map.gridRows <= SOUNDBOARD_GRID_ROWS_MAX ? map.gridRows : 4;
    ui.gridColumns = map.gridColumns >= 1 && map.gridColumns <= SOUNDBOARD_GRID_COLUMNS_MAX
        ? map.gridColumns : 4;
    bool occupied[SOUNDBOARD_GRID_CELLS_MAX]{};
    for (uint32_t i = 0; i < count; ++i) {
        ui.cellRows[i] = UINT8_MAX;
        ui.cellColumns[i] = UINT8_MAX;
        ui.modes[i] = SOUNDBOARD_MODE_PLAY;
        for (uint32_t j = 0; j < map.soundModeCount && j < MIDI_SOUND_MODES_MAX; ++j) {
            if (strcmp(ui.files[i], map.soundModes[j].sfxPath) == 0) {
                ui.modes[i] = map.soundModes[j].mode;
                break;
            }
        }
        for (uint32_t j = 0; j < map.gridCellCount && j < SOUNDBOARD_GRID_CELLS_MAX; ++j) {
            if (strcmp(ui.files[i], map.gridCells[j].sfxPath) != 0 ||
                map.gridCells[j].row >= ui.gridRows || map.gridCells[j].column >= ui.gridColumns) continue;
            uint32_t cell = (uint32_t)map.gridCells[j].row * ui.gridColumns + map.gridCells[j].column;
            if (occupied[cell]) continue;
            ui.cellRows[i] = map.gridCells[j].row;
            ui.cellColumns[i] = map.gridCells[j].column;
            occupied[cell] = true;
            break;
        }
    }
}

static int soundboardFileAtGridCell(const SoundboardUiState &ui, int row, int column) {
    for (int i = 0; i < ui.count; ++i) {
        if (ui.cellRows[i] == row && ui.cellColumns[i] == column) return i;
    }
    return -1;
}

static void drawSoundboard(FramebufferContext *fb, TouchState *touch) {
    SoundboardUiState &ui = soundboardUi;
    const int padding = 10;
    const int gap = 8;
    const int columns = ui.gridMode ? ui.gridColumns : (fb->width < 480 ? 2 : 4);
    const int rows = ui.gridMode ? ui.gridRows : 3;
    const int pageSize = columns * rows;
    const int headerHeight = 44;
    const int headerButtons = ui.localVisible ? 5 : 4;
    const int padWidth = ((int)fb->width - 2 * padding - (columns - 1) * gap) / columns;
    const int padHeight = ((int)fb->height - headerHeight - 2 * padding - (rows - 1) * gap) / rows;
    const int pages = ui.gridMode ? 1 : (ui.count + pageSize - 1) / pageSize;
    ui.page = clampInt(ui.page, 0, pages > 0 ? pages - 1 : 0);
    const bool down = touch && touch->is_pressed;
    const int touchX = touch ? touch->x : 0;
    const int touchY = touch ? touch->y : 0;

    if (down && !ui.wasDown) {
        ui.startX = touchX;
        ui.startY = touchY;
        ui.pressedPad = -1;
        ui.selectingSample = false;
        for (int cell = 0; cell < pageSize; ++cell) {
            int index = ui.gridMode
                ? soundboardFileAtGridCell(ui, cell / columns, cell % columns)
                : ui.page * pageSize + cell;
            if (index >= ui.count) break;
            if (index < 0) continue;
            int x = padding + (cell % columns) * (padWidth + gap);
            int y = headerHeight + padding + (cell / columns) * (padHeight + gap);
            if (pointInRect(touchX, touchY, x, y, padWidth, padHeight)) {
                ui.pressedPad = index;
                if (soundboardGridAction(ui.files[index]) == MIDI_ACTION_NONE &&
                    fb->app->midi && fb->app->midi->samplerModeActive) {
                    ui.selectingSample = true;
                    fb->app->midi->selectSamplerSound(ui.files[index]);
                } else if (ui.modes[index] == SOUNDBOARD_MODE_HOLD && fb->app->audio) {
                    char path[sizeof(SFX_ROOT_DIR) + MIDI_SFX_PATH_MAX];
                    snprintf(path, sizeof(path), "%s/%s", SFX_ROOT_DIR, ui.files[index]);
                    ui.held = fb->app->audio->startHeldSfx(path) == RET_OK;
                }
                break;
            }
        }
    }
    if (down && ui.held && ui.pressedPad >= 0) {
        int cell = ui.gridMode
            ? ui.cellRows[ui.pressedPad] * columns + ui.cellColumns[ui.pressedPad]
            : ui.pressedPad % pageSize;
        int x = padding + (cell % columns) * (padWidth + gap);
        int y = headerHeight + padding + (cell / columns) * (padHeight + gap);
        if (!pointInRect(touchX, touchY, x, y, padWidth, padHeight)) {
            fb->app->audio->stopHeldSfx();
            ui.held = false;
        }
    }
    if (!down && ui.wasDown) {
        if (ui.held && fb->app->audio) fb->app->audio->stopHeldSfx();
        ui.held = false;
        int dx = touchX - ui.startX;
        int dy = touchY - ui.startY;
        if (!ui.gridMode && dx > 50 && abs(dx) > abs(dy)) ui.page = clampInt(ui.page - 1, 0, pages > 0 ? pages - 1 : 0);
        else if (!ui.gridMode && dx < -50 && abs(dx) > abs(dy)) ui.page = clampInt(ui.page + 1, 0, pages > 0 ? pages - 1 : 0);
        else if (abs(dx) < kButtonDragThresholdPx && abs(dy) < kButtonDragThresholdPx) {
            if (ui.startY < headerHeight) {
                const int button = std::clamp(ui.startX * headerButtons / std::max(1, int(fb->width)), 0, headerButtons - 1);
                const int action = button - (ui.localVisible ? 1 : 0);
                if (ui.localVisible && button == 0) ui.localVisible = false;
                else if (action == 0 && fb->app->audio) fb->app->audio->stopAllSfx();
                else if (action == 1) {
                    if (fb->app->midi && fb->app->config) {
                        controlsUi.visible = true;
                        controlsUi.wasDown = false;
                        fb->app->midi->cachedMidiMap = fb->app->config->readMidiMapFile();
                    } else controlsError("Control runtime is unavailable.");
                }
                else if (!ui.gridMode && action == 2) ui.page = clampInt(ui.page - 1, 0, pages > 0 ? pages - 1 : 0);
                else if (!ui.gridMode && action == 3) ui.page = clampInt(ui.page + 1, 0, pages > 0 ? pages - 1 : 0);
            } else if (ui.pressedPad >= 0 && !ui.selectingSample &&
                       ui.modes[ui.pressedPad] != SOUNDBOARD_MODE_HOLD && fb->app->audio) {
                int cell = ui.gridMode
                    ? ui.cellRows[ui.pressedPad] * columns + ui.cellColumns[ui.pressedPad]
                    : ui.pressedPad % pageSize;
                int x = padding + (cell % columns) * (padWidth + gap);
                int y = headerHeight + padding + (cell / columns) * (padHeight + gap);
                if (pointInRect(touchX, touchY, x, y, padWidth, padHeight)) {
                    const uint8_t action = soundboardGridAction(ui.files[ui.pressedPad]);
                    if (action == MIDI_ACTION_STOP_ALL) {
                        fb->app->audio->stopAllSfx();
                    } else if (action == MIDI_ACTION_SAMPLER_TOGGLE) {
                        if (fb->app->midi) fb->app->midi->toggleSamplerMode();
                        else printf("[FBUI] [WARN] MIDI sampler is unavailable\n");
                    } else {
                        char path[sizeof(SFX_ROOT_DIR) + MIDI_SFX_PATH_MAX];
                        snprintf(path, sizeof(path), "%s/%s", SFX_ROOT_DIR, ui.files[ui.pressedPad]);
                        if (fb->app->audio->triggerSfx(path) != RET_OK) {
                            printf("[FBUI] [WARN] Could not play %s\n", path);
                        }
                    }
                }
            }
        }
        ui.pressedPad = -1;
        ui.selectingSample = false;
    }
    ui.wasDown = down;

    fb->beginFrame();
    fb->drawRect(0, 0, fb->width, fb->height, 15, 20, 30);
    fb->drawRect(0, 0, fb->width, headerHeight, 25, 35, 50);
    char title[48];
    const bool samplerActive = fb->app->midi && fb->app->midi->samplerModeActive;
    if (samplerActive) {
        snprintf(title, sizeof(title), "SAMPLER: SELECT SOUND");
    } else if (ui.gridMode) {
        if (fb->width < 480) snprintf(title, sizeof(title), "SFX %ux%u", ui.gridColumns, ui.gridRows);
        else snprintf(title, sizeof(title), "Soundboard Grid  %ux%u", ui.gridColumns, ui.gridRows);
    } else if (fb->width < 480) snprintf(title, sizeof(title), "SFX %d/%d", ui.page + 1, pages > 0 ? pages : 1);
    else snprintf(title, sizeof(title), "Soundboard  %d/%d", ui.page + 1, pages > 0 ? pages : 1);
    for (int i = 0; i < headerButtons; ++i) {
        const int action = i - (ui.localVisible ? 1 : 0);
        const char *label = action < 0 ? "Home" : action == 0 ? "STOP" :
            action == 1 ? "Controls" : ui.gridMode ? "" : action == 2 ? "<" : ">";
        const int left = i * int(fb->width) / headerButtons;
        const int right = (i + 1) * int(fb->width) / headerButtons;
        fb->drawText(left + (right - left - int(strlen(label)) * 8) / 2, 7, label,
                     action == 0 ? 245 : 180, action == 0 ? 125 : 235, action == 0 ? 105 : 225, 1);
    }
    fb->drawText(std::max(0, (int(fb->width) - int(strlen(title)) * 8) / 2), 28, title,
                 samplerActive ? 255 : 220, samplerActive ? 210 : 232, samplerActive ? 100 : 240, 1);
    if (ui.count == 0) fb->drawText(padding, headerHeight + 20, "No sounds uploaded", 190, 205, 220, 1);
    for (int cell = 0; cell < pageSize; ++cell) {
        int index = ui.gridMode
            ? soundboardFileAtGridCell(ui, cell / columns, cell % columns)
            : ui.page * pageSize + cell;
        if (!ui.gridMode && index >= ui.count) break;
        int x = padding + (cell % columns) * (padWidth + gap);
        int y = headerHeight + padding + (cell / columns) * (padHeight + gap);
        if (index < 0) {
            fb->drawRect(x, y, padWidth, padHeight, 22, 30, 40);
            drawRectBorder(fb, x, y, padWidth, padHeight, 50, 67, 78, 1);
            continue;
        }
        bool pressed = down && ui.pressedPad == index;
        const uint8_t action = soundboardGridAction(ui.files[index]);
        const bool selected = samplerActive && action == MIDI_ACTION_NONE && fb->app->midi->samplerSelectedValid &&
            strcmp(ui.files[index], fb->app->midi->samplerSelectedSfx) == 0;
        const bool samplerPad = samplerActive && action == MIDI_ACTION_SAMPLER_TOGGLE;
        if (selected || samplerPad) {
            fb->drawRect(x, y, padWidth, padHeight, pressed ? 145 : 105, pressed ? 115 : 80, 35);
            drawRectBorder(fb, x, y, padWidth, padHeight, 255, 210, 100, 2);
        } else {
            fb->drawRect(x, y, padWidth, padHeight, pressed ? 64 : 35, pressed ? 128 : 68, pressed ? 142 : 90);
            drawRectBorder(fb, x, y, padWidth, padHeight, pressed ? 126 : 77, pressed ? 216 : 144, pressed ? 210 : 165, 2);
        }
        char label[MIDI_SFX_PATH_MAX];
        const char *name = action == MIDI_ACTION_STOP_ALL ? "STOP ALL" :
            action == MIDI_ACTION_SAMPLER_TOGGLE ? "SAMPLER" : ui.files[index];
        trimLabelToWidth(name, label, sizeof(label), (padWidth - 16) / 8);
        fb->drawText(x + 8, y + padHeight / 2 - 4, label, 245, 248, 250, 1);
        if (selected && padWidth >= 64 && padHeight >= 32)
            fb->drawText(x + 8, y + padHeight - 16, "SAMPLE", 255, 225, 145, 1);
        else if (ui.modes[index] == SOUNDBOARD_MODE_HOLD) fb->drawText(x + 8, y + padHeight - 16, "HOLD", 160, 215, 210, 1);
    }
    fb->present();
}

void FramebufferContext::drawBootLogo() {
    if (!isReady()) {
        return;
    }

    if (!boot_logo_data) {
        // load boot logo from file
        FILE *f = fopen(BOOT_LOGO_PPM_PATH, "rb");
        if (!f) {
            return;
        }

        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);

        boot_logo_data = new uint8_t[size];
        if (fread(boot_logo_data, 1, size, f) != (size_t)size) {
            delete[] boot_logo_data;
            boot_logo_data = nullptr;
            fclose(f);
            return;
        }
        fclose(f);
    }

    // draw boot logo centered
    int img_w = 0;
    int img_h = 0;
    const char *pixel_data = (const char *)boot_logo_data;
    if (sscanf(pixel_data, "P6\n%d %d\n255\n", &img_w, &img_h) != 2) {
        return;
    }

    int x = (width - img_w) / 2;
    int y = calculateLogoY(height, img_h);
    if (_calculatedLogoHeight != img_h) {
        _calculatedLogoHeight = img_h;
    }
    
    // fill bg with a nice gray color
    drawRect(0, 0, width, height, 8, 11, 16);

    drawImage(x, y, 0, 0, (const unsigned char *)boot_logo_data);
}

void FramebufferContext::bootStatus(const char *status) {
    if (!isReady()) {
        return;
    }

    printf("[INIT] [INFO] BOOT: %s\n", status);

    beginFrame();

    // draw boot logo
    drawBootLogo();

    // draw status text centered below the logo
    int text_w = 0;
    int text_h = 0;
    for (const char *p = status; *p; ++p) {
        unsigned char c = (unsigned char)(*p);
        if (c >= 128) {
            continue;
        }
        text_w += 8;
        if (text_h < 8) {
            text_h = 8;
        }
    }

    int x = (width - text_w) / 2;
    int y = calculateTextY(height, text_h, _calculatedLogoHeight);

    drawText(x, y, status, 150, 188, 228, 1);

    present();

}

struct ButtonState {
    int id;
    bool wasTouchDown{false};
    bool tracking{false};
    bool dragged{false};
    int startX{0};
    int startY{0};
    int lastX{0};
    int lastY{0};
};

static ButtonState buttonStates[10];

void FramebufferContext::resetUi() {
    releaseControlsTouch(this);
    controlsUi = {};
    if (soundboardUi.held && app && app->audio) app->audio->stopHeldSfx();
    soundboardUi = {};
    deviceListScrollState = {};
    systemMetricsState = {};
    for (auto &meter : meterSmoothingState) meter = {};
    for (auto &button : buttonStates) button = {};
    _calculatedLogoHeight = 0;
    uiSleepEnabled = false;
    uiSleepFrameDrawn = false;
    uiSleepLastTouchDown = false;
}

static inline int imuiButton(FramebufferContext *fb, int buttonId, int x, int y, int w, int h,
                              const char *label, TouchState *touch) {
    if (buttonId >= 10) return 0;
    
    ButtonState &interaction = buttonStates[buttonId];
    interaction.id = buttonId;
    
    const bool touchDown = touch && touch->is_pressed;
    const int touchX = touch ? touch->x : interaction.lastX;
    const int touchY = touch ? touch->y : interaction.lastY;
    bool activated = false;

    if (touchDown) {
        interaction.lastX = touchX;
        interaction.lastY = touchY;
    }

    if (touchDown && !interaction.wasTouchDown && pointInRect(touchX, touchY, x, y, w, h)) {
        interaction.tracking = true;
        interaction.dragged = false;
        interaction.startX = touchX;
        interaction.startY = touchY;
    } else if (touchDown && interaction.tracking) {
        const int dx = touchX - interaction.startX;
        const int dy = touchY - interaction.startY;
        if ((dx * dx) + (dy * dy) > (kButtonDragThresholdPx * kButtonDragThresholdPx) ||
            !pointInRect(touchX, touchY, x, y, w, h)) {
            interaction.dragged = true;
        }
    } else if (!touchDown && interaction.wasTouchDown) {
        if (interaction.tracking && !interaction.dragged &&
            pointInRect(interaction.lastX, interaction.lastY, x, y, w, h)) {
            activated = true;
        }
        interaction.tracking = false;
        interaction.dragged = false;
    }

    interaction.wasTouchDown = touchDown;

    const bool isPressed = touchDown && interaction.tracking && !interaction.dragged;

    // Draw button with border
    if (isPressed) {
        fb->drawRect(x, y, w, h, 80, 120, 160);
        drawRectBorder(fb, x, y, w, h, 100, 150, 200, 2);
    } else {
        fb->drawRect(x, y, w, h, 60, 80, 110);
        drawRectBorder(fb, x, y, w, h, 120, 140, 170, 1);
    }

    // Draw label centered
    int text_w = 0;
    for (const char *p = label; *p; ++p) {
        unsigned char c = (unsigned char)(*p);
        if (c >= 128) continue;
        text_w += 8;
    }
    int text_x = x + (w - text_w) / 2;
    int text_y = y + (h - 8) / 2;

    fb->drawText(text_x, text_y, label, 255, 255, 255, 1);

    return activated ? 1 : 0;
}

struct ControlRect { int x, y, width, height; };

struct ControlButtonLabel {
    char text[64]{};
    int x{}, y{}, scale{1};
};

static ControlButtonLabel controlButtonLabel(const char *name, const ControlRect &rect, bool stateful) {
    ControlButtonLabel label;
    const int availableHeight = std::max(8, rect.height - 12 - (stateful && rect.height >= 30 ? 20 : 0));
    const auto glyphCount = [](const char *text) {
        return int(std::count_if(text, text + strlen(text),
            [](unsigned char c) { return c < 128; }));
    };
    label.scale = std::max(1, std::min({6, availableHeight / 24,
        (rect.width - 12) / (8 * std::max(1, glyphCount(name)))}));
    trimLabelToWidth(name, label.text, sizeof(label.text), std::max(1, (rect.width - 12) / (8 * label.scale)));
    label.x = rect.x + (rect.width - glyphCount(label.text) * 8 * label.scale) / 2;
    label.y = rect.y + 6 + (availableHeight - 8 * label.scale) / 2;
    return label;
}

static ControlRect controlRect(FramebufferContext *fb, const VirtualControl &control, bool editing) {
    const int width = std::max(12, int(fb->width) - 12);
    const int height = std::max(8, int(fb->height) - 44 - (editing ? 104 : 24));
    const int x = 6 + control.x * width / 12;
    const int y = 44 + control.y * height / 8;
    return {x, y, std::max(1, (control.x + control.width) * width / 12 + 6 - x - 4),
                  std::max(1, (control.y + control.height) * height / 8 + 44 - y - 4)};
}

static bool saveControlLayout(FramebufferContext *fb, const VirtualControl &layout) {
    auto map = std::make_unique<MidiMapData>(fb->app->config->readMidiMapFile());
    const auto found = std::find_if(map->virtualControls.begin(), map->virtualControls.end(),
        [&](const auto &control) { return control.id == layout.id; });
    if (found == map->virtualControls.end()) { controlsError("Control was removed. Refresh the page."); return false; }
    found->page = layout.page; found->x = layout.x; found->y = layout.y;
    found->width = layout.width; found->height = layout.height;
    std::string error;
    if (!validateVirtualControls(map->virtualControls, error)) { controlsError(error); return false; }
    if (!fb->app->midi->releaseVirtualControl(layout.id, error)) { controlsError(error); return false; }
    if (fb->app->config->writeVirtualControls(map.get()) != RET_OK) {
        controlsError("Could not save the shared layout."); return false;
    }
    fb->app->midi->cachedMidiMap = *map;
    controlsUi.page = layout.page;
    snprintf(controlsUi.message, sizeof(controlsUi.message), "Shared layout saved");
    return true;
}

static void drawVirtualControls(FramebufferContext *fb, TouchState *touch) {
    auto &ui = controlsUi;
    auto &midi = *fb->app->midi;
    const auto controls = midi.cachedMidiMap.virtualControls;
    const bool down = touch && touch->is_pressed;
    const int tx = touch ? touch->x : 0, ty = touch ? touch->y : 0;
    const uint64_t now = uiMonotonicMs();
    if (down) { ui.lastX = tx; ui.lastY = ty; }
    if (ui.active) {
        const auto current = std::find_if(controls.begin(), controls.end(),
            [&](const auto &control) { return control.id == ui.active; });
        if (current == controls.end() || virtualControlRevision(*current) != virtualControlRevision(ui.control))
            releaseControlsTouch(fb);
    }
    if (down && !ui.wasDown) {
        ui.startX = tx; ui.startY = ty;
        if (ty >= 44 && (!ui.editing || ty < int(fb->height) - 104)) {
            ui.selected = 0;
            for (const auto &control : controls) {
                if (control.page != ui.page) continue;
                const auto rect = controlRect(fb, control, ui.editing);
                if (!pointInRect(tx, ty, rect.x, rect.y, rect.width, rect.height)) continue;
                ui.control = control;
                ui.selected = control.id;
                const auto *style = midi.virtualButtonStyle(control);
                if (!ui.editing && control.kind != VirtualControlKind::Meter && (!style || style->enabled)) {
                    bool available;
                    ui.startValue = midi.virtualValue(control, available);
                    const float value = control.kind == VirtualControlKind::Button ? 1.0f :
                        control.kind == VirtualControlKind::Slider ? std::clamp(float(tx - rect.x) / rect.width, 0.0f, 1.0f) : ui.startValue;
                    std::string error;
                    if (midi.virtualEvent(control.id, "touch", true, value, error, virtualControlRevision(control))) {
                        ui.active = control.id; ui.lastEventMs = now;
                    } else controlsError(error);
                }
                break;
            }
        }
    }
    if (down && ui.active && now - ui.lastEventMs >= (ui.control.kind == VirtualControlKind::Button ? 400U : 35U)) {
        const auto rect = controlRect(fb, ui.control, ui.editing);
        const float value = ui.control.kind == VirtualControlKind::Button ? 1.0f :
            ui.control.kind == VirtualControlKind::Slider ? std::clamp(float(tx - rect.x) / rect.width, 0.0f, 1.0f) :
            std::clamp(ui.startValue + float(ui.startY - ty) / 150.0f, 0.0f, 1.0f);
        std::string error;
        if (!midi.virtualEvent(ui.active, "touch", true, value, error, virtualControlRevision(ui.control))) {
            controlsError(error); releaseControlsTouch(fb);
        }
        ui.lastEventMs = now;
    }
    if (!down && ui.wasDown) {
        if (ui.active && ui.control.kind != VirtualControlKind::Button) {
            const auto rect = controlRect(fb, ui.control, false);
            const float value = ui.control.kind == VirtualControlKind::Slider ? std::clamp(float(ui.lastX - rect.x) / rect.width, 0.0f, 1.0f) :
                std::clamp(ui.startValue + float(ui.startY - ui.lastY) / 150.0f, 0.0f, 1.0f);
            std::string error;
            if (!midi.virtualEvent(ui.active, "touch", true, value, error, virtualControlRevision(ui.control))) controlsError(error);
        }
        releaseControlsTouch(fb);
        const bool tap = abs(ui.lastX - ui.startX) < kButtonDragThresholdPx && abs(ui.lastY - ui.startY) < kButtonDragThresholdPx;
        if (tap && ui.startY < 44) {
            const int position = ui.startX * 10 / std::max(1, int(fb->width));
            const int button = position < 2 ? 0 : position < 5 ? 1 : position < 8 ? 2 : 3;
            if (button == 0) ui.visible = false;
            else if (button == 1) ui.page = (ui.page + 7) % 8;
            else if (button == 2) ui.page = (ui.page + 1) % 8;
            else ui.editing = !ui.editing;
            ui.selected = 0; ui.message[0] = '\0';
        } else if (ui.editing && ui.selected) {
            const auto selected = std::find_if(controls.begin(), controls.end(),
                [&](const auto &control) { return control.id == ui.selected; });
            if (selected != controls.end()) {
                auto next = *selected;
                if (tap && ui.startY >= int(fb->height) - 104 && ui.startY < int(fb->height) - 24) {
                    const int button = std::clamp(ui.startX * 5 / std::max(1, int(fb->width)), 0, 4) +
                        (ui.startY >= int(fb->height) - 64 ? 5 : 0);
                    switch (button) {
                        case 0: if (next.x) --next.x; break;
                        case 1: ++next.x; break;
                        case 2: if (next.y) --next.y; break;
                        case 3: ++next.y; break;
                        case 4: next.page = (next.page + 7) % 8; break;
                        case 5: if (next.width > 1) --next.width; break;
                        case 6: ++next.width; break;
                        case 7: if (next.height > 1) --next.height; break;
                        case 8: ++next.height; break;
                        case 9: next.page = (next.page + 1) % 8; break;
                    }
                    saveControlLayout(fb, next);
                } else if (!tap && ui.startY >= 44 && ui.startY < int(fb->height) - 104) {
                    const int gridWidth = std::max(12, int(fb->width) - 12);
                    const int gridHeight = std::max(8, int(fb->height) - 148);
                    next.x = std::clamp(int(next.x) + int(std::lround(float(ui.lastX - ui.startX) * 12 / gridWidth)), 0, 12 - int(next.width));
                    next.y = std::clamp(int(next.y) + int(std::lround(float(ui.lastY - ui.startY) * 8 / gridHeight)), 0, 8 - int(next.height));
                    saveControlLayout(fb, next);
                }
            }
        }
    }
    ui.wasDown = down;
    fb->beginFrame();
    fb->drawRect(0, 0, fb->width, fb->height, 15, 20, 30);
    fb->drawRect(0, 0, fb->width, 44, 25, 35, 50);
    char pageText[16]; snprintf(pageText, sizeof(pageText), "%u/8", unsigned(ui.page) + 1);
    const char *header[] = {"Home", "<", ">", ui.editing ? "Done" : "Edit"};
    const int edges[] = {0, 2, 5, 8, 10};
    for (int i = 0; i < 4; ++i) {
        const int left = edges[i] * int(fb->width) / 10;
        const int right = edges[i + 1] * int(fb->width) / 10;
        fb->drawText(left + (right - left - int(strlen(header[i])) * 8) / 2, 7, header[i], 180, 235, 225, 1);
    }
    fb->drawText((int(fb->width) - int(strlen(pageText)) * 8) / 2, 28, pageText, 180, 235, 225, 1);
    bool any = false;
    for (const auto &control : controls) {
        if (control.page != ui.page) continue;
        any = true;
        const auto rect = controlRect(fb, control, ui.editing);
        bool available;
        const float value = midi.virtualValue(control, available);
        const bool selected = ui.editing && ui.selected == control.id;
        const bool stateful = control.kind == VirtualControlKind::Button &&
            (control.action == VirtualControlAction::EffectToggle ||
             (control.action == VirtualControlAction::Global && strstr(control.target, "_toggle")));
        const bool on = stateful && available && ((value >= 0.5f) != (control.invertState != 0));
        const auto *style = ui.editing ? nullptr : midi.virtualButtonStyle(control);
        const bool styled = style && available;
        const uint8_t red = styled ? (style->color >> 16) & 255 : 0;
        const uint8_t green = styled ? (style->color >> 8) & 255 : 0;
        const uint8_t blue = styled ? style->color & 255 : 0;
        const bool darkText = styled && (unsigned(red) * 299 + unsigned(green) * 587 + unsigned(blue) * 114) >= 150000;
        const int light = midi.virtualLight(control);
        uint8_t lr, lg, lb;
        virtualLightColor(light, lr, lg, lb);
        if (styled) fb->drawRect(rect.x, rect.y, rect.width, rect.height, red, green, blue);
        else if (on) fb->drawRect(rect.x, rect.y, rect.width, rect.height, 30, 105, 70);
        else if (stateful) fb->drawRect(rect.x, rect.y, rect.width, rect.height, 50, 52, 60);
        else if (light > 0) fb->drawRect(rect.x, rect.y, rect.width, rect.height, lr * 2 / 5, lg * 2 / 5, lb * 2 / 5);
        else fb->drawRect(rect.x, rect.y, rect.width, rect.height, selected ? 65 : 35, available ? 78 : 40, 88);
        if (on && !selected) drawRectBorder(fb, rect.x, rect.y, rect.width, rect.height, 95, 225, 155, 2);
        else if (light > 0 && !selected) drawRectBorder(fb, rect.x, rect.y, rect.width, rect.height, lr, lg, lb, 2);
        else drawRectBorder(fb, rect.x, rect.y, rect.width, rect.height, selected ? 190 : 85, 190, 175, selected ? 2 : 1);
        const bool compactKnob = control.kind == VirtualControlKind::Knob && rect.height < 64;
        const int textWidth = std::max(1, rect.width - 12 - (compactKnob ? rect.height : 0));
        char label[64]; trimLabelToWidth(control.name, label, sizeof(label), std::max(1, textWidth / 8));
        if (control.kind == VirtualControlKind::Button) {
            const auto centered = controlButtonLabel(styled && style->label[0] ? style->label : control.name,
                                                     rect, stateful || (styled && style->status[0]));
            fb->drawText(centered.x, centered.y, centered.text, darkText ? 15 : 245,
                         darkText ? 15 : 248, darkText ? 15 : 250, centered.scale);
        } else {
            fb->drawText(rect.x + 6, rect.y + 8, label, 245, 248, 250, 1);
        }
        if (control.kind == VirtualControlKind::Meter) {
            float levels[16]{}; unsigned channels = 0; uint16_t mask = 0;
            const bool valid = virtualMeterMask(control.param, mask) && fb->app->audio &&
                fb->app->audio->copyGraphThingMeter(control.target, levels, channels) &&
                (!mask || !(static_cast<unsigned>(mask) >> channels));
            const int top = rect.y + 20, height = rect.height - 24;
            if (!valid) {
                if (height >= 8) fb->drawText(rect.x + 6, top, "Unavailable", 180, 190, 195, 1);
            } else if (height > 0) {
                unsigned count = 0;
                for (unsigned ch = 0; ch < channels; ++ch) if (!mask || (mask & (1U << ch))) ++count;
                for (unsigned ch = 0, row = 0; ch < channels; ++ch) {
                    if (mask && !(mask & (1U << ch))) continue;
                    const int y1 = top + int(row * height / count);
                    const int y2 = top + int((row + 1) * height / count);
                    const int barHeight = std::max(0, y2 - y1 - 1);
                    const bool showChannel = y2 - y1 >= 9 && rect.width >= 60;
                    const int left = rect.x + (showChannel ? 26 : 6);
                    const int width = std::max(0, rect.x + rect.width - 6 - left);
                    if (showChannel) {
                        char channel[3]; snprintf(channel, sizeof(channel), "%u", ch + 1);
                        fb->drawText(rect.x + 6, y1, channel, 180, 225, 220, 1);
                    }
                    fb->drawRect(left, y1, width, barHeight, 20, 30, 40);
                    fb->drawRect(left, y1, int(width * audioMeterFraction(levels[ch])), barHeight, 80, 195, 170);
                    ++row;
                }
            }
            continue;
        }
        if (stateful && rect.height >= 30)
            fb->drawText(rect.x + (rect.width - (on ? 16 : 24)) / 2, rect.y + rect.height - 16, on ? "ON" : "OFF",
                         on ? 120 : 150, on ? 240 : 155, 170, 1);
        if (styled && style->status[0] && rect.height >= 30) {
            char status[64];
            trimLabelToWidth(style->status, status, sizeof(status), std::max(1, (rect.width - 12) / 8));
            fb->drawText(rect.x + std::max(6, (rect.width - int(strlen(status)) * 8) / 2),
                         rect.y + rect.height - 16, status, darkText ? 15 : 245,
                         darkText ? 15 : 248, darkText ? 15 : 250, 1);
        }
        if (control.kind != VirtualControlKind::Button && rect.height >= 30) {
            const auto range = midi.virtualRange(control);
            char readout[64];
            const auto text = available ? range.format(value) : "Unavailable";
            trimLabelToWidth(text.c_str(), readout, sizeof(readout), std::max(1, textWidth / 8));
            fb->drawText(rect.x + (compactKnob ? 6 : std::max(6, (rect.width - int(strlen(readout)) * 8) / 2)),
                         rect.y + rect.height - 16, readout, 180, 250, 225, 1);
            if (control.kind == VirtualControlKind::Slider && rect.height >= 48) {
                const int trackWidth = std::max(1, rect.width - 20), trackY = rect.y + rect.height - 32;
                fb->drawRect(rect.x + 10, trackY, trackWidth, 6, 20, 30, 40);
                fb->drawRect(rect.x + 10, trackY, int(value * trackWidth), 6, 80, 195, 170);
                fb->drawRect(rect.x + 8 + int(value * (trackWidth - 1)), trackY - 4, 5, 14, 175, 250, 225);
            } else if (control.kind == VirtualControlKind::Knob) {
                const int radius = std::min((rect.width - 16) / 2, (rect.height - (compactKnob ? 8 : 44)) / 2);
                if (radius >= 3) {
                    const int cx = compactKnob ? rect.x + rect.width - radius - 6 : rect.x + rect.width / 2;
                    const int cy = compactKnob ? rect.y + rect.height / 2 : rect.y + 23 + radius;
                    constexpr float pi = 3.14159265f;
                    for (int step = 0; step < 90; ++step) {
                        const float a = (135 + step * 3) * pi / 180, b = a + 3 * pi / 180;
                        const bool filled = (step + 0.5f) / 90 <= value;
                        for (int r = std::max(1, radius - 2); r <= radius; ++r)
                            drawLine(fb, cx + int(std::lround(cos(a) * r)), cy + int(std::lround(sin(a) * r)),
                                     cx + int(std::lround(cos(b) * r)), cy + int(std::lround(sin(b) * r)),
                                     filled ? 110 : 60, filled ? 225 : 90, filled ? 190 : 100);
                    }
                    const float angle = (135 + 270 * value) * pi / 180;
                    drawLine(fb, cx, cy, cx + int(std::lround(cos(angle) * (radius - 3))),
                             cy + int(std::lround(sin(angle) * (radius - 3))), 190, 255, 230);
                    fb->drawRect(cx - 1, cy - 1, 3, 3, 190, 255, 230);
                }
            }
        }
    }
    if (!any) fb->drawText(10, 62, "Add controls from the WebUI", 190, 210, 220, 1);
    if (ui.editing) {
        const char *buttons[] = {"X-", "X+", "Y-", "Y+", "Pg-", "W-", "W+", "H-", "H+", "Pg+"};
        for (int i = 0; i < 10; ++i) {
            const int x = i % 5 * int(fb->width) / 5, y = int(fb->height) - 104 + i / 5 * 40;
            fb->drawRect(x + 2, y + 2, int(fb->width) / 5 - 4, 36, 45, 70, 85);
            fb->drawText(x + 10, y + 15, buttons[i], 230, 245, 245, 1);
        }
    }
    char message[128];
    trimLabelToWidth(ui.message[0] ? ui.message : ui.editing ? "Select, drag, or resize a control" : "Controls - shared WebUI layout",
                     message, sizeof(message), std::max(1, (int(fb->width) - 20) / 8));
    fb->drawText(10, int(fb->height) - 16, message, 180, 225, 220, 1);
    fb->present();
}

void FramebufferContext::drawMain(TouchState *touchState) {
    if (!isReady()) {
        return;
    }

    const bool touchDown = touchState && touchState->is_pressed;
    uint64_t viewNowMs = uiMonotonicMs();
    if (app && app->config && (!soundboardUi.lastConfigMs || viewNowMs - soundboardUi.lastConfigMs >= 500)) {
        soundboardUi.lastConfigMs = viewNowMs;
        bool visible = app->config->readConfigFile().framebufferSoundboard != 0;
        if (soundboardUi.visible && !visible && soundboardUi.held && app->audio) app->audio->stopHeldSfx();
        if (soundboardUi.visible != visible) {
            soundboardUi.wasDown = touchDown;
            soundboardUi.held = false;
            soundboardUi.pressedPad = -1;
            soundboardUi.localVisible = false;
        }
        soundboardUi.visible = visible;
        if (controlsUi.visible && app->midi) app->midi->cachedMidiMap = app->config->readMidiMapFile();
    }

    // The main loop ticks every ~10ms; idle redraws are capped near 30fps. Touch input is handled
    // inside the draw path, so frames are never skipped while touching or when touch state changes.
    static constexpr uint64_t kIdleFrameIntervalMs = 33;
    static uint64_t lastFrameMs = 0;
    static TouchState lastFrameTouch{};
    const TouchState currentTouch = touchState ? *touchState : TouchState{};
    const bool touchChanged = currentTouch.is_pressed != lastFrameTouch.is_pressed ||
                              currentTouch.x != lastFrameTouch.x || currentTouch.y != lastFrameTouch.y;
    if (!touchDown && !touchChanged && lastFrameMs && viewNowMs - lastFrameMs < kIdleFrameIntervalMs) {
        return;
    }
    lastFrameMs = viewNowMs;
    lastFrameTouch = currentTouch;

    if (controlsUi.visible && app && app->config && app->midi) {
        drawVirtualControls(this, touchState);
        return;
    }
    if (soundboardUi.visible || soundboardUi.localVisible) {
        if (app && app->config) refreshSoundboardFiles(app->config, viewNowMs);
        drawSoundboard(this, touchState);
        return;
    }

    if (uiSleepEnabled) {
        if (!uiSleepFrameDrawn) {
            beginFrame();
            drawRect(0, 0, width, height, 0, 0, 0);
            present();
            uiSleepFrameDrawn = true;
        }

        if (touchDown && !uiSleepLastTouchDown) {
            uiSleepEnabled = false;
            uiSleepFrameDrawn = false;
        }

        uiSleepLastTouchDown = touchDown;
        return;
    }

    uiSleepLastTouchDown = touchDown;

    refreshSystemMetrics();
    beginFrame();

    drawRect(0, 0, width, height, 15, 20, 30);

    const int padding = 10;
    const int panelWidth = (int)width - (2 * padding);
    const int logoHeight = 60;
    const int metricsHeight = 74;
    const int buttonHeight = 45;
    const int buttonCount = 5;
    const int buttonsPerRow = width < 480 ? 3 : buttonCount;
    const int buttonRows = (buttonCount + buttonsPerRow - 1) / buttonsPerRow;
    const int gap = 10;
    const int buttonsY = (int)height - padding - buttonRows * buttonHeight - (buttonRows - 1) * padding;
    const int metricsY = padding + logoHeight + gap;
    const int listY = metricsY + metricsHeight + gap;
    const int listHeight = buttonsY - gap - listY;
    const int headerHeight = 18;

    AudioDeviceInfo deviceInfos[kMaxUiDevices];
    uint64_t meterKeys[kMaxUiDevices] = {};
    bool bluetoothConnected[kMaxUiDevices] = {};
    size_t deviceCount = 0;
    if (app && app->audio) {
        deviceCount = app->audio->copyDeviceInfos(deviceInfos, 32);
        sortDeviceInfos(deviceInfos, deviceCount);
        for (size_t i = 0; i < deviceCount; ++i) {
            meterKeys[i] = deviceInfos[i].handle;
        }
    }
    if (app && app->bluetooth) {
        BluetoothRoutingDevice btDevices[BT_MAX_DEVICES];
        const size_t btCount = app->bluetooth->copyRoutingDevices(btDevices, BT_MAX_DEVICES);
        for (size_t i = 0; i < btCount && deviceCount < kMaxUiDevices; ++i) {
            const BluetoothRoutingDevice &device = btDevices[i];
            AudioDeviceInfo &info = deviceInfos[deviceCount];
            info = {};
            info.cardIndex = UINT32_MAX;
            info.hasPlayback = device.output;
            info.hasCapture = device.input;
            info.playbackChannels = device.output ? 2 : 0;
            info.captureChannels = device.input ? 2 : 0;
            char address[BT_ADDRESS_TEXT];
            bt::formatAddress(device.address, address, sizeof(address));
            snprintf(info.displayName, sizeof(info.displayName), "BT %.120s",
                     device.name[0] ? device.name : address);
            meterKeys[deviceCount] = kBluetoothMeterKey | bt::packAddress(device.address.b);
            bluetoothConnected[deviceCount] = device.connected;
            ++deviceCount;
        }
    }

    int contentHeight = headerHeight + 8;
    for (size_t i = 0; i < deviceCount; ++i) {
        contentHeight += deviceRowHeight(deviceInfos[i]);
    }
    int maxScroll = 0;
    if (contentHeight > listHeight) {
        maxScroll = contentHeight - listHeight;
    }
    updateScrollArea(deviceListScrollState, touchState, padding, listY, panelWidth, listHeight, maxScroll);

    // Draw scaled boot logo in header area
    drawRect(padding, padding, panelWidth, logoHeight, 15, 20, 30);
    drawRectBorder(this, padding, padding, panelWidth, logoHeight, 60, 80, 110, 1);
    
    if (boot_logo_data) {
        int img_w = 0;
        int img_h = 0;
        const char *pixel_data = (const char *)boot_logo_data;
        if (sscanf(pixel_data, "P6\n%d %d\n255\n", &img_w, &img_h) == 2 && img_h > 0) {
            // Scale to fit height perfectly with small margins
            float scale = (float)(logoHeight - 4) / (float)img_h;
            int scaled_w = (int)((float)img_w * scale);
            int scaled_h = (int)((float)img_h * scale);
            
            // Ensure it fits within panel width
            if (scaled_w > panelWidth - 8) {
                scale = (float)(panelWidth - 8) / (float)img_w;
                scaled_w = (int)((float)img_w * scale);
                scaled_h = (int)((float)img_h * scale);
            }
            
            int logo_x = padding + (panelWidth - scaled_w) / 2;
            int logo_y = padding + (logoHeight - scaled_h) / 2;
            drawImage(logo_x, logo_y, scaled_w, scaled_h, (const unsigned char *)boot_logo_data);
        }
    }

    drawRect(padding, metricsY, panelWidth, metricsHeight, 25, 35, 50);
    drawRectBorder(this, padding, metricsY, panelWidth, metricsHeight, 80, 120, 160, 1);
    drawText(padding + 8, metricsY + 6, "system", 150, 188, 228, 1);

    const int metricBarX = padding + 52;
    const int labelWidth = 75;
    const int metricBarW = panelWidth - metricBarX - labelWidth - 12;
    const int cpuBarY = metricsY + 18;
    const int ramBarY = metricsY + 43;
    drawText(padding + 8, cpuBarY, "cpu", 200, 220, 255, 1);
    drawText(padding + 8, ramBarY, "ram", 200, 220, 255, 1);
    drawRect(metricBarX, cpuBarY, metricBarW, 12, 40, 50, 70);
    drawRect(metricBarX, ramBarY, metricBarW, 12, 40, 50, 70);
    drawRectBorder(this, metricBarX, cpuBarY, metricBarW, 12, 80, 100, 120, 1);
    drawRectBorder(this, metricBarX, ramBarY, metricBarW, 12, 80, 100, 120, 1);
    drawMeterFill(this, metricBarX, cpuBarY, metricBarW, 12, systemMetricsState.cpuUsage);
    drawMeterFill(this, metricBarX, ramBarY, metricBarW, 12, systemMetricsState.ramUsage);

    char cpuLabel[32];
    char ramLabel[48];
    snprintf(cpuLabel, sizeof(cpuLabel), "%3d%%", (int)(systemMetricsState.cpuUsage * 100.0f + 0.5f));
    snprintf(ramLabel,
             sizeof(ramLabel),
             "%3d%% %lluM",
             (int)(systemMetricsState.ramUsage * 100.0f + 0.5f),
             (unsigned long long)(systemMetricsState.memUsedKb / 1024ULL));
    
    // Right-align labels after the bar with a small gap
    const int labelX = metricBarX + metricBarW + 8;
    drawText(labelX, cpuBarY, cpuLabel, 210, 225, 240, 1);
    drawText(labelX, ramBarY, ramLabel, 210, 225, 240, 1);

    drawRect(padding, listY, panelWidth, listHeight, 24, 31, 44);
    drawRectBorder(this, padding, listY, panelWidth, listHeight, 80, 120, 160, 1);
    drawText(padding + 8, listY + 6, "devices", 150, 188, 228, 1);

    const int listInnerX = padding + 8;
    const int listInnerY = listY + headerHeight;
    const int listInnerW = panelWidth - 16;
    const int meterW = 132;
    const int rowTextW = listInnerW - meterW - 16;
    const int maxNameChars = rowTextW / 8;
    const uint64_t nowMs = uiMonotonicMs();

    if (deviceCount == 0) {
        drawText(listInnerX, listInnerY + 10, "No audio devices found.", 190, 205, 220, 1);
    }

    int rowCursorY = listInnerY - deviceListScrollState.offset;
    for (size_t i = 0; i < deviceCount; ++i) {
        int rowHeight = deviceRowHeight(deviceInfos[i]);
        int rowY = rowCursorY;
        rowCursorY += rowHeight;
        if (rowY < listInnerY || (rowY + rowHeight - 2) > (listY + listHeight - 2)) {
            continue;
        }

        unsigned char rowShade = (i % 2 == 0) ? 34 : 29;
        drawRect(listInnerX, rowY, listInnerW, rowHeight - 2, rowShade, rowShade + 8, rowShade + 20);
        drawRectBorder(this, listInnerX, rowY, listInnerW, rowHeight - 2, 60, 86, 112, 1);

        char nameLabel[64];
        char detailLabel[64];
        trimLabelToWidth(deviceInfos[i].displayName, nameLabel, sizeof(nameLabel), maxNameChars);
        if (meterKeys[i] & kBluetoothMeterKey) {
            snprintf(detailLabel, sizeof(detailLabel), "A2DP %s p%u c%u",
                     bluetoothConnected[i] ? "connected" : "paired",
                     (unsigned)deviceInfos[i].playbackChannels,
                     (unsigned)deviceInfos[i].captureChannels);
        } else {
            snprintf(detailLabel,
                     sizeof(detailLabel),
                     "c%u d%u %s p%u c%u",
                     (unsigned)deviceInfos[i].cardIndex,
                     (unsigned)deviceInfos[i].deviceIndex,
                     deviceInfos[i].isUsb ? "usb" : "local",
                     (unsigned)channelCountForUi(deviceInfos[i].playbackChannels, deviceInfos[i].hasPlayback),
                     (unsigned)channelCountForUi(deviceInfos[i].captureChannels, deviceInfos[i].hasCapture));
        }

        drawText(listInnerX + 6, rowY + 4, nameLabel, 220, 232, 240, 1);
        drawText(listInnerX + 6, rowY + 16, detailLabel, 150, 170, 190, 1);

        const int meterX = listInnerX + listInnerW - meterW - 8;
        const int meterY = rowY + 4;
        const int meterH = rowHeight - 8;
        drawRect(meterX, meterY, meterW, meterH, 40, 50, 70);
        drawRectBorder(this, meterX, meterY, meterW, meterH, 72, 92, 118, 1);

        int playbackCount = channelCountForUi(deviceInfos[i].playbackChannels, deviceInfos[i].hasPlayback);
        int captureCount = channelCountForUi(deviceInfos[i].captureChannels, deviceInfos[i].hasCapture);
        int sectionGap = 6;
        int sectionCount = 0;
        if (playbackCount > 0) {
            sectionCount++;
        }
        if (captureCount > 0) {
            sectionCount++;
        }
        int sectionW = meterW - 10;
        if (sectionCount == 2) {
            sectionW = (meterW - 16 - sectionGap) / 2;
        }
        int sectionX = meterX + 5;
        if (playbackCount > 0) {
            drawChannelMeterGroup(this,
                                  sectionX,
                                  meterY + 3,
                                  sectionW,
                                  playbackCount,
                                  captureCount > 0 ? "out" : "play",
                                  meterKeys[i],
                                  0,
                                  nowMs,
                                  230,
                                  148,
                                  58);
            sectionX += sectionW + sectionGap;
        }
        if (captureCount > 0) {
            drawChannelMeterGroup(this,
                                  sectionX,
                                  meterY + 3,
                                  sectionW,
                                  captureCount,
                                  playbackCount > 0 ? "in" : "cap",
                                  meterKeys[i],
                                  1,
                                  nowMs,
                                  66,
                                  190,
                                  180);
        }
    }

    if (maxScroll > 0 && listHeight > 0) {
        const int trackX = padding + panelWidth - 6;
        const int trackY = listY + headerHeight + 2;
        const int trackH = listHeight - headerHeight - 4;
        int thumbH = (trackH * listHeight) / contentHeight;
        if (thumbH < 18) {
            thumbH = 18;
        }
        int thumbTravel = trackH - thumbH;
        int thumbY = trackY;
        if (thumbTravel > 0) {
            thumbY += (thumbTravel * deviceListScrollState.offset) / maxScroll;
        }
        drawRect(trackX, trackY, 3, trackH, 42, 52, 68);
        drawRect(trackX, thumbY, 3, thumbH, 112, 152, 194);
    }

    for (int i = 0; i < buttonCount; i++) {
        const int row = i / buttonsPerRow;
        const int rowCount = std::min(buttonsPerRow, buttonCount - row * buttonsPerRow);
        int buttonW = (panelWidth - ((rowCount - 1) * padding)) / rowCount;
        int btnX = padding + (i % buttonsPerRow) * (buttonW + padding);
        int btnY = buttonsY + row * (buttonHeight + padding);
        const char *btnLabel = nullptr;
        
        switch (i) {
            case 0: btnLabel = "Sleep"; break;
            case 1: btnLabel = "Reboot"; break;
            case 2: btnLabel = "Shutdown"; break;
            case 3: btnLabel = "Controls"; break;
            case 4: btnLabel = "Soundboard"; break;
        }
        
        int pressed = imuiButton(this, i, btnX, btnY, buttonW, buttonHeight, btnLabel, touchState);
        if (pressed) {
            if (i == 0) {
                uiSleepEnabled = true;
                uiSleepFrameDrawn = false;
            } else if (i == 1) {
                requestSystemReboot();
            } else if (i == 2) {
                requestSystemPoweroff();
            } else if (i == 3) {
                if (app && app->config && app->midi) {
                    controlsUi.visible = true;
                    controlsUi.wasDown = false;
                    app->midi->cachedMidiMap = app->config->readMidiMapFile();
                } else controlsError("Control runtime is unavailable.");
            } else if (i == 4) {
                soundboardUi.localVisible = true;
                soundboardUi.wasDown = false;
            }
        }
    }

    present();
}