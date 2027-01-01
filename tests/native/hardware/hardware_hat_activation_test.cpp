#define main audiox_main_not_run
#include "../../../src/init/init.cpp"
#undef main

#include <cassert>
#include <memory>

namespace {
unsigned starts, mutes, unmutes, coldplugs, rechecks;
bool startSucceeds = true, gpioSucceeds = true;
HatDetection recheckResult = HatDetection::Detected;
}

AudioContext::AudioContext(Audiox *context) : app(context) {}
AudioContext::~AudioContext() {}
audiox::plugin::PluginHost::~PluginHost() {}
HardwareModules::HardwareModules() {}
HardwareModules::~HardwareModules() {}
int HardwareModules::coldplug() { ++coldplugs; return 0; }
const char *audioxDetectBoard() { return "pi5"; }
HatActivation::~HatActivation() {}
HatDetection HatActivation::recheck(const char *) const {
    ++rechecks;
    return recheckResult;
}
bool HatActivation::start(const char *) {
    ++starts;
    applied_ = startSucceeds;
    return startSucceeds;
}
bool HatActivation::setUnmuted(bool unmuted) {
    if (unmuted) ++unmutes;
    else ++mutes;
    return gpioSucceeds;
}

int main() {
    Audiox app;
    auto audio = std::make_unique<AudioContext>(&app);
    HardwareModules modules;
    HatActivation hat;
    HatStreamGate gate;
    app.hatDetection = HatDetection::Absent;

    pollHat(app, *audio, modules, hat, gate, 1000, false);
    assert(starts == 0 && unmutes == 0);
    app.hatConfirmed.store(true);
    app.hatRecheckRequested.store(true);
    pollHat(app, *audio, modules, hat, gate, 1100, false);
    assert(starts == 1 && coldplugs == 1);
    assert(rechecks == 1 && !app.hatRecheckRequested.load());
    assert(app.hatActivation.load() == HatActivationState::WaitingForStreams);

    for (uint64_t t = 1200; t <= 2400; t += 100) {
        audio->hatCaptureProgressAtMs.store(t);
        audio->hatPlaybackProgressAtMs.store(t);
        pollHat(app, *audio, modules, hat, gate, t, false);
    }
    assert(unmutes == 0); // Playback has not acknowledged the silent request.
    audio->hatSilenceAck.store(audio->hatSilenceRequest.load());
    for (uint64_t t = 2500; t < 3500; t += 100) {
        audio->hatCaptureProgressAtMs.store(t);
        audio->hatPlaybackProgressAtMs.store(t);
        pollHat(app, *audio, modules, hat, gate, t, false);
        assert(unmutes == 0);
    }
    audio->hatCaptureProgressAtMs.store(3500);
    audio->hatPlaybackProgressAtMs.store(3500);
    pollHat(app, *audio, modules, hat, gate, 3500, false);
    assert(unmutes == 1 && audio->hatAudioEnabled.load());
    assert(app.hatActivation.load() == HatActivationState::Active);
    app.hatRecheckRequested.store(true);
    pollHat(app, *audio, modules, hat, gate, 3510, false);
    assert(rechecks == 2 && starts == 1 && mutes == 0 && unmutes == 1);

    audio->hatPlaybackProgressAtMs.store(3800);
    pollHat(app, *audio, modules, hat, gate, 3800, false);
    assert(mutes == 1 && !audio->hatAudioEnabled.load());
    assert(app.hatActivation.load() == HatActivationState::WaitingForStreams);
    audio->hatSilenceAck.store(audio->hatSilenceRequest.load());
    for (uint64_t t = 3900; t <= 4900; t += 100) {
        audio->hatCaptureProgressAtMs.store(t);
        audio->hatPlaybackProgressAtMs.store(t);
        pollHat(app, *audio, modules, hat, gate, t, false);
    }
    assert(unmutes == 2);
    audio->hatStreamFaultSequence.fetch_add(1);
    pollHat(app, *audio, modules, hat, gate, 4910, false);
    assert(mutes == 1 && audio->hatAudioEnabled.load()); // Recovered xrun: no mute.
    audio->hatCaptureProgressAtMs.store(0);
    audio->hatStreamFaultSequence.fetch_add(1);
    pollHat(app, *audio, modules, hat, gate, 4920, false);
    assert(mutes == 1 && audio->hatAudioEnabled.load());
    pollHat(app, *audio, modules, hat, gate, 4920 + HatStreamGate::kRecoveryGraceMs + 1, false);
    assert(mutes == 2 && !audio->hatAudioEnabled.load());

    app.hatConfirmed.store(false);
    pollHat(app, *audio, modules, hat, gate, 4920, false);
    assert(app.hatActivation.load() == HatActivationState::Inactive);
    assert(!audio->hatAudioEnabled.load());

    startSucceeds = false;
    app.hatConfirmed.store(true);
    pollHat(app, *audio, modules, hat, gate, 5000, false);
    assert(app.hatActivation.load() == HatActivationState::Error);
    assert(!audio->hatAudioEnabled.load());
    pollHat(app, *audio, modules, hat, gate, 5100, false);
    assert(starts == 2); // An error does not repeatedly apply an overlay.
    startSucceeds = true;
    app.hatRecheckRequested.store(true);
    pollHat(app, *audio, modules, hat, gate, 5110, false);
    assert(starts == 3 && app.hatActivation.load() == HatActivationState::WaitingForStreams);

    app.hatActivation.store(HatActivationState::Active);
    audio->hatAudioEnabled.store(true);
    gpioSucceeds = false;
    pollHat(app, *audio, modules, hat, gate, 5200, false);
    assert(app.hatActivation.load() == HatActivationState::Error);
    assert(!audio->hatAudioEnabled.load());
    gpioSucceeds = true;
    app.hatActivation.store(HatActivationState::Active);
    audio->hatAudioEnabled.store(true);
    const unsigned beforeShutdown = mutes;
    pollHat(app, *audio, modules, hat, gate, 5300, true);
    assert(mutes == beforeShutdown + 1);
    assert(!audio->hatAudioEnabled.load());
    assert(app.hatActivation.load() == HatActivationState::Inactive);
}
