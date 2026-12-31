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

// Unmutes after kStableMs of continuous progress. Once unmuted, a stream that is briefly
// recovering (an xrun re-prepares the PCM, so its progress reads 0) keeps the outputs enabled
// for kRecoveryGraceMs, at most kMaxRecoveries times per kRecoveryWindowMs. Stalled streams
// (stale progress), lost confirmation and repeated faults still mute immediately.
class HatStreamGate {
public:
    static constexpr uint64_t kStableMs = 1000;
    static constexpr uint64_t kStaleMs = 250;
    static constexpr uint64_t kRecoveryGraceMs = 150;
    static constexpr uint64_t kRecoveryWindowMs = 2000;
    static constexpr unsigned kMaxRecoveries = 4;

    bool update(uint64_t now, uint64_t capture, uint64_t playback, bool confirmed, uint64_t faultSequence) {
        // Several faults can land between polls; each one counts toward the limit.
        const uint64_t faults = faultSequence - faultSequence_;
        const bool fault = faults != 0;
        faultSequence_ = faultSequence;
        tolerated_ = false;
        const auto fresh = [now](uint64_t at) { return at && at <= now && now - at <= kStaleMs; };
        const bool progressing = confirmed && fresh(capture) && fresh(playback);
        if (locked_ && confirmed && (fault || !progressing)) {
            const bool stalled = (capture && !fresh(capture)) || (playback && !fresh(playback));
            if (stalled) return unlock(capture && !fresh(capture) ? "capture stalled" : "playback stalled");
            const uint64_t events = fault ? faults : (lostSince_ ? 0 : 1);
            if (events) {
                if (!recoveries_ || now - windowStart_ > kRecoveryWindowMs) {
                    windowStart_ = now;
                    recoveries_ = 0;
                }
                if (events > kMaxRecoveries - recoveries_) {
                    recoveries_ = kMaxRecoveries + 1;
                    return unlock("repeated stream faults");
                }
                recoveries_ += static_cast<unsigned>(events);
                tolerated_ = true;
            }
            if (progressing) {
                lostSince_ = 0;
                return true;
            }
            if (!lostSince_) lostSince_ = now;
            if (now - lostSince_ <= kRecoveryGraceMs) return true;
            return unlock(!capture ? "capture not running" : "playback not running");
        }
        if (fault || !progressing) {
            if (locked_) return unlock(confirmed ? "stream fault" : "not confirmed");
            stableSince_ = 0;
            return false;
        }
        lostSince_ = 0;
        if (locked_) return true;
        if (!stableSince_) stableSince_ = now;
        locked_ = now >= stableSince_ && now - stableSince_ >= kStableMs;
        if (locked_) recoveries_ = 0;
        return locked_;
    }
    // Set when the last update kept outputs enabled across a new stream fault.
    bool toleratedFault() const { return tolerated_; }
    unsigned recentRecoveries() const { return recoveries_; }
    const char *lossReason() const { return lossReason_; }

private:
    bool unlock(const char *reason) {
        locked_ = false;
        stableSince_ = lostSince_ = 0;
        lossReason_ = reason;
        return false;
    }

    bool locked_{false};
    bool tolerated_{false};
    unsigned recoveries_{0};
    uint64_t stableSince_{0};
    uint64_t lostSince_{0};
    uint64_t windowStart_{0};
    uint64_t faultSequence_{0};
    const char *lossReason_{""};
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
