#include "fan_control.hpp"

#include <cassert>
#include <stdlib.h>
#include <sys/stat.h>

#include <string>

using namespace audiox::fan;

static std::string root;

static void put(const std::string &relative, const char *text) {
	const std::string path = root + "/" + relative;
	FILE *file = fopen(path.c_str(), "w");
	assert(file);
	fputs(text, file);
	fclose(file);
}

static std::string get(const std::string &relative) {
	char text[128];
	assert(detail::readSysfsText((root + "/" + relative).c_str(), text, sizeof(text)));
	return text;
}

static void makeDir(const std::string &relative) {
	assert(mkdir((root + "/" + relative).c_str(), 0755) == 0);
}

int main() {
	Curve curve;
	assert(validCurve(curve));
	assert(nextLevel(curve, 0, 49999) == 0);
	assert(nextLevel(curve, 0, 50000) == 1);
	assert(nextLevel(curve, 0, 80000) == 4);
	assert(nextLevel(curve, 1, 45000) == 1);
	assert(nextLevel(curve, 1, 44999) == 0);
	assert(nextLevel(curve, 4, 69999) == 3);
	assert(levelPwm(curve, 0) == 0 && levelPwm(curve, 1) == 75 && levelPwm(curve, 4) == 250);

	Curve parsed;
	assert(parseCurve(formatCurve(curve).c_str(), &parsed));
	assert(parsed.temperaturesC[3] == 75 && parsed.speedsPwm[3] == 250 &&
		   parsed.hysteresisC == 5);
	// Files from builds that had an on/off toggle still load; the curve always runs.
	assert(parseCurve("enabled=0\nhysteresis=4\ntemperatures=45,55,65,75\nspeeds=60,120,180,240\n", &parsed));
	assert(parsed.hysteresisC == 4 && parsed.temperaturesC[0] == 45 && parsed.speedsPwm[0] == 60);
	assert(!parseCurve("hysteresis=5\ntemperatures=50,60,68,75\n", &parsed));
	assert(!parseCurve("enabled=1\nhysteresis=10\ntemperatures=50,60,68,75\nspeeds=75,125,175,250\n", &parsed));

	char directory[] = "/tmp/audiox-fan-XXXXXX";
	assert(mkdtemp(directory));
	root = directory;
	makeDir("thermal");
	makeDir("thermal/thermal_zone0");
	makeDir("thermal/thermal_zone1");
	makeDir("thermal/cooling_device0");
	makeDir("hwmon");
	makeDir("hwmon/hwmon1");
	makeDir("hwmon/hwmon1/device");
	makeDir("hwmon/hwmon2");
	makeDir("hwmon/hwmon2/device");
	makeDir("audiox-fan");
	makeDir("cooling_fan");
	put("thermal/thermal_zone0/type", "rp1_adc\n");
	put("thermal/thermal_zone1/type", "cpu-thermal\n");
	put("thermal/thermal_zone1/mode", "enabled\n");
	put("thermal/thermal_zone1/temp", "62000\n");
	put("thermal/thermal_zone1/trip_point_0_type", "active\n");
	put("thermal/thermal_zone1/trip_point_1_type", "critical\n");
	put("thermal/thermal_zone1/trip_point_1_temp", "110000\n");
	put("thermal/cooling_device0/type", "pwm-fan\n");
	put("thermal/cooling_device0/cur_state", "2\n");
	put("thermal/cooling_device0/max_state", "4\n");
	put("hwmon/hwmon1/name", "pwmfan\n");
	put("hwmon/hwmon1/pwm1", "255\n");
	assert(symlink((root + "/audiox-fan").c_str(), (root + "/hwmon/hwmon1/device/of_node").c_str()) == 0);
	put("hwmon/hwmon2/name", "pwmfan\n");
	put("hwmon/hwmon2/pwm1", "125\n");

	const std::string settings = root + "/fan.txt";
	const std::string headerNode = root + "/cooling_fan";
	{
		Controller missingHeader(settings, root + "/thermal", root + "/hwmon", headerNode);
		missingHeader.tick(1000);
		assert(!missingHeader.controlling() && get("thermal/thermal_zone1/mode") == "enabled");
	}
	assert(symlink(headerNode.c_str(), (root + "/hwmon/hwmon2/device/of_node").c_str()) == 0);
	{
		Controller fan(settings, root + "/thermal", root + "/hwmon", headerNode);
		// With nothing saved, AudioX still drives the fan with its default curve.
		assert(fan.load() && !fan.hasSavedSettings());
		fan.tick(1000);
		assert(fan.controlling() && get("thermal/thermal_zone1/mode") == "disabled");
		assert(get("hwmon/hwmon2/pwm1") == "125");
		assert(fan.save(curve));
		fan.tick(1000);
		assert(fan.controlling() && get("hwmon/hwmon2/pwm1") == "125");

		put("thermal/thermal_zone1/temp", "70000\n");
		fan.tick(1500);
		assert(get("hwmon/hwmon2/pwm1") == "125");
		fan.tick(2000);
		assert(get("hwmon/hwmon2/pwm1") == "175");
		assert(get("hwmon/hwmon1/pwm1") == "255");

		// Near the critical trip the kernel takes over at full speed, and only gets it back once well below.
		put("thermal/thermal_zone1/temp", "100000\n");
		fan.tick(3000);
		assert(!fan.controlling() && get("thermal/thermal_zone1/mode") == "enabled");
		assert(get("thermal/cooling_device0/cur_state") == "4");
		put("thermal/thermal_zone1/temp", "95000\n");
		fan.tick(4000);
		assert(!fan.controlling());
		put("thermal/thermal_zone1/temp", "89000\n");
		fan.tick(5000);
		assert(fan.controlling() && get("hwmon/hwmon2/pwm1") == "250");

		// A failed PWM write hands the fan to the kernel at full speed.
		put("thermal/cooling_device0/cur_state", "1\n");
		put("thermal/thermal_zone1/temp", "50000\n");
		assert(chmod((root + "/hwmon/hwmon2/pwm1").c_str(), 0444) == 0);
		fan.tick(16000);
		assert(!fan.controlling() && get("thermal/thermal_zone1/mode") == "enabled");
		assert(get("thermal/cooling_device0/cur_state") == "4");
		assert(chmod((root + "/hwmon/hwmon2/pwm1").c_str(), 0644) == 0);
		fan.tick(17000);
		fan.tick(28000);
		assert(fan.controlling());
	}
	assert(get("thermal/thermal_zone1/mode") == "enabled");

	Controller reloaded(settings, root + "/thermal", root + "/hwmon", headerNode);
	assert(reloaded.load() && reloaded.hasSavedSettings());
	put("fan.txt", "enabled=1\n");
	Controller invalid(settings, root + "/thermal", root + "/hwmon", headerNode);
	assert(!invalid.load() && invalid.curve().speedsPwm[0] == Curve{}.speedsPwm[0]);

	assert(!restoreKernelFanControl((root + "/thermal").c_str()));
	put("thermal/thermal_zone1/mode", "disabled\n");
	assert(restoreKernelFanControl((root + "/thermal").c_str()));
	assert(get("thermal/thermal_zone1/mode") == "enabled");
	assert(get("thermal/cooling_device0/cur_state") == "4");

	// config.txt always ends with exactly one full-speed failsafe block.
	const std::string block = kBootFailsafeBlock;
	assert(withBootFailsafe("arm_64bit=1") == "arm_64bit=1\n" + block);
	assert(withBootFailsafe("arm_64bit=1\n" + block) == "arm_64bit=1\n" + block);
	assert(withBootFailsafe("a=1\n" + block + "[pi4]\nb=2\n") == "a=1\n[pi4]\nb=2\n" + block);
	assert(withBootFailsafe("a=1\n# AudioX fan failsafe: begin\ndtparam=fan_temp0=50000\n") == "a=1\n" + block);

	const std::string cleanup = "rm -rf '" + root + "'";
	assert(system(cleanup.c_str()) == 0);
	printf("fan control tests passed\n");
	return 0;
}
