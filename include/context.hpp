#pragma once

#include <cstddef>
#include <atomic>
#include <mutex>
#include "hardware_hat.hpp"

struct AudioContext;
struct MidiContext;
struct ScriptContext;
struct TouchContext;
struct FramebufferContext;
struct ConfigStore;
struct HttpServer;
struct BluetoothContext;

struct Audiox {
    AudioContext *audio;
    MidiContext *midi;
    ScriptContext *scripts{nullptr};
    TouchContext *touch;
    FramebufferContext *fb;
    ConfigStore *config;
    HttpServer *http;
    BluetoothContext *bluetooth;
    HatDetection hatDetection{HatDetection::Unsupported};
    std::atomic<bool> hatConfirmed{false};
    std::atomic<HatActivationState> hatActivation{HatActivationState::Inactive};
    std::atomic<bool> hatShutdownRequested{false};
    std::mutex hatControlMutex;
    HatActivation *hatController{nullptr};
    bool ready;

    Audiox();

    void setReady();
    void eventLoop();
};