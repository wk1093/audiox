#pragma once

#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

// Pi 5 fan curve applied at runtime: AudioX always takes the cpu-thermal zone away
// from the kernel governor and drives the pwm-fan hwmon directly, so curve changes
// apply immediately. Boot config.txt sets every kernel fan step to full speed, so
// whenever AudioX is not driving the fan (early boot, crash, error) it runs flat out.
namespace audiox::fan {

// AudioX's default curve, used until one is saved.
struct Curve {
	int temperaturesC[4]{50, 60, 68, 75};
	int speedsPwm[4]{75, 125, 175, 250};
	int hysteresisC{5};
};

inline constexpr char kBootFailsafeBegin[] = "# AudioX fan failsafe: begin";
inline constexpr char kBootFailsafeEnd[] = "# AudioX fan failsafe: end";
inline constexpr char kHeaderFanNode[] = "/sys/firmware/devicetree/base/cooling_fan";
// Must match the Pi 5 lines in BOOT_CONFIG_LINES (Makefile); [all] keeps earlier
// conditional sections from filtering it out.
inline constexpr char kBootFailsafeBlock[] =
	"# AudioX fan failsafe: begin\n"
	"[all]\n"
	"dtparam=fan_temp0=1000\n"
	"dtparam=fan_temp0_speed=255\n"
	"dtparam=fan_temp1=2000\n"
	"dtparam=fan_temp1_speed=255\n"
	"dtparam=fan_temp2=3000\n"
	"dtparam=fan_temp2_speed=255\n"
	"dtparam=fan_temp3=4000\n"
	"dtparam=fan_temp3_speed=255\n"
	"# AudioX fan failsafe: end\n";
// Returns config with exactly one failsafe block, placed last so it overrides earlier fan settings.
std::string withBootFailsafe(std::string config);

bool validCurve(const Curve &curve);
bool parseCurve(const char *text, Curve *curve);
std::string formatCurve(const Curve &curve);
// Fan level 0 is off; levels 1-4 map to speedsPwm[0-3], like the kernel step_wise governor.
int nextLevel(const Curve &curve, int level, int temperatureMilliC);
int levelPwm(const Curve &curve, int level);

class Controller {
public:
	explicit Controller(std::string settingsPath,
						std::string thermalRoot = "/sys/class/thermal",
						std::string hwmonRoot = "/sys/class/hwmon",
						std::string headerFanNode = kHeaderFanNode);
	~Controller();
	Controller(const Controller &) = delete;
	Controller &operator=(const Controller &) = delete;

	// Missing settings keep the default curve; returns false only for an unreadable/invalid file.
	bool load();
	bool hasSavedSettings() const { return saved_; }
	// Persists first, then applies on the next tick.
	bool save(const Curve &curve);
	const Curve &curve() const { return curve_; }
	void tick(uint64_t nowMs);
	void release();
	bool controlling() const { return controlling_; }
	int pwm() const { return lastPwm_; }

private:
	bool discover();
	bool takeControl();

	std::string settingsPath_;
	std::string thermalRoot_;
	std::string hwmonRoot_;
	std::string headerFanNode_;
	std::string zonePath_;
	std::string pwmPath_;
	std::string coolingPath_;
	Curve curve_{};
	bool saved_{false};
	bool controlling_{false};
	bool criticalHandoff_{false};
	bool ticked_{false};
	int criticalMilliC_{110000};
	int level_{0};
	int lastPwm_{-1};
	uint64_t lastTickMs_{0};
	uint64_t lastWriteMs_{0};
	uint64_t lastDiscoverMs_{0};
};

namespace detail {
inline bool readSysfsText(const char *path, char *out, size_t size) {
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	const ssize_t count = read(fd, out, size - 1);
	close(fd);
	if (count <= 0) return false;
	out[count] = '\0';
	out[strcspn(out, "\r\n")] = '\0';
	return true;
}

inline bool writeSysfsText(const char *path, const char *text) {
	const int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
	if (fd < 0) return false;
	const size_t length = strlen(text);
	const bool ok = write(fd, text, length) == (ssize_t)length;
	return close(fd) == 0 && ok;
}

// Finds "<root>/<prefix>N" whose "type"/"name" file equals one of the names.
inline bool findSysfsEntry(const char *root, const char *prefix, const char *attribute,
						   const char *const *names, size_t nameCount,
						   char *out, size_t size, const char *deviceNode = nullptr) {
	struct stat expected{};
	if (deviceNode && stat(deviceNode, &expected) != 0) return false;
	DIR *dir = opendir(root);
	if (!dir) return false;
	bool found = false;
	const size_t prefixLength = strlen(prefix);
	while (!found) {
		const dirent *entry = readdir(dir);
		if (!entry) break;
		if (strncmp(entry->d_name, prefix, prefixLength) != 0) continue;
		char path[512];
		char value[64];
		if (deviceNode) {
			struct stat actual{};
			snprintf(path, sizeof(path), "%s/%s/device/of_node", root, entry->d_name);
			if (stat(path, &actual) != 0 || actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino)
				continue;
		}
		snprintf(path, sizeof(path), "%s/%s/%s", root, entry->d_name, attribute);
		if (!readSysfsText(path, value, sizeof(value))) continue;
		for (size_t i = 0; i < nameCount && !found; ++i) {
			if (strcmp(value, names[i]) == 0) {
				snprintf(out, size, "%s/%s", root, entry->d_name);
				found = true;
			}
		}
	}
	closedir(dir);
	return found;
}
} // namespace detail

// Hands a zone left disabled by a crashed runtime back to the kernel at full
// cooling (the boot failsafe keeps it there); the restarted runtime retakes it.
inline bool restoreKernelFanControl(const char *thermalRoot = "/sys/class/thermal") {
	static const char *const zoneNames[] = {"cpu-thermal"};
	static const char *const coolingNames[] = {"pwm-fan", "pwmfan"};
	char zone[512];
	if (!detail::findSysfsEntry(thermalRoot, "thermal_zone", "type", zoneNames, 1,
								zone, sizeof(zone))) return false;
	char path[600];
	char mode[32];
	snprintf(path, sizeof(path), "%s/mode", zone);
	if (!detail::readSysfsText(path, mode, sizeof(mode)) || strcmp(mode, "disabled") != 0)
		return false;
	if (!detail::writeSysfsText(path, "enabled")) return false;
	char cooling[512];
	if (detail::findSysfsEntry(thermalRoot, "cooling_device", "type", coolingNames, 2,
							   cooling, sizeof(cooling))) {
		char maxState[32];
		snprintf(path, sizeof(path), "%s/max_state", cooling);
		if (detail::readSysfsText(path, maxState, sizeof(maxState))) {
			snprintf(path, sizeof(path), "%s/cur_state", cooling);
			(void)detail::writeSysfsText(path, maxState);
		}
	}
	return true;
}

} // namespace audiox::fan
