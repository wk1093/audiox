#include "hardware_hat.hpp"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

int requestInputs(int chip, const unsigned *pins, unsigned count, unsigned long long bias) {
    gpio_v2_line_request request{};
    request.num_lines = count;
    for (unsigned i = 0; i < count; ++i) request.offsets[i] = pins[i];
    request.config.flags = GPIO_V2_LINE_FLAG_INPUT | bias;
    snprintf(request.consumer, sizeof(request.consumer), "audiox-hat-probe");
    if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request) < 0) return -1;
    return request.fd;
}

bool readInputs(int fd, unsigned long long mask, unsigned long long &bits) {
    gpio_v2_line_values values{};
    values.mask = mask;
    if (ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values) < 0) return false;
    bits = values.bits;
    return true;
}

int openHatChip(const char *board) {
    const char *label = board && !strcmp(board, "pi4") ? "pinctrl-bcm2711" :
                        board && !strcmp(board, "pi5") ? "pinctrl-rp1" : nullptr;
    if (!label) return -1;
    DIR *dir = opendir("/dev");
    if (!dir) return -1;
    int result = -1;
    dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "gpiochip", 8)) continue;
        char path[512];
        int n = snprintf(path, sizeof(path), "/dev/%s", entry->d_name);
        if (n < 0 || static_cast<size_t>(n) >= sizeof(path)) continue;
        int chip = open(path, O_RDONLY | O_CLOEXEC);
        if (chip < 0) continue;
        gpiochip_info info{};
        if (ioctl(chip, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 &&
            strncmp(info.label, label, sizeof(info.label)) == 0) {
            result = chip;
            break;
        }
        close(chip);
    }
    closedir(dir);
    return result;
}

bool applyOverlay(const char *board) {
    char source[128];
    snprintf(source, sizeof(source), "/usr/share/audiox/overlays/audiox-hat-v1-%s.dtbo", board);
    int fd = open(source, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("[HAT] [ERR] cannot open overlay %s: %s\n", source, strerror(errno));
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 1024 * 1024) {
        printf("[HAT] [ERR] invalid overlay file %s\n", source);
        close(fd);
        return false;
    }
    std::vector<char> bytes(static_cast<size_t>(st.st_size));
    size_t offset = 0;
    while (offset < bytes.size()) {
        ssize_t count = read(fd, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            printf("[HAT] [ERR] reading overlay %s failed: %s\n",
                   source, count < 0 ? strerror(errno) : "unexpected EOF");
            close(fd);
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    if (close(fd) < 0) {
        printf("[HAT] [ERR] closing overlay %s failed: %s\n", source, strerror(errno));
        return false;
    }

    constexpr const char *dir = "/sys/kernel/config/device-tree/overlays/audiox-hat-v1";
    if (mkdir(dir, 0755) < 0) {
        printf("[HAT] [ERR] cannot create configfs overlay %s: %s\n", dir, strerror(errno));
        return false;
    }
    bool ok = false;
    fd = open("/sys/kernel/config/device-tree/overlays/audiox-hat-v1/dtbo", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t count;
        do {
            count = write(fd, bytes.data(), bytes.size());
        } while (count < 0 && errno == EINTR);
        ok = count == static_cast<ssize_t>(bytes.size());
        if (!ok) printf("[HAT] [ERR] applying overlay failed: %s\n",
                        count < 0 ? strerror(errno) : "short write");
        if (close(fd) < 0) {
            printf("[HAT] [ERR] closing configfs overlay failed: %s\n", strerror(errno));
            ok = false;
        }
    } else {
        printf("[HAT] [ERR] cannot open configfs dtbo: %s\n", strerror(errno));
    }
    if (ok) {
        fd = open("/sys/kernel/config/device-tree/overlays/audiox-hat-v1/status", O_RDONLY | O_CLOEXEC);
        char status[32]{};
        ssize_t count = fd < 0 ? -1 : read(fd, status, sizeof(status) - 1);
        ok = count >= 7 && !strncmp(status, "applied", 7);
        if (!ok) printf("[HAT] [ERR] configfs did not report an applied overlay\n");
        if (fd >= 0 && close(fd) < 0) {
            printf("[HAT] [ERR] closing configfs status failed: %s\n", strerror(errno));
            ok = false;
        }
    }
    if (!ok && rmdir(dir) < 0)
        printf("[HAT] [ERR] cannot remove failed configfs overlay: %s; reboot before retrying\n", strerror(errno));
    return ok;
}

} // namespace

HatDetection probeAudioxHatChip(int chip) {
    const unsigned mutePins[] = {6, 13};
    int mute = requestInputs(chip, mutePins, 2, GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    if (mute < 0) return HatDetection::Error;
    unsigned long long bits = 0;
    bool ok = readInputs(mute, 3, bits);
    if (close(mute) < 0) ok = false;
    if (!ok) return HatDetection::Error;
    if (bits != 0) return HatDetection::Absent;

    const unsigned tachPin[] = {16};
    int tach = requestInputs(chip, tachPin, 1, GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN);
    if (tach < 0) return HatDetection::Error;
    const unsigned clockPin[] = {19};
    int clock = requestInputs(chip, clockPin, 1, GPIO_V2_LINE_FLAG_BIAS_DISABLED);
    if (clock < 0) {
        close(tach);
        return HatDetection::Error;
    }
    bool tachHigh = false, haveClockSample = false, lastClock = false;
    unsigned clockTransitions = 0;
    for (unsigned sample = 0; sample < 6 && ok; ++sample) {
        ok = readInputs(tach, 1, bits);
        tachHigh |= ok && (bits & 1);
        for (unsigned i = 0; i < 32 && ok; ++i) {
            ok = readInputs(clock, 1, bits);
            if (ok) {
                const bool current = bits & 1;
                if (haveClockSample && current != lastClock) ++clockTransitions;
                lastClock = current;
                haveClockSample = true;
            }
        }
        if (ok && usleep(500) < 0) ok = false;
    }
    if (close(clock) < 0) ok = false;
    if (close(tach) < 0) ok = false;
    if (!ok) return HatDetection::Error;
    if (!tachHigh) return HatDetection::Absent;
    if (clockTransitions < 2) return HatDetection::MissingClock;
    return HatDetection::Detected;
}

HatDetection detectAudioxHat(const char *board) {
    if (!board) return HatDetection::Unsupported;
    if (strcmp(board, "pi4") && strcmp(board, "pi5")) return HatDetection::Unsupported;
    int chip = openHatChip(board);
    const bool found = chip >= 0;
    HatDetection result = found ? probeAudioxHatChip(chip) : HatDetection::Error;
    if (found && close(chip) < 0) result = HatDetection::Error;
    if (result == HatDetection::Error)
        printf("[HAT] [WARN] GPIO probe %s\n", found ? "failed" : "chip not found or inaccessible");
    else if (result == HatDetection::MissingClock)
        printf("[HAT] [WARN] HAT-like GPIO signature detected but LRCLK is not toggling\n");
    else if (result == HatDetection::Detected)
        printf("[HAT] Possible AudioX HAT v1 detected; confirmation required\n");
    return result;
}

HatActivation::~HatActivation() {
    if (lines_ >= 0) {
        (void)setUnmuted(false);
        if (close(lines_) < 0) printf("[HAT] [ERR] closing mute GPIOs failed: %s\n", strerror(errno));
    }
}

int requestAudioxHatMuteChip(int chip) {
    gpio_v2_line_request request{};
    request.num_lines = 2;
    request.offsets[0] = 6;
    request.offsets[1] = 13;
    request.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
    request.config.num_attrs = 1;
    request.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
    request.config.attrs[0].attr.values = 0;
    request.config.attrs[0].mask = 3;
    snprintf(request.consumer, sizeof(request.consumer), "audiox-hat-mute");
    if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request) < 0) return -1;
    return request.fd;
}

