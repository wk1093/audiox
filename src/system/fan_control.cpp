#include "fan_control.hpp"

#include <errno.h>
#include <stdlib.h>

namespace audiox::fan {
namespace {

constexpr uint64_t kTickIntervalMs = 1000;
constexpr uint64_t kRewriteIntervalMs = 10000;
constexpr uint64_t kDiscoverIntervalMs = 10000;
// Return the fan to the kernel well before its critical (shutdown) trip, because a
// disabled zone does not enforce it.
constexpr int kCriticalHandoffMarginMilliC = 10000;
constexpr int kCriticalResumeMarginMilliC = 20000;

bool parseInts(const char *text, int *values, int count) {
	for (int i = 0; i < count; ++i) {
		char *end = nullptr;
		errno = 0;
		const long value = strtol(text, &end, 10);
		if (errno || end == text || value < -100000 || value > 100000) return false;
		values[i] = (int)value;
		if (i + 1 < count) {
			if (*end != ',') return false;
			text = end + 1;
		} else if (*end) {
			return false;
		}
	}
	return true;
}

bool readIntFile(const std::string &path, int *value) {
	char text[32];
	if (!detail::readSysfsText(path.c_str(), text, sizeof(text))) return false;
	char *end = nullptr;
	errno = 0;
	const long parsed = strtol(text, &end, 10);
	if (errno || end == text || *end) return false;
	*value = (int)parsed;
	return true;
}

bool writeIntFile(const std::string &path, int value) {
	char text[16];
	snprintf(text, sizeof(text), "%d", value);
	return detail::writeSysfsText(path.c_str(), text);
}

bool atomicWrite(const std::string &path, const std::string &text) {
	const std::string temporary = path + ".tmp";
	const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return false;
	size_t offset = 0;
	bool ok = true;
	while (offset < text.size()) {
		const ssize_t count = write(fd, text.data() + offset, text.size() - offset);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) { ok = false; break; }
		offset += (size_t)count;
	}
	if (ok) ok = fsync(fd) == 0;
	if (close(fd) < 0) ok = false;
	if (ok) ok = rename(temporary.c_str(), path.c_str()) == 0;
	if (!ok) {
		(void)unlink(temporary.c_str());
		return false;
	}
	const size_t slash = path.rfind('/');
	const std::string directory = slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
	const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir >= 0) {
		(void)fsync(dir);
		close(dir);
	}
	return true;
}

bool setFullCooling(const std::string &coolingPath) {
	int maxState = 0;
	return !coolingPath.empty() && readIntFile(coolingPath + "/max_state", &maxState) &&
		writeIntFile(coolingPath + "/cur_state", maxState);
}

} // namespace

std::string withBootFailsafe(std::string config) {
	for (;;) {
		const size_t begin = config.find(kBootFailsafeBegin);
		if (begin == std::string::npos) break;
		const size_t end = config.find(kBootFailsafeEnd, begin);
		const size_t lineEnd = end == std::string::npos ? std::string::npos : config.find('\n', end);
		config.erase(begin, lineEnd == std::string::npos ? std::string::npos : lineEnd + 1 - begin);
	}
	if (!config.empty() && config.back() != '\n') config += '\n';
	return config + kBootFailsafeBlock;
}

bool validCurve(const Curve &curve) {
	if (curve.hysteresisC < 1 || curve.hysteresisC > 15) return false;
	for (int i = 0; i < 4; ++i) {
		if (curve.temperaturesC[i] < 40 || curve.temperaturesC[i] > 80 ||
			curve.speedsPwm[i] < 1 || curve.speedsPwm[i] > 255) return false;
		if (i > 0 && (curve.temperaturesC[i] <= curve.temperaturesC[i - 1] ||
					  curve.speedsPwm[i] <= curve.speedsPwm[i - 1] ||
					  curve.temperaturesC[i] - curve.temperaturesC[i - 1] <= curve.hysteresisC))
			return false;
	}
	return true;
}

