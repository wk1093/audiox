#pragma once

#include <cstdint>

enum class HatDetection {
    Unsupported,
    Absent,
    MissingClock,
    Detected,
    Error,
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
    bool setUnmuted(bool unmuted);
    bool applied() const { return applied_; }

private:
    int lines_{-1};
    bool pi5_{false};
    bool applied_{false};
};
