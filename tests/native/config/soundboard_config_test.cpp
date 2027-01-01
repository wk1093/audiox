#include "audio/context.hpp"
#include "config/context.hpp"
#include "midi/context.hpp"
#include "touch/context.hpp"
#include "../script_device_stubs.hpp"
#include "../audio/soundfont_fixture.hpp"

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <linux/input.h>
#include <memory>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <thread>
#include <chrono>
#include <limits>
#include <filesystem>

static bool testClockEnabled = false;
size_t BluetoothContext::copyRoutingDevices(BluetoothRoutingDevice *, size_t) const { return 0; }
static uint64_t testNowMs = 0;
static unsigned midiPathChecks = 0;
static bool midiPathPresent = true;
static constexpr const char *testMidiPath = "/audiox-test-midi-device";
static bool fakeUsbMidi = false, fakeUsbConnected = false;
static int fakeUsbFd = -1;
static int limitedWriteFd = -1;
static size_t limitedWriteSize = SIZE_MAX;
static unsigned failFsyncAt = 0, fsyncCalls = 0;

extern "C" int fsync(int fd) {
    if (failFsyncAt && ++fsyncCalls == failFsyncAt) { errno = ENOSPC; return -1; }
    return syscall(SYS_fsync, fd);
}

extern "C" DIR *__real_opendir(const char *);
extern "C" DIR *__wrap_opendir(const char *path) {
    if (strcmp(path, "/dev/snd") == 0) {
        if (fakeUsbMidi) return __real_opendir("test-midi-nodes");
        errno = ENOENT;
        return nullptr;
    }
    return __real_opendir(path);
}

extern "C" FILE *__real_fopen(const char *, const char *);
extern "C" FILE *__wrap_fopen(const char *path, const char *mode) {
    const char *content = nullptr;
    if (fakeUsbMidi && strcmp(path, "/sys/class/sound/card7/id") == 0) content = "AudioXMIDI\n";
    if (fakeUsbMidi && strncmp(path, "/sys/class/udc/", 15) == 0)
        content = fakeUsbConnected ? "configured\n" : "not attached\n";
    if (!content) return __real_fopen(path, mode);
    FILE *file = tmpfile();
    assert(file && fputs(content, file) >= 0);
    rewind(file);
    return file;
}

extern "C" int __real_open(const char *, int, ...);
extern "C" int __wrap_open(const char *path, int flags, ...) {
    if (fakeUsbMidi && strcmp(path, "/dev/snd/midiC7D0") == 0) return dup(fakeUsbFd);
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        const mode_t mode = va_arg(args, int);
        va_end(args);
        return __real_open(path, flags, mode);
    }
    return __real_open(path, flags);
}

extern "C" int __real___open_2(const char *, int);
extern "C" int __wrap___open_2(const char *path, int flags) {
    if (fakeUsbMidi && strcmp(path, "/dev/snd/midiC7D0") == 0) return dup(fakeUsbFd);
    return __real___open_2(path, flags);
}

extern "C" ssize_t write(int fd, const void *buffer, size_t count) {
    if (fd == limitedWriteFd && count > limitedWriteSize) count = limitedWriteSize;
    return syscall(SYS_write, fd, buffer, count);
}

extern "C" int clock_gettime(clockid_t clock, struct timespec *ts) noexcept {
    if (testClockEnabled && clock == CLOCK_MONOTONIC) {
        ts->tv_sec = testNowMs / 1000;
        ts->tv_nsec = (testNowMs % 1000) * 1000000;
        return 0;
    }
    if (testClockEnabled && clock == CLOCK_REALTIME) {
        ts->tv_sec = 1700000000 + testNowMs / 1000;
        ts->tv_nsec = (testNowMs % 1000) * 1000000;
        return 0;
    }
    return syscall(SYS_clock_gettime, clock, ts);
}

extern "C" int access(const char *path, int mode) noexcept {
    if (fakeUsbMidi && strcmp(path, "/dev/snd/midiC7D0") == 0) return 0;
    if (testClockEnabled && strcmp(path, testMidiPath) == 0) {
        ++midiPathChecks;
        if (midiPathPresent) return 0;
        errno = ENOENT;
        return -1;
    }
    return syscall(SYS_faccessat, AT_FDCWD, path, mode);
}

static bool storageReadFails = false;
static int testStorageUsage(const char *path, struct statvfs *space) {
    if (storageReadFails) {
        errno = EIO;
        return -1;
    }
    return statvfs(path, space);
}

#define statvfs(...) testStorageUsage(__VA_ARGS__)
#include "../../../src/http/api.cpp"
#undef statvfs
#include "../../../src/framebuffer/ui.cpp"

namespace {

void touch(const char *path) {
    FILE *fp = fopen(path, "w");
    assert(fp);
    const unsigned char wav[] = {
        'R', 'I', 'F', 'F', 40, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
        0x80, 0xbb, 0, 0, 0, 0xee, 2, 0, 4, 0, 16, 0,
        'd', 'a', 't', 'a', 4, 0, 0, 0, 0, 0, 0, 0,
    };
    assert(fwrite(wav, 1, sizeof(wav), fp) == sizeof(wav));
    assert(fclose(fp) == 0);
}

void expectLights(int fd, uint8_t removedVelocity, uint8_t keptVelocity, uint8_t aliasVelocity = 0) {
    uint8_t messages[128 * 3];
    size_t received = 0;
    while (received < sizeof(messages)) {
        ssize_t n = read(fd, messages + received, sizeof(messages) - received);
        assert(n > 0);
        received += (size_t)n;
    }
    assert(messages[36 * 3] == 0x92);
    assert(messages[36 * 3 + 2] == removedVelocity);
    assert(messages[37 * 3 + 2] == aliasVelocity);
    assert(messages[38 * 3 + 2] == keptVelocity);
    assert(messages[39 * 3 + 2] == 5);
}

void expectDark(int fd) {
    uint8_t messages[128 * 3];
    size_t received = 0;
    while (received < sizeof(messages)) {
        ssize_t n = read(fd, messages + received, sizeof(messages) - received);
        assert(n > 0);
        received += (size_t)n;
    }
    for (int note = 0; note < 128; ++note) {
        assert(messages[note * 3] == 0x92);
        assert(messages[note * 3 + 1] == note);
        assert(messages[note * 3 + 2] == 0);
    }
}

std::string readMidiConfig() {
    std::ifstream file("config/midi_map.txt");
    assert(file);
    return std::string(std::istreambuf_iterator<char>(file), {});
}
std::string readScriptsConfig() {
    std::ifstream file("config/scripts.txt");
    assert(file);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

void testVirtualControls() {
    const int cwd = open(".", O_RDONLY | O_DIRECTORY);
    char temp[] = "/tmp/audiox-controls-test-XXXXXX";
    assert(cwd >= 0 && mkdtemp(temp) && chdir(temp) == 0);
    assert(mkdir("config", 0700) == 0 && mkdir("sfx", 0700) == 0);
    touch("sfx/held.wav");
    {
        Audiox app;
        ConfigStore config(&app);
        auto map = std::make_unique<MidiMapData>();
        map->effectStateCount = 2;
        map->effectStates[0] = {"fx_1", "gain", 1, 1, 0, 0, 0, "", 0, 0, ""};
        map->effectStates[1] = {"fx_2", "cut", 1, 1, 0, 0, 0, "", 0, 0, ""};
        map->effectCcMappingCount = 2;
        map->effectCcMappings[0] = {10, "fx_1", "level"};
        map->effectCcMappings[1] = {11, "fx_2", "channels"};
        map->effectToggleMappingCount = 2;
        map->effectToggleMappings[0] = {40, "fx_1"};
        map->effectToggleMappings[1] = {41, "fx_2"};
        map->ccVolumeMappingCount = 1;
        map->ccVolumeMappings[0] = {10, "soundboard_out"};
        map->soundModeCount = 1;
        map->soundModes[0] = {"held.wav", SOUNDBOARD_MODE_HOLD};
        map->chordCount = 2;
        map->chords[0].id = 50; map->chords[0].midiEnabled = 1; map->chords[0].note = 40;
        strcpy(map->chords[0].name, "Pedal");
        strcpy(map->chords[0].script, "hook('note_on', function(e) end); hook('note_off', function(e) end)");
        map->chords[0].eventMask = 3;
        map->chords[1] = map->chords[0]; map->chords[1].id = 51; map->chords[1].note = 41;
        assert(config.writeMidiMapFile(map.get()) == RET_OK);
        auto audio = std::make_unique<AudioContext>(&app);
        auto midi = std::make_unique<MidiContext>(&app);
        HttpServer http(&app);
        const auto request = [&](const char *path, const std::string &body, const char *expected = "200 OK") {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleVirtualControls(&http, sockets[0], "POST", path, body.data(), body.size()) == 0);
            char response[16384]{};
            assert(read(sockets[1], response, sizeof(response) - 1) > 0);
            if (!strstr(response, expected)) fprintf(stderr, "%s\n", response);
            assert(strstr(response, expected));
            close(sockets[0]); close(sockets[1]);
        };
        const auto importing = [&](const char *source, bool moving, unsigned x, unsigned y = 0) {
            return "source_hex=" + scriptHexEncode(source) + "&move=" + (moving ? "1" : "0") +
                "&kind=" + (strncmp(source, "effect_cc:", 10) == 0 ? "1" : "0") +
                "&page=0&x=" + std::to_string(x) + "&y=" + std::to_string(y) + "&width=4&height=2&name_hex=506564616c";
        };
        request("/api/controls/import", importing("effect_cc:10:fx_1:level", false, 0));
        assert(config.readMidiMapFile().effectCcMappingCount == 2);
        request("/api/controls/import", importing("effect_cc:10:fx_1:level", true, 4));
        auto saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
        assert(saved->effectCcMappingCount == 1 && saved->effectCcMappings[0].cc == 11 && saved->ccVolumeMappingCount == 1);
        request("/api/controls/import", importing("effect_note:40:fx_1", true, 8));
        assert(config.readMidiMapFile().chords[0].midiEnabled == 1);
        const auto before = readMidiConfig();
        failFsyncAt = 3; fsyncCalls = 0;
        request("/api/controls/import", importing("script:50:0:40", true, 0, 2), "500 Internal Server Error");
        failFsyncAt = 0;
        assert(readMidiConfig() == before && config.readMidiMapFile().chords[0].midiEnabled == 1);
        request("/api/controls/import", importing("script:50:0:40", true, 0, 2));
        saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
        assert(saved->chordCount == 2 && !saved->chords[0].midiEnabled && saved->chords[1].midiEnabled);
        assert(saved->virtualControls[3].eventKind == 1 && saved->virtualControls[3].number == 40);
        request("/api/controls/import", importing("effect_note:41:fx_2", true, 0), "400 Bad Request");
        assert(config.readMidiMapFile().effectToggleMappingCount == 1);
        failFsyncAt = 1; fsyncCalls = 0;
        request("/api/controls/import", importing("effect_note:41:fx_2", true, 4, 2), "500 Internal Server Error");
        failFsyncAt = 0;
        assert(config.readMidiMapFile().virtualControls.size() == 4 && config.readMidiMapFile().effectToggleMappingCount == 1);
        const std::string button = "id=0&kind=0&action=1&page=0&x=4&y=2&width=4&height=2&eventKind=0&channel=0&number=0"
            "&name_hex=4c6576656c20c3a9&target_hex=66785f31&param_hex=6c6576656c";
        request("/api/controls/save", button);
        request("/api/controls/save", button + "&id=0", "400 Bad Request");
        saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
        assert(!strcmp(saved->virtualControls[4].name, "Level \xc3\xa9"));
        request("/api/controls/save", "id=5" + button.substr(4) + "&invert=1");
        assert(config.readMidiMapFile().virtualControls[4].invertState == 1);
        request("/api/controls/save", "id=5" + button.substr(4) + "&invert=2", "400 Bad Request");
        request("/api/controls/save", "id=5" + button.substr(4) + "&invert=1&invert=0", "400 Bad Request");
        saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
        assert(saved->virtualControls[4].invertState == 1);
        {
            const std::string current = readMidiConfig();
            { std::ofstream file("config/midi_map.txt", std::ios::app); file << "virtual_control=60,0,2,7,0,0,1,1,0,0,0,4c,66785f31,\n"; }
            const auto legacy = config.readMidiMapFile();
            assert(legacy.virtualControls.size() == 6 && legacy.virtualControls[5].id == 60 && !legacy.virtualControls[5].invertState);
            { std::ofstream file("config/midi_map.txt"); file << current; assert(file.good()); }
        }
        const auto control = saved->virtualControls[4];
        {
            const auto range = midi->virtualRange(control);
            assert(range.min == 0 && range.max == 4);
            assert(range.format(0) == "0" && range.format(.5f) == "2" && range.format(1) == "4");
            assert(range.format(.3125f) == "1.25");
            const auto json = virtualControlsJson(*midi, *saved);
            assert(json.find("\"min\":0.000000,\"max\":4.000000,\"unit\":\"\"") != std::string::npos);
            bool available = false;
            assert(midi->virtualValue(control, available) == .25f && available);
        }
        testClockEnabled = true; testNowMs = 1000;
        std::string error;
        assert(midi->virtualEvent(5, "web-test", true, 1, error, virtualControlRevision(control)));
        assert(!midi->virtualEvent(5, "touch", false, 0, error));
        midi->pollVirtualControls(2499);
        assert(midi->virtualHolds.size() == 1);
        testNowMs = 1200;
        assert(midi->virtualEvent(5, "web-test", true, 1, error));
        midi->pollVirtualControls(2699);
        assert(midi->virtualHolds.size() == 1);
        midi->pollVirtualControls(2700);
        audiox::effects::SlotParams params{};
        assert(midi->virtualHolds.empty() && audio->getEffectParams("fx_1", &params) == RET_OK && params.values[0] == 0);
        assert(midi->virtualEvent(2, "web-test", true, .25f, error));
        assert(midi->virtualEvent(2, "web-test", false, .25f, error));
        assert(audio->getEffectParams("fx_1", &params) == RET_OK && params.values[0] == 1);
        assert(midi->virtualEvent(3, "web-test", true, 1, error));
        assert(audio->getEffectParams("fx_1", &params) == RET_OK && params.enabled == 0);
        assert(midi->virtualEvent(3, "web-test", false, 0, error));
        assert(audio->getEffectParams("fx_1", &params) == RET_OK && params.enabled == 0);
        assert(midi->virtualEvent(4, "web-test", true, 1, error));
        assert(midi->scripts.macroQueueCount && midi->scripts.macroQueue[0].event.kind == ScriptEventKind::NoteOn);
        assert(midi->virtualEvent(4, "web-test", false, 0, error));
        assert(midi->scripts.macroQueue[midi->scripts.macroQueueCount - 1].event.kind == ScriptEventKind::NoteOff);
        midi->scripts.stopMacros();
        assert(midi->virtualEvent(4, "web-test", true, 1, error));
        ScriptEvent queued{0, 41, 127, true};
        while (midi->scripts.macroQueueCount < SCRIPTS_MAX - 1) assert(midi->scripts.queueMacroEvent(1, queued));
        assert(!midi->scripts.queueMacroEvent(1, queued));
        assert(midi->virtualEvent(4, "web-test", false, 0, error));
        assert(midi->scripts.macroQueueCount == SCRIPTS_MAX && midi->virtualHolds.empty());
        midi->scripts.stopMacros();
        {
            const auto scriptControl = config.readMidiMapFile().virtualControls[3];
            auto ccControl = scriptControl; ccControl.eventKind = 2; ccControl.number = 7;
            assert(midi->hasVirtualScriptControl(50) && !midi->hasVirtualScriptControl(51));
            assert(midi->virtualLight(control) == -1);
            midi->scripts.syncVirtualLights();
            assert(midi->virtualLight(scriptControl) == 0);
            midi->scripts.macroLight[0] = 7; midi->scripts.syncVirtualLights();
            assert(midi->virtualLight(scriptControl) == 7);
            const uint8_t noteOn[] = {0x90, 40, 12}, noteOff[] = {0x80, 40, 0}, cc[] = {0xb0, 7, 64};
            midi->scripts.activeMacro = 0;
            midi->scripts.macroVirtualOutput[0] = false;
            assert(!midi->scripts.sendScriptMidi(noteOn, sizeof(noteOn)));
            midi->scripts.macroVirtualOutput[0] = true;
            assert(midi->scripts.sendScriptMidi(noteOn, sizeof(noteOn)));
            assert(midi->virtualLight(scriptControl) == 12);
            midi->scripts.macroMidiNotes[0][40] = true;
            midi->scripts.releaseMacroMidi();
            assert(!midi->scripts.macroMidiNotes[0][40] && midi->virtualLight(scriptControl) == 12);
            midi->scripts.macroLight[0] = 20; midi->scripts.syncVirtualLights();
            assert(midi->virtualLight(scriptControl) == 20);
            assert(midi->scripts.sendScriptMidi(noteOff, sizeof(noteOff)) && midi->virtualLight(scriptControl) == 0);
            assert(midi->scripts.sendScriptMidi(cc, sizeof(cc)) && midi->virtualLight(ccControl) == 64);
            midi->scripts.activeMacro = -1;
            midi->scripts.stopMacros(); midi->scripts.syncVirtualLights();
            assert(midi->virtualLight(scriptControl) == 0);
            const auto json = virtualControlsJson(*midi, config.readMidiMapFile());
            assert(json.find("\"light\":-1") != std::string::npos && json.find("\"light\":0") != std::string::npos);
            uint8_t r, g, b;
            virtualLightColor(0, r, g, b); assert(!r && !g && !b);
            virtualLightColor(1, r, g, b); assert(r == 230 && g == 60);
            virtualLightColor(13, r, g, b); assert(r == 230 && g == 60);
        }
        FramebufferContext fb(&app);
        fb.width = 600; fb.height = 400;
        {
            const auto original = std::make_unique<MidiMapData>(config.readMidiMapFile());
            auto native = std::make_unique<MidiMapData>(*original);
            auto &script = native->chords[1];
            script.midiEnabled = false;
            script.hookMode = true;
            strcpy(script.script,
                "hook('control_refresh',function(e) control.set(e.key,{label='Device',status='Ready',color='#118844'}) end); "
                "hook('control',function(e) if e.pressed then control.set(e.key,{status='Busy',enabled=false}) "
                "else state.released=true end end)");
            assert(config.writeMidiMapFile(native.get()) == RET_OK);
            const std::string button = "id=0&kind=0&action=8&page=7&x=0&y=0&width=4&height=2&eventKind=0&channel=0&number=0"
                "&name_hex=427574746f6e&target_hex=3531&param_hex=";
            request("/api/controls/save", button + scriptHexEncode("bad key"), "400 Bad Request");
            request("/api/controls/save", button + scriptHexEncode("main"));
            const auto map = config.readMidiMapFile();
            const auto nativeButton = map.virtualControls.back();
            assert(nativeButton.action == VirtualControlAction::ScriptButton && !strcmp(nativeButton.param, "main"));
            assert(!midi->hasVirtualScriptControl(51));
            testNowMs += 1000;
            midi->pollVirtualControls(testNowMs);
            midi->scripts.pollMacros(testNowMs);
            const auto *style = midi->virtualButtonStyle(nativeButton);
            assert(style && !strcmp(style->label, "Device") && !strcmp(style->status, "Ready") &&
                   style->color == 0x118844 && style->enabled);
            const auto json = virtualControlsJson(*midi, map);
            assert(json.find("\"status\":\"Ready\",\"color\":\"#118844\",\"enabled\":true") != std::string::npos);
            std::string nativeError;
            assert(midi->virtualEvent(nativeButton.id, "touch", true, 1, nativeError, virtualControlRevision(nativeButton)));
            assert(midi->virtualScriptReleasesPending() == 1);
            testNowMs += 20; midi->scripts.pollMacros(testNowMs);
            style = midi->virtualButtonStyle(nativeButton);
            assert(style && !style->enabled && !strcmp(style->status, "Busy"));
            controlsUi = {}; controlsUi.visible = true; controlsUi.page = 7;
            const auto area = controlRect(&fb, nativeButton, false);
            TouchState tap{}; tap.x = area.x + 5; tap.y = area.y + 5; tap.is_pressed = true;
            drawVirtualControls(&fb, &tap);
            assert(!controlsUi.active);
            assert(midi->virtualEvent(nativeButton.id, "touch", false, 0, nativeError));
            testNowMs += 20; midi->scripts.pollMacros(testNowMs);
            bool released = false;
            for (unsigned i = 0; i < midi->scripts.macroStates[1].count; ++i)
                if (!strcmp(midi->scripts.macroStates[1].entries[i].key, "released"))
                    released = midi->scripts.macroStates[1].entries[i].booleanValue;
            assert(released);
            assert(!midi->virtualEvent(nativeButton.id, "touch", true, 1, nativeError));
            assert(nativeError == "Script button is disabled.");
            assert(config.writeMidiMapFile(original.get()) == RET_OK);
            midi->cachedMidiMap = *original;
            midi->scripts.syncMacros();
            fb.resetUi();
        }
        {
            auto graph = std::make_unique<AudioGraphState>(audio->routingGraphPublished);
            audio->routingGraphPublished.thingCount = 1;
            auto &thing = audio->routingGraphPublished.things[0];
            strcpy(thing.id, "meter_test"); thing.inputs = 0; thing.outputs = 4;
            const std::string meter = "id=0&kind=3&action=7&page=7&x=0&y=0&width=4&height=2&eventKind=0&channel=0&number=0"
                "&name_hex=4d65746572&target_hex=6d657465725f74657374&param_hex=";
            request("/api/controls/save", meter + scriptHexEncode("000a"));
            const auto meterMap = config.readMidiMapFile();
            const auto &meterControl = meterMap.virtualControls.back();
            assert(meterControl.kind == VirtualControlKind::Meter && !strcmp(meterControl.param, "000a"));
            request("/api/controls/save", meter + scriptHexEncode("0010"), "400 Bad Request");
            request("/api/controls/save", meter + scriptHexEncode("0000"), "400 Bad Request");
            std::string error;
            assert(!midi->virtualEvent(meterControl.id, "touch", true, 1, error, virtualControlRevision(meterControl)));
            assert(error == "Meters are read-only.");
            midi->cachedMidiMap = meterMap;
            controlsUi = {}; controlsUi.visible = true; controlsUi.page = 7;
            const auto meterRect = controlRect(&fb, meterControl, false);
            TouchState meterTouch{};
            meterTouch.x = meterRect.x + 4; meterTouch.y = meterRect.y + 4; meterTouch.is_pressed = true;
            drawVirtualControls(&fb, &meterTouch);
            assert(!controlsUi.active && midi->virtualHolds.empty());
            bool available;
            midi->virtualValue(meterControl, available); assert(available);
            thing.outputs = 2;
            midi->virtualValue(meterControl, available); assert(!available);
            request("/api/controls/delete", "id=" + std::to_string(meterControl.id));
            audio->routingGraphPublished = *graph;
            fb.resetUi();
        }
        controlsUi.visible = true;
        auto rect = controlRect(&fb, control, false);
        TouchState touchState{};
        touchState.x = rect.x + rect.width / 2; touchState.y = rect.y + rect.height / 2; touchState.is_pressed = true;
        drawVirtualControls(&fb, &touchState);
        assert(controlsUi.active == 5);
        fb.resetUi();
        assert(midi->virtualHolds.empty());
        {
            auto gestureMap = std::make_unique<MidiMapData>(config.readMidiMapFile());
            for (const auto kind : {VirtualControlKind::Knob, VirtualControlKind::Slider}) {
                gestureMap->virtualControls[1].kind = kind;
                assert(config.writeVirtualControls(gestureMap.get()) == RET_OK);
                midi->cachedMidiMap = *gestureMap;
                controlsUi = {};
                controlsUi.visible = true;
                const auto &variable = gestureMap->virtualControls[1];
                const auto area = controlRect(&fb, variable, false);
                assert(audio->setEffectParamNormalized("fx_1", "level", .25f) == RET_OK);
                touchState.x = area.x + area.width / 4; touchState.y = area.y + area.height / 2;
                touchState.is_pressed = true;
                testNowMs += 40; drawVirtualControls(&fb, &touchState);
                assert(controlsUi.active == variable.id);
                if (kind == VirtualControlKind::Knob) touchState.y -= 30;
                else touchState.x = area.x + area.width / 2;
                testNowMs += 40; drawVirtualControls(&fb, &touchState);
                bool available;
                const float duringDrag = midi->virtualValue(variable, available);
                assert(available && duringDrag > .4f);
                if (kind == VirtualControlKind::Knob) touchState.y -= 15;
                else touchState.x = area.x + area.width * 3 / 4;
                const float expected = kind == VirtualControlKind::Knob ? .55f :
                    float(touchState.x - area.x) / area.width;
                testNowMs += 10; drawVirtualControls(&fb, &touchState);
                // The final movement is below the update interval; release must flush it.
                assert(midi->virtualValue(variable, available) == duringDrag);
                touchState.is_pressed = false; touchState.x = touchState.y = 0;
                drawVirtualControls(&fb, &touchState);
                assert(std::abs(midi->virtualValue(variable, available) - expected) < .00001f);
                assert(available && !controlsUi.active && midi->virtualHolds.empty());
            }
            fb.resetUi();
            const ControlRect small{10, 20, 100, 40}, large{10, 20, 300, 160};
            const auto smallText = controlButtonLabel("Bass", small, false);
            const auto largeText = controlButtonLabel("Bass", large, false);
            assert(smallText.scale == 1 && largeText.scale > smallText.scale);
            assert(smallText.x + 4 * 8 * smallText.scale / 2 == small.x + small.width / 2);
            assert(largeText.x + 4 * 8 * largeText.scale / 2 == large.x + large.width / 2);
            assert(largeText.y + 8 * largeText.scale / 2 == large.y + large.height / 2);
            const auto toggleText = controlButtonLabel("Bass", large, true);
            assert(toggleText.y + 8 * toggleText.scale < large.y + large.height - 16);
            const auto longText = controlButtonLabel("A very long button label that should fit", small, false);
            assert(longText.x >= small.x && longText.x + int(strlen(longText.text)) * 8 <= small.x + small.width);
        }
        {
            const int savedFd = fb.fd;
            auto *savedBuffer = fb.buffer, *savedStaging = fb.stagingBuffer;
            const auto savedBpp = fb.bpp, savedLineLength = fb.line_length;
            const auto savedPageLen = fb.page_len, savedDrawOffset = fb.draw_offset;
            const auto savedFrontPage = fb.front_page, savedDrawPage = fb.draw_page;
            const int savedPageflip = fb.pageflip_enabled;
            const auto savedBackend = fb.backend;
            std::vector<uint8_t> pixels(600 * 400 * 4), staging(pixels.size());
            fb.fd = 0; fb.buffer = pixels.data(); fb.stagingBuffer = staging.data(); fb.bpp = 32;
            fb.front_page = fb.draw_page = 0; fb.draw_offset = 0;
            fb.pageflip_enabled = 0; fb.backend = DisplayBackend::None;
            auto displayConfig = config.readConfigFile();
            displayConfig.framebufferSoundboard = 0;
            assert(config.writeConfigFile(&displayConfig) == RET_OK);
            for (const int width : {320, 600}) {
                fb.resetUi();
                fb.width = width; fb.height = 400;
                fb.line_length = width * 4; fb.page_len = fb.line_length * fb.height;
                TouchState tap{};
                const auto press = [&](int x, int y) {
                    tap.x = x; tap.y = y; tap.is_pressed = true;
                    testNowMs += 40; fb.drawMain(&tap);
                    tap.is_pressed = false;
                    testNowMs += 40; fb.drawMain(&tap);
                };
                testNowMs += 600; fb.drawMain(&tap);
                press(width < 480 ? width * 3 / 4 : width * 9 / 10, 375);
                assert(soundboardUi.localVisible && !soundboardUi.visible);
                testNowMs += 600; fb.drawMain(&tap);
                assert(soundboardUi.localVisible && !config.readConfigFile().framebufferSoundboard);
                press(width / 2, 10);
                assert(controlsUi.visible);
                press(width * 45 / 100, 10);
                assert(controlsUi.page == 7);
                press(width * 55 / 100, 10);
                assert(controlsUi.page == 0);
                press(width / 10, 10);
                assert(!controlsUi.visible && soundboardUi.localVisible);
                press(width / 10, 10);
                assert(!soundboardUi.localVisible && !soundboardUi.visible);
                press(width < 480 ? width * 3 / 4 : width * 9 / 10, 375);
                assert(soundboardUi.localVisible);
                displayConfig.framebufferSoundboard = 1;
                assert(config.writeConfigFile(&displayConfig) == RET_OK);
                testNowMs += 600; fb.drawMain(&tap);
                assert(soundboardUi.visible && !soundboardUi.localVisible);
                displayConfig.framebufferSoundboard = 0;
                assert(config.writeConfigFile(&displayConfig) == RET_OK);
                testNowMs += 600; fb.drawMain(&tap);
                assert(!soundboardUi.visible && !soundboardUi.localVisible);
            }
            fb.resetUi();
            fb.width = 320; fb.line_length = fb.width * 4; fb.page_len = fb.line_length * fb.height;
            touch("sfx/play.wav");
            assert(audio->reloadSfxBank() == RET_OK);
            const auto savedRootNote = midi->cachedMidiMap.samplerRootNote;
            midi->cachedMidiMap.samplerRootNote = 55;
            soundboardUi.gridMode = true;
            soundboardUi.gridRows = soundboardUi.gridColumns = 2;
            soundboardUi.count = 4;
            strcpy(soundboardUi.files[0], "play.wav");
            strcpy(soundboardUi.files[1], "held.wav");
            strcpy(soundboardUi.files[2], SOUNDBOARD_GRID_STOP_ALL_ID);
            strcpy(soundboardUi.files[3], SOUNDBOARD_GRID_SAMPLER_TOGGLE_ID);
            soundboardUi.modes[1] = SOUNDBOARD_MODE_HOLD;
            for (int i = 0; i < 4; ++i) {
                soundboardUi.cellRows[i] = i / 2;
                soundboardUi.cellColumns[i] = i % 2;
            }
            TouchState samplerTouch{};
            const auto touchSoundboard = [&](int x, int y, bool down) {
                samplerTouch.x = x; samplerTouch.y = y; samplerTouch.is_pressed = down;
                drawSoundboard(&fb, &samplerTouch);
            };
            const auto pixel = [&](int x, int y) {
                uint32_t color;
                memcpy(&color, staging.data() + y * fb.line_length + x * 4, sizeof(color));
                return color;
            };
            touchSoundboard(200, 260, true); touchSoundboard(200, 260, false);
            assert(midi->samplerModeActive && pixel(170, 232) == 0x695023);
            bool cueVisible = false;
            for (int y = 28; y < 36; ++y)
                for (int x = 0; x < 320; ++x) cueVisible |= pixel(x, y) == 0xffd264;
            assert(cueVisible);
            const auto triggeredBefore = audio->sfxTriggerSeq.load();
            const auto holdStopsBefore = audio->pendingSfxHoldStops.load();
            touchSoundboard(40, 80, true);
            assert(midi->samplerSelectedValid && strcmp(midi->samplerSelectedSfx, "play.wav") == 0);
            assert(audio->samplerSelectedName == "play.wav" && audio->samplerRootNote.load() == 55);
            touchSoundboard(40, 80, false);
            assert(pixel(16, 60) == 0x695023 && audio->sfxTriggerSeq.load() == triggeredBefore);
            touchSoundboard(200, 80, true); touchSoundboard(200, 80, false);
            assert(strcmp(midi->samplerSelectedSfx, "held.wav") == 0);
            assert(audio->samplerSelectedName == "held.wav" && pixel(170, 60) == 0x695023);
            assert(audio->sfxTriggerSeq.load() == triggeredBefore && audio->pendingSfxHoldStops.load() == holdStopsBefore);
            int keys[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, keys) == 0);
            MidiInput keyboard;
            keyboard.fd = keys[0]; keyboard.keyboard = true;
            midi->inputs.push_back(keyboard);
            const uint8_t note[] = {0x90, 67, 100};
            assert(write(keys[1], note, sizeof(note)) == sizeof(note));
            midi->serviceInputWhileIdle(10);
            assert(audio->sfxTriggerSeq.load() == triggeredBefore + 1);
            assert(std::fabs(audio->sfxQueue[(audio->sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP].pitchRatio - 2.0f) < 1e-6f);
            close(keys[1]);
            midi->serviceInputWhileIdle(10);
            assert(midi->inputs.back().fd == -1);
            midi->inputs.pop_back();
            {
                // The input thread queues keyboard notes for the synth without the main loop running.
                snprintf(midi->activeInstrumentId, sizeof(midi->activeInstrumentId), "%s", "synth_lane");
                audio->midiRingRead->store(audio->midiRingWrite->load());
                assert(midi->startInputThread() && midi->inputThreadRunning());
                int laneKeys[2];
                assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, laneKeys) == 0);
                MidiInput laneKeyboard;
                laneKeyboard.fd = laneKeys[0]; laneKeyboard.keyboard = true;
                midi->addInput(laneKeyboard);
                assert(midi->inputs.back().laneSerial != 0);
                const auto waitForRing = [&](uint32_t target) {
                    for (int i = 0; i < 500 && audio->midiRingWrite->load() < target; ++i) usleep(1000);
                    return audio->midiRingWrite->load() >= target;
                };
                const uint32_t ringBefore = audio->midiRingWrite->load();
                const auto seqBefore = midi->lastNoteSeq;
                const uint8_t laneNote[] = {0x90, 60, 90};
                assert(write(laneKeys[1], laneNote, sizeof(laneNote)) == sizeof(laneNote));
                assert(waitForRing(ringBefore + 1));
                const AudioMidiEvent &queued = audio->midiRing[ringBefore % AudioContext::kMidiQueueCap];
                assert(queued.status == 0x90 && queued.data0 == 60 && !strcmp(queued.targetId, "synth_lane"));
                const uint8_t programChanges[] = {0xC4, 1, 0};
                assert(write(laneKeys[1], programChanges, sizeof(programChanges)) == sizeof(programChanges));
                assert(waitForRing(ringBefore + 3));
                for (uint32_t i = 0; i < 2; ++i) {
                    const auto &program = audio->midiRing[(ringBefore + 1 + i) % AudioContext::kMidiQueueCap];
                    assert(program.status == 0xC4 && program.channel == 4 && program.data0 == 1 - i &&
                           program.data1 == 0 && !strcmp(program.targetId, "synth_lane"));
                }
                assert(midi->lastNoteSeq == seqBefore);
                midi->serviceInputWhileIdle(10);
                assert(midi->lastNoteSeq == seqBefore + 1 && midi->lastNote == 60);
                assert(audio->midiRingWrite->load() == ringBefore + 3);
                assert(midi->inputs.back().toggleDown[0][60]);
                const uint8_t controls[] = {0xB4, 7, 64, 1, 23};
                assert(write(laneKeys[1], controls, sizeof(controls)) == sizeof(controls));
                assert(waitForRing(ringBefore + 4));
                assert(audio->instrumentVolume.load() == 64);
                const auto &modulation = audio->midiRing[(ringBefore + 3) % AudioContext::kMidiQueueCap];
                assert(modulation.status == 0xB4 && modulation.data0 == 1 && modulation.data1 == 23 &&
                       !strcmp(modulation.targetId, "synth_lane"));
                midi->serviceInputWhileIdle(10);
                assert(audio->midiRingWrite->load() == ringBefore + 4);
                // Unplugging releases the note the thread started.
                close(laneKeys[1]);
                for (int i = 0; i < 50 && midi->inputs.back().fd >= 0; ++i) midi->serviceInputWhileIdle(10);
                assert(midi->inputs.back().fd == -1);
                assert(audio->midiRingWrite->load() == ringBefore + 5);
                const AudioMidiEvent &released = audio->midiRing[(ringBefore + 4) % AudioContext::kMidiQueueCap];
                assert(released.status == 0x80 && released.data0 == 60);
                midi->inputs.pop_back();
                midi->stopInputThread();
                assert(!midi->inputThreadRunning());
                midi->activeInstrumentId[0] = '\0';
            }
            const auto stopBefore = audio->pendingSfxStopAll.load();
            touchSoundboard(40, 260, true); touchSoundboard(40, 260, false);
            assert(audio->pendingSfxStopAll.load() == stopBefore + 1 && midi->samplerModeActive);
            touchSoundboard(200, 260, true); touchSoundboard(200, 260, false);
            assert(!midi->samplerModeActive && pixel(170, 232) != 0x695023);
            touchSoundboard(200, 80, true); touchSoundboard(200, 80, false);
            assert(audio->pendingSfxHoldStops.load() == holdStopsBefore + 1);
            soundboardUi.gridMode = false;
            soundboardUi.count = 2;
            midi->toggleSamplerMode();
            const auto normalBefore = audio->sfxTriggerSeq.load();
            touchSoundboard(40, 80, true);
            midi->toggleSamplerMode();
            touchSoundboard(40, 80, false);
            assert(strcmp(midi->samplerSelectedSfx, "play.wav") == 0 && audio->sfxTriggerSeq.load() == normalBefore);
            touchSoundboard(40, 80, true); touchSoundboard(40, 80, false);
            assert(audio->sfxTriggerSeq.load() == normalBefore + 1);
            midi->cachedMidiMap.samplerRootNote = savedRootNote;
            midi->selectSamplerSound("");
            fb.resetUi();
            fb.fd = savedFd; fb.buffer = savedBuffer; fb.stagingBuffer = savedStaging;
            fb.bpp = savedBpp; fb.line_length = savedLineLength; fb.page_len = savedPageLen;
            fb.draw_offset = savedDrawOffset; fb.front_page = savedFrontPage; fb.draw_page = savedDrawPage;
            fb.pageflip_enabled = savedPageflip; fb.backend = savedBackend; fb.width = 600;
        }
        auto layout = control; layout.page = 2; layout.x = 6; layout.y = 4; layout.width = 3; layout.height = 1;
        assert(saveControlLayout(&fb, layout));
        assert(config.readMidiMapFile().virtualControls[4].page == 2);
        controlsUi.visible = controlsUi.editing = true;
        rect = controlRect(&fb, layout, true);
        touchState.x = rect.x + 8; touchState.y = rect.y + 8; touchState.is_pressed = true;
        drawVirtualControls(&fb, &touchState);
        touchState.is_pressed = false; drawVirtualControls(&fb, &touchState);
        touchState.x = 150; touchState.y = 400 - 64 + 10; touchState.is_pressed = true;
        drawVirtualControls(&fb, &touchState);
        touchState.is_pressed = false; drawVirtualControls(&fb, &touchState);
        assert(config.readMidiMapFile().virtualControls[4].width == 4);
        saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
        saved->virtualControls[4].action = VirtualControlAction::Global;
        strcpy(saved->virtualControls[4].target, "sampler_toggle"); saved->virtualControls[4].param[0] = '\0';
        assert(config.writeVirtualControls(saved.get()) == RET_OK);
        assert(!midi->virtualEvent(5, "web-test", true, 1, error, virtualControlRevision(control)));
        assert(!midi->samplerModeActive);
        request("/api/controls/save", "id=0&kind=0&action=0&page=1&x=0&y=0&width=4&height=2&eventKind=0&channel=0&number=0"
            "&name_hex=486f6c64&target_hex=68656c642e776176&param_hex=");
        assert(midi->virtualEvent(6, "web-test", true, 1, error));
        const auto stopped = audio->pendingSfxHoldStops.load();
        assert(audio->startHeldSfx("./sfx/held.wav") == RET_OK);
        assert(midi->virtualEvent(6, "web-test", false, 0, error));
        assert(audio->pendingSfxHoldStops.load() == stopped);
        request("/api/controls/save", "id=0&kind=2&action=3&page=1&x=4&y=0&width=4&height=2&eventKind=0&channel=0&number=0"
            "&name_hex=566f6c756d65&target_hex=736f756e64626f6172645f6f7574&param_hex=");
        assert(midi->virtualEvent(7, "web-test", true, .75f, error));
        assert(audio->getThingGain("soundboard_out") == 1.5f);
        assert(midi->virtualEvent(7, "web-test", false, .75f, error));
        assert(audio->getThingGain("soundboard_out") == 1.5f);
        assert(midi->virtualEvent(4, "web-test", true, 1, error));
        request("/api/controls/delete", "id=4");
        assert(midi->virtualHolds.empty() && config.readMidiMapFile().virtualControls.size() == 6);
        testClockEnabled = false;
        fb.resetUi();
    }
    assert(fchdir(cwd) == 0); close(cwd);
    std::filesystem::remove_all(std::string(temp) + "/config");
    std::filesystem::remove_all(std::string(temp) + "/sfx");
    assert(rmdir(temp) == 0);
}