bool setAudioxHatMuteLines(int lines, bool pi5, bool unmuted) {
    gpio_v2_line_values values{};
    values.mask = 3;
    values.bits = unmuted ? (pi5 ? 3 : 2) : 0;
    return ioctl(lines, GPIO_V2_LINE_SET_VALUES_IOCTL, &values) == 0;
}

bool HatActivation::start(const char *board) {
    if (!board || (strcmp(board, "pi4") && strcmp(board, "pi5"))) return false;
    pi5_ = !strcmp(board, "pi5");
    if (lines_ < 0) {
        int chip = openHatChip(board);
        if (chip < 0) {
            printf("[HAT] [ERR] cannot open GPIO chip for mute control\n");
            return false;
        }
        const HatDetection detection = probeAudioxHatChip(chip);
        if (detection != HatDetection::Detected) {
            printf("[HAT] [ERR] passive signature changed before activation: %s\n",
                   hatDetectionName(detection));
            if (close(chip) < 0)
                printf("[HAT] [ERR] closing GPIO chip failed: %s\n", strerror(errno));
            return false;
        }
        int lines = requestAudioxHatMuteChip(chip);
        int error = errno;
        if (close(chip) < 0) {
            printf("[HAT] [ERR] closing GPIO chip failed: %s\n", strerror(errno));
            if (lines >= 0) close(lines);
            return false;
        }
        if (lines < 0) {
            printf("[HAT] [ERR] cannot claim mute GPIOs: %s\n", strerror(error));
            return false;
        }
        lines_ = lines;
    }
    if (!setUnmuted(false)) return false;
    if (!applied_) applied_ = applyOverlay(board);
    return applied_;
}

bool HatActivation::setUnmuted(bool unmuted) {
    if (lines_ < 0) return !unmuted;
    if (!setAudioxHatMuteLines(lines_, pi5_, unmuted)) {
        printf("[HAT] [ERR] cannot %s HAT: %s\n", unmuted ? "unmute" : "mute", strerror(errno));
        return false;
    }
    return true;
}
