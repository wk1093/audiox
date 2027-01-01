#pragma once

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <mutex>
#include "config/features.hpp"
#include "hardware_hat.hpp"

struct AudioContext;
struct MidiContext;
struct ScriptContext;
struct TouchContext;
struct FramebufferContext;
struct ConfigStore;
struct HttpServer;
struct BluetoothContext;
namespace audiox::fan { class Controller; }

struct Audiox {
    AudioContext *audio;
    MidiContext *midi{nullptr};
    ScriptContext *scripts{nullptr};
    TouchContext *touch;
    FramebufferContext *fb;
    ConfigStore *config;
    HttpServer *http;
    BluetoothContext *bluetooth;
    std::atomic<HatDetection> hatDetection{HatDetection::Unsupported};
    std::atomic<bool> hatRecheckRequested{false};
    std::atomic<bool> hatConfirmed{false};
    std::atomic<HatActivationState> hatActivation{HatActivationState::Inactive};
    std::atomic<bool> hatShutdownRequested{false};
    std::mutex hatControlMutex;
    HatActivation *hatController{nullptr};
    HatFanCurve hatFanCurve;
    std::atomic<uint32_t> featuresDisabledBits{0};
    bool featureEnabled(audiox::features::Feature feature) const {
        return audiox::features::isEffective(featuresDisabledBits.load(std::memory_order_acquire), feature);
    }
    // Pi 5 only; null elsewhere. Used on the main thread only.
    audiox::fan::Controller *fan{nullptr};
    bool ready;
    // Pi 5 main-loop stall diagnostics, written and read on the main thread only.
    bool mainLoopTimingEnabled{false};
    uint64_t mainLoopPeakMs{0};
    uint64_t mainLoopStalls{0};
    const char *mainLoopPeakStep{nullptr};
    uint64_t mainLoopPeakStepMs{0};

    Audiox();

    void setReady();
    void eventLoop();
};