void testMultipleMidiInputs() {
    auto app = std::make_unique<Audiox>();
    ConfigStore config(app.get());
    auto audio = std::make_unique<AudioContext>(app.get());
    auto midi = std::make_unique<MidiContext>(app.get());
    char synth[64]{};
    assert(audio->createEffect("harp", synth, sizeof(synth)) == RET_OK);
    midi->setActiveInstrument(synth);
    auto map = std::make_unique<MidiMapData>(config.readMidiMapFile());
    map->chordCount = 0;
    map->samplerKeyboardEnabled = 0;
    map->actionMappingCount = 1;
    map->actionMappings[0] = {42, MIDI_ACTION_STOP_ALL, 0};
    map->effectCcMappingCount = 1;
    map->effectCcMappings[0].cc = 51;
    strcpy(map->effectCcMappings[0].effectId, synth);
    strcpy(map->effectCcMappings[0].param, "gain");
    assert(config.writeMidiMapFile(map.get()) == RET_OK);
    midi->cachedMidiMap = *map;
    midi->nextProbeMs = midi->nextMidiMapReloadMs = UINT64_MAX;
    int normal[2], keyboard[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, normal) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, keyboard) == 0);
    MidiInput controller, keys;
    controller.fd = normal[0];
    strcpy(controller.id, "test:normal");
    strcpy(controller.path, "test-normal");
    strcpy(controller.name, "Controller");
    keys.fd = keyboard[0];
    strcpy(keys.id, "test:keyboard");
    strcpy(keys.path, "test-keyboard");
    strcpy(keys.name, "Keyboard");
    midi->inputs = {controller, keys};
    midi->fd = normal[0];
    midi->connected = 1;
    assert(midi->setDeviceMode(keys.id, true) == RET_OK);
    auto saved = std::make_unique<MidiMapData>();
    *saved = config.readMidiMapFile();
    assert(saved->deviceModes.size() == 1 && saved->deviceModes[0].keyboard);
    assert(strcmp(saved->deviceModes[0].id, keys.id) == 0);
    assert(midi->setDeviceMode("missing", true) == RET_ERR);
    auto server = std::make_unique<HttpServer>(app.get());
    auto deviceRequest = [&](const char *method, const char *body) {
        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        assert(handleMidiDevices(server.get(), sockets[0], method, body, strlen(body)) == 0);
        assert(shutdown(sockets[0], SHUT_WR) == 0);
        std::string response;
        char bytes[1024];
        ssize_t count;
        while ((count = read(sockets[1], bytes, sizeof(bytes))) > 0) response.append(bytes, count);
        close(sockets[0]);
        close(sockets[1]);
        return response;
    };
    assert(deviceRequest("GET", "").find("\"mode\":\"keyboard\"") != std::string::npos);
    assert(deviceRequest("POST", "id_hex=746573743a6b6579626f617264&mode=invalid").find("400 Bad Request") != std::string::npos);
    assert(deviceRequest("POST", "id_hex=6d697373696e67&mode=keyboard").find("409 Conflict") != std::string::npos);
    assert(deviceRequest("POST", "id_hex=746573743a6b6579626f617264&mode=keyboard").find("200 OK") != std::string::npos);
    {
        int usb[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, usb) == 0);
        midi->scripts.usb.midiFd = usb[0];
        midi->scripts.usb.nextProbeMs = UINT64_MAX;
        midi->cachedMidiMap.actionMappings[1] = {120, MIDI_ACTION_PASSTHROUGH_TOGGLE, 9};
        midi->cachedMidiMap.actionMappingCount = 2;
        const uint8_t messages[] = {0x89, 42, 0, 0x99, 42, 100, 42, 0, 120, 100, 120, 0,
                                    0xb9, 51, 64, 0xe9, 0, 64, 0xf8, 0xf0, 0x7d, 1, 0xf7};
        const uint8_t expected[] = {0x89, 42, 0, 0x99, 42, 100, 0x99, 42, 0, 0x99, 120, 100, 0x99, 120, 0,
                                    0xb9, 51, 64, 0xe9, 0, 64, 0xf8, 0xf0, 0x7d, 1, 0xf7};
        struct TestMode { uint8_t mode; bool passthroughOnly; };
        for (const TestMode test : {TestMode{0, false}, TestMode{1, false},
                                    TestMode{2, false}, TestMode{1, true}}) {
            midi->passthroughMode = midi->scripts.usb.mode = test.mode;
            midi->passthroughOnly = test.passthroughOnly;
            midi->scripts.usb.notePolicy[9][42] = 1;
            const auto localBefore = audio->midiQueueWrite.load();
            assert(write(keyboard[1], messages, sizeof(messages)) == sizeof(messages));
            midi->pollInput(midi->inputs[1], testNowMs);
            assert(audio->midiQueueWrite.load() > localBefore);
            uint8_t forwarded[sizeof(expected)]{};
            const ssize_t count = read(usb[1], forwarded, sizeof(forwarded));
            if (!test.mode) assert(count == -1 && errno == EAGAIN);
            else {
                assert(count == sizeof(expected));
                assert(memcmp(forwarded, expected, sizeof(expected)) == 0);
            }
            assert(midi->passthroughOnly == test.passthroughOnly);
            if (test.mode && !test.passthroughOnly) {
                midi->cachedMidiMap.actionMappingCount = 0;
                const uint8_t release[] = {0x89, 42, 0};
                assert(write(normal[1], release, sizeof(release)) == sizeof(release));
                midi->pollInput(midi->inputs[0], testNowMs);
                assert(read(usb[1], forwarded, sizeof(forwarded)) == -1 && errno == EAGAIN);
                midi->cachedMidiMap.actionMappingCount = 2;
            }
        }
        midi->passthroughOnly = false;
        midi->passthroughMode = 0;
        midi->scripts.usb.closeMidiDevice(false);
        midi->scripts.usb.mode = 0;
        close(usb[1]);
        midi->cachedMidiMap = *map;
    }
    audio->midiQueueRead.store(audio->midiQueueWrite.load());
    auto feed = [&](int socket, std::initializer_list<uint8_t> bytes) {
        assert(write(socket, bytes.begin(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
        midi->poll();
    };
    feed(normal[1], {0x90, 42});
    feed(keyboard[1], {0x99, 42, 100});
    feed(normal[1], {100});
    feed(keyboard[1], {0x9f, 50, 80});
    const auto start = audio->midiQueueRead.load(), end = audio->midiQueueWrite.load();
    assert(end - start == 2);
    assert(audio->midiQueue[start % AudioContext::kMidiQueueCap].status == 0x99);
    assert(audio->midiQueue[(start + 1) % AudioContext::kMidiQueueCap].status == 0x9f);
    assert(midi->lastNote == 50 && midi->inputs[0].runningStatus == 0x90);
    audiox::effects::SlotParams before{}, after{};
    assert(audio->getEffectParams(synth, &before) == RET_OK);
    feed(keyboard[1], {0xb7, 51, 0});
    assert(audio->getEffectParams(synth, &after) == RET_OK && before.values[0] == after.values[0]);
    feed(normal[1], {0xb3, 51, 0});
    assert(audio->getEffectParams(synth, &after) == RET_OK && after.values[0] == 0);
    audio->midiQueueRead.store(audio->midiQueueWrite.load());
    assert(audio->setEffectMidiHook(synth, audiox::effects::MIDI_HOOK_ALWAYS) == RET_OK);
    midi->setActiveInstrument("");
    audio->midiQueueRead.store(audio->midiQueueWrite.load());
    feed(normal[1], {0x9b, 70, 100});
    assert(audio->midiQueueWrite.load() == audio->midiQueueRead.load());
    const std::string hookBody = std::string("id=") + synth + "&hook=3";
    int hookSockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, hookSockets) == 0);
    assert(handleEffectMidiHook(server.get(), hookSockets[0], "POST", hookBody.data(), hookBody.size()) == 0);
    char hookResponse[1024];
    const auto hookLength = read(hookSockets[1], hookResponse, sizeof(hookResponse));
    assert(hookLength > 0 && std::string(hookResponse, hookLength).find("200 OK") != std::string::npos);
    close(hookSockets[0]);
    close(hookSockets[1]);
    feed(normal[1], {0x9b, 70, 100});
    assert(audio->midiQueueWrite.load() - audio->midiQueueRead.load() == 1);
    assert(audio->midiQueue[audio->midiQueueRead.load() % AudioContext::kMidiQueueCap].status == 0x9b);
    touch("sfx/midi-device-test.wav");
    assert(audio->reloadSfxBank() == RET_OK);
    midi->samplerModeActive = 0;
    midi->samplerSelectedValid = 1;
    strcpy(midi->samplerSelectedSfx, "midi-device-test.wav");
    midi->cachedMidiMap.samplerRootNote = 60;
    const auto triggered = audio->sfxTriggerSeq.load();
    feed(keyboard[1], {0x9f, 72, 100});
    assert(audio->sfxTriggerSeq.load() == triggered + 1);
    assert(std::fabs(audio->sfxQueue[(audio->sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP].pitchRatio - 2.0f) < 1e-6f);
    assert(midi->setDeviceMode(keys.id, false) == RET_OK);
    *saved = config.readMidiMapFile();
    assert(saved->deviceModes.size() == 1 && !saved->deviceModes[0].keyboard);
    midi->closeInput(midi->inputs[1]);
    assert(midi->fd == normal[0] && midi->connected);
    feed(normal[1], {0xb3, 51, 127});
    assert(midi->lastCc == 51 && midi->lastCcValue == 127);
    midi->disconnect();
    close(normal[1]);
    close(keyboard[1]);
    {
        int host[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, host) == 0);
        assert(mkdir("test-midi-nodes", 0700) == 0);
        touch("test-midi-nodes/midiC7D0");
        fakeUsbFd = host[0];
        fakeUsbMidi = fakeUsbConnected = true;
        midi->passthroughMode = midi->scripts.usb.mode = 2;
        midi->scripts.usb.nextProbeMs = 0;
        midi->nextProbeMs = 0;
        midi->nextUsbConfigMs = midi->nextMidiMapReloadMs = UINT64_MAX;
        midi->poll();
        assert(midi->connected && midi->fd < 0 && midi->inputs.size() == 1);
        assert(midi->inputs[0].host && strcmp(midi->inputs[0].id, AUDIOX_MIDI_HOST_ID) == 0);
        assert(deviceRequest("GET", "").find("\"name\":\"USB computer\"") != std::string::npos);
        const auto stops = audio->pendingSfxStopAll.load();
        const uint8_t action[] = {0x90, 42, 100, 0x80, 42, 0};
        assert(write(host[1], action, sizeof(action)) == sizeof(action));
        midi->pollInput(midi->inputs[0], testNowMs);
        assert(audio->pendingSfxStopAll.load() == stops + 1);
        uint8_t received[32];
        assert(read(host[1], received, sizeof(received)) == -1 && errno == EAGAIN);

        midi->setActiveInstrument(synth);
        midi->cachedMidiMap.samplerKeyboardEnabled = 1;
        midi->cachedMidiMap.samplerKeyboardChannel = 9;
        audio->midiQueueRead.store(audio->midiQueueWrite.load());
        const uint8_t normalPlay[] = {0x99, 55, 100, 0xb9, 64, 127};
        assert(write(host[1], normalPlay, sizeof(normalPlay)) == sizeof(normalPlay));
        midi->pollInput(midi->inputs[0], testNowMs);
        assert(audio->midiQueueWrite.load() - audio->midiQueueRead.load() == 2 && midi->sustainActive);
        const auto normalRelease = audio->midiQueueWrite.load();
        assert(deviceRequest("POST", "id_hex=617564696f783a7573622d686f7374&mode=keyboard")
               .find("200 OK") != std::string::npos);
        assert(audio->midiQueueWrite.load() - normalRelease == 2 && !midi->sustainActive);
        *saved = config.readMidiMapFile();
        assert(std::any_of(saved->deviceModes.begin(), saved->deviceModes.end(), [](const MidiDeviceMode &mode) {
            return strcmp(mode.id, AUDIOX_MIDI_HOST_ID) == 0 && mode.keyboard;
        }));
        audio->midiQueueRead.store(audio->midiQueueWrite.load());
        const uint8_t play[] = {0x99, 42, 100, 0xb9, 64, 127};
        assert(write(host[1], play, sizeof(play)) == sizeof(play));
        midi->pollInput(midi->inputs[0], testNowMs);
        assert(audio->pendingSfxStopAll.load() == stops + 1);
        assert(audio->midiQueueWrite.load() - audio->midiQueueRead.load() == 2);
        assert(read(host[1], received, sizeof(received)) == -1 && errno == EAGAIN);

        const auto beforeRelease = audio->midiQueueWrite.load();
        assert(deviceRequest("POST", "id_hex=617564696f783a7573622d686f7374&mode=normal")
               .find("200 OK") != std::string::npos);
        assert(audio->midiQueueWrite.load() - beforeRelease == 2);
        midi->passthroughOnly = true;
        assert(write(host[1], action, sizeof(action)) == sizeof(action));
        midi->pollInput(midi->inputs[0], testNowMs);
        assert(audio->pendingSfxStopAll.load() == stops + 1);
        assert(read(host[1], received, sizeof(received)) == -1 && errno == EAGAIN);
        midi->passthroughOnly = false;
        assert(midi->setDeviceMode(AUDIOX_MIDI_HOST_ID, true) == RET_OK);
        assert(write(host[1], play, sizeof(play)) == sizeof(play));
        midi->pollInput(midi->inputs[0], testNowMs);
        const auto beforeDisconnect = audio->midiQueueWrite.load();
        fakeUsbConnected = false;
        midi->nextProbeMs = 0;
        midi->scripts.usb.nextProbeMs = 0;
        midi->poll();
        assert(audio->midiQueueWrite.load() - beforeDisconnect == 2);
        assert(!midi->connected && midi->inputs.empty());
        fakeUsbConnected = true;
        midi->passthroughMode = 0;
        midi->nextProbeMs = 0;
        midi->poll();
        assert(midi->inputs.empty());
        midi->passthroughMode = 2;
        midi->nextProbeMs = 0;
        midi->poll();
        assert(midi->inputs.size() == 1 && midi->inputs[0].keyboard);
        fakeUsbConnected = false;
        midi->nextProbeMs = midi->scripts.usb.nextProbeMs = 0;
        midi->poll();
        assert(midi->inputs.empty());
        fakeUsbMidi = false;
        fakeUsbFd = -1;
        close(host[0]);
        close(host[1]);
        assert(unlink("test-midi-nodes/midiC7D0") == 0);
        assert(rmdir("test-midi-nodes") == 0);
    }
    assert(unlink("sfx/midi-device-test.wav") == 0);
}

} // namespace