bool parseCurve(const char *text, Curve *curve) {
	if (!text || !curve) return false;
	Curve parsed{};
	bool haveHysteresis = false, haveTemperatures = false, haveSpeeds = false;
	while (*text) {
		const char *lineEnd = strchr(text, '\n');
		const size_t length = lineEnd ? (size_t)(lineEnd - text) : strlen(text);
		char line[128];
		if (length >= sizeof(line)) return false;
		memcpy(line, text, length);
		line[length] = '\0';
		if (length && line[length - 1] == '\r') line[length - 1] = '\0';
		text += length + (lineEnd ? 1 : 0);
		if (!line[0] || line[0] == '#') continue;
		char *value = strchr(line, '=');
		if (!value) return false;
		*value++ = '\0';
		int number = 0;
		if (strcmp(line, "enabled") == 0) {
			// Older builds could turn the curve off; AudioX now always drives the fan.
			if (!parseInts(value, &number, 1) || (number != 0 && number != 1)) return false;
		} else if (strcmp(line, "hysteresis") == 0) {
			if (!parseInts(value, &parsed.hysteresisC, 1)) return false;
			haveHysteresis = true;
		} else if (strcmp(line, "temperatures") == 0) {
			if (!parseInts(value, parsed.temperaturesC, 4)) return false;
			haveTemperatures = true;
		} else if (strcmp(line, "speeds") == 0) {
			if (!parseInts(value, parsed.speedsPwm, 4)) return false;
			haveSpeeds = true;
		} else {
			return false;
		}
	}
	if (!haveHysteresis || !haveTemperatures || !haveSpeeds || !validCurve(parsed))
		return false;
	*curve = parsed;
	return true;
}

std::string formatCurve(const Curve &curve) {
	char out[192];
	snprintf(out, sizeof(out),
			 "hysteresis=%d\ntemperatures=%d,%d,%d,%d\nspeeds=%d,%d,%d,%d\n",
			 curve.hysteresisC,
			 curve.temperaturesC[0], curve.temperaturesC[1],
			 curve.temperaturesC[2], curve.temperaturesC[3],
			 curve.speedsPwm[0], curve.speedsPwm[1], curve.speedsPwm[2], curve.speedsPwm[3]);
	return out;
}

int nextLevel(const Curve &curve, int level, int temperatureMilliC) {
	if (level < 0) level = 0;
	if (level > 4) level = 4;
	while (level < 4 && temperatureMilliC >= curve.temperaturesC[level] * 1000) ++level;
	while (level > 0 &&
		   temperatureMilliC < (curve.temperaturesC[level - 1] - curve.hysteresisC) * 1000)
		--level;
	return level;
}

int levelPwm(const Curve &curve, int level) {
	if (level <= 0) return 0;
	return curve.speedsPwm[(level > 4 ? 4 : level) - 1];
}

Controller::Controller(std::string settingsPath, std::string thermalRoot, std::string hwmonRoot,
					   std::string headerFanNode)
	: settingsPath_(std::move(settingsPath)), thermalRoot_(std::move(thermalRoot)),
	  hwmonRoot_(std::move(hwmonRoot)), headerFanNode_(std::move(headerFanNode)) {}

Controller::~Controller() { release(); }

bool Controller::load() {
	const int fd = open(settingsPath_.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		saved_ = false;
		return errno == ENOENT;
	}
	char text[512];
	const ssize_t count = read(fd, text, sizeof(text) - 1);
	close(fd);
	Curve parsed{};
	if (count < 0 || count == (ssize_t)sizeof(text) - 1) return false;
	text[count] = '\0';
	if (!parseCurve(text, &parsed)) {
		printf("[FAN] [WARN] ignoring invalid fan settings in %s\n", settingsPath_.c_str());
		return false;
	}
	curve_ = parsed;
	saved_ = true;
	ticked_ = false;
	return true;
}

bool Controller::save(const Curve &curve) {
	if (!validCurve(curve)) return false;
	if (!atomicWrite(settingsPath_, formatCurve(curve))) {
		printf("[FAN] [ERR] failed to save %s: %s\n", settingsPath_.c_str(), strerror(errno));
		return false;
	}
	curve_ = curve;
	saved_ = true;
	ticked_ = false;
	return true;
}

