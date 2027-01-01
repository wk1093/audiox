#include "hardware_telemetry.hpp"
#include <cassert>
#include <cerrno>
#include <fcntl.h>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
bool failIoctl = false, malformed = false;
uint32_t firmwareFlags = 0;
int firmwareOpen(const char *path, int flags) {
    if (strcmp(path, "/dev/vcio") != 0) return ::open(path, flags);
    assert((flags & O_RDWR) != 0);
    return 123;
}
int firmwareClose(int fd) { return fd == 123 ? 0 : ::close(fd); }
int firmwareIoctl(int fd, unsigned long command, void *buffer) {
    assert(fd == 123 && command == _IOWR(100, 0, char *));
    auto *message = static_cast<uint32_t *>(buffer);
    assert(message[0] == 28 && message[1] == 0);
    assert(message[2] == 0x00030046 && message[3] == 4 && message[4] == 0 && message[6] == 0);
    if (failIoctl) { errno = EIO; return -1; }
    message[1] = 0x80000000;
    message[4] = malformed ? 0x80000008 : 0x80000004;
    message[5] = firmwareFlags;
    return 0;
}
}

#define open firmwareOpen
#define close firmwareClose
#define ioctl firmwareIoctl
#include "../../../src/system/hardware_telemetry.cpp"
#undef open
#undef close
#undef ioctl

int main() {
    using namespace audiox::system;
    char path[] = "/tmp/audiox-small-file-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    char buffer[4]{};
    size_t length = 99;
    assert(!readSmallFile(path, buffer, sizeof(buffer), &length));
    assert(length == 0 && buffer[0] == '\0');
    assert(write(fd, "abc", 3) == 3);
    assert(readSmallFile(path, buffer, sizeof(buffer), &length));
    assert(length == 3 && !strcmp(buffer, "abc"));
    assert(write(fd, "d", 1) == 1);
    assert(!readSmallFile(path, buffer, sizeof(buffer), &length));
    assert(!readSmallFile(path, buffer, 1));
    assert(!readSmallFile(path, buffer, 0));
    assert(::close(fd) == 0 && unlink(path) == 0);
    char cellsPath[] = "/tmp/audiox-dt-cells-XXXXXX";
    const int cellsFd = mkstemp(cellsPath);
    assert(cellsFd >= 0);
    unsigned char cells[64]{};
    int values[16]{};
    for (unsigned i = 0; i < 16; ++i) cells[i * 4 + 3] = i;
    assert(write(cellsFd, cells, sizeof(cells)) == sizeof(cells));
    assert(readDeviceTreeCells(cellsPath, 0, 15, values, 16));
    for (unsigned i = 0; i < 16; ++i) assert(values[i] == int(i));
    assert(!readDeviceTreeCells(cellsPath, 0, 15, values, 0));
    assert(!readDeviceTreeCells(cellsPath, 0, 15, values, 17));
    assert(!readDeviceTreeCells(cellsPath, 0, 14, values, 16));
    assert(!readDeviceTreeCells(cellsPath, 0, 15, values, 15));
    assert(ftruncate(cellsFd, 63) == 0);
    assert(!readDeviceTreeCells(cellsPath, 0, 15, values, 16));
    assert(ftruncate(cellsFd, 65) == 0);
    assert(!readDeviceTreeCells(cellsPath, 0, 15, values, 16));
    assert(::close(cellsFd) == 0 && unlink(cellsPath) == 0);
    uint32_t flags = 99;
    assert(readFirmwareThrottleFlags(&flags) && flags == 0);
    firmwareFlags = (1U << 0) | (1U << 18);
    assert(readFirmwareThrottleFlags(&flags) && flags == firmwareFlags);
    ThrottleFlags undervoltage, throttling, softLimit;
    parseFirmwareThrottleFlags(flags, &undervoltage, &throttling, &softLimit);
    assert(undervoltage.current == 1 && throttling.sinceBoot == 1);
    failIoctl = true;
    assert(!readFirmwareThrottleFlags(&flags));
    failIoctl = false;
    malformed = true;
    assert(!readFirmwareThrottleFlags(&flags));

    namespace fs = std::filesystem;
    char tmp[] = "/tmp/audiox-fan-hwmon-XXXXXX";
    assert(mkdtemp(tmp));
    const fs::path tree(tmp);
    const auto hwmon = tree / "hwmon";
    const auto header = tree / "cooling_fan";
    const auto hat = tree / "audiox-fan";
    fs::create_directory(header);
    fs::create_directory(hat);
    auto addFan = [&](const char *entry, const fs::path &node, int pwm, int rpm) {
        const auto device = hwmon / entry;
        fs::create_directories(device / "device");
        fs::create_directory_symlink(node, device / "device/of_node");
        std::ofstream(device / "name") << "pwmfan\n";
        std::ofstream(device / "pwm1") << pwm << '\n';
        std::ofstream(device / "fan1_input") << rpm << '\n';
    };
    addFan("hwmon0", hat, 120, 900);
    bool scanned = false;
    FanTelemetry fan;
    assert(!readFanHwmon(&fan, &scanned, hwmon.c_str(), header.c_str()) && scanned);
    addFan("hwmon1", header, 200, 3200);
    assert(readFanHwmon(&fan, &scanned, hwmon.c_str(), header.c_str()));
    assert(fan.pwm == 200 && fan.rpm == 3200);
    fs::remove_all(tree);
}