static void testSoundboardConfiguration() {
    int cwd = open(".", O_RDONLY | O_DIRECTORY);
    assert(cwd >= 0);
    char temp[] = "/tmp/audiox-soundboard-test-XXXXXX";
    assert(mkdtemp(temp));
    assert(chdir(temp) == 0);
    assert(mkdir("config", 0700) == 0);
    assert(mkdir("sfx", 0755) == 0);
    touch("sfx/keep.wav");
    touch("sfx/remove.wav");

    Audiox app;
    TouchContext touchscreen(nullptr);
    touchscreen.app = &app;
    errno = EDOM;
    touchscreen.poll();
    assert(errno == EDOM);
    assert(!touchscreen.state.is_pressed);

    int input[2];
    assert(pipe(input) == 0);
    assert(fcntl(input[0], F_SETFL, O_NONBLOCK) == 0);
    touchscreen.fd = input[0];
    const input_event events[] = {
        {{}, EV_ABS, ABS_X, 123},
        {{}, EV_ABS, ABS_Y, 456},
        {{}, EV_KEY, BTN_TOUCH, 1},
    };
    assert(write(input[1], events, sizeof(events)) == (ssize_t)sizeof(events));
    touchscreen.poll();
    assert(touchscreen.state.is_pressed);
    assert(touchscreen.state.x == 123 && touchscreen.state.y == 456);
    const input_event release = {{}, EV_KEY, BTN_TOUCH, 0};
    assert(write(input[1], &release, sizeof(release)) == (ssize_t)sizeof(release));
    touchscreen.poll();
    assert(!touchscreen.state.is_pressed);
    close(input[0]);
    close(input[1]);
    touchscreen.fd = -1;

    ConfigStore config(&app);
    FILE *fixture = fopen("config/config.txt", "w");
    assert(fixture);
    assert(fputs("\t usb_sample_rate\t =\t 44100\n"
                 " \t soundboard_mode \t=\t hold\t\n"
                 "\t framebuffer_view=\t soundboard\n", fixture) >= 0);
    assert(fclose(fixture) == 0);
    ConfigData indented = config.readConfigFile();
    assert(indented.sampleRate == 44100);
    assert(indented.soundboardMode == SOUNDBOARD_MODE_HOLD);
    assert(indented.framebufferSoundboard == 1);
    assert(indented.playbackChannels == 2 && indented.captureChannels == 2);

    fixture = fopen("config/midi_map.txt", "w");
    assert(fixture);
    assert(fputs("\t note_map\t=\t 38,\t keep.wav\t\n"
                 " \t sound_mode =\t keep.wav,\t hold\t\n", fixture) >= 0);
    assert(fclose(fixture) == 0);
    MidiMapData indentedMidi = config.readMidiMapFile();
    assert(indentedMidi.mappingCount == 1 && indentedMidi.mappings[0].note == 38);
    assert(strcmp(indentedMidi.mappings[0].sfxPath, "keep.wav") == 0);
    assert(indentedMidi.soundModeCount == 1);
    assert(indentedMidi.soundModes[0].mode == SOUNDBOARD_MODE_HOLD);
    char ordered[SOUNDBOARD_ORDER_MAX][MIDI_SFX_PATH_MAX] = {};
    uint32_t orderedCount = 0;
    assert(config.listSoundboardFiles(ordered, SOUNDBOARD_ORDER_MAX, &orderedCount) == RET_OK);
    assert(orderedCount == 2 && strcmp(ordered[0], "keep.wav") == 0);

    MidiMapData data = {};
    data.globalLight = {2, 12, 24, 5};
    data.mappingCount = 4;
    data.mappings[0] = {36, "remove.wav"};
    data.mappings[1] = {37, "remove.wav"};
    data.mappings[2] = {38, "keep.wav"};
    data.mappings[3] = {41, "already-missing.wav"};
    snprintf(data.mappings[1].sfxPath, sizeof(data.mappings[1].sfxPath), "%s/sfx/remove.wav", temp);
    data.soundLightCount = 3;
    data.soundLights[0] = {"remove.wav", 1, 1, 11, 22};
    data.soundLights[1] = {"keep.wav", 1, 1, 15, 25};
    data.soundLights[2] = {"already-missing.wav", 1, 1, 13, 23};
    data.soundModeCount = 3;
    data.soundModes[0] = {"remove.wav", SOUNDBOARD_MODE_HOLD};
    data.soundModes[1] = {"keep.wav", SOUNDBOARD_MODE_PLAY};
    data.soundModes[2] = {"already-missing.wav", SOUNDBOARD_MODE_HOLD};
    data.soundOrderCount = 3;
    data.soundOrder[0] = {"keep.wav"};
    data.soundOrder[1] = {"remove.wav"};
    data.soundOrder[2] = {"already-missing.wav"};
    data.actionMappingCount = 1;
    data.actionMappings[0] = {39, MIDI_ACTION_STOP_ALL};
    data.effectStateCount = 2;
    data.effectStates[0] = {"fx_7", "cut", 1, 0, 0, 0, 0, "", 0, 0, ""};
    data.effectStates[1] = {"fx_8", "gain", 1, 1, 0, 0, 0, "", 0, 0, ""};
    data.effectParamCount = 1;
    data.effectParams[0] = {"fx_7", "channels", 6};
    data.effectToggleMappingCount = 1;
    data.effectToggleMappings[0] = {40, "fx_7"};
    assert(config.writeMidiMapFile(&data) == RET_OK);

    {
        auto audioStorage = std::make_unique<AudioContext>(&app);
        auto &audio = *audioStorage;
        audiox::effects::SlotParams cut = {};
        assert(audio.getEffectParams("fx_7", &cut) == RET_OK);
        assert(cut.type == audiox::effects::EFFECT_CUT && cut.enabled == 1 && cut.values[0] == 6);
        auto midiStorage = std::make_unique<MidiContext>(&app);
        assert(app.scripts == &midiStorage->scripts);
        auto &midi = *midiStorage;
        assert(midi.cachedMidiMap.mappingCount == 3);
        assert(midi.cachedMidiMap.soundLightCount == 2);
        assert(midi.cachedMidiMap.soundModeCount == 2);
        assert(midi.cachedMidiMap.soundOrderCount == 2);
        int leds[2];
        assert(pipe(leds) == 0);
        midi.fd = leds[1];
        midi.connected = 1;
        midi.refreshAllLighting();
        expectLights(leds[0], 11, 15, 12);

        HttpServer http(&app);
        auto dimRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleMidiLightDim(&http, sockets[0], method, body, strlen(body)) == 0);
            char reply[4096] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        const std::string savedLighting = readMidiConfig();
        dimRequest("GET", "", "\"dimmed\":false");
        dimRequest("POST", "dimmed=1", "\"dimmed\":true");
        expectDark(leds[0]);
        dimRequest("GET", "", "\"dimmed\":true");
        dimRequest("POST", "", "400 Bad Request");
        dimRequest("POST", "dimmed=2", "400 Bad Request");
        dimRequest("POST", "dimmed=true", "400 Bad Request");
        dimRequest("DELETE", "", "405 Method Not Allowed");
        assert(midi.lightsDimmed);
        midi.refreshAllLighting();
        expectDark(leds[0]);
        midi.holdActive = 1;
        midi.heldNote = 36;
        midi.samplerModeActive = 1;
        midi.cachedMidiMap = config.readMidiMapFile();
        midi.refreshLightingFromState();
        assert(fcntl(leds[0], F_SETFL, O_NONBLOCK) == 0);
        uint8_t unexpected;
        assert(read(leds[0], &unexpected, 1) == -1 && errno == EAGAIN);
        assert(fcntl(leds[0], F_SETFL, 0) == 0);
        midi.holdActive = 0;
        midi.heldNote = 255;
        midi.samplerModeActive = 0;
        midi.disconnect();
        close(leds[0]);
        assert(pipe(leds) == 0);
        midi.fd = leds[1];
        midi.connected = 1;
        midi.refreshAllLighting();
        expectDark(leds[0]);
        assert(readMidiConfig() == savedLighting);
        {
            MidiContext restarted(nullptr);
            assert(!restarted.lightsDimmed);
            restarted.cachedMidiMap = config.readMidiMapFile();
            restarted.fd = leds[1];
            restarted.connected = 1;
            restarted.refreshAllLighting();
            expectLights(leds[0], 11, 15, 12);
        }
        assert(midi.lightsDimmed);
        dimRequest("POST", "dimmed=0", "\"dimmed\":false");
        expectLights(leds[0], 11, 15, 12);
        app.midi = nullptr;
        dimRequest("GET", "", "503 Service Unavailable");
        app.midi = &midi;

        midi.heldNote = 36;
        midi.holdActive = 1;
        midi.samplerSelectedValid = 1;
        strcpy(midi.samplerSelectedSfx, "remove.wav");
        auto orderRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleSoundboardOrder(&http, sockets[0], method, body, strlen(body)) == 0);
            char reply[4096] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        orderRequest("GET", "", "keep.wav\nremove.wav\n");
        orderRequest("POST", "remove.wav\nkeep.wav\n", "200 OK");
        orderRequest("GET", "", "remove.wav\nkeep.wav\n");
        assert(strcmp(config.readMidiMapFile().soundOrder[0].sfxPath, "remove.wav") == 0);
        assert(strcmp(midi.cachedMidiMap.soundOrder[0].sfxPath, "remove.wav") == 0);
        refreshSoundboardFiles(&config, 1000);
        assert(soundboardUi.count == 2 && strcmp(soundboardUi.files[0], "remove.wav") == 0);
        orderRequest("POST", "keep.wav\nkeep.wav\n", "400 Bad Request");
        orderRequest("POST", "keep.wav\n", "409 Conflict");
        orderRequest("POST", "../keep.wav\nremove.wav\n", "409 Conflict");
        orderRequest("POST", "\n", "400 Bad Request");
        orderRequest("DELETE", "", "405 Method Not Allowed");
        orderRequest("GET", "", "remove.wav\nkeep.wav\n");
        uint8_t gridLedVelocity[128]{};
        auto layoutRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleSoundboardLayout(&http, sockets[0], method, body, strlen(body)) == 0);
            char reply[8192] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
            assert(fcntl(leds[0], F_SETFL, O_NONBLOCK) == 0);
            uint8_t message[3];
            ssize_t bytes = 0;
            while ((bytes = read(leds[0], message, sizeof(message))) > 0) {
                assert(bytes == 3);
                gridLedVelocity[message[1]] = message[2];
            }
            assert(bytes == -1 && errno == EAGAIN);
            assert(fcntl(leds[0], F_SETFL, 0) == 0);
            return std::string(reply);
        };
        auto beforeLayoutStorage = std::make_unique<MidiMapData>(config.readMidiMapFile());
        auto& beforeLayout = *beforeLayoutStorage;
        layoutRequest("GET", "", "\"mode\":\"normal\"");
        layoutRequest("POST", "mode=grid&rows=2&columns=2", "\"mode\":\"grid\"");
        auto gridStorage = std::make_unique<MidiMapData>(config.readMidiMapFile());
        auto& grid = *gridStorage;
        assert(grid.soundboardLayout == SOUNDBOARD_LAYOUT_GRID);
        assert(grid.gridRows == 2 && grid.gridColumns == 2);
        assert(grid.mappingCount == beforeLayout.mappingCount);
        for (uint32_t i = 0; i < grid.mappingCount; ++i) {
            assert(grid.mappings[i].note == beforeLayout.mappings[i].note);
            assert(strcmp(grid.mappings[i].sfxPath, beforeLayout.mappings[i].sfxPath) == 0);
        }
        layoutRequest("POST", "corner=top_left&note=38", "200 OK");
        layoutRequest("POST", "corner=top_right&note=39", "200 OK");
        layoutRequest("POST", "corner=bottom_left&note=46", "200 OK");
        layoutRequest("POST", "corner=bottom_right&note=47", "200 OK");
        layoutRequest("GET", "", "\"sfx\":\"keep.wav\",\"row\":0,\"column\":0");
        grid = config.readMidiMapFile();
        uint8_t inferredNote = 0;
        assert(soundboardGridNote(&grid, 1, 1, &inferredNote) && inferredNote == 47);
        layoutRequest("POST", "sfx=keep.wav&row=1&column=0", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 2);
        assert(grid.mappingCount == 3);
        assert(grid.soundLightCount == beforeLayout.soundLightCount);
        assert(grid.soundModeCount == beforeLayout.soundModeCount);
        refreshSoundboardFiles(&config, 3500);
        assert(soundboardUi.gridMode && soundboardUi.gridRows == 2 && soundboardUi.gridColumns == 2);
        assert(soundboardFileAtGridCell(soundboardUi, 1, 0) == 1);
        bool keepMappedToGridPad = false;
        for (uint32_t i = 0; i < grid.mappingCount; ++i)
            if (strcmp(grid.mappings[i].sfxPath, "keep.wav") == 0 && grid.mappings[i].note == 46)
                keepMappedToGridPad = true;
        assert(keepMappedToGridPad);
        layoutRequest("POST", "sfx=remove.wav&row=1&column=0", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.mappingCount == 2);
        assert(midi.cachedMidiMap.mappingCount == grid.mappingCount);
        bool removeSwapped = false, keepSwapped = false;
        for (uint32_t i = 0; i < grid.mappingCount; ++i) {
            if (strcmp(grid.mappings[i].sfxPath, "remove.wav") == 0 && grid.mappings[i].note == 46)
                removeSwapped = true;
            if (strcmp(grid.mappings[i].sfxPath, "keep.wav") == 0 && grid.mappings[i].note == 39)
                keepSwapped = true;
        }
        assert(removeSwapped && keepSwapped);
        assert(gridLedVelocity[36] == 0 && gridLedVelocity[37] == 0);
        assert(gridLedVelocity[46] == 11);
        refreshSoundboardFiles(&config, 6000);
        assert(soundboardFileAtGridCell(soundboardUi, 1, 0) == 0);
        assert(soundboardFileAtGridCell(soundboardUi, 0, 1) == 1);
        layoutRequest("POST", "sfx=keep.wav&unassign=1", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 1 && grid.mappingCount == 1);
        assert(strcmp(grid.mappings[0].sfxPath, "remove.wav") == 0);
        assert(layoutRequest("GET", "", "200 OK").find("\"sfx\":\"keep.wav\"") == std::string::npos);
        layoutRequest("POST", "mode=normal", "200 OK");
        layoutRequest("POST", "mode=grid", "200 OK");
        assert(config.readMidiMapFile().gridCellCount == 1);
        touch("sfx/grid-new.wav");
        assert(layoutRequest("GET", "", "200 OK").find("\"sfx\":\"grid-new.wav\"") == std::string::npos);
        assert(unlink("sfx/grid-new.wav") == 0);
        layoutRequest("POST", "sfx=keep.wav&row=1&column=0", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 1 && grid.mappingCount == 1);
        assert(strcmp(grid.gridCells[0].sfxPath, "keep.wav") == 0);
        assert(strcmp(grid.mappings[0].sfxPath, "keep.wav") == 0 && grid.mappings[0].note == 46);
        layoutRequest("POST", "sfx=keep.wav&unassign=1", "200 OK");
        assert(config.readMidiMapFile().gridCellCount == 0);
        layoutRequest("POST", "mode=normal", "200 OK");
        layoutRequest("POST", "mode=grid", "200 OK");
        assert(config.readMidiMapFile().gridCellCount == 0);
        refreshSoundboardFiles(&config, 9000);
        assert(soundboardUi.gridMode && soundboardFileAtGridCell(soundboardUi, 1, 0) == -1);
        assert(soundboardFileAtGridCell(soundboardUi, 0, 0) == -1);
        layoutRequest("POST", "corner=top_right&note=40", "400 Bad Request");
        layoutRequest("POST", "", "400 Bad Request");
        layoutRequest("POST", "rows=2", "400 Bad Request");
        layoutRequest("POST", "sfx=keep.wav&unassign=0", "400 Bad Request");
        layoutRequest("POST", "sfx=keep.wav&unassign=1&row=0&column=0", "400 Bad Request");
        layoutRequest("POST", "sfx=keep.wav&row=1&column=0", "200 OK");
        layoutRequest("POST", "mode=grid&rows=1&columns=1", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCornerMask == 0 && grid.gridCellCount == 0 && grid.mappingCount == 0);
        layoutRequest("POST", "mode=normal", "\"mode\":\"normal\"");
        assert(config.readMidiMapFile().soundboardLayout == SOUNDBOARD_LAYOUT_NORMAL);
        auto actionGridStorage = std::make_unique<MidiMapData>(beforeLayout);
        auto& actionGrid = *actionGridStorage;
        actionGrid.soundboardLayout = SOUNDBOARD_LAYOUT_GRID;
        actionGrid.gridInitialized = 1;
        actionGrid.gridRows = actionGrid.gridColumns = 2;
        actionGrid.gridCornerMask = 15;
        actionGrid.gridCornerNotes[0] = 38;
        actionGrid.gridCornerNotes[1] = 39;
        actionGrid.gridCornerNotes[2] = 46;
        actionGrid.gridCornerNotes[3] = 47;
        actionGrid.gridCellCount = 1;
        actionGrid.gridCells[0] = {"keep.wav", 0, 0};
        assert(config.writeMidiMapFile(&actionGrid) == RET_OK);
        layoutRequest("POST", "action=stop_all&row=0&column=1", "200 OK");
        layoutRequest("POST", "action=sampler_toggle&row=1&column=1", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 3 && grid.actionMappingCount == 2);
        assert(config.purgeMissingSoundMappings(&grid) == RET_OK && grid.gridCellCount == 3);
        layoutRequest("POST", "action=stop_all&row=0&column=0", "200 OK");
        grid = config.readMidiMapFile();
        bool stopAt38 = false, keepAt39 = false;
        for (uint32_t i = 0; i < grid.actionMappingCount; ++i)
            if (grid.actionMappings[i].action == MIDI_ACTION_STOP_ALL && grid.actionMappings[i].note == 38)
                stopAt38 = true;
        for (uint32_t i = 0; i < grid.mappingCount; ++i)
            if (strcmp(grid.mappings[i].sfxPath, "keep.wav") == 0 && grid.mappings[i].note == 39)
                keepAt39 = true;
        assert(stopAt38 && keepAt39 && gridLedVelocity[38] == 5);
        refreshSoundboardFiles(&config, 12000);
        const int stopIndex = soundboardFileAtGridCell(soundboardUi, 0, 0);
        const int samplerIndex = soundboardFileAtGridCell(soundboardUi, 1, 1);
        assert(stopIndex >= 0 && samplerIndex >= 0);
        assert(soundboardGridAction(soundboardUi.files[stopIndex]) == MIDI_ACTION_STOP_ALL);
        assert(soundboardGridAction(soundboardUi.files[samplerIndex]) == MIDI_ACTION_SAMPLER_TOGGLE);
        layoutRequest("POST", "action=sampler_toggle&row=0&column=0", "200 OK");
        grid = config.readMidiMapFile();
        bool samplerAt38 = false, stopAt47 = false;
        for (uint32_t i = 0; i < grid.actionMappingCount; ++i) {
            if (grid.actionMappings[i].action == MIDI_ACTION_SAMPLER_TOGGLE && grid.actionMappings[i].note == 38)
                samplerAt38 = true;
            if (grid.actionMappings[i].action == MIDI_ACTION_STOP_ALL && grid.actionMappings[i].note == 47)
                stopAt47 = true;
        }
        assert(samplerAt38 && stopAt47);
        layoutRequest("POST", "action=sampler_toggle&unassign=1", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 2 && grid.actionMappingCount == 1);
        assert(grid.actionMappings[0].action == MIDI_ACTION_STOP_ALL);
        layoutRequest("POST", "action=unknown&row=0&column=0", "400 Bad Request");
        layoutRequest("POST", "action=stop_all&sfx=keep.wav&row=0&column=0", "400 Bad Request");
        auto samplerRequest = [&](const char *method, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleMidiSamplerMode(&http, sockets[0], method) == 0);
            char reply[512]{};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
            // Drain any lighting changes produced by the runtime mode toggle.
            layoutRequest("GET", "", "200 OK");
        };
        samplerRequest("GET", "\"active\":false");
        samplerRequest("POST", "\"active\":true");
        assert(midi.samplerModeActive == 1);
        samplerRequest("POST", "\"active\":false");
        samplerRequest("PUT", "405 Method Not Allowed");
        app.midi = nullptr;
        samplerRequest("POST", "503 Service Unavailable");
        app.midi = &midi;
        auto freshGridStorage = std::make_unique<MidiMapData>(beforeLayout);
        auto& freshGrid = *freshGridStorage;
        freshGrid.gridInitialized = 0;
        freshGrid.gridCellCount = 0;
        assert(config.writeMidiMapFile(&freshGrid) == RET_OK);
        layoutRequest("POST", "mode=grid&rows=1&columns=1", "200 OK");
        grid = config.readMidiMapFile();
        assert(grid.gridCellCount == 1 && grid.gridRows == 1 && grid.gridColumns == 1);
        assert(grid.mappingCount == beforeLayout.mappingCount);
        char capacityFiles[SOUNDBOARD_GRID_ELEMENTS_MAX][MIDI_SFX_PATH_MAX]{};
        for (unsigned i = 0; i < SOUNDBOARD_GRID_CELLS_MAX; ++i)
            snprintf(capacityFiles[i], MIDI_SFX_PATH_MAX, "sound-%u.wav", i);
        strcpy(capacityFiles[SOUNDBOARD_GRID_CELLS_MAX], SOUNDBOARD_GRID_STOP_ALL_ID);
        strcpy(capacityFiles[SOUNDBOARD_GRID_CELLS_MAX + 1], SOUNDBOARD_GRID_SAMPLER_TOGGLE_ID);
        auto capacityGridStorage = std::make_unique<MidiMapData>();
        auto& capacityGrid = *capacityGridStorage;
        capacityGrid.gridRows = capacityGrid.gridColumns = 8;
        SoundboardGridCell capacityCells[SOUNDBOARD_GRID_CELLS_MAX]{};
        uint32_t capacityCount = 0;
        assert(buildSoundboardGridCells(capacityGrid, capacityFiles, SOUNDBOARD_GRID_ELEMENTS_MAX,
            capacityCells, &capacityCount, false, true) == RET_OK);
        assert(capacityCount == SOUNDBOARD_GRID_CELLS_MAX);
        for (uint32_t i = 0; i < capacityCount; ++i)
            assert(soundboardGridAction(capacityCells[i].sfxPath) == MIDI_ACTION_NONE);
        assert(config.writeMidiMapFile(&beforeLayout) == RET_OK);
        midi.cachedMidiMap = beforeLayout;
        soundboardUi.lastFilesMs = 0;
        refreshSoundboardFiles(&config, 1000);
        soundboardUi.lastFilesMs = 0;
        touch("sfx/new.WAV");
        assert(mkdir("sfx/not-a-file.wav", 0755) == 0);
        orderRequest("GET", "", "remove.wav\nkeep.wav\nnew.WAV\n");
        soundboardUi.wasDown = true;
        refreshSoundboardFiles(&config, 4000);
        assert(soundboardUi.count == 2);
        soundboardUi.wasDown = false;
        refreshSoundboardFiles(&config, 7000);
        assert(soundboardUi.count == 3 && strcmp(soundboardUi.files[2], "new.WAV") == 0);
        assert(unlink("sfx/new.WAV") == 0);
        assert(rmdir("sfx/not-a-file.wav") == 0);
        int response[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, response) == 0);
        assert(handleSystemInfo(&http, response[0], "GET", "/api/system/info") == 0);
        char systemReply[2048] = {};
        assert(read(response[1], systemReply, sizeof(systemReply) - 1) > 0);
        assert(strstr(systemReply, "200 OK"));
        char expectedBoard[32];
        snprintf(expectedBoard, sizeof(expectedBoard), "\"board\":\"%s\"", audioxDetectBoard());
        assert(strstr(systemReply, expectedBoard));
        struct statvfs space{};
        assert(statvfs(ROOT_MOUNT_POINT, &space) == 0);
        char expectedStorage[96];
        snprintf(expectedStorage, sizeof(expectedStorage), "\"storage\":{\"total_bytes\":%llu,",
                 (unsigned long long)((uint64_t)space.f_blocks * space.f_frsize));
        assert(strstr(systemReply, expectedStorage));
        assert(strstr(systemReply, "\"used_bytes\":"));
        assert(strstr(systemReply, "\"free_bytes\":"));
        assert(strstr(systemReply, "\"reserved_bytes\":"));
        close(response[0]);
        close(response[1]);
        storageReadFails = true;
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, response) == 0);
        assert(handleSystemInfo(&http, response[0], "GET", "/api/system/info") == 0);
        memset(systemReply, 0, sizeof(systemReply));
        assert(read(response[1], systemReply, sizeof(systemReply) - 1) > 0);
        assert(strstr(systemReply, "\"storage\":null"));
        assert(strstr(systemReply, expectedBoard));
        close(response[0]);
        close(response[1]);
        storageReadFails = false;
        {
            // A slow ffmpeg must not hold up the request (HTTP shares the main loop with MIDI input).
            FILE *fake = fopen("ffmpeg", "w");
            assert(fake);
            fputs("#!/bin/sh\nsleep 1\necho 'ffmpeg version fake'\n", fake);
            fclose(fake);
            assert(chmod("ffmpeg", 0755) == 0);
            auto systemInfo = [&] {
                int sockets[2];
                assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
                assert(handleSystemInfo(&http, sockets[0], "GET", "/api/system/info") == 0);
                char reply[4096]{};
                assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
                close(sockets[0]);
                close(sockets[1]);
                return std::string(reply);
            };
            const auto started = std::chrono::steady_clock::now();
            assert(systemInfo().find("\"ffmpeg\":\"Checking\"") != std::string::npos);
            assert(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
            bool resolved = false;
            for (int i = 0; i < 100 && !resolved; ++i) {
                usleep(50000);
                resolved = systemInfo().find("\"ffmpeg\":\"ffmpeg version fake\"") != std::string::npos;
            }
            assert(resolved);
            assert(unlink("ffmpeg") == 0);
        }
        const bool beforeHistoryClock = testClockEnabled;
        const uint64_t beforeHistoryTime = testNowMs;
        testClockEnabled = true;
        testNowMs = 3000;
        auto historyRequest = [&](const char *method, const char *query) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleSystemHistory(&http, sockets[0], method, query) == RET_OK);
            char buffer[4096]{};
            assert(read(sockets[1], buffer, sizeof(buffer) - 1) > 0);
            close(sockets[0]);
            close(sockets[1]);
            return std::string(buffer);
        };
        assert(historyRequest("GET", "limit=1000").find("\"samples\":[]") != std::string::npos);
        audiox::system::CpuTimes historyCpu{100, 50};
        for (uint64_t i = 1; i <= 3; ++i) {
            historyCpu.total += 100;
            audiox::system::systemHistory.add(i * 1000, 55, &historyCpu, i, 1);
        }
        const auto recent = historyRequest("GET", "limit=2");
        assert(recent.find("200 OK") != std::string::npos);
        assert(recent.find("\"id\":1,") == std::string::npos);
        assert(recent.find("\"id\":2,") != std::string::npos);
        assert(recent.find("\"id\":3,") != std::string::npos);
        assert(recent.find("\"capacity\":600,\"retention_ms\":600000") != std::string::npos);
        assert(audiox::system::systemHistory.size() == 3);
        for (const char *invalid : {"limit=0", "limit=1001", "limit=-1", "limit=1.5", "limit=abc", "limit=2&limit=3", "foo=3"})
            assert(historyRequest("GET", invalid).find("400 Bad Request") != std::string::npos);
        assert(historyRequest("POST", "limit=2").find("405 Method Not Allowed") != std::string::npos);
        testNowMs = 602999;
        const auto expiring = historyRequest("GET", "limit=1000");
        assert(expiring.find("\"id\":2,") == std::string::npos);
        assert(expiring.find("\"id\":3,") != std::string::npos);
        testNowMs = 603000;
        assert(historyRequest("GET", "limit=600").find("\"samples\":[]") != std::string::npos);
        testNowMs = beforeHistoryTime;
        testClockEnabled = beforeHistoryClock;
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, response) == 0);
        assert(handleApiDeleteRootfs(&http, response[0], "/api/rootfs/sfx/remove.wav") == 0);
        char reply[512] = {};
        assert(read(response[1], reply, sizeof(reply) - 1) > 0);
        assert(strstr(reply, "200 OK"));
        struct stat deleted;
        assert(stat("sfx/remove.wav", &deleted) < 0 && errno == ENOENT);
        close(response[0]);
        close(response[1]);
        expectLights(leds[0], 0, 15);
        assert(midi.holdActive == 0 && midi.heldNote == 255);
        assert(audio.pendingSfxHoldStops.load() == 1);
        assert(midi.samplerSelectedValid == 0 && !midi.samplerSelectedSfx[0]);

        MidiMapData saved = config.readMidiMapFile();
        assert(saved.mappingCount == 1 && saved.mappings[0].note == 38);
        assert(saved.soundLightCount == 1 && strcmp(saved.soundLights[0].sfxPath, "keep.wav") == 0);
        assert(saved.soundModeCount == 1 && strcmp(saved.soundModes[0].sfxPath, "keep.wav") == 0);
        assert(saved.soundOrderCount == 1 && strcmp(saved.soundOrder[0].sfxPath, "keep.wav") == 0);
        refreshSoundboardFiles(&config, 10000);
        assert(soundboardUi.count == 1 && strcmp(soundboardUi.files[0], "keep.wav") == 0);
        assert(saved.actionMappingCount == 1 && saved.effectToggleMappingCount == 1);
        assert(saved.effectStateCount == 2 && saved.effectParamCount == 1);
        assert(saved.effectParams[0].value == 6);

        // Repeated cleanup is harmless and bypassed Cut survives another reload.
        saved.effectStates[0].enabled = 0;
        assert(config.writeMidiMapFile(&saved) == RET_OK);
        audio.loadEffectsFromConfig();
        assert(audio.getEffectParams("fx_7", &cut) == RET_OK);
        assert(cut.type == audiox::effects::EFFECT_CUT && cut.enabled == 0 && cut.values[0] == 6);
        assert(midi.reloadSoundboardMappings() == RET_OK);
        expectLights(leds[0], 0, 15);

        MidiMapData failed = saved;
        failed.mappingCount = 3;
        failed.mappings[1] = {41, "missing.wav"};
        failed.mappings[2] = {42, "loop.wav"};
        assert(symlink("loop.wav", "sfx/loop.wav") == 0);
        assert(config.purgeMissingSoundMappings(&failed) == RET_ERR);
        assert(failed.mappingCount == 3);
        assert(config.readMidiMapFile().mappingCount == 1);
        assert(unlink("sfx/loop.wav") == 0);

        MidiMapData stale = config.readMidiMapFile();
        stale.mappingCount = 2;
        stale.mappings[1] = {42, "deleted-outside-app.wav"};
        assert(config.writeMidiMapFile(&stale) == RET_OK);
        midi.samplerSelectedValid = 1;
        strcpy(midi.samplerSelectedSfx, "keep.wav");
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, response) == 0);
        assert(handleSoundboardReload(&http, response[0], "POST", "/api/soundboard/reload") == 0);
        memset(reply, 0, sizeof(reply));
        assert(read(response[1], reply, sizeof(reply) - 1) > 0);
        assert(strstr(reply, "200 OK"));
        assert(config.readMidiMapFile().mappingCount == 1);
        assert(midi.samplerSelectedValid == 1);
        expectLights(leds[0], 0, 15);
        close(response[0]);
        close(response[1]);

        close(leds[0]);
        midi.disconnect();

        auto pluginRequest = [&](const char *method, const char *path, const std::string &body) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            std::thread request([&]() {
                int result;
                if (!strncmp(path, "/api/plugins", 12))
                    result = handlePlugins(&http, sockets[0], method, path, body.data(), body.size());
                else if (!strcmp(path, "/api/effect/create"))
                    result = handleEffectCreate(&http, sockets[0], method, path, body.data(), body.size());
                else if (!strcmp(path, "/api/effect/set"))
                    result = handleEffectSet(&http, sockets[0], method, path, body.data(), body.size());
                else if (!strcmp(path, "/api/effect/midi_hook"))
                    result = handleEffectMidiHook(&http, sockets[0], method, body.data(), body.size());
                else if (!strcmp(path, "/api/effect/delete"))
                    result = handleEffectDelete(&http, sockets[0], method, path, body.data(), body.size());
                else if (!strncmp(path, "/api/effect/apo?", 16))
                    result = handleEffectApo(&http, sockets[0], method, body.data(), body.size(), path + 16);
                else if (!strcmp(path, "/api/midi/sampler_instrument"))
                    result = handleMidiSamplerInstrument(&http, sockets[0], method, body.data(), body.size());
                else if (!strcmp(path, "/api/midi/sampler_mode"))
                    result = handleMidiSamplerMode(&http, sockets[0], method);
                else result = handleEffects(&http, sockets[0], method, path);
                assert(result == 0);
                assert(shutdown(sockets[0], SHUT_WR) == 0);
            });
            std::string response;
            char chunk[4096];
            ssize_t got;
            while ((got = read(sockets[1], chunk, sizeof(chunk))) > 0) response.append(chunk, got);
            assert(got == 0);
            request.join();
            close(sockets[0]);
            close(sockets[1]);
            return response;
        };
        const auto savedBeforeBuiltinCount = config.readMidiMapFile().effectStateCount;
        {
            const auto created = pluginRequest("POST", "/api/effect/create", "type=looper");
            assert(created.find("200 OK") != std::string::npos);
            const auto idStart = created.find("\"id\":\"");
            assert(idStart != std::string::npos);
            const std::string id = created.substr(idStart + 6, created.find('"', idStart + 6) - idStart - 6);
            audiox::effects::SlotParams looper{};
            assert(audio.getEffectParams(id.c_str(), &looper) == RET_OK);
            assert(looper.type == audiox::effects::EFFECT_LOOPER && !looper.pluginHost);
            assert(looper.midiHook == audiox::effects::MIDI_HOOK_CONTROLLER);
            const auto metadata = pluginRequest("GET", "/api/effects", "");
            assert(metadata.find("\"type\":\"looper\"") != std::string::npos);
            assert(metadata.find("\"midi_hook\":3") != std::string::npos);
            assert(pluginRequest("POST", "/api/midi/sampler_instrument", "id=" + id).find("409 Conflict") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/midi_hook", "id=" + id + "&hook=1").find("409 Conflict") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/set", "id=" + id + "&param=pedal_note&value=72").find("200 OK") != std::string::npos);
            auto legacy = std::make_unique<MidiMapData>(config.readMidiMapFile());
            for (uint32_t index = 0; index < legacy->effectStateCount; ++index) {
                auto &state = legacy->effectStates[index];
                if (id != state.effectId) continue;
                strcpy(state.type, "plugin_looper");
                state.midiHook = audiox::effects::MIDI_HOOK_INSTRUMENT;
                state.hasMidiHook = 1;
            }
            assert(config.writeMidiMapFile(legacy.get()) == RET_OK);
            audio.loadEffectsFromConfig();
            assert(audio.getEffectParams(id.c_str(), &looper) == RET_OK && looper.values[3] == 72 &&
                looper.type == audiox::effects::EFFECT_LOOPER &&
                looper.midiHook == audiox::effects::MIDI_HOOK_CONTROLLER);
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + id).find("200 OK") != std::string::npos);
        }
        for (const char *type : {"pitch", "compressor", "limiter", "eq", "multiband", "noise_reduction",
                                 "advanced_eq", "bass_enhancer", "crossfeed", "maximizer",
                                 "delay", "harp", "piano"}) {
            const auto created = pluginRequest("POST", "/api/effect/create", std::string("type=") + type);
            assert(created.find("200 OK") != std::string::npos);
            saved = config.readMidiMapFile();
            assert(saved.effectStateCount == savedBeforeBuiltinCount + 1);
            const auto &definition = saved.effectStates[saved.effectStateCount - 1];
            assert(!strcmp(definition.type, type));
            const std::string effectId = definition.effectId;
            const auto *spec = audiox::effects::effectTypeSpecFor(audiox::effects::effectTypeFromString(type));
            for (uint8_t index = 0; index < spec->paramCount; ++index) {
                const auto &param = spec->params[index];
                const float value = param.minValue + (param.maxValue - param.minValue) * .25f;
                assert(pluginRequest("POST", "/api/effect/set", "id=" + effectId +
                    "&param=" + param.name + "&value=" + std::to_string(value)).find("200 OK") != std::string::npos);
            }
            audio.loadEffectsFromConfig();
            audiox::effects::SlotParams restored{};
            assert(audio.getEffectParams(effectId.c_str(), &restored) == RET_OK);
            assert(restored.type == spec->type && restored.enabled);
            const auto metadata = pluginRequest("GET", "/api/effects", "");
            assert(metadata.find(std::string("\"type\":\"") + type + "\"") != std::string::npos);
            const char *label = !strcmp(type, "pitch") ? "Pitch Shift" : !strcmp(type, "compressor") ? "Compressor" :
                !strcmp(type, "limiter") ? "Limiter" : !strcmp(type, "eq") ? "Parametric EQ" :
                !strcmp(type, "multiband") ? "Multiband Compressor" :
                !strcmp(type, "advanced_eq") ? "Advanced EQ" : !strcmp(type, "bass_enhancer") ? "Bass Enhancer" :
                !strcmp(type, "crossfeed") ? "Crossfeed" : !strcmp(type, "maximizer") ? "Maximizer" :
                !strcmp(type, "delay") ? "Delay" : !strcmp(type, "harp") ? "Harp Synth" :
                !strcmp(type, "piano") ? "Piano Synth" : "Noise Reduction";
            assert(metadata.find(std::string("\"name\":\"") + label + " " + effectId.substr(3) +
                                  "\"") != std::string::npos);
            for (uint8_t index = 0; index < spec->paramCount; ++index) {
                const auto &param = spec->params[index];
                const float value = param.minValue + (param.maxValue - param.minValue) * .25f;
                assert(fabsf(restored.values[index] -
                    (audiox::effects::isIntegerEffectParam(spec->type, index) ? roundf(value) : value)) < 1e-4f);
                assert(metadata.find(std::string("\"name\":\"") + param.name + "\"") != std::string::npos);
                assert(audio.setEffectParamNormalized(effectId.c_str(), param.name, 1) == RET_OK);
                audiox::effects::SlotParams midiControlled{};
                assert(audio.getEffectParams(effectId.c_str(), &midiControlled) == RET_OK);
                assert(midiControlled.values[index] == param.maxValue);
            }
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + effectId).find("200 OK") != std::string::npos);
            assert(config.readMidiMapFile().effectStateCount == savedBeforeBuiltinCount);
        }
        puts("New builtin HTTP creation, parameter metadata, full parameter persistence/reload and deletion tests passed");
        {
            const auto bytes = soundfont_test::font();
            FILE *upload = tmpfile();
            assert(upload && fwrite(bytes.data(), 1, bytes.size(), upload) == bytes.size());
            assert(fflush(upload) == 0);
            std::string error;
            assert(audiox::effects::installSoundFont(fileno(upload), "HTTP Test.sf2", error));
            assert(fclose(upload) == 0);
            assert(pluginRequest("POST", "/api/effect/create", "type=soundfont").find("200 OK") != std::string::npos);
            saved = config.readMidiMapFile();
            const std::string effectId = saved.effectStates[saved.effectStateCount - 1].effectId;
            const std::string selection = "id=" + effectId + "&soundfont_hex=" + scriptHexEncode("HTTP Test.sf2") +
                "&param=preset&value=1";
            assert(pluginRequest("POST", "/api/effect/set", selection).find("200 OK") != std::string::npos);
            const auto metadata = pluginRequest("GET", "/api/effects", "");
            assert(metadata.find("\"soundfont\":\"HTTP Test.sf2\",\"soundfont_loaded\":true") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/set", "id=" + effectId + "&param=preset&value=2")
                .find("400 Bad Request") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/set", "id=" + effectId + "&soundfont_hex=zz")
                .find("400 Bad Request") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/set", "id=" + effectId + "&soundfont_hex=" +
                scriptHexEncode("Missing.sf2")).find("422 Unprocessable Entity") != std::string::npos);
            audio.loadEffectsFromConfig();
            audiox::effects::SlotParams restored{};
            assert(audio.getEffectParams(effectId.c_str(), &restored) == RET_OK);
            assert(restored.soundfontState && !strcmp(restored.soundfont, "HTTP Test.sf2") && restored.values[1] == 1);
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + effectId).find("200 OK") != std::string::npos);
            assert(unlink("soundfonts/HTTP Test.sf2") == 0);
            assert(rmdir("soundfonts") == 0);
        }
        {
            const auto created = pluginRequest("POST", "/api/effect/create", "type=advanced_eq");
            const size_t idAt = created.find("\"id\":\"") + 6;
            const std::string effectId = created.substr(idAt, created.find('"', idAt) - idAt);
            const std::string apoPath = "/api/effect/apo?id=" + effectId;
            const auto imported = pluginRequest("POST", apoPath.c_str(),
                "Preamp: -4.5 dB\nFilter 1: ON LSC Fc 105 Hz Gain 5 dB Q 0.7\n"
                "Filter 2: ON PK Fc 3000 Hz Gain -2,5 dB Q 2\nDelay: 3 ms\n");
            assert(imported.find("200 OK") != std::string::npos);
            assert(imported.find("\"bands\":2") != std::string::npos);
            assert(imported.find("Delay") != std::string::npos);
            audio.loadEffectsFromConfig();
            audiox::effects::SlotParams restored{};
            assert(audio.getEffectParams(effectId.c_str(), &restored) == RET_OK);
            assert(restored.values[0] == -4.5f && restored.values[1] == 2);
            assert(restored.values[2] == audiox::effects::AEQ_LOW_SHELF && restored.values[3] == 105);
            assert(restored.values[6] == audiox::effects::AEQ_PEAK && restored.values[8] == -2.5f);
            const auto exported = pluginRequest("GET", apoPath.c_str(), "");
            assert(exported.find("Preamp: -4.5 dB") != std::string::npos);
            assert(exported.find("Filter 2: ON PK Fc 3000 Hz Gain -2.5 dB Q 2") != std::string::npos);
            assert(pluginRequest("POST", apoPath.c_str(), "Device: all\n").find("422") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/create", "type=gain").find("200 OK") != std::string::npos);
            saved = config.readMidiMapFile();
            const std::string gainPath = std::string("/api/effect/apo?id=") +
                saved.effectStates[saved.effectStateCount - 1].effectId;
            assert(pluginRequest("GET", gainPath.c_str(), "").find("409 Conflict") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + gainPath.substr(19)).find("200 OK") !=
                   std::string::npos);
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + effectId).find("200 OK") != std::string::npos);
        }
        puts("Advanced EQ Equalizer APO import/export endpoint tests passed");
        const auto emptyCatalog = pluginRequest("GET", "/api/plugins", "");
        if (emptyCatalog.find("\"plugins\":[]") == std::string::npos) fprintf(stderr, "%s\n", emptyCatalog.c_str());
        assert(emptyCatalog.find("\"plugins\":[]") != std::string::npos);
        assert(pluginRequest("PUT", "/api/plugins/install", "invalid").find("400 Bad Request") != std::string::npos);
        assert(pluginRequest("POST", "/api/plugins/remove", "id=../../config").find("400 Bad Request") != std::string::npos);
        assert(pluginRequest("GET", "/api/plugins/plugin_gain/assets/../midi_map.txt", "").find("404 Not Found") != std::string::npos);
        assert(pluginRequest("POST", "/api/effect/create", "type=plugin_missing").find("400 Bad Request") != std::string::npos);
        if (const char *fixture = getenv("AUDIOX_TEST_PLUGIN_PACKAGE")) {
            assert(chmod(".", 0755) == 0);
            std::ifstream input(fixture, std::ios::binary);
            assert(input);
            std::string packageBytes(std::istreambuf_iterator<char>(input), {});
            audiox::plugin::Package package;
            std::string error;
            assert(audiox::plugin::parsePackage(reinterpret_cast<const uint8_t *>(packageBytes.data()),
                packageBytes.size(), package, error));
            const std::string id = package.metadata.id;
            auto savedBefore = config.readMidiMapFile();
            char displayName[64]{};
            midiEffectDisplayName(savedBefore, "fx_99", "plugin_not_installed",
                                  displayName, sizeof(displayName));
            assert(!strcmp(displayName, "plugin_not_installed 99"));
            auto softclipMetadata = package.metadata;
            strcpy(softclipMetadata.id, "plugin_softclip");
            strcpy(softclipMetadata.name, "Example Soft Clip");
            assert(audiox::plugin::registerPackage(softclipMetadata, error));
            midiEffectDisplayName(savedBefore, "fx_99", "plugin_softclip",
                                  displayName, sizeof(displayName));
            assert(!strcmp(displayName, "Example Soft Clip 99"));
            auto typed = softclipMetadata;
            strcpy(typed.id, "plugin_typed");
            typed.paramCount = 3;
            for (unsigned p = 0; p < typed.paramCount; ++p) {
                auto& parameter = typed.params[p];
                snprintf(parameter.name, sizeof(parameter.name), "p%u", p);
                strcpy(parameter.label, "Typed");
                strcpy(parameter.type, p == 0 ? "integer" : p == 1 ? "boolean" : "enum");
                parameter.min = 0;
                parameter.max = p == 0 ? 10 : p == 1 ? 1 : 2;
                parameter.defaultValue = 0;
                parameter.step = 1;
            }
            strcpy(typed.params[2].options, "A~B~C");
            assert(audiox::plugin::registerPackage(typed, error));
            audiox::effects::SlotParams typedSlot{};
            typedSlot.type = audiox::plugin::findType(typed.id);
            for (unsigned p = 0; p < 3; ++p) {
                assert(audiox::effects::setSlotParamValue(&typedSlot, typed.params[p].name, 0.6f) == RET_OK);
                assert(typedSlot.values[p] == 1);
                assert(audiox::effects::setSlotParamNormalized(&typedSlot, typed.params[p].name, 0.6f) == RET_OK);
                assert(typedSlot.values[p] == roundf(typed.params[p].max * 0.6f));
            }
            typedSlot.values[2] = 1.6f;
            audiox::effects::clampSlotParams(&typedSlot);
            assert(typedSlot.values[2] == 2);
            auto namedPlugin = std::make_unique<MidiMapData>();
            namedPlugin->effectStateCount = 1;
            strcpy(namedPlugin->effectStates[0].effectId, "fx_99");
            strcpy(namedPlugin->effectStates[0].name, "Custom clip");
            midiEffectDisplayName(*namedPlugin, "fx_99", "plugin_softclip",
                                  displayName, sizeof(displayName));
            assert(!strcmp(displayName, "Custom clip"));
            auto withMissing = savedBefore;
            auto &missing = withMissing.effectStates[withMissing.effectStateCount++];
            missing = {};
            strcpy(missing.effectId, "fx_1234");
            strcpy(missing.type, id.c_str());
            missing.enabled = 1;
            auto &stored = withMissing.effectParams[withMissing.effectParamCount++];
            stored = {};
            strcpy(stored.effectId, missing.effectId);
            strcpy(stored.param, package.metadata.params[0].name);
            stored.value = 1.6f;
            audiox::effects::SlotParams unavailable{};
            unavailable.enabled = 1;
            unavailable.type = audiox::plugin::reserveType(id.c_str());
            upsertEffectStateFromRuntime(&withMissing, missing.effectId, unavailable);
            assert(withMissing.effectParamCount == savedBefore.effectParamCount + 1);
            assert(config.writeMidiMapFile(&withMissing) == RET_OK);
            audio.effectStates[missing.effectId] = unavailable;
            assert(pluginRequest("PUT", "/api/plugins/install", packageBytes).find("200 OK") != std::string::npos);
            assert(audiox::plugin::available(audiox::plugin::findType(id.c_str())));
            assert(pluginRequest("PUT", "/api/plugins/install", packageBytes).find("409 Conflict") != std::string::npos);
            assert(audiox::plugin::available(audiox::plugin::findType(id.c_str())));
            assert(pluginRequest("GET", "/api/plugins", "").find(id) != std::string::npos);
            const auto catalogResponse = pluginRequest("GET", "/api/plugins", "");
            assert(catalogResponse.find("\"description\":\"" +
                audiox::json::escape(package.metadata.params[0].description) + "\"") != std::string::npos);
            assert(catalogResponse.find("\"type\":\"float\"") != std::string::npos);
            assert(pluginRequest("POST", "/api/plugins/reload", "id=" + id).find("200 OK") != std::string::npos);
            audiox::effects::SlotParams restored{};
            assert(audio.getEffectParams("fx_1234", &restored) == RET_OK);
            assert(restored.pluginHost && restored.values[0] == 1.6f);
            assert(pluginRequest("POST", "/api/effect/delete", "id=fx_1234").find("200 OK") != std::string::npos);
            const std::string ui = pluginRequest("GET", ("/api/plugins/" + id + "/assets/index.html").c_str(), "");
            assert(ui.find("X-Frame-Options: SAMEORIGIN\r\n") != std::string::npos);
            assert(ui.find("X-Frame-Options: DENY") == std::string::npos);
            assert(ui.find("frame-ancestors 'self'") != std::string::npos);
            assert(ui.find("sandbox allow-scripts") != std::string::npos);
            assert(ui.find("connect-src 'none'") != std::string::npos);
            const std::string created = pluginRequest("POST", "/api/effect/create", "type=" + id);
            assert(created.find("200 OK") != std::string::npos);
            const auto persisted = config.readMidiMapFile();
            const auto &effect = persisted.effectStates[persisted.effectStateCount - 1];
            assert(!strcmp(effect.type, id.c_str()));
            const std::string effectId = effect.effectId;
            const auto effectsResponse = pluginRequest("GET", "/api/effects", "");
            assert(effectsResponse.find("\"plugin_status\":\"ready\"") != std::string::npos);
            {
                std::lock_guard<std::mutex> lock(audio.effectsMutex);
                auto &runtime = audio.pluginRuntimeStates[effectId];
                runtime.revision = audio.effectStates.at(effectId).pluginHost->revision();
                runtime.status = audiox::plugin::PluginHost::Status::Fault;
                strcpy(runtime.error, "plugin create failed");
            }
            const auto failedPlugin = pluginRequest("GET", "/api/effects", "");
            assert(failedPlugin.find("\"plugin_status\":\"fault\"") != std::string::npos);
            assert(failedPlugin.find("\"plugin_error\":\"plugin create failed\"") != std::string::npos);
            {
                std::lock_guard<std::mutex> lock(audio.effectsMutex);
                ++audio.pluginRuntimeStates[effectId].revision;
            }
            assert(pluginRequest("GET", "/api/effects", "").find("\"plugin_status\":\"ready\"") != std::string::npos);
            {
                std::lock_guard<std::mutex> lock(audio.effectsMutex);
                audio.pluginRuntimeStates.erase(effectId);
            }
            const std::string expectedName = std::string(package.metadata.name) + " " + effectId.substr(3);
            assert(effectsResponse.find("\"name\":\"" + expectedName + "\"") != std::string::npos);
            assert(effectsResponse.find("\"description\":\"" +
                audiox::json::escape(package.metadata.params[0].description) + "\"") != std::string::npos);
            assert(pluginRequest("POST", "/api/plugins/remove", "id=" + id).find("409 Conflict") != std::string::npos);
            if (package.metadata.paramCount) {
                const auto &parameter = package.metadata.params[0];
                if (parameter.min <= 0.00002f && parameter.max >= 0.00002f) {
                    const auto tinyUpdate = pluginRequest("POST", "/api/effect/set",
                        "id=" + effectId + "&param=" + parameter.name + "&value=0.00002");
                    char expected[96]{};
                    snprintf(expected, sizeof(expected), "\"%s\":%.9g", parameter.name, double(0.00002f));
                    assert(tinyUpdate.find("200 OK") != std::string::npos);
                    assert(tinyUpdate.find(expected) != std::string::npos);
                    assert(pluginRequest("GET", "/api/effects", "").find(expected) != std::string::npos);
                }
                assert(pluginRequest("POST", "/api/effect/set",
                    "id=" + effectId + "&param=" + parameter.name + "&value=" +
                    std::to_string(parameter.max)).find("200 OK") != std::string::npos);
                audiox::effects::SlotParams params{};
                assert(audio.getEffectParams(effectId.c_str(), &params) == RET_OK);
                float value = 0;
                assert(audiox::effects::getSlotParamValue(params, parameter.name, &value) == RET_OK);
                assert(value == parameter.max);
            }
            assert(pluginRequest("POST", "/api/plugins/reload", "id=" + id).find("200 OK") != std::string::npos);
            assert(pluginRequest("POST", "/api/effect/delete", "id=" + effectId).find("200 OK") != std::string::npos);
            audio.pollPlugins();
            assert(pluginRequest("POST", "/api/plugins/remove", "id=" + id).find("200 OK") != std::string::npos);
            assert(!audiox::plugin::available(audiox::plugin::findType(id.c_str())));
            audiox::plugin::PackageMetadata wide{};
            strcpy(wide.id, "plugin_wide");
            strcpy(wide.name, "Wide metadata");
            strcpy(wide.version, "1");
            wide.paramCount = 32;
            for (unsigned i = 0; i < wide.paramCount; ++i) {
                auto &parameter = wide.params[i];
                snprintf(parameter.name, sizeof(parameter.name), "p%u", i);
                memset(parameter.label, '"', sizeof(parameter.label) - 1);
                parameter.min = -std::numeric_limits<float>::max();
                parameter.max = parameter.defaultValue = std::numeric_limits<float>::max();
            }
            assert(audiox::plugin::registerPackage(wide, error));
            auto wideSaved = std::make_unique<MidiMapData>(savedBefore);
            audiox::effects::SlotParams wideSlot{};
            wideSlot.type = audiox::plugin::findType(wide.id);
            audiox::effects::setSlotDefaultsForType(&wideSlot, wideSlot.type);
            assert(audiox::effects::setSlotParamValue(&wideSlot, "p31", 0.123f) == RET_OK);
            upsertEffectStateFromRuntime(wideSaved.get(), "fx_4000", wideSlot);
            assert(config.writeMidiMapFile(wideSaved.get()) == RET_OK);
            auto wideReloaded = std::make_unique<MidiMapData>(config.readMidiMapFile());
            bool foundLast = false;
            for (unsigned i = 0; i < wideReloaded->effectParamCount; ++i) {
                const auto& p = wideReloaded->effectParams[i];
                if (!strcmp(p.effectId, "fx_4000") && !strcmp(p.param, "p31")) {
                    assert(fabsf(p.value - 0.123f) < 0.000001f);
                    foundLast = true;
                }
            }
            assert(foundLast);
            assert(config.writeMidiMapFile(&savedBefore) == RET_OK);
            for (unsigned i = 0; i < 24; ++i) {
                auto &effect = audio.effectStates["fx_" + std::to_string(2000 + i)];
                effect.enabled = 1;
                effect.type = audiox::plugin::findType(wide.id);
                audiox::effects::setSlotDefaultsForType(&effect, effect.type);
            }
            const auto fullResponse = pluginRequest("GET", "/api/effects", "");
            assert(fullResponse.find("200 OK") != std::string::npos);
            assert(fullResponse.size() > 49152);
            assert(fullResponse.find("\"id\":\"fx_2023\"") != std::string::npos);
            assert(fullResponse.substr(fullResponse.size() - 3) == "]}\n");
            for (unsigned i = 0; i < 24; ++i)
                audio.effectStates.erase("fx_" + std::to_string(2000 + i));
            audiox::plugin::PackageMetadata precise{};
            strcpy(precise.id, "plugin_precise");
            strcpy(precise.name, "Precise metadata");
            strcpy(precise.version, "1");
            precise.paramCount = 1;
            auto &parameter = precise.params[0];
            strcpy(parameter.name, "constructor");
            strcpy(parameter.label, "Small amount");
            parameter.min = 0.000001f;
            parameter.max = 0.00003f;
            parameter.defaultValue = 0.00002f;
            assert(audiox::plugin::registerPackage(precise, error));
            auto &preciseEffect = audio.effectStates["fx_3000"];
            preciseEffect.type = audiox::plugin::findType(precise.id);
            audiox::effects::setSlotDefaultsForType(&preciseEffect, preciseEffect.type);
            const auto preciseResponse = pluginRequest("GET", "/api/effects", "");
            char expectedBounds[160]{};
            snprintf(expectedBounds, sizeof(expectedBounds), "\"min\":%.9g,\"max\":%.9g,\"default\":%.9g",
                     double(parameter.min), double(parameter.max), double(parameter.defaultValue));
            assert(preciseResponse.find(expectedBounds) != std::string::npos);
            audio.effectStates.erase("fx_3000");
            if (const char *hangModule = getenv("AUDIOX_TEST_PLUGIN_HANG_MODULE")) {
                std::ifstream library(hangModule, std::ios::binary);
                assert(library);
                const std::vector<uint8_t> module(std::istreambuf_iterator<char>(library), {});
                for (auto &entry : package.entries)
                    if (entry.kind == audiox::plugin::Module) entry.data = module;
                std::vector<uint8_t> hanging;
                assert(audiox::plugin::buildPackage(package.entries, hanging, error));
                assert(pluginRequest("PUT", "/api/plugins/install",
                    std::string(hanging.begin(), hanging.end())).find("200 OK") != std::string::npos);
                // The application's host is metadata-only, even for code whose create hangs.
                char createdId[64]{};
                const auto started = std::chrono::steady_clock::now();
                assert(audio.createEffect(id.c_str(), createdId, sizeof(createdId)) == RET_OK);
                assert(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
                assert(audio.deleteEffect(createdId) == RET_OK);
                audio.pollPlugins();
                assert(pluginRequest("POST", "/api/plugins/remove", "id=" + id).find("200 OK") != std::string::npos);
            }
            assert(config.writeMidiMapFile(&savedBefore) == RET_OK);
            assert(unlink("plugins/.lock") == 0);
            assert(rmdir("plugins") == 0);
            assert(chmod(".", 0700) == 0);
        }

        auto chordRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleMidiChords(&http, sockets[0], method, body, strlen(body)) == 0);
            char text[4096]{};
            assert(read(sockets[1], text, sizeof(text) - 1) > 0);
            if (!strstr(text, expected)) fprintf(stderr, "Expected %s; response: %s\n", expected, text);
            assert(strstr(text, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        chordRequest("GET", "", "\"chords\":[]");
        auto noMacros = config.readMidiMapFile();
        {
            std::ofstream legacy("config/scripts.txt", std::ios::app);
            legacy << "key_chord=3,50,ALT+TAB\n";
            legacy.close();
            assert(legacy);
        }
        auto legacyMacro = config.readMidiMapFile();
        assert(legacyMacro.chordCount == 1 && legacyMacro.chords[0].channel == 3);
        assert(legacyMacro.chords[0].id > 0 && !strcmp(legacyMacro.chords[0].name, "MIDI 3:50"));
        assert(legacyMacro.chords[0].midiEnabled);
        assert(config.writeMidiMapFile(&legacyMacro) == RET_OK);
        assert(config.readMidiMapFile().chords[0].id == legacyMacro.chords[0].id);
        assert(readMidiConfig().find("automation=") == std::string::npos);
        assert(readScriptsConfig().find("automation=") != std::string::npos);
        assert(!legacyMacro.chords[0].idleVelocity && !legacyMacro.chords[0].pressedVelocity);
        assert(legacyMacro.chords[0].hookMode && !legacyMacro.chords[0].keys[0]);
        assert(strstr(legacyMacro.chords[0].script, "tap(\"ALT+TAB\")"));
        assert(legacyMacro.chords[0].eventMask == 129);
        {
            std::ofstream malformed("config/scripts.txt", std::ios::app);
            malformed << "key_macro=1,61,1,2,BAD\"KEY," << scriptHexEncode("tap(\"A\")") << "\n";
            malformed.close();
            assert(malformed);
        }
        assert(config.readMidiMapFile().chordCount == 1);
        assert(config.writeMidiMapFile(&noMacros) == RET_OK);
        {
            std::ofstream legacy("config/scripts.txt", std::ios::app);
            legacy << "key_macro=1,61,3,7,-," << scriptHexEncode("return -- trailing comment") << "\n";
            legacy << "automation=900,1,2,63,4,8," << scriptHexEncode("Imported") << ",-,"
                   << scriptHexEncode("state.value=event.type") << "\n";
            legacy << "automation_events=900,126\nautomation_config_write=900,1\n";
            legacy.close();
            const auto originalText = readScriptsConfig();
            auto imported = std::make_unique<MidiMapData>(config.readMidiMapFile());
            assert(imported->chordCount == 2);
            assert(imported->chords[0].hookMode && imported->chords[0].eventMask == 129);
            assert(imported->chords[0].idleVelocity == 3 && imported->chords[0].pressedVelocity == 7);
            assert(!imported->chords[0].configWriteAllowed);
            assert(imported->chords[1].id == 900 && imported->chords[1].eventMask == 254);
            assert(imported->chords[1].configWriteAllowed && imported->chords[1].hookMode);
            assert(readScriptsConfig() == originalText);
            assert(config.writeMidiMapFile(imported.get()) == RET_OK);
            auto reread = std::make_unique<MidiMapData>(config.readMidiMapFile());
            assert(scriptMacroEqual(imported->chords[0], reread->chords[0]));
            assert(scriptMacroEqual(imported->chords[1], reread->chords[1]));
        }
        assert(config.writeMidiMapFile(&noMacros) == RET_OK);
        chordRequest("POST", "channel=0&note=62&keys=CTRL+SHIFT+F13", "200 OK");
        assert(config.readMidiMapFile().chordCount == 1);
        chordRequest("POST", "channel=16&note=62&keys=CTRL+A", "400 Bad Request");
        chordRequest("POST", "channel=0&note=62&keys=CTRL+", "400 Bad Request");
        chordRequest("POST", "channel=0&note=62&keys=CTRL+F14", "200 OK");
        assert(config.readMidiMapFile().chordCount == 1);
        const std::string scriptTail = "\ntap(\"A\")";
        const std::string maxScript = "--" +
            std::string(SCRIPT_MAX - 1 - 2 - scriptTail.size(), 'x') + scriptTail;
        std::string longRequest = "channel=0&note=62&keys=&script_hex=" + scriptHexEncode(maxScript.c_str());
        chordRequest("POST", longRequest.c_str(), "200 OK");
        assert(strstr(config.readMidiMapFile().chords[0].script, maxScript.c_str()));
        std::string tooLong = maxScript + "\n";
        longRequest = "channel=0&note=62&keys=&script_hex=" + scriptHexEncode(tooLong.c_str());
        chordRequest("POST", longRequest.c_str(), "400 Bad Request");
        assert(strstr(config.readMidiMapFile().chords[0].script, maxScript.c_str()));
        chordRequest("POST", "channel=0&note=62&keys=CTRL+F14", "200 OK");
        chordRequest("GET", "", scriptHexEncode("tap(\"CTRL+F14\")").c_str());
        chordRequest("PUT", "", "405 Method Not Allowed");
        ConfigData usbConfig = config.readConfigFile();
        assert(!usbConfig.midiPassthrough && !usbConfig.keyboardMacros);
        assert(midi.setPassthroughOnly(true) == RET_ERR && !midi.passthroughOnly);
        usbConfig.midiPassthrough = 1;
        usbConfig.keyboardMacros = 1;
        assert(config.writeConfigFile(&usbConfig) == RET_OK);
        assert(config.readConfigFile().midiPassthrough == 1 && config.readConfigFile().keyboardMacros == 1);
        assert(config.readConfigFile().schemaVersion == CONFIG_SCHEMA_VERSION);
        {
            std::ifstream savedConfig("config/config.txt");
            assert(savedConfig);
            std::string firstLine;
            assert(std::getline(savedConfig, firstLine));
            assert(firstLine == "config_version=1");
        }
        assert(!config.readMidiMapFile().samplerKeyboardEnabled);
        assert(mkdir("config/config.txt.tmp", 0755) == 0);
        ConfigData failedUsbConfig = usbConfig;
        failedUsbConfig.midiPassthrough = 2;
        assert(config.writeConfigFile(&failedUsbConfig) == RET_ERR);
        assert(config.readConfigFile().midiPassthrough == 1);
        assert(rmdir("config/config.txt.tmp") == 0);

        auto updateNoticeRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleUpdateNotifications(&http, sockets[0], method, body, strlen(body)) == 0);
            char reply[1024] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        assert(!config.readConfigFile().updateNotificationsOff);
        updateNoticeRequest("GET", "", "{\"enabled\":true}");
        updateNoticeRequest("POST", "enabled=0", "{\"enabled\":false}");
        assert(config.readConfigFile().updateNotificationsOff == 1);
        assert(config.readConfigFile().midiPassthrough == 1);
        updateNoticeRequest("GET", "", "{\"enabled\":false}");
        updateNoticeRequest("POST", "enabled=maybe", "400 Bad Request");
        updateNoticeRequest("DELETE", "", "405 Method Not Allowed");
        {
            std::ifstream savedConfig("config/config.txt");
            std::string text((std::istreambuf_iterator<char>(savedConfig)), std::istreambuf_iterator<char>());
            assert(text.find("\nupdate_notifications=0\n") != std::string::npos);
        }
        updateNoticeRequest("POST", "enabled=1", "{\"enabled\":true}");
        assert(!config.readConfigFile().updateNotificationsOff);

        auto hatRequest = [&](const char *method, const char *body, const char *expected,
                              const char *path = "/api/system/hat") {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            int rc;
            if (!strcmp(path, "/api/system/hat/recheck"))
                rc = handleHatRecheck(&http, sockets[0], method);
            else if (!strcmp(path, "/api/system/hat/fan"))
                rc = handleHatFanConfig(&http, sockets[0], method, body, strlen(body));
            else
                rc = handleHatConfirmation(&http, sockets[0], method, body, strlen(body));
            assert(rc == 0);
            char reply[1024] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        assert(!config.readConfigFile().hatV1Confirmed);
        hatRequest("POST", "", "409 Conflict", "/api/system/hat/recheck");
        app.hatDetection = HatDetection::Absent;
        hatRequest("GET", "", "405 Method Not Allowed", "/api/system/hat/recheck");
        hatRequest("POST", "", "202 Accepted", "/api/system/hat/recheck");
        assert(app.hatRecheckRequested.exchange(false));
        hatRequest("POST", "confirmed=1", "409 Conflict");
        app.hatDetection = HatDetection::Detected;
        hatRequest("POST", "confirmed=maybe", "400 Bad Request");
        hatRequest("POST", "confirmed=1", "{\"confirmed\":true}");
        assert(config.readConfigFile().hatV1Confirmed && app.hatConfirmed.load());
        {
            ConfigStore restartedConfig(&app);
            assert(restartedConfig.readConfigFile().hatV1Confirmed);
        }
        app.config = &config;
        hatRequest("POST", "confirmed=0", "{\"confirmed\":false}");
        assert(!config.readConfigFile().hatV1Confirmed && !app.hatConfirmed.load());
        app.hatDetection = HatDetection::Unsupported;
        hatRequest("GET", "", "409 Conflict", "/api/system/hat/fan");

        const char *fanForm = "enabled=1&temperature0=48&temperature1=57&temperature2=66&temperature3=75"
                              "&speed0=75&speed1=125&speed2=175&speed3=255&hysteresis=5";
        ConfigData fanConfig = config.readConfigFile();
        assert(!readFanCurveForm(fanForm, strlen(fanForm), fanConfig.hatFanCurve));
        assert(config.writeConfigFile(&fanConfig) == RET_OK);
        {
            ConfigStore restartedConfig(&app);
            const auto savedFan = restartedConfig.readConfigFile().hatFanCurve;
            assert(savedFan.enabled && savedFan.valid() && savedFan.temperatures[0] == 48 &&
                   savedFan.speeds[3] == 255);
        }
        app.config = &config;

        auto updateChannelRequest = [&](const char *method, const char *body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleUpdateChannel(&http, sockets[0], method, body, strlen(body)) == 0);
            char reply[1024] = {};
            assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
            assert(strstr(reply, expected));
            close(sockets[0]);
            close(sockets[1]);
        };
        ConfigData defaultChannel{};
        assert(config.writeConfigFile(&defaultChannel) == RET_OK);
#if defined(AUDIOX_VERSION_STRING)
        const bool nightlyBuild = strstr(AUDIOX_VERSION_STRING, "-nightly") || strstr(AUDIOX_VERSION_STRING, ".nightly");
#else
        const bool nightlyBuild = false;
#endif
        assert(config.readConfigFile().updateChannel ==
               (nightlyBuild ? UPDATE_CHANNEL_NIGHTLY : UPDATE_CHANNEL_STABLE));
        assert(config.writeConfigFile(&usbConfig) == RET_OK);
        updateChannelRequest("POST", "channel=nightly", "{\"channel\":\"nightly\"}");
        assert(config.readConfigFile().updateChannel == UPDATE_CHANNEL_NIGHTLY);
        assert(config.readConfigFile().midiPassthrough == 1);
        updateChannelRequest("GET", "", "{\"channel\":\"nightly\"}");
        updateNoticeRequest("POST", "enabled=0", "{\"enabled\":false}");
        updateChannelRequest("GET", "", "{\"channel\":\"nightly\"}");
        updateChannelRequest("POST", "channel=invalid", "400 Bad Request");
        updateChannelRequest("POST", "", "400 Bad Request");
        updateChannelRequest("DELETE", "", "405 Method Not Allowed");
        assert(mkdir("config/config.txt.tmp", 0755) == 0);
        updateChannelRequest("POST", "channel=stable", "500 Internal Server Error");
        assert(rmdir("config/config.txt.tmp") == 0);
        updateChannelRequest("GET", "", "{\"channel\":\"nightly\"}");
        {
            std::ifstream savedConfig("config/config.txt");
            std::string text((std::istreambuf_iterator<char>(savedConfig)), std::istreambuf_iterator<char>());
            assert(text.find("\nupdate_channel=nightly\n") != std::string::npos);
        }
        updateChannelRequest("PUT", "channel=stable", "{\"channel\":\"stable\"}");
        updateChannelRequest("GET", "", "{\"channel\":\"stable\"}");
        {
            ConfigStore restartedConfig(&app);
            assert(restartedConfig.readConfigFile().updateChannel == UPDATE_CHANNEL_STABLE);
        }
        app.config = &config;
        updateNoticeRequest("POST", "enabled=1", "{\"enabled\":true}");

        int midiInput[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, midiInput) == 0);
        midi.fd = midiInput[0];
        midi.connected = 1;
        strcpy(midi.devPath, testMidiPath);
        auto trackMidiInput = [&](int inputFd) {
            MidiInput input;
            input.fd = inputFd;
            strcpy(input.path, testMidiPath);
            strcpy(input.id, "test-controller");
            strcpy(input.name, "Test Controller");
            midi.inputs = {input};
        };
        trackMidiInput(midi.fd);
        midi.nextProbeMs = 1000;
        midi.nextMidiMapReloadMs = 5000;
        testNowMs = 1000;
        testClockEnabled = true;
        midi.poll();
        assert(midiPathChecks == 1 && midi.nextProbeMs == 1500);
        int usbMidi[2], usbKeyboard[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, usbMidi) == 0);
        assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, usbKeyboard) == 0);
        midi.scripts.usb.midiFd = usbMidi[0];
        midi.scripts.usb.keyboardFd = usbKeyboard[0];
        midi.scripts.usb.nextProbeMs = UINT64_MAX;
        const uint8_t incoming[] = {
            0x80,38,0, 0x90,61,100, 0x80,61,0, // Mapped release suppressed, unmapped note pair forwarded.
            0x90,62,100, 0x80,62,0, // Macro trigger is consumed in unmapped mode.
            0xf8, 0xc0,7, 0xf2,1,2, // Non-note messages are not lost.
        };
        assert(write(midiInput[1], incoming, sizeof(incoming)) == (ssize_t)sizeof(incoming));
        testNowMs = 1001;
        midi.poll();
        testNowMs = 1002;
        midi.poll();
        auto readKeyboardReport = [](int fd, uint8_t *payload, size_t size) -> ssize_t {
            assert(size == 8);
            uint8_t report[SCRIPT_HID_REPORT_LENGTH]{};
            const ssize_t n = read(fd, report, sizeof(report));
            if (n < 0) return n;
            assert(n == sizeof(report) && report[0] == SCRIPT_KEYBOARD_REPORT_ID);
            memcpy(payload, report + 1, size);
            return size;
        };
        uint8_t forwarded[32]{}, keyReport[8]{};
        const uint8_t expectedMidi[] = {0x90,61,100,0x80,61,0,0xf8,0xc0,7,0xf2,1,2};
        ssize_t forwardedCount = read(usbMidi[1], forwarded, sizeof(forwarded));
        if (forwardedCount != (ssize_t)sizeof(expectedMidi)) {
            fprintf(stderr, "Expected %zu forwarded MIDI bytes, got %zd:", sizeof(expectedMidi), forwardedCount);
            for (ssize_t i = 0; i < forwardedCount; ++i) fprintf(stderr, " %02x", forwarded[i]);
            fputc('\n', stderr);
        }
        assert(forwardedCount == (ssize_t)sizeof(expectedMidi));
        assert(memcmp(forwarded, expectedMidi, sizeof(expectedMidi)) == 0);
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        assert(keyReport[0] == 1 && keyReport[2] == 105);
        testNowMs = 1032;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        for (auto byte : keyReport) assert(byte == 0);

        {
            auto saved = std::make_unique<MidiMapData>(config.readMidiMapFile());
            auto response = [&](auto handler) {
                int sockets[2];
                assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
                assert(handler(sockets[0]) == 0);
                char reply[8192]{};
                assert(read(sockets[1], reply, sizeof(reply) - 1) > 0);
                close(sockets[0]);
                close(sockets[1]);
                return std::string(reply);
            };
            const auto bind = [&](const char *body) {
                return response([&](int fd) {
                    return handleMidiActionSet(&http, fd, "POST", "", body, strlen(body));
                });
            };
            assert(bind("note=120&action=passthrough_toggle").find("400 Bad Request") != std::string::npos);
            for (const char *channel : {"-1", "16", "junk", "1junk", ""}) {
                const std::string body = std::string("note=120&action=passthrough_toggle&channel=") + channel;
                assert(bind(body.c_str()).find("400 Bad Request") != std::string::npos);
            }
            assert(bind("note=119&action=passthrough_toggle&channel=0").find("200 OK") != std::string::npos);
            assert(bind("note=120&action=passthrough_toggle&channel=9").find("200 OK") != std::string::npos);
            midi.cachedMidiMap = config.readMidiMapFile();
            assert(midi.cachedMidiMap.actionMappings[midi.cachedMidiMap.actionMappingCount - 1].action ==
                   MIDI_ACTION_PASSTHROUGH_TOGGLE);
            assert(midi.cachedMidiMap.actionMappingCount == saved->actionMappingCount + 1);
            assert(midi.cachedMidiMap.actionMappings[midi.cachedMidiMap.actionMappingCount - 1].channel == 9);
            {
                ConfigStore restartedConfig(&app);
                const auto loaded = restartedConfig.readMidiMapFile();
                assert(loaded.actionMappings[loaded.actionMappingCount - 1].channel == 9);
            }
            app.config = &config;
            assert(response([&](int fd) { return handleMidiActions(&http, fd, "GET", ""); })
                   .find("\"action\":\"passthrough_toggle\",\"channel\":9") != std::string::npos);
            {
                const std::string current = readMidiConfig();
                std::string legacy = current;
                const auto position = legacy.find("note_action=120,passthrough_toggle,9");
                assert(position != std::string::npos);
                legacy.replace(position, strlen("note_action=120,passthrough_toggle,9"),
                               "note_action=120,passthrough_toggle");
                { std::ofstream file("config/midi_map.txt"); file << legacy; assert(file.good()); }
                ConfigStore legacyConfig(&app);
                const auto loaded = legacyConfig.readMidiMapFile();
                assert(loaded.actionMappings[loaded.actionMappingCount - 1].channel == 0);
                { std::ofstream file("config/midi_map.txt"); file << current; assert(file.good()); }
            }
            app.config = &config;
            assert(response([&](int fd) { return handleMidiPassthroughOnly(&http, fd, "GET"); })
                   .find("\"active\":false") != std::string::npos);
            assert(response([&](int fd) { return handleMidiPassthroughOnly(&http, fd, "DELETE"); })
                   .find("405 Method Not Allowed") != std::string::npos);
            uint8_t discard[16384];
            while (read(midiInput[1], discard, sizeof(discard)) > 0) {}
            auto collectLights = [&]() {
                std::vector<uint8_t> bytes;
                for (unsigned retry = 0; retry < 100; ++retry) {
                    ssize_t size;
                    while ((size = read(midiInput[1], discard, sizeof(discard))) > 0)
                        bytes.insert(bytes.end(), discard, discard + size);
                    if (!midi.scripts.controllerPendingSize) break;
                    assert(midi.scripts.flushControllerMidi());
                }
                assert(!midi.scripts.controllerPendingSize);
                return bytes;
            };
            collectLights();
            const uint8_t wrongChannel[] = {0x90,120,100, 0x80,120,0};
            assert(write(midiInput[1], wrongChannel, sizeof(wrongChannel)) == sizeof(wrongChannel));
            midi.poll();
            assert(!midi.passthroughOnly);
            assert(read(usbMidi[1], discard, sizeof(discard)) == sizeof(wrongChannel));
            assert(!memcmp(discard, wrongChannel, sizeof(wrongChannel)));
            const uint8_t toggle[] = {0x99,120,100, 120,100, 120,0};
            assert(write(midiInput[1], toggle, sizeof(toggle)) == sizeof(toggle));
            midi.poll();
            assert(midi.passthroughOnly); // Repeated note-on does not toggle twice.
            const auto lights = collectLights();
            assert(lights.size() == 16 * 128 * 3);
            for (size_t i = 0; i < lights.size(); i += 3) {
                assert(lights[i] == (0x90 | (i / 3 / 128)));
                assert(lights[i + 1] == (i / 3 % 128) && lights[i + 2] == 0);
            }
            assert(read(usbMidi[1], discard, sizeof(discard)) == -1 && errno == EAGAIN);
            assert(!midi.scripts.triggerMacro(0));
            const auto notesBefore = midi.lastNoteSeq, ccBefore = midi.lastCcSeq;
            const auto sfxBefore = audio.sfxQueueWrite.load();
            audiox::effects::SlotParams effectBefore{};
            assert(audio.getEffectParams("fx_7", &effectBefore) == RET_OK);
            std::vector<uint8_t> messages;
            for (uint8_t channel = 0; channel < 16; ++channel) {
                for (uint8_t note : {uint8_t(38), uint8_t(39), uint8_t(40), uint8_t(62)}) {
                    messages.insert(messages.end(), {uint8_t(0x90 | channel), note, 100,
                                                    uint8_t(0x80 | channel), note, 0});
                }
                if (channel != 9) {
                    messages.insert(messages.end(), {uint8_t(0x90 | channel), 120, 100,
                                                    uint8_t(0x80 | channel), 120, 0});
                }
                messages.insert(messages.end(), {uint8_t(0xb0 | channel), 7, 80,
                                                uint8_t(0xc0 | channel), 5,
                                                uint8_t(0xd0 | channel), 10,
                                                uint8_t(0xe0 | channel), 0, 64});
            }
            messages.insert(messages.end(), {0xf0, 0x7d, 1, 0xf7, 0xf8, 0xf2, 1, 2});
            assert(write(midiInput[1], messages.data(), messages.size()) == ssize_t(messages.size()));
            midi.poll();
            std::vector<uint8_t> received;
            ssize_t size;
            while ((size = read(usbMidi[1], discard, sizeof(discard))) > 0)
                received.insert(received.end(), discard, discard + size);
            assert(received == messages);
            assert(midi.passthroughOnly);
            assert(midi.lastNoteSeq == notesBefore && midi.lastCcSeq == ccBefore);
            assert(audio.sfxQueueWrite.load() == sfxBefore && midi.scripts.macroQueueCount == 0);
            audiox::effects::SlotParams effectAfter{};
            assert(audio.getEffectParams("fx_7", &effectAfter) == RET_OK);
            assert(effectAfter.enabled == effectBefore.enabled);
            midi.refreshLightingFromState();
            assert(read(midiInput[1], discard, sizeof(discard)) == -1 && errno == EAGAIN);
            midi.passthroughMode = midi.scripts.usb.mode = 2;
            assert(write(midiInput[1], toggle, sizeof(toggle)) == sizeof(toggle));
            midi.poll();
            assert(!midi.passthroughOnly);
            assert(!collectLights().empty());
            assert(read(usbMidi[1], discard, sizeof(discard)) == -1 && errno == EAGAIN);
            midi.passthroughMode = midi.scripts.usb.mode = 1;
            midi.scripts.activeMacro = 0;
            midi.scripts.macroQueueCount = 1;
            assert(response([&](int fd) { return handleMidiPassthroughOnly(&http, fd, "POST"); })
                   .find("\"active\":true") != std::string::npos);
            assert(midi.scripts.activeMacro == -1 && midi.scripts.macroQueueCount == 0);
            collectLights();
            midi.scripts.pollScriptLifecycle(testNowMs, true);
            assert(!midi.scripts.macroQueueCount);
            assert(response([&](int fd) { return handleMidiPassthroughOnly(&http, fd, "POST"); })
                   .find("\"active\":false") != std::string::npos);
            collectLights();
            assert(config.writeMidiMapFile(saved.get()) == RET_OK);
            midi.cachedMidiMap = *saved;
            MidiContext restarted(nullptr);
            assert(!restarted.passthroughOnly);
            app.midi = &midi;
        }

        chordRequest("POST", "channel=0&note=62&keys=CTRL+A&idle_velocity=128", "400 Bad Request");
        chordRequest("POST", "channel=0&note=62&keys=&script_hex=00", "400 Bad Request");
        std::string badScript = "channel=0&note=62&keys=&script_hex=" + scriptHexEncode("if then");
        chordRequest("POST", badScript.c_str(), "400 Bad Request");
        assert(strstr(config.readMidiMapFile().chords[0].script, "tap(\"CTRL+F14\")"));

        const char *script = "light(9)\ntap(\"CTRL+C\")\nwait(40)\nlight(4)\ntap(\"CTRL+V\")";
        std::string macroBody = "channel=0&note=62&keys=&idle_velocity=2&pressed_velocity=7&script_hex=" +
            scriptHexEncode(script);
        chordRequest("POST", macroBody.c_str(), "200 OK");
        auto savedMacro = config.readMidiMapFile();
        assert(savedMacro.chords[0].idleVelocity == 2 && savedMacro.chords[0].pressedVelocity == 7);
        assert(strstr(savedMacro.chords[0].script, script));
        chordRequest("GET", "", "\"idle_velocity\":2,\"pressed_velocity\":7,\"script_hex\":");

        auto drainLights = [&]() {
            uint8_t messages[1024];
            while (read(midiInput[1], messages, sizeof(messages)) > 0) {}
            assert(errno == EAGAIN);
        };
        drainLights();
        const uint8_t macroOn[] = {0x90, 62, 100};
        assert(write(midiInput[1], macroOn, sizeof(macroOn)) == (ssize_t)sizeof(macroOn));
        testNowMs = 1040;
        midi.poll();
        assert(midi.scripts.macroPressed[0] && midi.ledStateByNote[62] == 9);
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        assert(keyReport[0] == 1 && keyReport[2] == 6); // CTRL+C
        testNowMs = 1069;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) < 0 && errno == EAGAIN);
        testNowMs = 1070;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        for (auto byte : keyReport) assert(byte == 0);
        const uint8_t macroOff[] = {0x90, 62, 0};
        assert(write(midiInput[1], macroOff, sizeof(macroOff)) == (ssize_t)sizeof(macroOff));
        testNowMs = 1071;
        midi.poll();
        assert(!midi.scripts.macroPressed[0] && midi.ledStateByNote[62] == 9);
        testNowMs = 1109;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) < 0 && errno == EAGAIN);
        testNowMs = 1110;
        midi.poll();
        assert(midi.ledStateByNote[62] == 4);
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        assert(keyReport[0] == 1 && keyReport[2] == 25); // CTRL+V
        midi.setLightsDimmed(true);
        assert(midi.ledStateByNote[62] == 0);
        midi.setLightsDimmed(false);
        assert(midi.ledStateByNote[62] == 4);
        testNowMs = 1140;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        for (auto byte : keyReport) assert(byte == 0);
        assert(midi.scripts.activeMacro == -1 && midi.ledStateByNote[62] == 2);
        for (unsigned i = 0; i < SCRIPTS_MAX + 1; ++i) midi.scripts.triggerMacro(0);
        assert(midi.scripts.macroQueueCount == SCRIPTS_MAX);
        midi.scripts.pollMacros(testNowMs);
        midi.scripts.macroDeadlineMs = testNowMs;
        midi.scripts.pollMacros(testNowMs);
        assert(midi.scripts.activeMacro == -1 && !midi.scripts.macroQueueCount && !midi.scripts.usb.chordCount);
        midi.scripts.triggerMacro(0);
        midi.connected = 0;
        midi.scripts.pollMacros(testNowMs + 10);
        assert(!midi.scripts.macroQueueCount && midi.scripts.activeMacro == -1);
        midi.connected = 1;

        // LED press/release and MIDI learn retain the source channel even when HID is idle.
        const uint8_t otherChannel[] = {0x99, 45, 80};
        assert(write(midiInput[1], otherChannel, sizeof(otherChannel)) == (ssize_t)sizeof(otherChannel));
        testNowMs = 1141;
        midi.poll();
        assert(midi.lastChannel == 9 && midi.lastNote == 45);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, response) == 0);
        assert(handleMidiLastNote(&http, response[0], "GET", "/api/midi/last_note") == 0);
        memset(reply, 0, sizeof(reply));
        assert(read(response[1], reply, sizeof(reply) - 1) > 0);
        assert(strstr(reply, "\"last_channel\":9"));
        close(response[0]);
        close(response[1]);
        assert(read(usbMidi[1], forwarded, sizeof(forwarded)) == 3);

        // Synth MIDI hook persistence, exclusive pad toggle (Piano vs Harp), keyboard channel routing,
        // and sampler_toggle disabling active synths to return to soundboard sampler.
        {
            auto savedBeforeSynthPtr = std::make_unique<MidiMapData>(config.readMidiMapFile());
            auto &savedBeforeSynth = *savedBeforeSynthPtr;
            auto apiReq = [&](const char *method, const char *path, const std::string &body) {
                int sockets[2];
                assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
                std::thread t([&]() {
                    int r = 0;
                    if (!strcmp(path, "/api/effect/create"))
                        r = handleEffectCreate(&http, sockets[0], method, path, body.data(), body.size());
                    else if (!strcmp(path, "/api/effect/delete"))
                        r = handleEffectDelete(&http, sockets[0], method, path, body.data(), body.size());
                    else if (!strcmp(path, "/api/effect/midi_hook"))
                        r = handleEffectMidiHook(&http, sockets[0], method, body.data(), body.size());
                    else if (!strcmp(path, "/api/effect/midi_toggle/set"))
                        r = handleEffectMidiToggleSet(&http, sockets[0], method, path, body.data(), body.size());
                    else if (!strcmp(path, "/api/midi/sampler_instrument"))
                        r = handleMidiSamplerInstrument(&http, sockets[0], method, body.data(), body.size());
                    else if (!strcmp(path, "/api/midi/sampler_mode"))
                        r = handleMidiSamplerMode(&http, sockets[0], method);
                    else if (!strcmp(path, "/api/midi/actions"))
                        r = handleMidiActions(&http, sockets[0], method, path);
                    else if (!strcmp(path, "/api/midi/action/set"))
                        r = handleMidiActionSet(&http, sockets[0], method, path, body.data(), body.size());
                    else if (!strcmp(path, "/api/midi/action/delete"))
                        r = handleMidiActionDelete(&http, sockets[0], method, path, body.data(), body.size());
                    else if (!strcmp(path, "/api/midi/sustain"))
                        r = handleMidiSustain(&http, sockets[0], method, body.data(), body.size());
                    else
                        r = handleEffects(&http, sockets[0], method, path);
                    assert(r == 0);
                    assert(shutdown(sockets[0], SHUT_WR) == 0);
                });
                std::string resp;
                char buf[4096];
                ssize_t got;
                while ((got = read(sockets[1], buf, sizeof(buf))) > 0) resp.append(buf, got);
                t.join();
                close(sockets[0]);
                close(sockets[1]);
                return resp;
            };
            auto extractId = [](const std::string &resp) {
                const size_t pos = resp.find("\"id\":\"");
                assert(pos != std::string::npos);
                return resp.substr(pos + 6, resp.find('"', pos + 6) - (pos + 6));
            };
            const std::string pianoId = extractId(apiReq("POST", "/api/effect/create", "type=piano"));
            const std::string harpId = extractId(apiReq("POST", "/api/effect/create", "type=harp"));
            const std::string delayId = extractId(apiReq("POST", "/api/effect/create", "type=delay"));
            audio.loadEffectsFromConfig();
            assert(audio.setEffectEnabled(pianoId.c_str(), false) == RET_OK);
            assert(audio.setEffectEnabled(harpId.c_str(), false) == RET_OK);
            midi.setActiveInstrument("");

            // Verify midi_capable, default midi_hook=1 for synths, 409 Conflict for non-MIDI delay, and persistence.
            const auto fxList = apiReq("GET", "/api/effects", "");
            assert(fxList.find("\"id\":\"" + pianoId + "\"") != std::string::npos);
            assert(fxList.find("\"midi_capable\":true") != std::string::npos);
            assert(apiReq("POST", "/api/effect/midi_hook", "id=" + delayId + "&hook=2").find("409 Conflict") !=
                   std::string::npos);
            assert(apiReq("POST", "/api/effect/midi_hook", "id=" + harpId + "&hook=2").find("200 OK") !=
                   std::string::npos);
            auto mapAfterHookPtr = std::make_unique<MidiMapData>(config.readMidiMapFile());
            const auto &mapAfterHook = *mapAfterHookPtr;
            bool foundHarpHook = false;
            for (uint32_t i = 0; i < mapAfterHook.effectStateCount; ++i) {
                if (!strcmp(mapAfterHook.effectStates[i].effectId, harpId.c_str())) {
                    assert(mapAfterHook.effectStates[i].hasMidiHook &&
                           mapAfterHook.effectStates[i].midiHook == audiox::effects::MIDI_HOOK_ALWAYS);
                    foundHarpHook = true;
                }
            }
            assert(foundHarpHook);
            audio.loadEffectsFromConfig();
            audiox::effects::SlotParams harpHookParams{};
            assert(audio.getEffectParams(harpId.c_str(), &harpHookParams) == RET_OK);
            assert(harpHookParams.midiHook == audiox::effects::MIDI_HOOK_ALWAYS);
            assert(apiReq("POST", "/api/effect/midi_hook", "id=" + harpId + "&hook=1").find("200 OK") !=
                   std::string::npos);

            // Map fx_toggle pads for Piano (ch 0 note 50) and Harp (ch 0 note 51), and sampler_toggle (ch 0 note 52).
            assert(apiReq("POST", "/api/effect/midi_toggle/set",
                          "id=" + pianoId + "&channel=0&note=50&enabled_vel=9&bypassed_vel=1")
                       .find("200 OK") != std::string::npos);
            assert(apiReq("POST", "/api/effect/midi_toggle/set",
                          "id=" + harpId + "&channel=0&note=51&enabled_vel=9&bypassed_vel=1")
                       .find("200 OK") != std::string::npos);
            auto cfgWithSynthsPtr = std::make_unique<MidiMapData>(config.readMidiMapFile());
            auto &cfgWithSynths = *cfgWithSynthsPtr;
            cfgWithSynths.samplerKeyboardEnabled = 1;
            cfgWithSynths.samplerKeyboardChannel = 1; // Channel 2
            cfgWithSynths.actionMappings[cfgWithSynths.actionMappingCount++] = {52, MIDI_ACTION_SAMPLER_TOGGLE, 0};
            assert(config.writeMidiMapFile(&cfgWithSynths) == RET_OK);
            assert(midi.reloadSoundboardMappings() == RET_OK);
            drainLights();

            // Clear any queued MIDI events in audio before testing delivery.
            audio.midiQueueRead.store(audio.midiQueueWrite.load(std::memory_order_acquire), std::memory_order_release);

            // Press Piano pad -> Piano active, Harp inactive, samplerModeActive == 0.
            const uint8_t pianoPad[] = {0x90, 50, 100};
            assert(write(midiInput[1], pianoPad, sizeof(pianoPad)) == 3);
            testNowMs = 1142;
            midi.poll();
            assert(!strcmp(midi.activeInstrumentId, pianoId.c_str()));
            assert(midi.samplerModeActive == 0);
            const uint8_t pianoActiveLed = midi.ledStateByNote[50];
            const uint8_t harpIdleLed = midi.ledStateByNote[51];
            assert(pianoActiveLed != harpIdleLed);
            audiox::effects::SlotParams spPiano{}, spHarp{};
            assert(audio.getEffectParams(pianoId.c_str(), &spPiano) == RET_OK && spPiano.enabled == 1);
            assert(audio.getEffectParams(harpId.c_str(), &spHarp) == RET_OK && spHarp.enabled == 0);

            // Send note on keyboard channel (ch 1) -> queued to Piano in AudioContext, NOT forwarded to usbMidi.
            const uint8_t keyNote[] = {0x91, 60, 105};
            assert(write(midiInput[1], keyNote, sizeof(keyNote)) == 3);
            testNowMs = 1143;
            midi.poll();
            assert(read(usbMidi[1], forwarded, sizeof(forwarded)) < 0 && errno == EAGAIN);
            uint32_t r = audio.midiQueueRead.load(std::memory_order_relaxed);
            uint32_t w = audio.midiQueueWrite.load(std::memory_order_acquire);
            assert(r != w);
            assert(!strcmp(audio.midiQueue[r % AudioContext::kMidiQueueCap].targetId, pianoId.c_str()));
            assert(audio.midiQueue[r % AudioContext::kMidiQueueCap].status == 0x91);
            assert(audio.midiQueue[r % AudioContext::kMidiQueueCap].data0 == 60);
            audio.midiQueueRead.store(w, std::memory_order_release);

            // Press Harp pad -> mutually exclusive switch to Harp (Piano deactivated via All-Notes-Off, Harp active & lit).
            const uint8_t harpPad[] = {0x90, 51, 100};
            assert(write(midiInput[1], harpPad, sizeof(harpPad)) == 3);
            testNowMs = 1144;
            midi.poll();
            assert(!strcmp(midi.activeInstrumentId, harpId.c_str()));
            assert(midi.ledStateByNote[50] == harpIdleLed && midi.ledStateByNote[51] == pianoActiveLed);
            assert(audio.getEffectParams(harpId.c_str(), &spHarp) == RET_OK && spHarp.enabled == 1);
            r = audio.midiQueueRead.load(std::memory_order_relaxed);
            w = audio.midiQueueWrite.load(std::memory_order_acquire);
            assert(r != w);
            assert(!strcmp(audio.midiQueue[r % AudioContext::kMidiQueueCap].targetId, pianoId.c_str()));
            assert(audio.midiQueue[r % AudioContext::kMidiQueueCap].status == 0xB0 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data0 == 123);
            audio.midiQueueRead.store(w, std::memory_order_release);

            // Press sampler_toggle pad -> disables active synths and switches to soundboard sampler!
            const uint8_t samplerPad[] = {0x90, 52, 100};
            assert(write(midiInput[1], samplerPad, sizeof(samplerPad)) == 3);
            testNowMs = 1145;
            midi.poll();
            assert(!midi.activeInstrumentId[0]);
            assert(midi.samplerModeActive == 1);
            assert(midi.ledStateByNote[51] == harpIdleLed);
            r = audio.midiQueueRead.load(std::memory_order_relaxed);
            w = audio.midiQueueWrite.load(std::memory_order_acquire);
            assert(r != w);
            assert(!strcmp(audio.midiQueue[r % AudioContext::kMidiQueueCap].targetId, harpId.c_str()));
            assert(audio.midiQueue[r % AudioContext::kMidiQueueCap].status == 0xB0 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data0 == 123);
            audio.midiQueueRead.store(w, std::memory_order_release);

            // Press sampler_toggle pad again with no synth active -> disables soundboard sampler.
            assert(write(midiInput[1], samplerPad, sizeof(samplerPad)) == 3);
            testNowMs = 1146;
            midi.poll();
            assert(midi.samplerModeActive == 0);

            // Also verify HTTP /api/midi/sampler_instrument and /api/midi/sampler_mode.
            const auto instSet = apiReq("POST", "/api/midi/sampler_instrument", "id=" + harpId);
            assert(instSet.find("\"active_instrument\":\"" + harpId + "\"") != std::string::npos);
            const auto toggledSampler = apiReq("POST", "/api/midi/sampler_mode", "");
            assert(toggledSampler.find("\"active\":true") != std::string::npos);
            assert(toggledSampler.find("\"active_instrument\":\"\"") != std::string::npos);
            assert(!midi.activeInstrumentId[0] && midi.samplerModeActive == 1);
            midi.toggleSamplerMode();
            assert(midi.samplerModeActive == 0);

            // Verify sustain_toggle MIDI mapping + HTTP /api/midi/sustain + CC64 dispatch.
            assert(apiReq("POST", "/api/midi/action/set", "note=53&action=sustain_toggle").find("200 OK") != std::string::npos);
            assert(apiReq("GET", "/api/midi/actions", "").find("\"sustain_toggle\"") != std::string::npos);
            assert(midi.reloadSoundboardMappings() == RET_OK);
            assert(apiReq("POST", "/api/midi/sampler_instrument", "id=" + harpId).find("200 OK") != std::string::npos);
            audio.midiQueueRead.store(audio.midiQueueWrite.load(std::memory_order_acquire), std::memory_order_release);
            assert(apiReq("POST", "/api/midi/sustain", "").find("\"active\":true") != std::string::npos);
            assert(midi.sustainActive == 1U);
            r = audio.midiQueueRead.load(std::memory_order_relaxed);
            w = audio.midiQueueWrite.load(std::memory_order_acquire);
            assert(r != w);
            assert(!strcmp(audio.midiQueue[r % AudioContext::kMidiQueueCap].targetId, harpId.c_str()));
            assert((audio.midiQueue[r % AudioContext::kMidiQueueCap].status & 0xF0) == 0xB0 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data0 == 64 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data1 == 127);
            audio.midiQueueRead.store(w, std::memory_order_release);

            const unsigned char sustainPad[3] = {0x90, 53, 100};
            assert(write(midiInput[1], sustainPad, sizeof(sustainPad)) == 3);
            testNowMs = 1152;
            midi.poll();
            assert(midi.sustainActive == 0U);
            assert(apiReq("GET", "/api/midi/sustain", "").find("\"active\":false") != std::string::npos);
            r = audio.midiQueueRead.load(std::memory_order_relaxed);
            w = audio.midiQueueWrite.load(std::memory_order_acquire);
            assert(r != w);
            assert((audio.midiQueue[r % AudioContext::kMidiQueueCap].status & 0xF0) == 0xB0 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data0 == 64 &&
                   audio.midiQueue[r % AudioContext::kMidiQueueCap].data1 == 0);
            audio.midiQueueRead.store(w, std::memory_order_release);
            assert(apiReq("POST", "/api/midi/action/delete", "note=53").find("200 OK") != std::string::npos);

            const std::string fontId = extractId(apiReq("POST", "/api/effect/create", "type=soundfont"));
            assert(apiReq("POST", "/api/midi/sampler_instrument", "id=" + fontId).find("200 OK") != std::string::npos);
            while (read(usbMidi[1], forwarded, sizeof(forwarded)) > 0) {}
            w = audio.midiQueueWrite.load();
            audio.midiQueueRead.store(w);
            const uint8_t programs[] = {0xC1, 1, 0xC2, 7};
            assert(write(midiInput[1], programs, sizeof(programs)) == sizeof(programs));
            midi.poll();
            assert(audio.midiQueueWrite.load() == w + 1);
            const auto &program = audio.midiQueue[w % AudioContext::kMidiQueueCap];
            assert(program.status == 0xC1 && program.channel == 1 && program.data0 == 1 && program.data1 == 0 &&
                   !strcmp(program.targetId, fontId.c_str()));
            assert(read(usbMidi[1], forwarded, sizeof(forwarded)) == 2 && forwarded[0] == 0xC2 && forwarded[1] == 7);
            audio.midiQueueRead.store(w + 1);
            const uint8_t controls[] = {0xB1, 7, 42, 1, 85};
            assert(write(midiInput[1], controls, sizeof(controls)) == sizeof(controls));
            midi.poll();
            assert(audio.instrumentVolume.load() == 42 && audio.midiQueueWrite.load() == w + 2);
            const auto &modulation = audio.midiQueue[(w + 1) % AudioContext::kMidiQueueCap];
            assert(modulation.status == 0xB1 && modulation.data0 == 1 && modulation.data1 == 85 &&
                   !strcmp(modulation.targetId, fontId.c_str()));
            audio.midiQueueRead.store(w + 2);
            assert(apiReq("POST", "/api/effect/delete", "id=" + fontId).find("200 OK") != std::string::npos);
            assert(apiReq("POST", "/api/effect/delete", "id=" + pianoId).find("200 OK") != std::string::npos);
            assert(apiReq("POST", "/api/effect/delete", "id=" + harpId).find("200 OK") != std::string::npos);
            assert(apiReq("POST", "/api/effect/delete", "id=" + delayId).find("200 OK") != std::string::npos);
            assert(config.writeMidiMapFile(&savedBeforeSynth) == RET_OK);
            audio.loadEffectsFromConfig();
            assert(midi.reloadSoundboardMappings() == RET_OK);
            drainLights();
            while (read(usbMidi[1], forwarded, sizeof(forwarded)) > 0) {}
        }

        // Editing/removing a running macro cancels queued steps and releases the active tap.
        assert(write(midiInput[1], macroOn, sizeof(macroOn)) == (ssize_t)sizeof(macroOn));
        testNowMs = 1162;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        chordRequest("DELETE", "channel=0&note=62", "200 OK");
        testNowMs = 1163;
        midi.poll();
        assert(readKeyboardReport(usbKeyboard[1], keyReport, sizeof(keyReport)) == 8);
        for (auto byte : keyReport) assert(byte == 0);
        assert(midi.scripts.activeMacro == -1 && midi.scripts.macroQueueCount == 0 && midi.ledStateByNote[62] == 0);
        assert(config.readMidiMapFile().chordCount == 0);
        chordRequest("DELETE", "channel=0&note=62", "200 OK");
        for (testNowMs = 1164; testNowMs < 1499; ++testNowMs) midi.poll();
        assert(midiPathChecks == 1 && midi.fd >= 0);

        // MIDI input remains responsive between device health checks.
        midiPathPresent = false;
        const uint8_t cc[] = {0xb0, 127, 42};
        assert(write(midiInput[1], cc, sizeof(cc)) == (ssize_t)sizeof(cc));
        midi.poll();
        assert(midi.lastCc == 127 && midi.lastCcValue == 42);
        assert(midiPathChecks == 1 && midi.fd >= 0);
        testNowMs = 1499;
        midi.poll();
        assert(read(usbMidi[1], forwarded, sizeof(forwarded)) == 3);
        testNowMs = 1500;
        midi.poll();
        assert(midiPathChecks == 2 && midi.fd < 0 && midi.nextProbeMs == 2000);
        for (testNowMs = 1501; testNowMs < 2000; ++testNowMs) midi.poll();
        assert(midiPathChecks == 2 && midi.nextProbeMs == 2000);
        close(midiInput[1]);
        close(usbMidi[1]);
        close(usbKeyboard[1]);

        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, midiInput) == 0);
        assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, usbKeyboard) == 0);
        midi.fd = midiInput[0];
        midi.connected = 1;
        midi.nextProbeMs = UINT64_MAX;
        trackMidiInput(midi.fd);
        midi.nextMidiMapReloadMs = UINT64_MAX;
        midi.scripts.usb.keyboardFd = usbKeyboard[0];
        midi.scripts.usb.nextProbeMs = UINT64_MAX;
        midi.scripts.macroUsbGeneration = midi.scripts.usb.sessionGeneration;

        auto saveScript = [&](const char *source) {
            std::string body = "channel=0&note=62&keys=&idle_velocity=2&pressed_velocity=7&script_hex=" +
                scriptHexEncode(source);
            chordRequest("POST", body.c_str(), "200 OK");
            drainLights();
        };
        auto stepMacro = [&](uint64_t time) {
            testNowMs = time;
            midi.scripts.pollMacros(time);
            midi.scripts.usb.poll(time, 1, true);
        };
        auto expectReport = [&](uint8_t modifier, uint8_t usage) {
            uint8_t report[8]{};
            ssize_t count = readKeyboardReport(usbKeyboard[1], report, sizeof(report));
            if (count != 8) fprintf(stderr, "Expected HID report modifier=%u usage=%u at %llu ms, got %zd; macro error: %s\n",
                                    modifier, usage, static_cast<unsigned long long>(testNowMs), count, midi.scripts.macroErrors[0]);
            assert(count == 8);
            assert(report[0] == modifier && report[2] == usage);
            for (unsigned i : {1U,3U,4U,5U,6U,7U}) assert(!report[i]);
        };
        auto noReport = [&]() {
            uint8_t report[8];
            assert(readKeyboardReport(usbKeyboard[1], report, sizeof(report)) == -1 && errno == EAGAIN);
        };
        saveScript("state.count = (state.count or 0) + 1\n"
                   "light(event.velocity)\n"
                   "if event.channel ~= 0 or event.note ~= 62 or not event.pressed then unknown() end\n"
                   "if state.count == 1 then press('CTRL+A'); wait(100); release(); type('aA!\\n\\t',80)\n"
                   "else type('B',30) end");
        assert(write(midiInput[1], macroOn, sizeof(macroOn)) == (ssize_t)sizeof(macroOn));
        testNowMs = 2000;
        midi.poll();
        expectReport(1, 4);
        assert(midi.scripts.usb.keyHeld && midi.ledStateByNote[62] == 100);
        midi.scripts.triggerMacro(0, 50); // Capture the second event now; evaluate it after the first sequence.
        stepMacro(2001); // The hold wait starts after the press has reached HID.
        stepMacro(2100);
        noReport();
        assert(midi.scripts.usb.keyHeld);
        stepMacro(2101);
        expectReport(0, 0);
        stepMacro(2102);
        expectReport(0, 4);
        stepMacro(2132);
        expectReport(0, 0);
        stepMacro(2133);
        stepMacro(2181);
        noReport();
        stepMacro(2182);
        expectReport(2, 4);
        stepMacro(2212);
        expectReport(0, 0);
        stepMacro(2213);
        stepMacro(2262);
        expectReport(2, 30);
        stepMacro(2292);
        expectReport(0, 0);
        stepMacro(2293);
        stepMacro(2342);
        expectReport(0, 40);
        stepMacro(2372);
        expectReport(0, 0);
        stepMacro(2373);
        stepMacro(2422);
        expectReport(0, 43);
        stepMacro(2452);
        expectReport(0, 0);
        stepMacro(2453);
        assert(midi.scripts.activeMacro == -1 && midi.scripts.macroQueueCount == 1);
        stepMacro(2454);
        expectReport(2, 5);
        assert(midi.ledStateByNote[62] == 50);
        stepMacro(2484);
        expectReport(0, 0);
        stepMacro(2485);
        assert(midi.scripts.activeMacro == -1);

        // A press without an explicit release cannot leak into the next macro.
        saveScript("press('ALT')");
        midi.scripts.triggerMacro(0);
        stepMacro(2500);
        expectReport(4, 0);
        stepMacro(2501);
        expectReport(0, 0);
        stepMacro(2502);
        assert(midi.scripts.activeMacro == -1 && !midi.scripts.usb.keyDown);
        // tap/type replace, rather than accidentally inherit, a previous held chord.
        saveScript("press('CTRL'); tap('A')");
        midi.scripts.triggerMacro(0);
        stepMacro(2520);
        expectReport(1, 0);
        stepMacro(2521);
        expectReport(0, 0);
        stepMacro(2522);
        expectReport(0, 4);
        stepMacro(2552);
        expectReport(0, 0);
        stepMacro(2553);
        assert(midi.scripts.activeMacro == -1);

        // State is transactional: a failing event queues no partial actions or state mutation.
        saveScript("state.count=(state.count or 0)+1\n"
                   "if event.velocity == 100 then state.count=99; press('CTRL'); unknown() end\n"
                   "if state.count==1 then type('x') else type('y') end");
        midi.scripts.triggerMacro(0, 100);
        stepMacro(2570);
        noReport();
        assert(midi.scripts.activeMacro == -1 && midi.scripts.macroErrors[0][0]);
        const std::string errorField = "\"runtime_error_hex\":\"" + scriptHexEncode(midi.scripts.macroErrors[0]);
        chordRequest("GET", "", errorField.c_str());
        midi.scripts.triggerMacro(0, 50);
        stepMacro(2580);
        expectReport(0, 27);
        assert(!midi.scripts.macroErrors[0][0]);
        stepMacro(2610);
        expectReport(0, 0);
        stepMacro(2611);
        // USB session loss resets persistent state even while no macro is running.
        ++midi.scripts.usb.sessionGeneration;
        stepMacro(2620);
        midi.scripts.triggerMacro(0, 50);
        stepMacro(2630);
        expectReport(0, 27);
        stepMacro(2660);
        expectReport(0, 0);
        stepMacro(2661);

        saveScript("while true do end");
        midi.scripts.triggerMacro(0);
        stepMacro(2680);
        assert(strstr(midi.scripts.macroErrors[0], "instruction limit"));
        noReport();
        assert(midi.scripts.activeMacro == -1 && !midi.scripts.usb.keyDown);
        saveScript("state.count=(state.count or 0)+1\n"
                   "log(string.format('You have pressed this %d times',state.count))\n"
                   "if state.last then log('It has been '..((millis()-state.last)//1000)..' seconds') end\n"
                   "state.last=millis()\n"
                   "log(tostring(epoch()))");
        testNowMs = 3000;
        midi.scripts.triggerMacro(0);
        stepMacro(3100);
        assert(!strcmp(midi.scripts.macroPlan.actions[0].text, "You have pressed this 1 times"));
        assert(!strcmp(midi.scripts.macroPlan.actions[1].text, "1700000003"));
        testNowMs = 6500;
        midi.scripts.triggerMacro(0);
        stepMacro(6900);
        assert(!strcmp(midi.scripts.macroPlan.actions[0].text, "You have pressed this 2 times"));
        assert(!strcmp(midi.scripts.macroPlan.actions[1].text, "It has been 3 seconds"));
        assert(!strcmp(midi.scripts.macroPlan.actions[2].text, "1700000006"));

        assert(audio.reloadSfxBank() == RET_OK);
        auto triggered = audio.sfxTriggerSeq.load();
        saveScript("sound.play('keep.wav',1.5)");
        midi.scripts.triggerMacro(0);
        stepMacro(7000);
        assert(audio.sfxTriggerSeq.load() == triggered + 1);
        assert(!strcmp(audio.sfxLastTriggeredBasename, "keep.wav"));
        assert(audio.sfxQueue[(audio.sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP].pitchRatio == 1.5f);
        auto stopAllBefore = audio.pendingSfxStopAll.load();
        saveScript("sound.stop_all()");
        midi.scripts.triggerMacro(0);
        stepMacro(7020);
        assert(audio.pendingSfxStopAll.load() == stopAllBefore + 1);
        saveScript("sound.play('missing.wav')");
        midi.scripts.triggerMacro(0);
        stepMacro(7040);
        assert(strstr(midi.scripts.macroErrors[0], "sound.play failed") && midi.scripts.activeMacro == -1);

        drainLights();
        saveScript("midi.program(1,5); midi.note_on(1,60,90); wait(50); midi.note_off(1,60)");
        drainLights();
        midi.scripts.triggerMacro(0);
        stepMacro(7100);
        uint8_t controllerBytes[32]{};
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 5);
        const uint8_t startMidi[] = {0xc1,5,0x91,60,90};
        assert(!memcmp(controllerBytes, startMidi, sizeof(startMidi)));
        assert(midi.scripts.macroMidiNotes[1][60]);
        stepMacro(7149);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) < 0 && errno == EAGAIN);
        stepMacro(7150);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 3);
        assert(controllerBytes[0] == 0x81 && controllerBytes[1] == 60 && controllerBytes[2] == 0);
        assert(!midi.scripts.macroMidiNotes[1][60]);
        saveScript("midi.cc(2,64,127); midi.note_on(2,61,80)");
        drainLights();
        midi.scripts.triggerMacro(0);
        stepMacro(7200);
        const uint8_t cleanupMidi[] = {0xb2,64,127,0x92,61,80,0xb2,64,0,0x82,61,0};
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == (ssize_t)sizeof(cleanupMidi));
        assert(!memcmp(controllerBytes, cleanupMidi, sizeof(cleanupMidi)));
        saveScript("midi.note_on(2,61,80); wait(500)");
        drainLights();
        midi.scripts.triggerMacro(0);
        stepMacro(7250);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 3);
        midi.scripts.stopMacros();
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 3);
        assert(controllerBytes[0] == 0x82 && controllerBytes[1] == 61 && !controllerBytes[2]);

        saveScript("midi.send(248)");
        drainLights();
        // A real nonblocking socket under backpressure preserves the entire queued message.
        uint8_t fill[1024]{};
        while (write(midi.fd, fill, sizeof(fill)) > 0) {}
        assert(errno == EAGAIN);
        midi.scripts.triggerMacro(0);
        stepMacro(7300);
        assert(midi.scripts.controllerPendingSize == 1 && midi.scripts.controllerPending[0] == 248);
        drainLights();
        stepMacro(7301);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 1 && controllerBytes[0] == 248);
        assert(!midi.scripts.controllerPendingSize && midi.scripts.activeMacro == -1);

        saveScript("midi.note_on(0,60,90); wait(50); midi.note_off(0,60)");
        drainLights();
        limitedWriteFd = midi.fd;
        limitedWriteSize = 1;
        midi.scripts.triggerMacro(0);
        stepMacro(7350);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 1 && controllerBytes[0] == 0x90);
        assert(midi.scripts.controllerPendingSize == 2);
        stepMacro(7351);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 1 && controllerBytes[0] == 60);
        stepMacro(7352);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 1 && controllerBytes[0] == 90);
        limitedWriteFd = -1;
        limitedWriteSize = SIZE_MAX;
        stepMacro(7401);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) < 0 && errno == EAGAIN);
        stepMacro(7402);
        assert(read(midiInput[1], controllerBytes, sizeof(controllerBytes)) == 3 && controllerBytes[0] == 0x80);
        assert(midi.scripts.activeMacro == -1);

        // LED backpressure must not stall keyboard-only macros.
        saveScript("press('CTRL'); wait(5)");
        while (write(midi.fd, fill, sizeof(fill)) > 0) {}
        assert(errno == EAGAIN);
        midi.sendRawMidi(0x90, 62, 2);
        assert(midi.scripts.controllerPendingSize == 3);
        midi.scripts.triggerMacro(0);
        stepMacro(7415);
        expectReport(1, 0);
        stepMacro(7420);
        stepMacro(7425);
        expectReport(0, 0);
        stepMacro(7426);
        assert(midi.scripts.activeMacro == -1);
        drainLights();
        stepMacro(7427);
        drainLights();

        saveScript("press('GUI'); wait(500)");
        midi.scripts.triggerMacro(0);
        stepMacro(7450);
        expectReport(8, 0);
        midi.disconnect();
        expectReport(0, 0);
        assert(!midi.scripts.usb.keyHeld && midi.scripts.activeMacro == -1);

        // Named web automations do not need either USB Keyboard or a controller.
        midi.keyboardEnabled = false;
        auto macroRequest = [&](const char *method, const std::string &body, const char *expected,
                                bool run = false, bool scripts = false) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleMidiChords(&http, sockets[0], method, body.data(), body.size(), true, run, scripts) == 0);
            std::string responseText;
            char responseBuffer[4096];
            ssize_t count;
            assert(shutdown(sockets[0], SHUT_WR) == 0);
            while ((count = read(sockets[1], responseBuffer, sizeof(responseBuffer))) > 0)
                responseText.append(responseBuffer, static_cast<size_t>(count));
            if (responseText.find(expected) == std::string::npos)
                fprintf(stderr, "Expected %s, got %s\n", expected, responseText.c_str());
            assert(responseText.find(expected) != std::string::npos);
            close(sockets[0]);
            close(sockets[1]);
        };
        auto saveNamed = [&](const char *name, const char *source, uint32_t id = 0, bool binding = false) {
            std::string body = "name_hex=" + scriptHexEncode(name) +
                "&midi_enabled=" + (binding ? "1" : "0") + "&channel=0&note=62&keys=&script_hex=" +
                scriptHexEncode(source);
            if (id) body += "&id=" + std::to_string(id);
            macroRequest("POST", body, "200 OK");
            auto saved = config.readMidiMapFile();
            return id ? id : saved.chords[saved.chordCount - 1].id;
        };
        uint32_t webId = saveNamed("Mix \"scene\" & one",
            "assert(event.source=='web'); state.count=(state.count or 0)+1; "
            "effects.enable('fx_7',false); effects.set('fx_7','channels',3); "
            "volume.set('sfx',75); volume.adjust('sfx',-5)");
        assert(webId > 0);
        macroRequest("GET", "", "\"name\":\"Mix \\\"scene\\\" & one\"");
        macroRequest("GET", "", "\"midi_enabled\":false");
        audio.routingGraph.thingCount = 1;
        strcpy(audio.routingGraph.things[0].id, "sfx");
        const auto persisted = readMidiConfig();
        const auto volumes = std::string("config/volumes.txt");
        assert(access(volumes.c_str(), F_OK) != 0 && errno == ENOENT);
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8000);
        assert(midi.scripts.activeMacro == -1 && !midi.scripts.macroErrors[midi.scripts.compiledMacroCount - 1][0]);
        audiox::effects::SlotParams scriptedParams{};
        assert(audio.getEffectParams("fx_7", &scriptedParams) == RET_OK);
        assert(!scriptedParams.enabled && scriptedParams.values[0] == 3);
        assert(fabs(audio.getThingGain("sfx") - 0.7f) < 0.00001f);
        assert(readMidiConfig() == persisted);
        assert(access(volumes.c_str(), F_OK) != 0 && errno == ENOENT);
        // USB session churn must not reset or stall a keyboard-free script's state.
        ++midi.scripts.usb.sessionGeneration;
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8020);
        assert(midi.scripts.macroStates[midi.scripts.compiledMacroCount - 1].entries[0].integerValue == 2);
        uint32_t secondId = saveNamed("Web only", "effects.toggle('fx_7'); volume.adjust('sfx',100)");
        assert(secondId != webId);
        macroRequest("POST", "id=" + std::to_string(secondId), "200 OK", true);
        stepMacro(8040);
        assert(audio.getThingGain("sfx") == 1.0f);
        assert(audio.getEffectParams("fx_7", &scriptedParams) == RET_OK && scriptedParams.enabled);
        saveNamed("Renamed", "effects.set('fx_7','channels',99)", webId);
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8060);
        assert(strstr(midi.scripts.macroErrors[1], "effect action failed"));
        assert(audio.getEffectParams("fx_7", &scriptedParams) == RET_OK && scriptedParams.values[0] == 3);
        saveNamed("Renamed", "volume.set('missing',50)", webId);
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8080);
        assert(strstr(midi.scripts.macroErrors[1], "unknown audio thing ID"));
        saveNamed("Renamed", "state.count=1; tap('A')", webId);
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8100);
        assert(strstr(midi.scripts.macroErrors[1], "keyboard actions require"));
        assert(!midi.scripts.macroStates[1].count);
        saveNamed("Renamed", "midi.send(248)", webId);
        macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
        stepMacro(8120);
        assert(strstr(midi.scripts.macroErrors[1], "connected controller"));
        const auto beforeBuiltinScripts = scriptedParams;
        unsigned builtinScriptIndex = 0;
        for (const char *type : {"compressor", "limiter", "eq", "multiband", "noise_reduction",
                                 "advanced_eq", "bass_enhancer", "crossfeed", "maximizer"}) {
            const uint8_t effectType = audiox::effects::effectTypeFromString(type);
            const auto &param = audiox::effects::effectTypeSpecFor(effectType)->params[0];
            const float value = param.minValue + (param.maxValue - param.minValue) * .25f;
            assert(audio.setEffectType("fx_7", effectType) == RET_OK);
            const std::string source = std::string("effects.set('fx_7','") + param.name + "'," +
                std::to_string(value) + "); effects.enable('fx_7',false); effects.toggle('fx_7')";
            saveNamed("Renamed", source.c_str(), webId);
            const auto persistedSource = readMidiConfig();
            macroRequest("POST", "id=" + std::to_string(webId), "200 OK", true);
            stepMacro(8130 + 10 * builtinScriptIndex++);
            assert(!midi.scripts.macroErrors[1][0]);
            assert(audio.getEffectParams("fx_7", &scriptedParams) == RET_OK);
            assert(scriptedParams.type == effectType && scriptedParams.enabled);
            assert(fabsf(scriptedParams.values[0] - value) < 1e-4f);
            assert(readMidiConfig() == persistedSource);
        }
        assert(audio.setEffectType("fx_7", beforeBuiltinScripts.type) == RET_OK);
        assert(audio.setEffectParam("fx_7", "channels", beforeBuiltinScripts.values[0]) == RET_OK);
        macroRequest("POST", "id=4294967296", "400 Bad Request", true);
        macroRequest("POST", "id=999", "404 Not Found", true);
        macroRequest("GET", "", "405 Method Not Allowed", true);
        macroRequest("DELETE", "id=" + std::to_string(webId), "200 OK");
        assert(config.readMidiMapFile().chords[1].id == secondId);
        macroRequest("DELETE", "id=" + std::to_string(secondId), "200 OK");
        std::string midiBody = "name_hex=" + scriptHexEncode("MIDI effect toggle") +
            "&midi_enabled=1&channel=5&note=66&keys=&script_hex=" +
            scriptHexEncode("assert(event.source=='midi' and event.channel==5 and event.velocity==80); "
                          "state.count=(state.count or 0)+1; effects.toggle('fx_7')");
        macroRequest("POST", midiBody, "200 OK");
        uint32_t midiId = config.readMidiMapFile().chords[1].id;
        // A bound note cannot be shared accidentally by two automations.
        macroRequest("POST", midiBody, "409 Conflict");
        usbConfig.keyboardMacros = 0;
        assert(config.writeConfigFile(&usbConfig) == RET_OK);
        midi.nextUsbConfigMs = 0;
        midi.nextMidiMapReloadMs = 9000;
        int automationInput[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, automationInput) == 0);
        midi.fd = automationInput[0];
        midi.connected = 1;
        trackMidiInput(midi.fd);
        midi.nextProbeMs = 9000;
        const uint8_t automationNote[] = {0x95, 66, 80};
        assert(write(automationInput[1], automationNote, sizeof(automationNote)) == 3);
        testNowMs = 8250;
        midi.poll();
        assert(!midi.keyboardEnabled && midi.scripts.activeMacro == -1);
        assert(midi.scripts.macroStates[1].count == 1 && midi.scripts.macroStates[1].entries[0].integerValue == 1);
        assert(!midi.scripts.macroErrors[1][0]);
        assert(config.readMidiMapFile().chords[1].eventMask == 129);
        auto hookScript = [&](uint8_t mask, const char *source, bool binding = false) {
            std::string body = "id=" + std::to_string(midiId) + "&name_hex=" +
                scriptHexEncode("Event hook") + "&midi_enabled=" + (binding ? "1" : "0") +
                "&channel=5&note=66&keys=&event_mask=" + std::to_string(mask) +
                "&script_hex=" + scriptHexEncode(source);
            macroRequest("POST", body, "200 OK");
            assert(config.readMidiMapFile().chords[1].eventMask == (mask | 128));
        };
        hookScript(6, "state.count=(state.count or 0)+1; state.kind=event.type; "
                      "state.value=event.value; assert(not event.pressed)", true);
        macroRequest("POST", midiBody, "200 OK");
        uint32_t separatePressId = config.readMidiMapFile().chords[2].id;
        macroRequest("POST", midiBody, "409 Conflict");
        macroRequest("DELETE", "id=" + std::to_string(separatePressId), "200 OK");
        auto receiveMidi = [&](const uint8_t (&message)[3]) {
            assert(write(automationInput[1], message, sizeof(message)) == 3);
            testNowMs += 20;
            midi.poll();
        };
        auto hookState = [&](const char *key) -> const ScriptStateEntry & {
            for (unsigned i = 0; i < midi.scripts.macroStates[1].count; ++i)
                if (!strcmp(midi.scripts.macroStates[1].entries[i].key, key)) return midi.scripts.macroStates[1].entries[i];
            assert(false);
            return midi.scripts.macroStates[1].entries[0];
        };
        receiveMidi({0x95, 66, 100});
        assert(!midi.scripts.macroStates[1].count);
        receiveMidi({0x85, 66, 9});
        assert(hookState("count").integerValue == 1);
        receiveMidi({0x95, 66, 0});
        assert(hookState("count").integerValue == 2);
        receiveMidi({0xb5, 65, 42});
        assert(hookState("count").integerValue == 2);
        receiveMidi({0xb5, 66, 42});
        assert(hookState("count").integerValue == 3 && hookState("value").integerValue == 42);
        assert(!midi.scripts.macroErrors[1][0]);

        hookScript(24, "assert(event.source=='audio' and event.sound=='keep.wav'); "
                       "state.count=(state.count or 0)+1; state.pressed=event.pressed");
        audio.publishScriptSoundEvent("keep.wav", true);
        audio.publishScriptSoundEvent("keep.wav", false);
        for (unsigned i = 0; i < 3; ++i) {
            testNowMs += 20;
            midi.poll();
        }
        assert(hookState("count").integerValue == 2);
        assert(!hookState("pressed").booleanValue);

        hookScript(96, "assert(event.source=='device' and "
                       "event.pressed==(event.type=='device_connect')); state.kind=event.type; state.device=event.device");
        ScriptEvent connection{};
        connection.kind = ScriptEventKind::DeviceConnect;
        strcpy(connection.device, testMidiPath);
        midi.scripts.dispatchMacroEvent(connection);
        testNowMs += 20;
        midi.poll();
        assert(!strcmp(hookState("kind").stringValue, "device_connect"));
        midi.disconnect();
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!strcmp(hookState("kind").stringValue, "device_disconnect"));
        assert(!midi.scripts.macroErrors[1][0]);
        close(automationInput[1]);

        auto saveCallbacks = [&](const std::string &source, const char *status = "200 OK",
                                 bool allowManagement = false) {
            std::string body = "id=" + std::to_string(midiId) +
                "&name_hex=" + scriptHexEncode("Multi-hook addon") +
                "&midi_enabled=1&channel=5&note=66&script_hex=" +
                scriptHexEncode(source.c_str());
            if (allowManagement) body += "&config_write_ack=1";
            macroRequest("POST", body, status, false, true);
        };
        {
            const std::string source = "hook('device_active','activity_mic',function(e) state.active=e.active end)";
            const std::string body = "id=" + std::to_string(midiId) +
                "&name_hex=" + scriptHexEncode("Activity") +
                "&midi_enabled=0&channel=5&note=66&script_hex=" + scriptHexEncode(source.c_str());
            macroRequest("POST", body, "409 Conflict", false, true);
            macroRequest("POST", body + "&activity_ack=2", "400 Bad Request", false, true);
            macroRequest("POST", body + "&activity_ack=1", "200 OK", false, true);
            midi.scripts.syncMacros();
            const auto graph = audio.routingGraphPublished;
            audio.routingGraphPublished.thingCount = 1;
            strcpy(audio.routingGraphPublished.things[0].id, "activity_mic");
            audio.routingGraphPublished.things[0].inputs = 0;
            audio.routingGraphPublished.things[0].outputs = 1;
            audio.nodeChannelLevels[0][0].store(0);
            midi.scripts.pollDeviceActivity(100);
            assert(midi.scripts.macroQueueCount == 0);
            audio.nodeChannelLevels[0][0].store(.1f);
            midi.scripts.pollDeviceActivity(199);
            assert(midi.scripts.macroQueueCount == 0);
            midi.scripts.pollDeviceActivity(200);
            assert(midi.scripts.macroQueueCount == 1 && midi.scripts.macroQueue[0].event.active);
            midi.scripts.pollDeviceActivity(300);
            assert(midi.scripts.macroQueueCount == 1);
            audio.nodeChannelLevels[0][0].store(.001f);
            midi.scripts.pollDeviceActivity(400);
            assert(midi.scripts.macroQueueCount == 1 && !midi.scripts.macroQueue[0].event.active);
            midi.scripts.macroQueueCount = 0;
            midi.scripts.pollDeviceActivity(500);
            assert(midi.scripts.macroQueueCount == 0);
            audio.nodeChannelLevels[0][0].store(.1f);
            midi.scripts.pollDeviceActivity(600);
            assert(midi.scripts.macroQueueCount == 1);
            midi.scripts.stopMacros();
            midi.scripts.syncMacros();
            assert(midi.scripts.deviceActivity[1].count == 1 &&
                   midi.scripts.deviceActivity[1].devices[0].active);
            audio.routingGraphPublished.thingCount = 0;
            midi.scripts.macroQueueCount = SCRIPTS_MAX;
            for (auto &entry : midi.scripts.macroQueue) entry.event.kind = ScriptEventKind::Run;
            midi.scripts.pollDeviceActivity(700);
            assert(midi.scripts.deviceActivity[1].devices[0].active);
            midi.scripts.macroQueueCount = 0;
            midi.scripts.pollDeviceActivity(800);
            assert(midi.scripts.macroQueueCount == 1 &&
                   !midi.scripts.macroQueue[0].event.active);
            audio.routingGraphPublished = graph;
            midi.scripts.stopMacros();
        }
        std::string strictScript = "id=" + std::to_string(midiId) +
            "&name_hex=" + scriptHexEncode("Strict callbacks") +
            "&midi_enabled=0&channel=5&note=66&script_hex=" +
            scriptHexEncode("hook('run',function() end)");
        macroRequest("POST", strictScript + "&hook_mode=0", "400 Bad Request", false, true);
        macroRequest("POST", strictScript + "&keys=CTRL+A", "400 Bad Request", false, true);
        saveCallbacks("log('top-level sequence')", "400 Bad Request");
        saveCallbacks("", "400 Bad Request");
        saveCallbacks("hook('sound_finish',function(e) state.count=(state.count or 0)+1 end)");
        auto callbacksSaved = config.readMidiMapFile();
        assert(callbacksSaved.chords[1].hookMode && callbacksSaved.chords[1].eventMask == 16);
        macroRequest("GET", "", "\"hook_mode\":true");
        macroRequest("GET", "", "{\"scripts\":[", false, true);
        macroRequest("POST", "id=" + std::to_string(midiId), "callback script has no run hook", true);
        assert(!midi.scripts.macroQueueCount);
        saveCallbacks("hook('bogus',function() end)", "400 Bad Request");
        saveCallbacks("log('must not execute'); hook('run',function() end)", "400 Bad Request");
        assert(config.readMidiMapFile().chords[1].eventMask == 16);
        std::string addon =
            "local seen=0; "
            "local function count(e) seen=seen+1; assert(seen==1); "
            "state.count=(state.count or 0)+1; state.kind=e.type end; "
            "hook('run',count); hook('note_off',count); hook('cc',count); "
            "hook('sound_finish',count); hook('device_connect',count)";
        addon += "\n--" + std::string(SCRIPT_STORAGE_MAX - 1 - addon.size() - 3, 'x');
        assert(addon.size() == SCRIPT_STORAGE_MAX - 1);
        saveCallbacks(addon);
        callbacksSaved = config.readMidiMapFile();
        assert(callbacksSaved.chords[1].eventMask == 182);
        assert(!strcmp(callbacksSaved.chords[1].script, addon.c_str()));
        assert(midi.scripts.macroEventMasks[1] == 182);
        macroRequest("GET", "", scriptHexEncode(addon.c_str()).c_str());
        saveCallbacks(addon + "x", "400 Bad Request");
        assert(!strcmp(config.readMidiMapFile().chords[1].script, addon.c_str()));
        for (unsigned i = 1; i <= 2; ++i) {
            macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true, true);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(hookState("count").integerValue == i);
            assert(!strcmp(hookState("kind").stringValue, "run") && !midi.scripts.macroErrors[1][0]);
        }
        ScriptEvent addonRelease{5, 66, 0, false};
        addonRelease.kind = ScriptEventKind::NoteOff;
        midi.scripts.dispatchMacroEvent(addonRelease);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("count").integerValue == 3 && !strcmp(hookState("kind").stringValue, "note_off"));
        addonRelease.kind = ScriptEventKind::ControlChange;
        midi.scripts.dispatchMacroEvent(addonRelease);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("count").integerValue == 4 && !strcmp(hookState("kind").stringValue, "cc"));
        ScriptEvent addonFinish{};
        addonFinish.kind = ScriptEventKind::SoundFinish;
        addonFinish.pressed = false;
        midi.scripts.dispatchMacroEvent(addonFinish);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("count").integerValue == 5 && !strcmp(hookState("kind").stringValue, "sound_finish"));
        midi.scripts.dispatchMacroEvent(connection);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("count").integerValue == 6 && !strcmp(hookState("kind").stringValue, "device_connect"));
        assert(!midi.scripts.macroErrors[1][0]);

        std::string configScript = "id=" + std::to_string(midiId) +
            "&name_hex=" + scriptHexEncode("Config hook") +
            "&midi_enabled=0&channel=0&note=0&keys=&script_hex=" +
            scriptHexEncode("config.write('volumes.txt','sfx=0.5\\n')");
        macroRequest("POST", configScript, "409 Conflict");
        macroRequest("POST", configScript + "&config_write_ack=2", "400 Bad Request");
        macroRequest("POST", configScript + "&config_write_ack=1", "200 OK");
        assert(config.readMidiMapFile().chords[1].configWriteAllowed);
        macroRequest("GET", "", "\"config_write_allowed\":true");
        assert(access("config/volumes.txt", F_OK) != 0);
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        char configText[128]{};
        size_t configLength = 0;
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_OK);
        assert(!strcmp(configText, "sfx=0.5\n"));
        assert(!midi.scripts.macroErrors[1][0]);
        assert(unlink("config/volumes.txt") == 0);
        saveCallbacks("hook('boot',function(e) assert(e.source=='system'); "
                      "state.boots=(state.boots or 0)+1 end); "
                      "hook('timer',function(e) assert(e.source=='system'); "
                      "state.ticks=(state.ticks or 0)+1 end)", "200 OK", true);
        assert(config.readMidiMapFile().chords[1].eventMask == 768);
        initBootRecovery();
        pollBootRecovery(0);
        const uint64_t startupAt = testNowMs;
        midi.scripts.pollScriptLifecycle(testNowMs, bootStartupStable());
        assert(!midi.scripts.macroQueueCount && !midi.scripts.bootHooksDispatched);
        testNowMs = startupAt + (BOOT_RECOVERY_CONFIRM_SECONDS - 1) * 1000;
        pollBootRecovery(0);
        midi.scripts.pollScriptLifecycle(testNowMs, bootStartupStable());
        assert(!midi.scripts.macroQueueCount && !bootStartupStable());
        testNowMs = startupAt + BOOT_RECOVERY_CONFIRM_SECONDS * 1000;
        pollBootRecovery(0);
        assert(bootStartupStable());
        midi.scripts.pollScriptLifecycle(testNowMs, bootStartupStable());
        assert(midi.scripts.macroQueueCount == 1);
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("boots").integerValue == 1);
        midi.scripts.pollScriptLifecycle(testNowMs + 999, true);
        assert(!midi.scripts.macroQueueCount);
        testNowMs += 1000;
        midi.scripts.pollScriptLifecycle(testNowMs, true);
        assert(midi.scripts.macroQueueCount == 1);
        midi.scripts.pollScriptLifecycle(testNowMs + 1000, true);
        assert(midi.scripts.macroQueueCount == 1);
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("ticks").integerValue == 1 && hookState("boots").integerValue == 1);
        midi.scripts.pollScriptLifecycle(testNowMs + 5000, true);
        assert(midi.scripts.macroQueueCount == 1);
        testNowMs += 5000;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("ticks").integerValue == 2 && hookState("boots").integerValue == 1);
        saveCallbacks("hook('boot',function() state.late=true end)");
        midi.scripts.pollScriptLifecycle(testNowMs + 1000, true);
        assert(!midi.scripts.macroQueueCount && midi.scripts.bootHooksDispatched);
        saveCallbacks("hook('run',function() system.restart() end)", "409 Conflict");
        saveCallbacks("hook('run',function() system.restart(); error('abort') end)", "200 OK", true);
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(scriptRestartRequests == 0 && strstr(midi.scripts.macroErrors[1], "abort"));
        saveCallbacks("hook('run',function() system.restart() end)", "200 OK", true);
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(scriptRestartRequests == 1 && strstr(midi.scripts.macroErrors[1], "system.restart failed"));
        saveCallbacks("hook('run',function() settings.set('midi_passthrough','unmapped') end)",
                      "200 OK", true);
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(config.readConfigFile().midiPassthrough == 1 && !midi.scripts.macroErrors[1][0]);
        {
            BluetoothContext bluetooth(&app);
            bluetooth.deviceCount = 1;
            bluetooth.devices[0] = {};
            assert(bt::parseAddress("AA:BB:CC:DD:EE:FF", &bluetooth.devices[0].address));
            strcpy(bluetooth.devices[0].name, "Test phone");
            bluetooth.devices[0].paired = true;
            memset(bluetooth.devices[0].linkKey, 0xA5, sizeof(bluetooth.devices[0].linkKey));
            saveCallbacks("hook('bluetooth_change',function(e) assert(e.source=='bluetooth'); "
                          "local b=bluetooth.devices(); assert(b.ready and #b.devices==1); "
                          "assert(b.devices[1].address=='AA:BB:CC:DD:EE:FF'); "
                          "assert(b.devices[1].linkKey==nil and b.devices[1].link_key==nil); "
                          "state.changes=(state.changes or 0)+1 end); "
                          "hook('run',function() bluetooth.connect('AA:BB:CC:DD:EE:FF') end)",
                          "200 OK", true);
            midi.scripts.pollScriptLifecycle(testNowMs, true);
            assert(!midi.scripts.macroQueueCount);
            bluetooth.scanning = true;
            midi.scripts.pollScriptLifecycle(testNowMs + 1, true);
            assert(midi.scripts.macroQueueCount == 1);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(hookState("changes").integerValue == 1 && !midi.scripts.macroErrors[1][0]);
            midi.scripts.pollScriptLifecycle(testNowMs + 1, true);
            assert(!midi.scripts.macroQueueCount);
            saveCallbacks("hook('bluetooth_connect',function(e) "
                          "assert(e.device=='AA:BB:CC:DD:EE:FF' and e.source=='bluetooth'); "
                          "state.connected=(state.connected or 0)+1 end); "
                          "hook('bluetooth_disconnect',function(e) "
                          "assert(e.device=='AA:BB:CC:DD:EE:FF'); "
                          "state.disconnected=(state.disconnected or 0)+1 end)",
                          "200 OK", true);
            assert(config.readMidiMapFile().chords[1].eventMask == 98304);
            bluetooth.linkStatus[0].used = true;
            bluetooth.linkStatus[0].address = bluetooth.devices[0].address;
            bluetooth.linkStatus[0].inputConnected = true;
            midi.scripts.pollScriptLifecycle(testNowMs + 1, false);
            assert(!midi.scripts.macroQueueCount);
            midi.scripts.macroQueueCount = SCRIPTS_MAX;
            midi.scripts.pollScriptLifecycle(testNowMs + 1, true);
            assert(midi.scripts.macroQueueCount == SCRIPTS_MAX);
            midi.scripts.macroQueueCount = 0;
            midi.scripts.pollScriptLifecycle(testNowMs + 1, true);
            assert(midi.scripts.macroQueueCount == 1);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(hookState("connected").integerValue == 1);
            midi.scripts.pollScriptLifecycle(testNowMs + 1, true);
            assert(!midi.scripts.macroQueueCount);
            bluetooth.linkStatus[0].inputConnected = false;
            midi.scripts.pollScriptLifecycle(testNowMs + 2, true);
            assert(midi.scripts.macroQueueCount == 1);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(hookState("disconnected").integerValue == 1);
            saveCallbacks("hook('run',function() bluetooth.connect('AA:BB:CC:DD:EE:FF') end)",
                          "200 OK", true);
            macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(scriptBluetoothRequests == 1 && strstr(midi.scripts.macroErrors[1], "Bluetooth request rejected"));
            scriptBluetoothResult = RET_OK;
            macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(scriptBluetoothRequests == 2 && !midi.scripts.macroErrors[1][0]);
            saveCallbacks("hook('run',function() bluetooth.media_key('AA:BB:CC:DD:EE:FF','pause') end)",
                          "200 OK", true);
            macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(scriptBluetoothRequests == 3 && !midi.scripts.macroErrors[1][0]);
            saveCallbacks("hook('bluetooth_media_key',function(e) "
                          "assert(e.source=='bluetooth' and e.device=='AA:BB:CC:DD:EE:FF'); "
                          "assert(e.key=='pause'); state.presses=(state.presses or 0)+(e.pressed and 1 or 0); "
                          "state.releases=(state.releases or 0)+(e.pressed and 0 or 1) end)",
                          "200 OK", true);
            assert(config.readMidiMapFile().chords[1].eventMask == 8192);
            bluetooth.queueMediaEvent(bluetooth.devices[0].address, {0x46, true});
            bluetooth.queueMediaEvent(bluetooth.devices[0].address, {0x46, false});
            midi.scripts.pollBluetoothMediaEvents();
            assert(midi.scripts.macroQueueCount == 2 && !bluetooth.mediaEventCount);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            testNowMs += 20;
            midi.scripts.pollMacros(testNowMs);
            assert(hookState("presses").integerValue == 1);
            assert(hookState("releases").integerValue == 1 && !midi.scripts.macroErrors[1][0]);
            // Wraparound and overflow reporting preserve FIFO order.
            bluetooth.mediaEventHead = BluetoothContext::MEDIA_EVENTS_MAX - 1;
            for (unsigned i = 0; i < BluetoothContext::MEDIA_EVENTS_MAX + 3; ++i)
                bluetooth.queueMediaEvent(bluetooth.devices[0].address, {0x46, (i % 2) == 0});
            assert(bluetooth.mediaEventCount == BluetoothContext::MEDIA_EVENTS_MAX);
            assert(bluetooth.mediaEventsDropped == 3);
            BluetoothMediaEvent queued{};
            for (unsigned i = 0; i < BluetoothContext::MEDIA_EVENTS_MAX; ++i) {
                assert(bluetooth.popMediaEvent(queued));
                assert(queued.key.operation == 0x46 && queued.key.pressed == ((i % 2) == 0));
            }
            assert(!bluetooth.popMediaEvent(queued));
            bluetooth.queueMediaEvent(bluetooth.devices[0].address, {0x46, true});
            bluetooth.queueMediaEvent(bluetooth.devices[0].address, {0x46, false});
            midi.scripts.pollBluetoothMediaEvents();
            assert(midi.scripts.macroQueueCount == 2 && !bluetooth.mediaEventsDropped);
            midi.scripts.stopMacros();
            saveCallbacks("hook('bluetooth_media_key',function(e) "
                          "if e.pressed and e.key=='pause' then tap('MEDIA_PAUSE') end end)",
                          "200 OK", true);
            int mediaKeyboard[2];
            assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, mediaKeyboard) == 0);
            const int previousMediaFd = midi.scripts.usb.mediaFd;
            const bool previousKeyboardEnabled = midi.scripts.usb.keyboardEnabled;
            const auto previousUsbMode = midi.scripts.usb.mode;
            const auto previousUsbProbeMs = midi.scripts.usb.nextProbeMs;
            midi.scripts.usb.mediaFd = mediaKeyboard[0];
            midi.scripts.usb.mode = 1;
            midi.scripts.usb.nextProbeMs = UINT64_MAX;
            midi.scripts.usb.keyboardEnabled = midi.keyboardEnabled = true;
            midi.scripts.macroUsbGeneration = midi.scripts.usb.sessionGeneration;
            const uint8_t pause[] = {0x10, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0x46, 0x00};
            const uint8_t pauseRelease[] = {0x20, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0xc6, 0x00};
            for (const uint8_t *packet : {pause, pauseRelease}) {
                uint8_t response[8]{};
                bt::MediaKey key{};
                bool hasKey = false;
                assert(bt::avrcpResponse(packet, 8, response, sizeof(response), key, hasKey) == 8);
                assert(hasKey && response[3] == 0x09);
                bluetooth.queueMediaEvent(bluetooth.devices[0].address, key);
            }
            midi.scripts.pollBluetoothMediaEvents();
            testNowMs += 20;
            stepMacro(testNowMs);
            uint8_t report[3]{};
            assert(read(mediaKeyboard[1], report, sizeof(report)) == sizeof(report));
            assert(report[0] == SCRIPT_MEDIA_REPORT_ID && report[1] == 0xb1 && report[2] == 0);
            testNowMs += 30;
            stepMacro(testNowMs);
            assert(read(mediaKeyboard[1], report, sizeof(report)) == sizeof(report));
            assert(report[0] == SCRIPT_MEDIA_REPORT_ID && !report[1] && !report[2]);
            testNowMs += 20;
            stepMacro(testNowMs);
            assert(read(mediaKeyboard[1], report, sizeof(report)) < 0 && errno == EAGAIN);
            testNowMs += 20;
            stepMacro(testNowMs);
            assert(read(mediaKeyboard[1], report, sizeof(report)) < 0 && errno == EAGAIN);
            assert(!midi.scripts.macroErrors[1][0] && !midi.scripts.macroQueueCount);
            midi.scripts.stopMacros();
            close(mediaKeyboard[0]);
            close(mediaKeyboard[1]);
            midi.scripts.usb.mediaFd = previousMediaFd;
            midi.scripts.usb.keyboardEnabled = previousKeyboardEnabled;
            midi.scripts.usb.mode = previousUsbMode;
            midi.scripts.usb.nextProbeMs = previousUsbProbeMs;
            midi.keyboardEnabled = false;
        }
        saveCallbacks(
            "ui.option('enabled',{label='Enabled',type='boolean',default=true}); "
            "ui.option('level',{label='Level',type='number',default=50,min=0,max=100}); "
            "ui.option('name',{label='Name',type='string',default='default'}); "
            "ui.option('count',{label='Count',type='int',default=1,min=0,max=10}); "
            "ui.option('mode',{label='Mode',type='enum',default='one',choices={'one','two'}}); "
            "ui.button('apply','<Apply>'); "
            "hook('config_change',function(e) state.key=e.key; state.value=e.value; "
            "assert(script_config.get(e.key)==e.value) end); "
            "hook('ui',function(e) assert(e.key=='apply' and e.value==nil); state.applied=true end); "
            "hook('run',function() storage.write('private.bin','A\\0B'); "
            "script_config.set('starts',script_config.get('starts',0)+1) end)");
        macroRequest("GET", "", "\"type\":\"number\",\"value\":50", false, true);
        auto controlRequest = [&](const std::string &body, const char *expected) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleScriptControl(&http, sockets[0], "POST", body.data(), body.size()) == 0);
            assert(shutdown(sockets[0], SHUT_WR) == 0);
            std::string response;
            char buffer[2048];
            ssize_t got;
            while ((got = read(sockets[1], buffer, sizeof(buffer))) > 0)
                response.append(buffer, static_cast<size_t>(got));
            if (response.find(expected) == std::string::npos)
                fprintf(stderr, "Expected %s, got %s\n", expected, response.c_str());
            assert(response.find(expected) != std::string::npos);
            close(sockets[0]);
            close(sockets[1]);
        };
        const std::string controlId = "id=" + std::to_string(midiId);
        auto option = [&](const char *key, const char *value, const char *status = "200 OK") {
            controlRequest(controlId + "&key_hex=" + scriptHexEncode(key) +
                           "&value_hex=" + scriptHexEncode(value), status);
        };
        option("level", "70");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("value").numberValue == 70 && !midi.scripts.macroErrors[1][0]);
        option("enabled", "false");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!hookState("value").booleanValue);
        option("name", "<unsafe>&text");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!strcmp(hookState("value").stringValue, "<unsafe>&text"));
        macroRequest("GET", "", "\"type\":\"number\",\"value\":70", false, true);
        option("level", "101", "400 Bad Request");
        option("level", "nan", "400 Bad Request");
        option("enabled", "1", "400 Bad Request");
        option("unknown", "x", "404 Not Found");
        controlRequest(controlId + "&key_hex=" + scriptHexEncode("apply"), "button queued");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("applied").booleanValue && !midi.scripts.macroErrors[1][0]);
        controlRequest(controlId + "&key_hex=" + scriptHexEncode("apply") + "&value_hex=31",
                       "400 Bad Request");
        controlRequest(controlId + "&id=1&key_hex=31", "400 Bad Request");
        const std::string dataDirectory = "config/scripts/" + std::to_string(midiId);
        ScriptStorage privateStorage(midiId);
        ScriptState savedOptions{};
        assert(privateStorage.readSettings(savedOptions) == RET_OK && savedOptions.count == 3);
        assert(access((dataDirectory + "/private.bin").c_str(), F_OK) != 0);
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        std::string binary;
        assert(privateStorage.readFile("private.bin", binary) == RET_OK && binary == std::string("A\0B", 3));
        assert(privateStorage.readSettings(savedOptions) == RET_OK && savedOptions.count == 4);
        macroRequest("GET", "", "\"choices\":[\"one\",\"two\"]", false, true);
        option("count", "1.5", "400 Bad Request");
        option("count", "9007199254740992", "400 Bad Request");
        option("mode", "invalid", "400 Bad Request");
        option("count", "3");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(hookState("value").numberIsInteger && hookState("value").integerValue == 3);
        option("mode", "two");
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!strcmp(hookState("value").stringValue, "two"));
        const uint32_t orphanId = saveNamed("Temporary storage owner", "log('temporary')");
        ScriptStorage orphan(orphanId);
        assert(orphan.writeFile("owned.txt", "private", 7) == RET_OK);
        macroRequest("DELETE", "id=" + std::to_string(orphanId), "200 OK");
        const uint32_t replacementId = saveNamed("New isolated script", "log('replacement')");
        assert(replacementId > orphanId);
        ScriptStorage replacement(replacementId);
        std::string isolated;
        assert(replacement.readFile("owned.txt", isolated) == RET_ERR && errno == ENOENT);
        macroRequest("DELETE", "id=" + std::to_string(replacementId), "200 OK");
        assert(orphan.removeFile("owned.txt") == RET_OK);
        assert(rmdir(("config/scripts/" + std::to_string(orphanId)).c_str()) == 0);
        for (unsigned i = 0; i < SCRIPTS_MAX; ++i)
            controlRequest(controlId + "&key_hex=" + scriptHexEncode("apply"), "200 OK");
        option("level", "80", "409 Conflict");
        assert(privateStorage.readSettings(savedOptions) == RET_OK);
        for (unsigned i = 0; i < savedOptions.count; ++i)
            if (!strcmp(savedOptions.entries[i].key, "level")) assert(savedOptions.entries[i].numberValue == 70);
        midi.scripts.stopMacros();
        const std::string settingsPath = dataDirectory + "/.settings";
        assert(unlink(settingsPath.c_str()) == 0);
        assert(mkdir(settingsPath.c_str(), 0700) == 0);
        option("level", "80", "500 Internal Server Error");
        assert(!midi.scripts.macroQueueCount);
        macroRequest("GET", "", "\"ui_error_hex\":", false, true);
        assert(rmdir(settingsPath.c_str()) == 0);
        ScriptStateEntry restored{};
        strcpy(restored.key, "level");
        restored.kind = ScriptValueKind::Number;
        restored.numberValue = 70;
        assert(privateStorage.setSetting(restored) == RET_OK);
        saveCallbacks("hook('run',function() assert(script_config.get('level')==70); "
                      "assert(storage.read('private.bin')=='A\\0B') end)");
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!midi.scripts.macroErrors[1][0]);
        saveCallbacks("hook('run',function() storage.write('abort.bin','bad'); "
                      "script_config.set('level',80); error('abort storage') end)");
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(strstr(midi.scripts.macroErrors[1], "abort storage"));
        assert(privateStorage.readFile("abort.bin", binary) == RET_ERR && errno == ENOENT);
        assert(privateStorage.readSettings(savedOptions) == RET_OK);
        for (unsigned i = 0; i < savedOptions.count; ++i)
            if (!strcmp(savedOptions.entries[i].key, "level")) assert(savedOptions.entries[i].numberValue == 70);
        saveCallbacks("hook('run',function() storage.remove('private.bin') end)");
        macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        testNowMs += 20;
        midi.scripts.pollMacros(testNowMs);
        assert(!midi.scripts.macroErrors[1][0] && privateStorage.readFile("private.bin", binary) == RET_ERR);
        assert(unlink((dataDirectory + "/.settings").c_str()) == 0);
        assert(rmdir(dataDirectory.c_str()) == 0);
        assert(rmdir("config/scripts") == 0);
        hookScript(1, "state.count=(state.count or 0)+1");
        for (unsigned i = 0; i < SCRIPTS_MAX; ++i)
            macroRequest("POST", "id=" + std::to_string(midiId), "200 OK", true);
        macroRequest("POST", "id=" + std::to_string(midiId), "409 Conflict", true);
        midi.disconnect();
        close(midiInput[1]);
        close(usbKeyboard[1]);
        testClockEnabled = false;
    }

    {
        char configText[SCRIPT_CONFIG_READ_MAX + 1]{};
        size_t configLength = 0;
        assert(config.readScriptConfig("bluetooth.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        assert(config.readScriptConfig("../config.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        assert(symlink("config.txt", "config/volumes.txt") == 0);
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        assert(unlink("config/volumes.txt") == 0);
        assert(mkdir("config/volumes.txt", 0700) == 0);
        assert(config.writeScriptConfig("volumes.txt", "sfx=1\n", 6) == RET_ERR);
        assert(rmdir("config/volumes.txt") == 0);
        assert(config.writeScriptConfig("volumes.txt", "sfx=1\n", 6) == RET_OK);
        ScriptState state{};
        ScriptPlan plan{};
        char error[256]{};
        ScriptEvent event{};
        assert(scriptEvaluate("local s=settings.get(); assert(s.midi_passthrough=='unmapped'); "
                                  "assert(value_type(s.keyboard_macros)=='boolean')",
                                  event, state, plan, error, sizeof(error), &config));
        assert(scriptEvaluate("settings.set('usb_capture_channels',16)",
                                  event, state, plan, error, sizeof(error), &config, true));
        assert(plan.count == 1 && plan.actions[0].kind == ScriptKind::SettingsSet &&
               plan.actions[0].setting.numberValue == 16);
        for (const char *invalid : {
                "settings.set('usb_capture_channels',17)", "settings.set('usb_sample_size',0)",
                "settings.set('keyboard_macros',1)", "settings.set('midi_passthrough','invalid')",
                "settings.set('unknown',true)", "bluetooth.connect('../config.txt')",
                "bluetooth.auto_connect('AA:BB:CC:DD:EE:FF',1)",
                "bluetooth.connect('00:00:00:00:00:00')", "system.logs('config.txt')",
                "system.logs('stdout',129)", "system.restart(1)"}) {
            assert(!scriptEvaluate(invalid, event, state, plan, error, sizeof(error), &config, true));
            assert(error[0] && plan.count == 0);
        }
        assert(!scriptEvaluate("settings.set('keyboard_macros',true)",
                                   event, state, plan, error, sizeof(error), &config));
        FILE *log = fopen("stdout.log", "w");
        assert(log && fputs("first\nsecond\nlast\n", log) >= 0 && fclose(log) == 0);
        assert(scriptEvaluate("assert(system.logs('stdout',2)=='second\\nlast\\n')",
                                  event, state, plan, error, sizeof(error), &config));
        assert(!scriptEvaluate("for i=1,5 do system.logs() end",
                                   event, state, plan, error, sizeof(error), &config));
        assert(strstr(error, "read limit"));
        assert(!scriptEvaluate("system.logs('stderr')",
                                   event, state, plan, error, sizeof(error), &config));
        assert(unlink("stdout.log") == 0);
        assert(scriptEvaluate("assert(config.read('volumes.txt')=='sfx=1\\n'); "
                                  "assert(config.lines('volumes.txt')[1]=='sfx=1')",
                                  event, state, plan, error, sizeof(error), &config));
        assert(!scriptEvaluate("for i=1,5 do config.read('volumes.txt') end",
                                   event, state, plan, error, sizeof(error), &config));
        assert(strstr(error, "read limit"));
        assert(!scriptEvaluate("config.write('volumes.txt','sfx=0\\n'); error('abort')",
                                   event, state, plan, error, sizeof(error), &config, true));
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_OK);
        assert(!strcmp(configText, "sfx=1\n"));
        FILE *fp = fopen("config/volumes.txt", "w");
        assert(fp);
        std::string line = std::string(511, 'x') + "\n";
        for (unsigned i = 0; i < 128; ++i)
            assert(fwrite(line.data(), 1, line.size(), fp) == line.size());
        assert(fclose(fp) == 0);
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_OK);
        assert(configLength == SCRIPT_CONFIG_READ_MAX);
        assert(scriptEvaluate("assert(#config.read('volumes.txt')==65536)",
                                  event, state, plan, error, sizeof(error), &config));
        assert(scriptEvaluate("local lines=config.lines('volumes.txt'); assert(#lines==128 and #lines[1]==511)",
                                  event, state, plan, error, sizeof(error), &config));
        fp = fopen("config/volumes.txt", "w");
        assert(fp);
        std::string oversized(SCRIPT_CONFIG_READ_MAX + 1, 'x');
        assert(fwrite(oversized.data(), 1, oversized.size(), fp) == oversized.size());
        assert(fclose(fp) == 0);
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        fp = fopen("config/volumes.txt", "w");
        assert(fp && fwrite("x\0y", 1, 3, fp) == 3);
        assert(fclose(fp) == 0);
        assert(config.readScriptConfig("volumes.txt", configText, sizeof(configText), &configLength) == RET_ERR);
        assert(unlink("config/volumes.txt") == 0);
    }

    // MIDI soundboard upload, synth linking, trigger validation, and deletion cleanup.
    {
        Audiox sbApp;
        ConfigStore sbConfig(&sbApp);
        AudioContext sbAudio(&sbApp);
        MidiContext sbMidi(&sbApp);
        HttpServer sbHttp(&sbApp);

        // Minimal SMF Format 0 file: MThd (len=6, fmt=0, tracks=1, ppqn=480) + MTrk with Tempo 500000 + NoteOn A4 + NoteOff A4 + EOT.
        const uint8_t validMidi[] = {
            'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 0x01, 0xE0,
            'M', 'T', 'r', 'k', 0, 0, 0, 20,
            0x00, 0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20,
            0x00, 0x90, 69, 100,
            0x83, 0x60, 0x80, 69, 0,
            0x00, 0xFF, 0x2F, 0x00
        };
        std::vector<AudioMidiClipEvent> parsed;
        uint32_t durFrames = 0;
        assert(parseStandardMidiFile(validMidi, sizeof(validMidi), SAMPLE_RATE, &parsed, &durFrames) == RET_OK);
        assert(parsed.size() == 2 && durFrames > 0);
        assert(parsed[0].status == 0x90 && parsed[0].data0 == 69 && parsed[0].data1 == 100 && parsed[0].frame == 0);
        assert(parsed[1].status == 0x80 && parsed[1].data0 == 69);

        const uint8_t badMidi[] = {'B', 'A', 'D', '!', 0, 0, 0, 0};
        assert(parseStandardMidiFile(badMidi, sizeof(badMidi), SAMPLE_RATE, &parsed, &durFrames) == RET_ERR);

        auto sendReq = [&](const char *method, const char *path, const void *body = nullptr, size_t len = 0) {
            int socks[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, socks) == 0);
            if (strcmp(method, "PUT") == 0 && strncmp(path, "/api/rootfs/", 12) == 0) {
                assert(handleApiPutRootfs(&sbHttp, socks[0], path, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(path, HTTP_MIDI_TUNING_PATH) == 0) {
                assert(handleMidiTuning(&sbHttp, socks[0], method, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(path, HTTP_MIDI_TUNING_SCALA_PATH) == 0) {
                assert(handleMidiTuningScala(&sbHttp, socks[0], method, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(path, HTTP_FEATURES_PATH) == 0) {
                assert(handleFeatures(&sbHttp, socks[0], method, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(path, HTTP_EASY_MODE_PATH) == 0) {
                assert(handleEasyMode(&sbHttp, socks[0], method, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(method, "DELETE") == 0) {
                assert(handleApiDeleteRootfs(&sbHttp, socks[0], path) == 0);
            } else if (strcmp(path, HTTP_SOUNDBOARD_SYNTHS_PATH) == 0) {
                assert(handleSoundboardSynths(&sbHttp, socks[0], method, path) == 0);
            } else if (strcmp(path, HTTP_SOUNDBOARD_SYNTH_SET_PATH) == 0) {
                assert(handleSoundboardSynthSet(&sbHttp, socks[0], method, path, static_cast<const char *>(body), len) == 0);
            } else if (strcmp(path, HTTP_SOUNDBOARD_EDO_SET_PATH) == 0) {
                assert(handleSoundboardEdoSet(&sbHttp, socks[0], method, path, static_cast<const char *>(body), len) == 0);
            } else if (strncmp(path, HTTP_SOUNDBOARD_TRIGGER_PREFIX, strlen(HTTP_SOUNDBOARD_TRIGGER_PREFIX)) == 0) {
                assert(handleSoundboardTrigger(&sbHttp, socks[0], method, path, HTTP_SOUNDBOARD_TRIGGER_PREFIX, 0) == 0);
            } else {
                assert(false);
            }
            assert(shutdown(socks[0], SHUT_WR) == 0);
            std::string reply;
            char buf[2048];
            ssize_t n;
            while ((n = read(socks[1], buf, sizeof(buf))) > 0) reply.append(buf, n);
            close(socks[0]);
            close(socks[1]);
            return reply;
        };

        // Storing a valid .mid file makes it appear in listSoundboardFiles and load into sfxSlots.
        assert(sendReq("PUT", "/api/rootfs/sfx/melody.mid", validMidi, sizeof(validMidi)).find("200 OK") != std::string::npos);
        assert(access("sfx/melody.mid", F_OK) == 0);
        assert(sbAudio.reloadSfxBank() == RET_OK);

        char sbFiles[SOUNDBOARD_ORDER_MAX][MIDI_SFX_PATH_MAX]{};
        uint32_t sbCount = 0;
        assert(sbConfig.listSoundboardFiles(sbFiles, SOUNDBOARD_ORDER_MAX, &sbCount) == RET_OK);
        bool sawMelody = false;
        for (uint32_t i = 0; i < sbCount; ++i) {
            if (strcmp(sbFiles[i], "melody.mid") == 0) sawMelody = true;
        }
        assert(sawMelody);

        // Unlinked trigger fails with 409 Conflict when neither an active instrument nor a sampler WAV exists.
        sbAudio.samplerSlotIndex.store(-1, std::memory_order_release);
        assert(sendReq("POST", "/api/soundboard/trigger/melody.mid").find("409 Conflict") != std::string::npos);

        // With a loaded WAV sample and no active instrument, unlinked MIDI plays via the sampler.
        free(sbAudio.sfxSlots[0].pcm);
        sbAudio.sfxSlots[0] = {};
        sbAudio.sfxSlots[0].loaded = 1;
        sbAudio.sfxSlots[0].isMidi = 0;
        strcpy(sbAudio.sfxSlots[0].name, "sample.wav");
        sbAudio.sfxSlots[0].channels = 1;
        sbAudio.sfxSlots[0].frames = 8;
        sbAudio.sfxSlots[0].sampleRate = SAMPLE_RATE;
        sbAudio.sfxSlots[0].sampleCount = 8;
        sbAudio.sfxSlots[0].pcm = static_cast<int16_t *>(calloc(8, sizeof(int16_t)));
        sbAudio.samplerSlotIndex.store(0, std::memory_order_release);
        bool follow = false, samplerFallback = false;
        char resolved[64]{};
        assert(sbAudio.resolveMidiSoundTarget("melody.mid", resolved, sizeof(resolved), nullptr, &follow, &samplerFallback));
        assert(follow && samplerFallback && !resolved[0]);
        assert(sendReq("POST", "/api/soundboard/trigger/melody.mid").find("200 OK") != std::string::npos);
        const AudioSfxTriggerEvent &samplerEv = sbAudio.sfxQueue[(sbAudio.sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP];
        assert(samplerEv.followActive == 1U && !samplerEv.targetId[0]);

        // Create a non-MIDI effect (gain) and MIDI synth effects (piano, harp).
        char gainId[64]{}, pianoId[64]{}, harpId[64]{};
        assert(sbAudio.createEffect("gain", gainId, sizeof(gainId)) == RET_OK);
        assert(sbAudio.createEffect("piano", pianoId, sizeof(pianoId)) == RET_OK);
        assert(sbAudio.createEffect("harp", harpId, sizeof(harpId)) == RET_OK);
        (void)sbAudio.setEffectEnabled(pianoId, 0U);
        (void)sbAudio.setEffectEnabled(harpId, 0U);

        // When unlinked and an active instrument is selected, trigger plays via activeInstrumentId and follows it.
        sbMidi.setActiveInstrument(harpId);
        assert(sbAudio.resolveMidiSoundTarget("melody.mid", resolved, sizeof(resolved), nullptr, &follow, &samplerFallback));
        assert(follow && !samplerFallback && strcmp(resolved, harpId) == 0);
        assert(sendReq("POST", "/api/soundboard/trigger/melody.mid").find("200 OK") != std::string::npos);
        const AudioSfxTriggerEvent &harpEv = sbAudio.sfxQueue[(sbAudio.sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP];
        assert(harpEv.followActive == 1U && strcmp(harpEv.targetId, harpId) == 0);
        audiox::effects::SlotParams harpAfter = {};
        assert(sbAudio.getEffectParams(harpId, &harpAfter) == RET_OK && harpAfter.enabled == 1U);

        // Reject linking to a non-MIDI effect.
        const std::string badLink = std::string("sfx=melody.mid&effect_id=") + gainId;
        assert(sendReq("POST", "/api/soundboard/synth/set", badLink.data(), badLink.size()).find("409 Conflict") != std::string::npos);

        // Explicit link overrides the active instrument, and unlinking returns to the active instrument.
        const std::string goodLink = std::string("sfx=melody.mid&effect_id=") + pianoId;
        assert(sendReq("POST", "/api/soundboard/synth/set", goodLink.data(), goodLink.size()).find("200 OK") != std::string::npos);
        assert(sbAudio.resolveMidiSoundTarget("melody.mid", resolved, sizeof(resolved)) && strcmp(resolved, pianoId) == 0);
        const std::string synthsJson = sendReq("GET", "/api/soundboard/synths");
        assert(synthsJson.find("200 OK") != std::string::npos && synthsJson.find("melody.mid") != std::string::npos && synthsJson.find(pianoId) != std::string::npos);
        const MidiMapData persisted = sbConfig.readMidiMapFile();
        assert(persisted.soundSynthCount == 1 && strcmp(persisted.soundSynths[0].sfxPath, "melody.mid") == 0 && strcmp(persisted.soundSynths[0].effectId, pianoId) == 0);

        const uint32_t beforeTrig = sbAudio.sfxTriggerSeq.load();
        assert(sendReq("POST", "/api/soundboard/trigger/melody.mid").find("200 OK") != std::string::npos);
        assert(sbAudio.sfxTriggerSeq.load() == beforeTrig + 1);
        audiox::effects::SlotParams pianoAfter = {};
        assert(sbAudio.getEffectParams(pianoId, &pianoAfter) == RET_OK && pianoAfter.enabled == 1U);

        const std::string clearLink = "sfx=melody.mid&effect_id=";
        assert(sendReq("POST", "/api/soundboard/synth/set", clearLink.data(), clearLink.size()).find("200 OK") != std::string::npos);
        assert(sbAudio.resolveMidiSoundTarget("melody.mid", resolved, sizeof(resolved)) && strcmp(resolved, harpId) == 0);
        assert(sendReq("POST", "/api/soundboard/synth/set", goodLink.data(), goodLink.size()).find("200 OK") != std::string::npos);

        // Per-file custom EDO persistence, validation, trigger propagation, and delete cleanup.
        const std::string badEdoLow = "sfx=melody.mid&edo=0";
        assert(sendReq("POST", "/api/soundboard/edo/set", badEdoLow.data(), badEdoLow.size()).find("400 Bad Request") != std::string::npos);
        const std::string badEdoStr = "sfx=melody.mid&edo=abc";
        assert(sendReq("POST", "/api/soundboard/edo/set", badEdoStr.data(), badEdoStr.size()).find("400 Bad Request") != std::string::npos);

        const std::string setEdo19 = "sfx=melody.mid&edo=19";
        assert(sendReq("POST", "/api/soundboard/edo/set", setEdo19.data(), setEdo19.size()).find("200 OK") != std::string::npos);
        assert(sbAudio.resolveMidiSoundEdo("melody.mid") == 19U);
        const std::string synthsWithEdo = sendReq("GET", "/api/soundboard/synths");
        assert(synthsWithEdo.find("\"edo_count\":1") != std::string::npos && synthsWithEdo.find("\"edo\":19") != std::string::npos);
        const MidiMapData edoPersisted = sbConfig.readMidiMapFile();
        assert(edoPersisted.soundEdoCount == 1 && strcmp(edoPersisted.soundEdos[0].sfxPath, "melody.mid") == 0 && edoPersisted.soundEdos[0].edo == 19U);

        assert(sendReq("POST", "/api/soundboard/trigger/melody.mid").find("200 OK") != std::string::npos);
        const AudioSfxTriggerEvent &edoEv = sbAudio.sfxQueue[(sbAudio.sfxQueueWrite.load() - 1) % AUDIO_SFX_QUEUE_CAP];
        assert(edoEv.edo == 19U);

        // Resetting back to 12 removes the custom EDO override; setting 31 then deleting purges it.
        const std::string setEdo12 = "sfx=melody.mid&edo=12";
        assert(sendReq("POST", "/api/soundboard/edo/set", setEdo12.data(), setEdo12.size()).find("200 OK") != std::string::npos);
        assert(sbAudio.resolveMidiSoundEdo("melody.mid") == 12U);
        assert(sbConfig.readMidiMapFile().soundEdoCount == 0);
        const std::string setEdo31 = "sfx=melody.mid&edo=31";
        assert(sendReq("POST", "/api/soundboard/edo/set", setEdo31.data(), setEdo31.size()).find("200 OK") != std::string::npos);

        // Deleting melody.mid purges sound_synth and sound_edo entries.
        assert(sendReq("DELETE", "/api/rootfs/sfx/melody.mid").find("200 OK") != std::string::npos);
        const MidiMapData afterDel = sbConfig.readMidiMapFile();
        assert(afterDel.soundSynthCount == 0);
        assert(afterDel.soundEdoCount == 0);

        // Global tuning HTTP API: defaults, EDO, Just Intonation, Scala import/clear, validation, persistence.
        const std::string tuningDefault = sendReq("GET", "/api/midi/tuning");
        assert(tuningDefault.find("\"mode\":\"edo\"") != std::string::npos);
        assert(tuningDefault.find("\"edo\":12") != std::string::npos);
        assert(tuningDefault.find("\"root_note\":69") != std::string::npos);

        const std::string badMode = "mode=unknown";
        assert(sendReq("POST", "/api/midi/tuning", badMode.data(), badMode.size()).find("400 Bad Request") != std::string::npos);
        const std::string badScalaMode = "mode=scala";
        assert(sendReq("POST", "/api/midi/tuning", badScalaMode.data(), badScalaMode.size()).find("400 Bad Request") != std::string::npos);

        const std::string setJi = "mode=just&just_preset=5-limit&root_note=60&reference_hz=261.6256";
        assert(sendReq("POST", "/api/midi/tuning", setJi.data(), setJi.size()).find("200 OK") != std::string::npos);
        const MidiMapData jiSaved = sbConfig.readMidiMapFile();
        assert(jiSaved.tuning.mode == audiox::tuning::TUNING_JUST);
        assert(jiSaved.tuning.justPreset == audiox::tuning::JI_5_LIMIT);
        assert(jiSaved.tuning.rootNote == 60U);
        assert(std::fabs(jiSaved.tuning.referenceHz - 261.6256f) < 0.01f);
        assert(std::fabs(sbAudio.getTuningTable().freqHz(64) - (261.6256f * 5.0f / 4.0f)) < 0.05f);

        const std::string badScl = "Broken\n2\n1/0\n2/1\n";
        assert(sendReq("POST", "/api/midi/tuning/scala", badScl.data(), badScl.size()).find("400 Bad Request") != std::string::npos);
        const std::string badHexScl = "name_hex=746573742e73636c&scl_hex=ZZZZ";
        const std::string badHexResp = sendReq("POST", "/api/midi/tuning/scala", badHexScl.data(), badHexScl.size());
        assert(badHexResp.find("400 Bad Request") != std::string::npos);
        assert(badHexResp.find("invalid hex-encoded Scala payload") != std::string::npos);
        const std::string badNameHex = "name_hex=ZZ&scl_hex=61";
        const std::string badNameResp = sendReq("POST", "/api/midi/tuning/scala", badNameHex.data(), badNameHex.size());
        assert(badNameResp.find("400 Bad Request") != std::string::npos);
        assert(badNameResp.find("invalid hex-encoded Scala filename") != std::string::npos);
        const std::string goodScl =
            "! test.scl\n"
            "Custom 3-note\n"
            "3\n"
            "400.0\n"
            "3/2\n"
            "2/1\n";
        assert(sendReq("POST", "/api/midi/tuning/scala", goodScl.data(), goodScl.size()).find("200 OK") != std::string::npos);
        const MidiMapData sclSaved = sbConfig.readMidiMapFile();
        assert(sclSaved.tuning.mode == audiox::tuning::TUNING_SCALA);
        assert(sclSaved.tuning.scalaDegreeCount == 3U);
        assert(std::fabs(sbAudio.getTuningTable().freqHz(62) - (261.6256f * 1.5f)) < 0.05f);

        assert(sendReq("DELETE", "/api/midi/tuning/scala").find("200 OK") != std::string::npos);
        const MidiMapData sclCleared = sbConfig.readMidiMapFile();
        assert(sclCleared.tuning.mode == audiox::tuning::TUNING_EDO);
        assert(sclCleared.tuning.scalaDegreeCount == 0U);

        // Feature toggles HTTP API, hierarchy, validation, and persistence in config.txt.
        const std::string featDefault = sendReq("GET", "/api/features");
        assert(featDefault.find("200 OK") != std::string::npos);
        assert(featDefault.find("\"id\":\"midi\",\"parent\":null") != std::string::npos);
        assert(featDefault.find("\"id\":\"midi.tuning\",\"parent\":\"midi\"") != std::string::npos);
        assert(featDefault.find("\"enabled\":false") == std::string::npos);

        const std::string featBad = "id=does.not.exist&enabled=0";
        assert(sendReq("POST", "/api/features", featBad.data(), featBad.size()).find("400 Bad Request") != std::string::npos);

        const std::string featOffMidi = "id=midi&enabled=0";
        const std::string featOffResp = sendReq("POST", "/api/features", featOffMidi.data(), featOffMidi.size());
        assert(featOffResp.find("200 OK") != std::string::npos);
        assert(sbApp.featureEnabled(audiox::features::Feature::Midi) == false);
        assert(sbApp.featureEnabled(audiox::features::Feature::MidiTuning) == false);
        const ConfigData featCfg = sbConfig.readConfigFile();
        assert(!featCfg.features.rawEnabled(audiox::features::Feature::Midi));
        // Child raw flag stays enabled so re-enabling parent restores it.
        assert(featCfg.features.rawEnabled(audiox::features::Feature::MidiTuning));
        assert(!featCfg.features.enabled(audiox::features::Feature::MidiTuning));

        const std::string featOnMidi = "id=midi&enabled=1";
        assert(sendReq("POST", "/api/features", featOnMidi.data(), featOnMidi.size()).find("200 OK") != std::string::npos);
        assert(sbApp.featureEnabled(audiox::features::Feature::Midi) == true);
        assert(sbApp.featureEnabled(audiox::features::Feature::MidiTuning) == true);

        const std::string featBatch = "disabled=bluetooth,midi.tuning";
        assert(sendReq("POST", "/api/features", featBatch.data(), featBatch.size()).find("200 OK") != std::string::npos);
        assert(!sbApp.featureEnabled(audiox::features::Feature::Bluetooth));
        assert(!sbApp.featureEnabled(audiox::features::Feature::BluetoothMedia));
        assert(!sbApp.featureEnabled(audiox::features::Feature::MidiTuning));
        assert(sbApp.featureEnabled(audiox::features::Feature::Midi));

        const std::string featReset = "reset=1";
        assert(sendReq("POST", "/api/features", featReset.data(), featReset.size()).find("200 OK") != std::string::npos);
        assert(sbApp.featuresDisabledBits.load() == 0U);

        // Easy Mode API & fresh-install default (missing config.txt -> easyMode=1 + beginner preset).
        const std::string easyGet0 = sendReq("GET", "/api/easy_mode");
        assert(easyGet0.find("\"easy_mode\":false") != std::string::npos);
        const std::string easyOn = "enabled=1&apply_preset=1";
        const std::string easyOnResp = sendReq("POST", "/api/easy_mode", easyOn.data(), easyOn.size());
        assert(easyOnResp.find("200 OK") != std::string::npos);
        assert(easyOnResp.find("\"easy_mode\":true") != std::string::npos);
        assert(sbConfig.readConfigFile().easyMode == 1U);
        assert(!sbApp.featureEnabled(audiox::features::Feature::Scripts));
        assert(!sbApp.featureEnabled(audiox::features::Feature::Midi));
        assert(sbApp.featureEnabled(audiox::features::Feature::Routing));
        assert(sbApp.featureEnabled(audiox::features::Feature::Effects));
        assert(sbApp.featureEnabled(audiox::features::Feature::Bluetooth));
        assert(sbApp.featureEnabled(audiox::features::Feature::Volume));

        // Switching back to Full Mode with apply_preset=1 restores all features (fresh state).
        const std::string easyOff = "enabled=0&apply_preset=1";
        assert(sendReq("POST", "/api/easy_mode", easyOff.data(), easyOff.size()).find("200 OK") != std::string::npos);
        assert(sbConfig.readConfigFile().easyMode == 0U);
        assert(sbApp.featuresDisabledBits.load() == 0U);

        // Custom Full Mode flags are preserved across Easy Mode ON -> OFF.
        const std::string disableDesktop = "id=desktop&enabled=0";
        assert(sendReq("POST", "/api/features", disableDesktop.data(), disableDesktop.size()).find("200 OK") != std::string::npos);
        assert(!sbApp.featureEnabled(audiox::features::Feature::Desktop));
        assert(sendReq("POST", "/api/easy_mode", easyOn.data(), easyOn.size()).find("200 OK") != std::string::npos);
        assert(sbConfig.readConfigFile().easyMode == 1U);
        assert(sendReq("POST", "/api/easy_mode", easyOff.data(), easyOff.size()).find("200 OK") != std::string::npos);
        assert(sbConfig.readConfigFile().easyMode == 0U);
        assert(!sbApp.featureEnabled(audiox::features::Feature::Desktop));
        assert(sbApp.featureEnabled(audiox::features::Feature::Scripts));
        assert(sbApp.featureEnabled(audiox::features::Feature::Midi));

        // Fresh install (no config.txt) defaults to Easy Mode + beginner feature preset.
        assert(unlink("config/config.txt") == 0);
        const ConfigData freshCfg = sbConfig.readConfigFile();
        assert(freshCfg.easyMode == 1U);
        assert(freshCfg.features.disabledBits == audiox::features::kEasyModeDisabledMask);
    }

    {
        testMultipleMidiInputs();
        const std::string futureConfig = "config_version=2\nusb_sample_rate=96000\n";
        FILE *future = fopen("config/config.txt", "w");
        assert(future);
        assert(fwrite(futureConfig.data(), 1, futureConfig.size(), future) == futureConfig.size());
        assert(fclose(future) == 0);
        ConfigData unsupported = config.readConfigFile();
        assert(unsupported.schemaVersion == 2);
        assert(config.writeConfigFile(&unsupported) == RET_ERR);
        ConfigData stale{};
        assert(config.writeConfigFile(&stale) == RET_ERR);
        assert(config.writeScriptConfig("config.txt", "config_version=1\n", 17) == RET_ERR);
        std::ifstream preserved("config/config.txt");
        assert(preserved);
        assert(std::string(std::istreambuf_iterator<char>(preserved), {}) == futureConfig);
    }

    {
        const std::string futureMap = "# audiox midi map v2\nnote_map=36,future.wav\n";
        FILE *future = fopen("config/midi_map.txt", "w");
        assert(future);
        assert(fwrite(futureMap.data(), 1, futureMap.size(), future) == futureMap.size());
        assert(fclose(future) == 0);
        MidiMapData emptyMap{};
        assert(config.writeMidiMapFile(&emptyMap) == RET_ERR);
        assert(config.writeScriptConfig("midi_map.txt", "", 0) == RET_ERR);
        assert(readMidiConfig() == futureMap);
        assert(unlink("config/midi_map.txt") == 0);

        assert(config.writeMidiMapFile(&emptyMap) == RET_OK);
        const std::string savedMap = readMidiConfig();
        const std::string futureParams = "# audiox fx params v2\nfx_param=fx_1,gain,0.5\n";
        future = fopen("config/fx_params.txt", "w");
        assert(future);
        assert(fwrite(futureParams.data(), 1, futureParams.size(), future) == futureParams.size());
        assert(fclose(future) == 0);
        assert(config.writeMidiMapFile(&emptyMap) == RET_ERR);
        assert(readMidiConfig() == savedMap);
        std::ifstream preservedParams("config/fx_params.txt");
        assert(preservedParams);
        assert(std::string(std::istreambuf_iterator<char>(preservedParams), {}) == futureParams);
    }

    {
        HttpServer storageServer(&app);
        auto desktopRequest = [&](const char *method, const char *body, const char *query = nullptr,
                                  bool inventory = false) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert((inventory ? handleDesktopInventory(&storageServer, sockets[0], method, body, strlen(body), query) :
                    handleDesktopRoute(&storageServer, sockets[0], method, body, strlen(body), query)) == 0);
            assert(shutdown(sockets[0], SHUT_WR) == 0);
            std::string response;
            char buffer[1024];
            ssize_t n;
            while ((n = read(sockets[1], buffer, sizeof(buffer))) > 0) response.append(buffer, n);
            close(sockets[0]);
            close(sockets[1]);
            return response;
        };
        assert(desktopRequest("POST", "stream=-1&sink=2&session=1").find("400 Bad Request") != std::string::npos);
        assert(desktopRequest("POST", "stream=4294967296&sink=2&session=1").find("400 Bad Request") != std::string::npos);
        assert(desktopRequest("POST", "stream=1&sink=2&session=0").find("400 Bad Request") != std::string::npos);
        assert(desktopRequest("POST", "stream=1&sink=2&session=1").find("409 Conflict") != std::string::npos);
        assert(desktopRequest("GET", "", "id=1").find("404 Not Found") != std::string::npos);
        assert(desktopRequest("GET", "", "id=0").find("400 Bad Request") != std::string::npos);
        assert(desktopRequest("POST", "session=0", nullptr, true).find("400 Bad Request") != std::string::npos);
        assert(desktopRequest("POST", "session=1", nullptr, true).find("409 Conflict") != std::string::npos);
        assert(desktopRequest("GET", "", "id=1", true).find("404 Not Found") != std::string::npos);
        auto updateRequest = [&](const char *method, const char *body, const char *query = nullptr) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            assert(handleDesktopUpdate(&storageServer, sockets[0], method, body, strlen(body), query) == 0);
            assert(shutdown(sockets[0], SHUT_WR) == 0);
            std::string response;
            char buffer[1024];
            ssize_t n;
            while ((n = read(sockets[1], buffer, sizeof(buffer))) > 0) response.append(buffer, n);
            close(sockets[0]);
            close(sockets[1]);
            return response;
        };
        assert(updateRequest("POST", "tag=../../bad").find("400 Bad Request") != std::string::npos);
        assert(updateRequest("POST", "tag=v1.2.3+4").find("409 Conflict") != std::string::npos);
        assert(updateRequest("GET", "", "id=1").find("404 Not Found") != std::string::npos);
        auto request = [&](const char *method, const char *path) {
            int sockets[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
            int result = !strcmp(path, "/api/config/legacy")
                ? handleLegacyConfig(&storageServer, sockets[0], method)
                : !strcmp(method, "DELETE") ? handleApiDeleteRootfs(&storageServer, sockets[0], path)
                : !strcmp(method, "PUT") ? handleApiPutRootfs(&storageServer, sockets[0], path, "", 0)
                : handleApiGetRootfs(&storageServer, sockets[0], path);
            assert(result == 0);
            assert(shutdown(sockets[0], SHUT_WR) == 0);
            std::string response;
            char buffer[4096];
            ssize_t n;
            while ((n = read(sockets[1], buffer, sizeof(buffer))) > 0) response.append(buffer, n);
            close(sockets[0]);
            close(sockets[1]);
            return response;
        };
        assert(request("GET", "/api/config/legacy").find("\"legacy_entries\":0") != std::string::npos);
        FILE *legacy = fopen("config.txt", "w");
        assert(legacy && fputs("legacy settings", legacy) >= 0 && fclose(legacy) == 0);
        assert(request("GET", "/api/config/legacy").find("\"legacy_entries\":1") != std::string::npos);
        assert(request("DELETE", "/api/config/legacy").find("500 Internal Server Error") != std::string::npos);
        assert(access("config.txt", F_OK) == 0);
        FILE *marker = fopen("config/.layout-version", "w");
        assert(marker && fputs("1\n", marker) >= 0 && fclose(marker) == 0);
        const auto active = request("GET", "/api/rootfs/config/config.txt");
        assert(request("PUT", "/api/rootfs/config.txt").find("409 Conflict") != std::string::npos);
        assert(request("DELETE", "/api/rootfs/config/config.txt").find("409 Conflict") != std::string::npos);
        assert(active == request("GET", "/api/rootfs/config.txt"));
        assert(active.find("legacy settings") == std::string::npos);
        assert(request("DELETE", "/api/config/legacy").find("200 OK") != std::string::npos);
        assert(request("GET", "/api/config/legacy").find("\"legacy_entries\":0") != std::string::npos);
        assert(request("GET", "/api/rootfs/config/config.txt") == active);
        assert(unlink("config/.layout-version") == 0);
    }

    assert(unlink("sfx/keep.wav") == 0);
    assert(rmdir("sfx") == 0);
    assert(unlink("config/config.txt") == 0);
    assert(unlink("config/midi_map.txt") == 0);
    assert(unlink("config/fx_params.txt") == 0);
    assert(unlink("config/scripts.txt") == 0);
    assert(rmdir("config") == 0);
    assert(fchdir(cwd) == 0);
    close(cwd);
    assert(rmdir(temp) == 0);
    puts("soundboard ordering, framebuffer sync, cleanup, MIDI lighting, and Cut persistence tests passed");
}

int main() {
    testVirtualControls();
    testSoundboardConfiguration();
}