bool Controller::discover() {
	static const char *const zoneNames[] = {"cpu-thermal"};
	static const char *const hwmonNames[] = {"pwmfan", "pwm-fan"};
	static const char *const coolingNames[] = {"pwm-fan", "pwmfan"};
	char zone[512];
	char hwmon[512];
	if (!detail::findSysfsEntry(thermalRoot_.c_str(), "thermal_zone", "type", zoneNames, 1,
								zone, sizeof(zone)) ||
		!detail::findSysfsEntry(hwmonRoot_.c_str(), "hwmon", "name", hwmonNames, 2,
								hwmon, sizeof(hwmon), headerFanNode_.c_str())) return false;
	zonePath_ = zone;
	pwmPath_ = std::string(hwmon) + "/pwm1";
	char cooling[512];
	coolingPath_ = detail::findSysfsEntry(thermalRoot_.c_str(), "cooling_device", "type",
										  coolingNames, 2, cooling, sizeof(cooling))
		? cooling : "";
	criticalMilliC_ = 110000;
	for (int i = 0; i < 16; ++i) {
		char type[32];
		const std::string trip = zonePath_ + "/trip_point_" + std::to_string(i);
		if (!detail::readSysfsText((trip + "_type").c_str(), type, sizeof(type))) break;
		int temperature = 0;
		if (strcmp(type, "critical") == 0 && readIntFile(trip + "_temp", &temperature) &&
			temperature > 0) {
			criticalMilliC_ = temperature;
			break;
		}
	}
	return true;
}

bool Controller::takeControl() {
	if (!detail::writeSysfsText((zonePath_ + "/mode").c_str(), "disabled")) {
		printf("[FAN] [ERR] could not take fan control from the kernel: %s\n", strerror(errno));
		return false;
	}
	controlling_ = true;
	level_ = 0;
	lastPwm_ = -1;
	printf("[FAN] AudioX fan curve active\n");
	return true;
}

void Controller::release() {
	if (!controlling_) return;
	controlling_ = false;
	lastPwm_ = -1;
	if (!detail::writeSysfsText((zonePath_ + "/mode").c_str(), "enabled")) {
		printf("[FAN] [ERR] could not return fan control to the kernel: %s\n", strerror(errno));
		return;
	}
	// Don't wait for the governor's next update; the boot failsafe keeps it at full speed.
	(void)setFullCooling(coolingPath_);
	printf("[FAN] [WARN] fan returned to the kernel at full speed\n");
}

void Controller::tick(uint64_t nowMs) {
	if (ticked_ && nowMs - lastTickMs_ < kTickIntervalMs) return;
	const bool firstTick = !ticked_;
	ticked_ = true;
	lastTickMs_ = nowMs;
	if (zonePath_.empty() || pwmPath_.empty()) {
		if (!firstTick && lastDiscoverMs_ && nowMs - lastDiscoverMs_ < kDiscoverIntervalMs) return;
		lastDiscoverMs_ = nowMs ? nowMs : 1;
		if (!discover()) return;
	}
	int temperature = 0;
	if (!readIntFile(zonePath_ + "/temp", &temperature)) {
		printf("[FAN] [WARN] CPU temperature unavailable; returning fan to the kernel\n");
		release();
		zonePath_.clear();
		return;
	}
	if (temperature >= criticalMilliC_ - kCriticalHandoffMarginMilliC) {
		if (!criticalHandoff_)
			printf("[FAN] [WARN] CPU at %d.%03d C; returning fan to the kernel\n",
				   temperature / 1000, temperature % 1000);
		criticalHandoff_ = true;
		release();
		return;
	}
	if (criticalHandoff_) {
		if (temperature > criticalMilliC_ - kCriticalResumeMarginMilliC) return;
		criticalHandoff_ = false;
	}
	if (!controlling_ && !takeControl()) return;
	level_ = nextLevel(curve_, level_, temperature);
	const int pwm = levelPwm(curve_, level_);
	if (pwm == lastPwm_ && nowMs - lastWriteMs_ < kRewriteIntervalMs) return;
	if (!writeIntFile(pwmPath_, pwm)) {
		printf("[FAN] [ERR] failed to set fan PWM: %s\n", strerror(errno));
		release();
		pwmPath_.clear();
		return;
	}
	lastPwm_ = pwm;
	lastWriteMs_ = nowMs;
}

} // namespace audiox::fan
