#include "hardware_hat.hpp"

#include <cassert>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <linux/gpio.h>
#include <limits>
#include <sys/ioctl.h>
#include <sys/stat.h>

namespace {
int scenario;
unsigned requests;
unsigned clockReads;
unsigned tachReads;
unsigned closedLines;
unsigned expectedOutput;
unsigned directoryReads;
bool removedOverlay;
const char *chipLabel = "pinctrl-bcm2711";
}

extern "C" int __wrap_ioctl(int fd, unsigned long op, ...) {
    va_list ap;
    va_start(ap, op);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (op == GPIO_GET_CHIPINFO_IOCTL) {
        assert(scenario >= 10 && fd == 100);
        auto *info = static_cast<gpiochip_info *>(arg);
        snprintf(info->label, sizeof(info->label), "%s", chipLabel);
        return 0;
    }
    if (op == GPIO_V2_GET_LINE_IOCTL) {
        auto *request = static_cast<gpio_v2_line_request *>(arg);
        assert(fd == 100);
        if (scenario >= 7 && (request->config.flags & GPIO_V2_LINE_FLAG_OUTPUT)) {
            assert(request->num_lines == 2 && request->offsets[0] == 6 && request->offsets[1] == 13);
            assert(request->config.flags == GPIO_V2_LINE_FLAG_OUTPUT);
            assert(request->config.num_attrs == 1 && request->config.attrs[0].mask == 3);
            assert(request->config.attrs[0].attr.id == GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES);
            assert(request->config.attrs[0].attr.values == 0);
            if (scenario == 8) { errno = EBUSY; return -1; }
            request->fd = 101;
            return 0;
        }
        assert((request->config.flags & GPIO_V2_LINE_FLAG_INPUT) != 0);
        assert((request->config.flags & GPIO_V2_LINE_FLAG_OUTPUT) == 0);
        if (requests == 0) {
            assert(request->num_lines == 2 && request->offsets[0] == 6 && request->offsets[1] == 13);
            assert(request->config.flags & GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
        } else if (requests == 1) {
            assert(request->num_lines == 1 && request->offsets[0] == 16);
            assert(request->config.flags & GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN);
        } else {
            assert(request->num_lines == 1 && request->offsets[0] == 19);
            assert(request->config.flags & GPIO_V2_LINE_FLAG_BIAS_DISABLED);
            if (scenario == 5) { errno = EBUSY; ++requests; return -1; }
        }
        request->fd = 101 + requests++;
        return 0;
    }
    if (op == GPIO_V2_LINE_SET_VALUES_IOCTL) {
        auto *values = static_cast<gpio_v2_line_values *>(arg);
        assert(fd == 101 && values->mask == 3 && values->bits == expectedOutput);
        if (scenario == 9) { errno = EIO; return -1; }
        return 0;
    }
    assert(op == GPIO_V2_LINE_GET_VALUES_IOCTL);
    auto *values = static_cast<gpio_v2_line_values *>(arg);
    if (scenario == 4 && fd == 103) { errno = EIO; return -1; }
    if (fd == 101) values->bits = scenario == 1 ? 1 : 0;
    else if (fd == 102) values->bits = scenario == 2 || (scenario == 14 && ++tachReads < 35) ? 0 : 1;
    else { assert(fd == 103); values->bits = (scenario == 3 || scenario == 13) ? 0 : (++clockReads & 1); }
    return 0;
}

extern "C" int __wrap_close(int fd) {
    if (scenario >= 10) {
        assert(fd == 100 || fd == 101 || fd == 102 || fd == 103 ||
               fd == 200 || fd == 201 || fd == 202);
        if (fd >= 101 && fd <= 103) closedLines |= 1U << (fd - 101);
        return 0;
    }
    assert(fd >= 101 && fd <= 103);
    closedLines |= 1U << (fd - 101);
    if (scenario == 6 && fd == 102) { errno = EIO; return -1; }
    return 0;
}
extern "C" int __wrap_usleep(unsigned int) { return 0; }
extern "C" DIR *__wrap_opendir(const char *path) {
    assert(scenario >= 10 && !strcmp(path, "/dev"));
    directoryReads = 0;
    static dirent entry{};
    return reinterpret_cast<DIR *>(&entry);
}
extern "C" dirent *__wrap_readdir(DIR *) {
    static dirent entry{};
    if (directoryReads++) return nullptr;
    snprintf(entry.d_name, sizeof(entry.d_name), "gpiochip0");
    return &entry;
}
extern "C" int __wrap_closedir(DIR *) { return 0; }
extern "C" int __wrap_open(const char *path, int, ...) {
    assert(scenario >= 10);
    if (!strcmp(path, "/dev/gpiochip0")) return 100;
    if (strstr(path, "/usr/share/audiox/overlays/audiox-hat-v1-") == path) return 200;
    if (!strcmp(path, "/sys/kernel/config/device-tree/overlays/audiox-hat-v1/dtbo")) return 201;
    if (!strcmp(path, "/sys/kernel/config/device-tree/overlays/audiox-hat-v1/status")) return 202;
    assert(false);
    return -1;
}
extern "C" int __wrap_fstat(int fd, struct stat *st) {
    assert(fd == 200);
    st->st_size = 4;
    return 0;
}
extern "C" ssize_t __wrap_read(int fd, void *buffer, size_t count) {
    if (fd == 200) {
        assert(count == 4);
        memcpy(buffer, "dtbo", 4);
        return 4;
    }
    assert(fd == 202 && count >= 8);
    const char *status = scenario == 12 ? "unapplied\n" : "applied\n";
    memcpy(buffer, status, strlen(status));
    return static_cast<ssize_t>(strlen(status));
}
extern "C" ssize_t __wrap_write(int fd, const void *buffer, size_t count) {
    assert(fd == 201 && count == 4 && !memcmp(buffer, "dtbo", 4));
    if (scenario == 11) { errno = EINVAL; return -1; }
    return static_cast<ssize_t>(count);
}
extern "C" int __wrap_mkdir(const char *path, mode_t) {
    assert(!strcmp(path, "/sys/kernel/config/device-tree/overlays/audiox-hat-v1"));
    assert((closedLines & 7U) == 7U);
    return 0;
}
extern "C" int __wrap_rmdir(const char *path) {
    assert(!strcmp(path, "/sys/kernel/config/device-tree/overlays/audiox-hat-v1"));
    removedOverlay = true;
    return 0;
}

int main() {
    for (scenario = 0; scenario < 7; ++scenario) {
        requests = clockReads = closedLines = 0;
        const HatDetection result = probeAudioxHatChip(100);
        const HatDetection expected[] = {HatDetection::Detected, HatDetection::Absent,
            HatDetection::Absent, HatDetection::MissingClock, HatDetection::Error,
            HatDetection::Error, HatDetection::Error};
        assert(result == expected[scenario]);
        assert(closedLines == (scenario == 1 ? 1U : scenario == 5 ? 3U : 7U));
    }
    assert(detectAudioxHat("qemu") == HatDetection::Unsupported);
    scenario = 7;
    assert(requestAudioxHatMuteChip(100) == 101);
    expectedOutput = 0;
    assert(setAudioxHatMuteLines(101, false, false));
    expectedOutput = 2;
    assert(setAudioxHatMuteLines(101, false, true));
    expectedOutput = 3;
    assert(setAudioxHatMuteLines(101, true, true));
    scenario = 8;
    assert(requestAudioxHatMuteChip(100) == -1);
    scenario = 9;
    assert(!setAudioxHatMuteLines(101, true, true));
    for (scenario = 10; scenario <= 12; ++scenario) {
        removedOverlay = false;
        requests = clockReads = closedLines = 0;
        chipLabel = scenario == 10 ? "pinctrl-bcm2711" : "pinctrl-rp1";
        expectedOutput = 0;
        {
            HatActivation activation;
            assert(activation.start(scenario == 10 ? "pi4" : "pi5") == (scenario == 10));
            if (scenario == 10) {
                expectedOutput = 2;
                assert(activation.setUnmuted(true));
                assert(activation.recheck("pi4") == HatDetection::Detected && requests == 3);
                expectedOutput = 0;
            }
        }
        assert(removedOverlay == (scenario != 10));
    }
    scenario = 13;
    chipLabel = "pinctrl-rp1";
    requests = clockReads = closedLines = 0;
    {
        HatActivation activation;
        assert(!activation.start("pi5"));
        assert(!activation.applied());
    }
    assert((closedLines & 7U) == 7U);
    scenario = 14;
    requests = clockReads = tachReads = closedLines = 0;
    assert(probeAudioxHatChip(100) == HatDetection::Detected);
    assert(tachReads == 35 && (closedLines & 7U) == 7U);

    HatFanCurve curve;
    int step = -1;
    assert(curve.duty(45, step) == 255);
    curve.enabled = true;
    assert(curve.duty(45, step) == 0);
    assert(curve.duty(60, step) == 125);
    assert(curve.duty(56, step) == 125);
    assert(curve.duty(54, step) == 75);
    assert(curve.duty(80, step) == 255);
    assert(curve.duty(76, step) == 255);
    assert(curve.duty(74, step) == 250);
    assert(curve.duty(std::numeric_limits<double>::quiet_NaN(), step) == 255);

    HatStreamGate gate;
    for (uint64_t t = 1000; t < 2000; t += 100)
        assert(!gate.update(t, t, t, true, 0));
    assert(gate.update(2000, 2000, 2000, true, 0));
    // A recovered xrun (fault bumped, progress already resumed) keeps outputs enabled.
    assert(gate.update(2010, 2010, 2010, true, 1) && gate.toleratedFault());
    assert(gate.update(2020, 2020, 2020, true, 1) && !gate.toleratedFault());
    // A re-preparing stream reads 0 progress; brief gaps stay within the grace period.
    assert(gate.update(2030, 0, 2030, true, 2) && gate.toleratedFault());
    assert(gate.update(2030 + HatStreamGate::kRecoveryGraceMs, 0, 2170, true, 2));
    assert(gate.update(2200, 2200, 2200, true, 2) && gate.recentRecoveries() == 2);
    // A stream that does not resume within the grace period mutes.
    assert(gate.update(2300, 2300, 0, true, 3));
    assert(!gate.update(2300 + HatStreamGate::kRecoveryGraceMs + 1, 2450, 0, true, 3));
    assert(!strcmp(gate.lossReason(), "playback not running"));
    // Faults before lock still restart the stability window.
    for (uint64_t t = 2500; t < 3500; t += 100)
        assert(!gate.update(t, t, t, true, 3));
    assert(!gate.update(3500, 3500, 3500, true, 4));
    for (uint64_t t = 3600; t < 4600; t += 100)
        assert(!gate.update(t, t, t, true, 4));
    assert(gate.update(4600, 4600, 4600, true, 4));
    // Stale (non-zero) progress is a stall, not a recovery: mute without grace.
    assert(!gate.update(4900, 4600, 4900, true, 4));
    assert(!strcmp(gate.lossReason(), "capture stalled"));
    for (uint64_t t = 5000; t < 6000; t += 100)
        assert(!gate.update(t, t, t, true, 4));
    assert(gate.update(6000, 6000, 6000, true, 4));
    assert(!gate.update(6100, 6100, 6100, false, 4));
    assert(!strcmp(gate.lossReason(), "not confirmed"));
    assert(!gate.update(6200, 6300, 6200, true, 4));
    // Too many faults within the window mute even if each one recovers.
    for (uint64_t t = 6300; t < 7300; t += 100)
        assert(!gate.update(t, t, t, true, 4));
    assert(gate.update(7300, 7300, 7300, true, 4));
    for (uint64_t i = 1; i <= HatStreamGate::kMaxRecoveries; ++i)
        assert(gate.update(7300 + i * 10, 7300 + i * 10, 7300 + i * 10, true, 4 + i));
    assert(!gate.update(7400, 7400, 7400, true, 9));
    assert(!strcmp(gate.lossReason(), "repeated stream faults"));
    // Faults spread beyond the window are each tolerated.
    for (uint64_t t = 7500; t < 8500; t += 100)
        assert(!gate.update(t, t, t, true, 9));
    assert(gate.update(8500, 8500, 8500, true, 9));
    for (uint64_t i = 1; i <= 2 * HatStreamGate::kMaxRecoveries; ++i) {
        const uint64_t t = 8500 + i * (HatStreamGate::kRecoveryWindowMs / 2 + 1);
        assert(gate.update(t, t, t, true, 9 + i));
    }
    // Several faults between polls each count toward the limit.
    uint64_t seq = 9 + 2 * HatStreamGate::kMaxRecoveries;
    assert(!gate.update(16900, 16900, 16900, false, seq));
    for (uint64_t t = 17000; t < 18000; t += 100)
        assert(!gate.update(t, t, t, true, seq));
    assert(gate.update(18000, 18000, 18000, true, seq));
    assert(gate.update(18010, 18010, 18010, true, seq + HatStreamGate::kMaxRecoveries) &&
           gate.recentRecoveries() == HatStreamGate::kMaxRecoveries);
    seq += HatStreamGate::kMaxRecoveries;
    assert(!gate.update(18020, 18020, 18020, true, seq + 1));
    assert(!strcmp(gate.lossReason(), "repeated stream faults"));
    seq += 1;
    for (uint64_t t = 18100; t < 19100; t += 100)
        assert(!gate.update(t, t, t, true, seq));
    assert(gate.update(19100, 19100, 19100, true, seq));
    assert(!gate.update(19110, 19110, 19110, true, seq + HatStreamGate::kMaxRecoveries + 1));
    assert(!strcmp(gate.lossReason(), "repeated stream faults"));
    seq += HatStreamGate::kMaxRecoveries + 1;
    // Faults that arrive while a stream is still recovering are counted too.
    for (uint64_t t = 19200; t < 20200; t += 100)
        assert(!gate.update(t, t, t, true, seq));
    assert(gate.update(20200, 20200, 20200, true, seq));
    assert(gate.update(20210, 0, 20210, true, seq + 1) && gate.recentRecoveries() == 1);
    for (uint64_t i = 2; i <= HatStreamGate::kMaxRecoveries; ++i)
        assert(gate.update(20210 + i * 10, 0, 20210 + i * 10, true, seq + i));
    assert(!gate.update(20270, 0, 20270, true, seq + HatStreamGate::kMaxRecoveries + 1));
    assert(!strcmp(gate.lossReason(), "repeated stream faults"));
}
