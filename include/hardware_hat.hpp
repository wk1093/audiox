#pragma once

#include <cstdint>

enum class HatDetection {
    Unsupported,
    Absent,
    MissingClock,
    Detected,
    Error,
};

struct HatFanCurve {
    bool enabled{false};
    int temperatures[4]{50, 60, 68, 75};
    int speeds[4]{75, 125, 175, 250};
    int hysteresis{5};

    bool valid() const {
        if (hysteresis < 1 || hysteresis > 15) return false;
        for (int i = 0; i < 4; ++i) {
            if (temperatures[i] < 40 || temperatures[i] > 80 || speeds[i] < 1 || speeds[i] > 255)
                return false;
            if (i && (temperatures[i] - temperatures[i - 1] <= hysteresis || speeds[i] <= speeds[i - 1]))
                return false;
        }
        return true;
    }

    int duty(double temperature, int &step) const;
};

struct HatFanReading {
    int pwm{-1};
    int rpm{-1};
};

inline const char *hatDetectionName(HatDetection detection) {
    switch (detection) {
    case HatDetection::Unsupported: return "unsupported";
    case HatDetection::Absent: return "absent";
    case HatDetection::MissingClock: return "missing_clock";
    case HatDetection::Detected: return "detected";
    case HatDetection::Error: return "error";
    }
    return "error";
}

HatDetection detectAudioxHat(const char *board);
HatDetection probeAudioxHatChip(int chip);
int requestAudioxHatMuteChip(int chip);
bool setAudioxHatMuteLines(int lines, bool pi5, bool unmuted);

enum class HatActivationState {
    Inactive,
    Applying,
    WaitingForStreams,
    Active,
    Error,
};

inline const char *hatActivationName(HatActivationState state) {
    switch (state) {
    case HatActivationState::Inactive: return "inactive";
    case HatActivationState::Applying: return "applying";
    case HatActivationState::WaitingForStreams: return "waiting_for_streams";
    case HatActivationState::Active: return "active";
    case HatActivationState::Error: return "error";
    }
    return "error";
}

class HatStreamGate {
public:
    bool update(uint64_t now, uint64_t capture, uint64_t playback, bool confirmed, uint64_t faultSequence) {
        if (faultSequence != faultSequence_) {
            faultSequence_ = faultSequence;
            stableSince_ = 0;
            return false;
        }
        const bool progressing = confirmed && capture && playback &&
            capture <= now && playback <= now &&
            now - capture <= 250 && now - playback <= 250;
        if (!progressing) {
            stableSince_ = 0;
            return false;
        }
        if (!stableSince_) stableSince_ = now;
        return now >= stableSince_ && now - stableSince_ >= 1000;
    }
private:
    uint64_t stableSince_{0};
    uint64_t faultSequence_{0};
};

class HatActivation {
public:
    ~HatActivation();
    HatActivation(const HatActivation &) = delete;
    HatActivation &operator=(const HatActivation &) = delete;
    HatActivation() = default;

    bool start(const char *board);
    HatDetection recheck(const char *board) const;
    bool setUnmuted(bool unmuted);
    bool applied() const { return applied_; }
    void updateFan(const HatFanCurve &curve, double temperature);
    void resetFanCurve() { fanStep_ = -1; }
    HatFanReading fanReading() const { return fanReading_; }

private:
    int lines_{-1};
    bool pi5_{false};
    bool applied_{false};
    int fanStep_{-1};
    HatFanReading fanReading_;
    bool fanWarned_{false};
    bool fanTempWarned_{false};
};
