#include <sys/stat.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <string>

#include "defs.hpp"
#include "context.hpp"
#include "init.hpp"
#include "framebuffer/context.hpp"
#include "config/context.hpp"
#include "touch/context.hpp"
#include "audio/context.hpp"
#include "audio/health.hpp"
#include "midi/context.hpp"
#include "http/context.hpp"
#include "http/network.hpp"
#include "http/mdns.hpp"
#include "bluetooth/context.hpp"
#include "watchdog_heartbeat.hpp"
#include "diagnostics.hpp"
#include "hardware_modules.hpp"
#include "hardware_power_button.hpp"
#include "fan_control.hpp"
#include "system_history.hpp"
#include "usage_telemetry.hpp"

#define HANDLE_ERROR(func) \
    do { \
        int ret = (func); \
        if (ret == RET_ERR) { \
            printf("[INIT] [CRIT] %s failed with error code %d\n", #func, ret); \
            flushLogs(); \
            if (!freopen(AUDIOX_FATAL_CONSOLE, "w", stdout)) { \
                printf("[INIT] [WARN] failed to redirect stdout to %s: %s\n", AUDIOX_FATAL_CONSOLE, strerror(errno)); \
            } \
            if (!freopen(AUDIOX_FATAL_CONSOLE, "w", stderr)) { \
                printf("[INIT] [WARN] failed to redirect stderr to %s: %s\n", AUDIOX_FATAL_CONSOLE, strerror(errno)); \
            } \
            FILE *old = fopen("/audiox/stdout.log", "r"); \
            if (old) { \
                char buf[256]; \
                while (fgets(buf, sizeof(buf), old)) { \
                    fputs(buf, stdout); \
                } \
                fclose(old); \
            } \
            printf("[INIT] [CRIT] halting system due to fatal error.\n"); \
            while (1) { \
                sleep(60); \
            } \
        } else if (ret == RET_WARN) { \
            printf("[INIT] [WARN] %s returned warning code %d\n", #func, ret); \
        } else if (ret != RET_OK) { \
            printf("[INIT] [WARN] %s returned unexpected code %d\n", #func, ret); \
        } \
    } while (0)

static uint64_t monotonicMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

static void pollHat(Audiox &app, AudioContext &audio, HardwareModules &modules,
                    HatActivation &hat, HatStreamGate &gate, uint64_t now, bool shuttingDown) {
    std::lock_guard<std::mutex> lock(app.hatControlMutex);
    HatActivationState state = app.hatActivation.load(std::memory_order_acquire);
    if (app.hatRecheckRequested.exchange(false) && !shuttingDown) {
        app.hatDetection.store(hat.recheck(audioxDetectBoard()), std::memory_order_release);
        if (state == HatActivationState::Error && app.hatConfirmed.load()) {
            state = HatActivationState::Inactive;
            app.hatActivation.store(state, std::memory_order_release);
        } else if (state == HatActivationState::WaitingForStreams) {
            (void)modules.coldplug();
        }
    }
    const bool confirmed = !shuttingDown && app.hatDetection == HatDetection::Detected &&
        app.hatConfirmed.load(std::memory_order_acquire);
    if (!confirmed) {
        gate.update(now, 0, 0, false, audio.hatStreamFaultSequence.load(std::memory_order_acquire));
        if (state != HatActivationState::Inactive && !hat.setUnmuted(false)) {
            audio.hatAudioEnabled.store(false, std::memory_order_release);
            app.hatActivation.store(HatActivationState::Error, std::memory_order_release);
            return;
        }
        audio.hatAudioEnabled.store(false, std::memory_order_release);
        if (state != HatActivationState::Inactive)
            audio.hatSilenceRequest.fetch_add(1, std::memory_order_acq_rel);
        app.hatActivation.store(HatActivationState::Inactive, std::memory_order_release);
        return;
    }
    if (state == HatActivationState::Error) {
        gate.update(now, 0, 0, false, audio.hatStreamFaultSequence.load(std::memory_order_acquire));
        audio.hatAudioEnabled.store(false, std::memory_order_release);
        (void)hat.setUnmuted(false);
        return;
    }
    if (state == HatActivationState::Inactive) {
        app.hatActivation.store(HatActivationState::Applying, std::memory_order_release);
        if (!hat.start(audioxDetectBoard())) {
            audio.hatAudioEnabled.store(false, std::memory_order_release);
            app.hatActivation.store(HatActivationState::Error, std::memory_order_release);
            return;
        }
        (void)modules.coldplug();
        audio.hatSilenceRequest.fetch_add(1, std::memory_order_acq_rel);
        state = HatActivationState::WaitingForStreams;
        app.hatActivation.store(state, std::memory_order_release);
    }
    const bool locked = gate.update(now,
        audio.hatCaptureProgressAtMs.load(std::memory_order_acquire),
        audio.hatPlaybackProgressAtMs.load(std::memory_order_acquire),
        app.hatConfirmed.load(std::memory_order_acquire) &&
            audio.hatSilenceAck.load(std::memory_order_acquire) ==
                audio.hatSilenceRequest.load(std::memory_order_acquire) &&
            (state != HatActivationState::Active ||
             audio.hatAudioEnabled.load(std::memory_order_acquire)),
        audio.hatStreamFaultSequence.load(std::memory_order_acquire));
    if (!locked && state == HatActivationState::Active) {
        const bool muted = hat.setUnmuted(false);
        audio.hatAudioEnabled.store(false, std::memory_order_release);
        audio.hatSilenceRequest.fetch_add(1, std::memory_order_acq_rel);
        app.hatActivation.store(muted ? HatActivationState::WaitingForStreams :
                                      HatActivationState::Error, std::memory_order_release);
        if (muted) printf("[HAT] [WARN] stream progress lost (%s); outputs muted\n", gate.lossReason());
    } else if (locked && gate.toleratedFault()) {
        printf("[HAT] [WARN] stream fault (likely xrun) recovered without muting (%u/%u in %llu ms)\n",
               gate.recentRecoveries(), HatStreamGate::kMaxRecoveries,
               (unsigned long long)HatStreamGate::kRecoveryWindowMs);
    } else if (locked && state == HatActivationState::WaitingForStreams) {
        if (!hat.setUnmuted(true)) {
            audio.hatAudioEnabled.store(false, std::memory_order_release);
            (void)hat.setUnmuted(false);
            app.hatActivation.store(HatActivationState::Error, std::memory_order_release);
            return;
        }
        audio.hatAudioEnabled.store(true, std::memory_order_release);
        app.hatActivation.store(HatActivationState::Active, std::memory_order_release);
        printf("[HAT] streams progressing; outputs enabled\n");
    }
}
// Attributes main-loop time to its slowest step; MIDI input waits for the whole loop body.
struct MainLoopTimer {
    Audiox &app;
    uint64_t startMs{}, lastMs{}, slowestMs{};
    const char *current{}, *slowest{};

    void begin() {
        if (!app.mainLoopTimingEnabled) return;
        startMs = lastMs = monotonicMs();
        slowestMs = 0;
        current = slowest = nullptr;
    }
    void step(const char *next) {
        if (!app.mainLoopTimingEnabled) return;
        const uint64_t now = monotonicMs();
        if (current && now - lastMs > slowestMs) {
            slowestMs = now - lastMs;
            slowest = current;
        }
        current = next;
        lastMs = now;
    }
    void end() {
        if (!app.mainLoopTimingEnabled) return;
        step(nullptr);
        // Startup work (config load, first scans) is not what delays notes while playing.
        if (!bootStartupStable()) return;
        const uint64_t total = lastMs - startMs;
        if (total >= 20) ++app.mainLoopStalls;
        if (total > app.mainLoopPeakMs) {
            app.mainLoopPeakMs = total;
            app.mainLoopPeakStep = slowest;
            app.mainLoopPeakStepMs = slowestMs;
        }
    }
};

static void drawPowerButtonStatus(FramebufferContext *fb, const char *title,
                                  const char *detail, unsigned char r,
                                  unsigned char g, unsigned char b) {
    if (!fb || !fb->isReady()) return;
    fb->beginFrame();
    fb->drawRect(0, 0, (int)fb->width, (int)fb->height, 5, 9, 16);
    const int titleWidth = (int)strlen(title) * 16;
    int titleX = ((int)fb->width - titleWidth) / 2;
    if (titleX < 0) titleX = 0;
    const int titleY = ((int)fb->height - 32) / 2;
    fb->drawText(titleX, titleY,
                 title, r, g, b, 2);
    if (detail && detail[0]) {
        const int detailWidth = (int)strlen(detail) * 8;
        int detailX = ((int)fb->width - detailWidth) / 2;
        if (detailX < 0) detailX = 0;
        fb->drawText(detailX, titleY + 40,
                     detail, 220, 225, 235, 1);
    }
    fb->present();
}

static pid_t startPowerButtonShutdown(int *resultFd) {
    if (!resultFd) {
        errno = EINVAL;
        return -1;
    }
    int resultPipe[2];
    if (pipe2(resultPipe, O_CLOEXEC | O_NONBLOCK) < 0) return -1;
    const pid_t child = fork();
    if (child < 0) {
        const int savedErrno = errno;
        close(resultPipe[0]);
        close(resultPipe[1]);
        errno = savedErrno;
        return -1;
    }
    if (child == 0) {
        close(resultPipe[0]);
        sync();
        sleep(1);
        if (reboot(RB_POWER_OFF) < 0) {
            const int error = errno;
            ssize_t count;
            do {
                count = write(resultPipe[1], &error, sizeof(error));
            } while (count < 0 && errno == EINTR);
            if (count != (ssize_t)sizeof(error)) {
                fprintf(stderr, "[INIT] [ERR] reporting power-off failure (%s) failed: %s\n",
                        strerror(error), count < 0 ? strerror(errno) : "short pipe write");
            }
            _exit(1);
        }
        _exit(0);
    }
    close(resultPipe[1]);
    *resultFd = resultPipe[0];
    return child;
}

int main() {
    umask(0);
    printf("[INIT] audiox main process pid=%d ppid=%d\n", getpid(), getppid());

    // global appstate context
    Audiox mainContext;

    HANDLE_ERROR(mountFilesystems());

    // Display, touch, backlight and bus drivers are loaded for the hardware that is
    // actually present (device modaliases), both now and whenever it is hotplugged.
    HardwareModules hardware;
    {
        struct utsname uts{};
        std::string modulesDir = "/lib/modules/";
        if (uname(&uts) == 0) modulesDir += uts.release;
        hardware.configure(modulesDir.c_str());
    }
    if (!hardware.openUevents()) {
        printf("[INIT] [WARN] Kernel uevents unavailable; hotplugged hardware will not load drivers.\n");
    }
    HANDLE_ERROR(loadBaseModules());
    printf("[INIT] Hardware coldplug loaded %d module(s).\n", hardware.coldplug());

    // framebuffer should start asap so it can show boot logo and status
    FramebufferContext fb(&mainContext);

    // The firmware's simple framebuffer is usually up immediately, but it only drives
    // the display the firmware chose; wait briefly for the KMS driver to bind
    // (it replaces simplefb and drives every connected display).
    {
        const uint64_t startMs = monotonicMs();
        uint64_t lastProbeMs = 0;
        while (!fb.usingKms()) {
            const uint64_t nowMs = monotonicMs();
            if (nowMs - startMs >= 3000) break;
            // The KMS driver is up but nothing is connected (headless, or a non-KMS
            // panel that fbdev serves); later connections arrive as hotplug events.
            if (nowMs - startMs >= 1000 && fb.kms.idleCard) break;
            HardwareModules::PollResult events = hardware.poll();
            if (events.displayChanged || nowMs - lastProbeMs >= 100) {
                fb.displayEvent();
                lastProbeMs = nowMs;
            }
            fb.checkForFramebuffer();
            usleep(20000);
        }
        if (!fb.isReady()) printf("[INIT] No display yet; it will be picked up when connected.\n");
    }

    // disable cursor
    fprintf(stdout, "\e[?25l");

    fb.drawBootLogo();

    fb.bootStatus("Loading kernel modules...");
    HANDLE_ERROR(loadAllModules()); // all the audio and usb drivers.
    // Devices created by those drivers (e.g. USB touchscreens) need their modules too.
    (void)hardware.coldplug();

    fb.bootStatus("Setting up filesystem...");
    HANDLE_ERROR(mountRootfs(&mainContext));

    fb.bootStatus("Setting up logging...");
    // this makes it write to audiox.log in the rootfs.
    HANDLE_ERROR(setupLogging(&mainContext)); // want this as soon as possible so errors are logged to rootfs
    initBootRecovery();
    
    fb.bootStatus("Loading configuration...");
    ConfigStore config(&mainContext);
    const ConfigData bootConfig = config.readConfigFile();
    mainContext.hatDetection = detectAudioxHat(audioxDetectBoard());
    mainContext.hatConfirmed.store(bootConfig.hatV1Confirmed != 0, std::memory_order_release);
    mainContext.hatFanCurve = bootConfig.hatFanCurve;
    mainContext.featuresDisabledBits.store(bootConfig.features.disabledBits, std::memory_order_release);
    HatActivation hat;
    HatStreamGate hatGate;
    mainContext.hatController = &hat;
    printf("[INIT] config: sampleRate=%u, playbackChannels=%u, captureChannels=%u, sampleSize=%u\n",
           bootConfig.sampleRate,
           bootConfig.playbackChannels,
           bootConfig.captureChannels,
           bootConfig.sampleSize);

    fb.bootStatus("Setting up Audio gadget...");
    HANDLE_ERROR(setupAudioGadget(&mainContext));

    fb.bootStatus("Setting up Network gadget...");
    HANDLE_ERROR(setupNetworkGadget(&mainContext));

    fb.bootStatus("Binding USB gadget...");
    HANDLE_ERROR(bindUsbGadget(&mainContext));

    fb.bootStatus("Setting up network interface...");
    HANDLE_ERROR(setupNetworkInterface(&mainContext));

#if AUDIOX_QEMU
    fb.bootStatus("Setting up QEMU debug network and USB/IP...");
    HANDLE_ERROR(setupQemuDebug(&mainContext));
#endif

    // these constructors mostly just set up the context, and don't start anything
    // some will open the device files and do basic hardware initialization though.
    fb.bootStatus("Setting up touchscreen...");
    TouchContext touch(&mainContext);
    fb.bootStatus("Setting up audio subsystem...");
    AudioContext audio(&mainContext);
    fb.bootStatus("Setting up MIDI subsystem...");
    MidiContext midi(&mainContext);
    fb.bootStatus("Starting HTTP server...");
    HttpServer http(&mainContext);
    BluetoothContext bluetooth(&mainContext);
    const bool isPi5 = strcmp(audioxDetectBoard(), "pi5") == 0;
    audio.midiTimingEnabled = isPi5;
    mainContext.mainLoopTimingEnabled = isPi5;
    PowerButton powerButton(isPi5);
    audiox::fan::Controller fan(CONFIG_ROOT_DIR "/fan.txt");
    if (isPi5) {
        (void)fan.load();
        syncBootConfigFan(&fan);
        mainContext.fan = &fan;
    }

    // starts the initial worker threads
    // these might get removed or new threads added based on config, and auto device discovery
    fb.bootStatus("Starting audio worker...");
    audiox::audioHealth.ignoreUntil(audiox::healthMonotonicMs() + audiox::AudioHealth::kBootIgnoreMs);
    HANDLE_ERROR(audio.setupThreads());

    using audiox::features::Feature;
    uint32_t appliedDisabled = mainContext.featuresDisabledBits.load(std::memory_order_acquire);
    const auto featOn = [](uint32_t disabled, Feature f) {
        return audiox::features::isEffective(disabled, f);
    };
    if (featOn(appliedDisabled, Feature::Bluetooth)) {
        fb.bootStatus("Starting bluetooth thread...");
        HANDLE_ERROR(bluetooth.start());
    } else {
        printf("[FEATURES] Bluetooth disabled; skipping Bluetooth worker startup\n");
    }

    // Keyboard notes reach the synth from this thread instead of waiting for the main loop.
    if (featOn(appliedDisabled, Feature::Midi)) {
        if (!midi.startInputThread()) printf("[MIDI] [WARN] input thread unavailable; reading MIDI on the main loop\n");
    } else {
        printf("[FEATURES] MIDI disabled; skipping MIDI input thread startup\n");
    }

    HANDLE_ERROR(http.startSocket());
    audiox::mdns::Responder mdns(USB_NET_IFACE, AUDIOX_MDNS_HOSTNAME);

    fb.bootStatus("Starting main event loop...");
    mainContext.setReady();
    flushLogs();
    // Heartbeat on elapsed time, not iteration count: slow iterations (e.g. software
    // framebuffer drawing in QEMU) would otherwise stretch the interval past the watchdog timeout.
    uint64_t lastHeartbeatMs = monotonicMs();
    uint64_t lastHatCheckMs = lastHeartbeatMs;
    unsigned bootHatRetries = 3;
    pid_t poweroffPid = -1;
    int poweroffResultFd = -1;
    bool poweroffPending = false;
    bool poweroffFailed = false;
    MainLoopTimer loopTimer{mainContext};
    while (1) {
        const uint32_t desiredDisabled = mainContext.featuresDisabledBits.load(std::memory_order_acquire);
        if (desiredDisabled != appliedDisabled) {
            const uint32_t prev = appliedDisabled;
            appliedDisabled = desiredDisabled;
            auto changed = [&](Feature f) {
                return featOn(prev, f) != featOn(desiredDisabled, f);
            };
            if (changed(Feature::Bluetooth)) {
                if (featOn(desiredDisabled, Feature::Bluetooth)) {
                    printf("[FEATURES] Enabling Bluetooth\n");
                    (void)bluetooth.start();
                } else {
                    printf("[FEATURES] Disabling Bluetooth; stopping worker\n");
                    bluetooth.stop();
                }
            }
            if (changed(Feature::Midi)) {
                if (featOn(desiredDisabled, Feature::Midi)) {
                    printf("[FEATURES] Enabling MIDI\n");
                    if (!midi.startInputThread())
                        printf("[MIDI] [WARN] input thread unavailable; reading MIDI on the main loop\n");
                } else {
                    printf("[FEATURES] Disabling MIDI; disconnecting inputs and stopping thread\n");
                    midi.stopInputThread();
                    midi.disconnect();
                    audio.setActiveInstrumentTarget("");
                    audio.stopAllSfx();
                }
            }
            if (changed(Feature::MidiTuning)) {
                if (featOn(desiredDisabled, Feature::MidiTuning)) {
                    audio.setTuningConfig(config.readMidiMapFile().tuning);
                } else {
                    audio.setTuningConfig(audiox::tuning::defaultTuningConfig());
                }
            }
            if (changed(Feature::MidiForwarding) && !featOn(desiredDisabled, Feature::MidiForwarding)) {
                if (midi.passthroughOnly) (void)midi.setPassthroughOnly(false);
            }
            if (changed(Feature::MidiLighting)) {
                if (featOn(desiredDisabled, Feature::MidiLighting)) {
                    midi.refreshLightingFromState();
                } else if (midi.connected) {
                    for (uint8_t note = 0; note < 128; ++note)
                        midi.sendRawMidi(0x80u | (midi.cachedMidiMap.globalLight.channel & 0x0Fu), note, 0);
                }
            }
            if (changed(Feature::Soundboard) && !featOn(desiredDisabled, Feature::Soundboard)) {
                audio.stopAllSfx();
            }
            if (changed(Feature::MidiSampler) && !featOn(desiredDisabled, Feature::MidiSampler)) {
                audio.stopAllSfx();
            }
            if (changed(Feature::Scripts) && !featOn(desiredDisabled, Feature::Scripts) && mainContext.scripts) {
                mainContext.scripts->stopMacros();
            }
        }
        // Keep the control-loop pause while still handling MIDI input as soon as it arrives.
        if (featOn(appliedDisabled, Feature::Midi)) midi.serviceInputWhileIdle(10);
        else usleep(10000);
        loopTimer.begin();
        const uint64_t nowMs = monotonicMs();
        loopTimer.step("logs");
        if (nowMs - lastHeartbeatMs >= 1000) {
            flushLogsPeriodic(nowMs);
            lastHeartbeatMs = nowMs;
            audioxWatchdogHeartbeat();
        }
        loopTimer.step("events");
        mainContext.eventLoop();
        loopTimer.step("kernel_log");
        audiox::diagnostics::pollKernelLog();
        loopTimer.step("boot_recovery");
        pollBootRecovery(audio.processingProgressAtMs.load(std::memory_order_acquire));
        loopTimer.step("hardware");
        if (hardware.poll().displayChanged) fb.displayEvent();
        fb.checkForFramebuffer();
        loopTimer.step("touch");
        if (fb.isReady()) {
            touch.checkForDevice();
            touch.poll();
            loopTimer.step("display");
            if (!poweroffPending && !poweroffFailed) fb.drawMain(&touch.state);
        } else if (touch.isReady()) {
            touch.suspend();
        }
        loopTimer.step("history");
        audiox::system::pollSystemHistory(nowMs);
        loopTimer.step("telemetry");
        if (featOn(appliedDisabled, Feature::SystemTelemetry))
            audiox::telemetry::poll(mainContext, nowMs);
        loopTimer.step("fan");
        if (mainContext.fan) mainContext.fan->tick(nowMs);
        loopTimer.step("http");
        http.poll();
        loopTimer.step("hat");
        if (nowMs - lastHatCheckMs >= 1000) {
            lastHatCheckMs = nowMs;
            const auto detection = mainContext.hatDetection.load();
            if (bootHatRetries && detection != HatDetection::Detected && detection != HatDetection::Unsupported) {
                --bootHatRetries;
                mainContext.hatRecheckRequested.store(true);
            } else {
                bootHatRetries = 0;
            }
            if (hat.applied()) {
                std::lock_guard<std::mutex> lock(mainContext.hatControlMutex);
                const bool enabled = mainContext.hatConfirmed.load() && !poweroffPending &&
                    !mainContext.hatShutdownRequested.load();
                hat.updateFan(enabled ? mainContext.hatFanCurve : HatFanCurve{},
                              audiox::system::readCpuTemperature());
            }
        }
        pollHat(mainContext, audio, hardware, hat, hatGate, monotonicMs(),
                poweroffPending || mainContext.hatShutdownRequested.load(std::memory_order_acquire));
        loopTimer.step("mdns");
        mdns.poll();
        loopTimer.step("audio");
        audio.poll(); // no audio processing, only hotplug/talking to config for device/routing settings.
        loopTimer.step("midi");
        if (featOn(appliedDisabled, Feature::Midi)) midi.poll();
        loopTimer.step("scripts");
        if (featOn(appliedDisabled, Feature::Scripts))
            mainContext.scripts->pollScriptLifecycle(nowMs, bootStartupStable());
        loopTimer.end();
        if (poweroffPending) {
            int rebootError = 0;
            const ssize_t count = read(poweroffResultFd, &rebootError, sizeof(rebootError));
            int childStatus = 0;
            pid_t exited = waitpid(poweroffPid, &childStatus,
                                    count == (ssize_t)sizeof(rebootError) ? 0 : WNOHANG);
            while (exited < 0 && errno == EINTR) {
                exited = waitpid(poweroffPid, &childStatus,
                                 count == (ssize_t)sizeof(rebootError) ? 0 : WNOHANG);
            }
            if (count == (ssize_t)sizeof(rebootError) || exited == poweroffPid) {
                if (poweroffResultFd >= 0) close(poweroffResultFd);
                poweroffResultFd = -1;
                poweroffPid = -1;
                poweroffPending = false;
                poweroffFailed = true;
                if (count != (ssize_t)sizeof(rebootError)) {
                    rebootError = EIO;
                }
                printf("[INIT] [ERR] power-button shutdown failed: reboot(RB_POWER_OFF): %s (errno %d)\n",
                       strerror(rebootError), rebootError);
                drawPowerButtonStatus(&fb, "Shutdown failed",
                                      strerror(rebootError), 255, 105, 105);
                flushLogs();
            }
        } else if (powerButton.pollPressed()) {
            pollHat(mainContext, audio, hardware, hat, hatGate, nowMs, true);
            poweroffFailed = false;
            drawPowerButtonStatus(&fb, "Shutting down...", nullptr, 240, 245, 255);
            flushLogs();
            poweroffPid = startPowerButtonShutdown(&poweroffResultFd);
            if (poweroffPid < 0) {
                const int error = errno;
                poweroffFailed = true;
                printf("[INIT] [ERR] power-button shutdown could not start: %s (errno %d)\n",
                       strerror(error), error);
                drawPowerButtonStatus(&fb, "Shutdown failed",
                                      strerror(error), 255, 105, 105);
                flushLogs();
            } else {
                poweroffPending = true;
            }
        }
    }

}
