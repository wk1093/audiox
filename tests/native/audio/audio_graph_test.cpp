#include "../../../src/http/api.cpp"

#include <cassert>
#include <dirent.h>
#include <fstream>
#include <limits>
#include <sys/stat.h>
#include <sys/socket.h>

namespace {
bool failSync = false;
bool failClose = false;
bool failScan = false;

std::string readFile(const char *path) {
    std::ifstream input(path);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

void writeFile(const char *path, const std::string &text) {
    std::ofstream output(path);
    output << text;
    output.close();
    assert(output.good());
}

template<typename Handler>
std::string request(Handler handler) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(handler(sockets[0]) == 0);
    assert(shutdown(sockets[0], SHUT_WR) == 0);
    std::string response;
    char buffer[4096];
    ssize_t size;
    while ((size = read(sockets[1], buffer, sizeof(buffer))) > 0) {
        response.append(buffer, static_cast<size_t>(size));
    }
    assert(size == 0);
    close(sockets[0]);
    close(sockets[1]);
    return response;
}
}

extern "C" DIR *__real_opendir(const char *);
extern "C" DIR *__wrap_opendir(const char *path) {
    if (strcmp(path, "/dev/snd") == 0) {
        if (failScan) { errno = EACCES; return nullptr; }
        return __real_opendir("snd");
    }
    return __real_opendir(path);
}
extern "C" int __real_stat(const char *, struct stat *);
extern "C" int __wrap_stat(const char *path, struct stat *info) {
    if (strncmp(path, "/dev/snd/", 9) == 0) {
        std::string local = std::string("snd/") + (path + 9);
        return __real_stat(local.c_str(), info);
    }
    return __real_stat(path, info);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    if (failSync) { errno = EIO; return -1; }
    return __real_fsync(fd);
}
extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
    const int result = __real_close(fd);
    if (failClose) { failClose = false; errno = EIO; return -1; }
    return result;
}

#include "../script_device_stubs.hpp"
size_t BluetoothContext::copyRoutingDevices(BluetoothRoutingDevice *, size_t) const { return 0; }
int BluetoothContext::buildStatusJson(char *, size_t) { assert(false); return RET_ERR; }
int reloadAudioGadget(void *) { assert(false); return RET_ERR; }

int main() {
    int fanTemperatures[4] = {}, fanSpeeds[4] = {}, fanHysteresis = 0;
    bool fanEnabled = true;
    const char defaultFanConfig[] = "# boot config\n";
    assert(readPi5FanSettings(defaultFanConfig, sizeof(defaultFanConfig) - 1,
                             fanTemperatures, fanSpeeds, &fanHysteresis, &fanEnabled));
    assert(!fanEnabled && fanTemperatures[0] == 50 && fanTemperatures[1] == 60 &&
           fanTemperatures[2] == 68 && fanTemperatures[3] == 75);
    assert(fanSpeeds[0] == 75 && fanSpeeds[1] == 125 && fanSpeeds[2] == 175 &&
           fanSpeeds[3] == 250 && fanHysteresis == 5);
    const char customFanConfig[] =
        "# AudioX Pi 5 fan curve: begin\n[all]\n"
        "dtparam=fan_temp0=45000\ndtparam=fan_temp0_hyst=5000\ndtparam=fan_temp0_speed=50\n"
        "dtparam=fan_temp1=55000\ndtparam=fan_temp1_hyst=5000\ndtparam=fan_temp1_speed=100\n"
        "dtparam=fan_temp2=65000\ndtparam=fan_temp2_hyst=5000\ndtparam=fan_temp2_speed=150\n"
        "dtparam=fan_temp3=75000\ndtparam=fan_temp3_hyst=5000\ndtparam=fan_temp3_speed=250\n"
        "# AudioX Pi 5 fan curve: end\n";
    assert(readPi5FanSettings(customFanConfig, sizeof(customFanConfig) - 1,
                             fanTemperatures, fanSpeeds, &fanHysteresis, &fanEnabled));
    assert(fanEnabled && fanTemperatures[0] == 45 && fanTemperatures[3] == 75 &&
           fanSpeeds[0] == 50 && fanSpeeds[3] == 250 && fanHysteresis == 5);
    const char invalidFanConfig[] =
        "# AudioX Pi 5 fan curve: begin\n[all]\ndtparam=fan_temp0=50000\n"
        "# AudioX Pi 5 fan curve: end\n";
    assert(!readPi5FanSettings(invalidFanConfig, sizeof(invalidFanConfig) - 1,
                              fanTemperatures, fanSpeeds, &fanHysteresis, &fanEnabled));

    char original[4096];
    assert(getcwd(original, sizeof(original)));
    char directory[] = "/tmp/audiox-graph-XXXXXX";
    assert(mkdtemp(directory));
    assert(chdir(directory) == 0);
    assert(mkdir("config", 0700) == 0);
    writeFile("config/midi_map.txt", "");
    writeFile("config/fx_params.txt", "");
    {
        Audiox app;
        ConfigStore config(&app);
        app.config = &config;
        auto audio = std::make_unique<AudioContext>(&app);
        app.audio = audio.get();
        HttpServer http(&app);
        assert(audio->reloadRoutingGraph() == RET_OK);
        const auto initial = audio->routingGraph.generation;
        audio->poll();
        assert(audio->routingGraph.generation == initial);

        assert(mkdir("snd", 0700) == 0);
        writeFile("snd/pcmC98D0p", "");
        writeFile("config/routing.txt", "edge=soundboard_out,alsa_card98_dev0_out,0,0\n");
        audio->nextHotplugScanMs = 0;
        audio->poll();
        assert(audio->devices.size() == 1);
        assert(audio->routingGraph.generation > initial);
        assert(audio->routingGraph.edgeCount == 1);
        AudioGraphState delivered{};
        assert(audio->routingGraphMailbox.consume(&delivered));
        assert(memcmp(&delivered, &audio->routingGraph, sizeof(delivered)) == 0);
        const auto connected = audio->routingGraph.generation;
        const auto topology = audio->deviceGeneration.load();
        audio->nextHotplugScanMs = 0;
        audio->poll();
        assert(audio->routingGraph.generation == connected);
        assert(audio->deviceGeneration == topology);
        assert(!audio->routingGraphMailbox.consume(&delivered));
        failScan = true;
        audio->nextHotplugScanMs = 0;
        audio->poll();
        failScan = false;
        assert(audio->routingGraph.generation == connected && audio->devices.size() == 1);

        // All device-name surfaces must escape quotes, backslashes and controls.
        strcpy(audio->devices.begin()->second.displayName, "USB \"Studio\"\\\n\t\001");
        const std::string escaped = "USB \\\"Studio\\\"\\\\\\u000a\\u0009\\u0001";
        const auto things = request([&](int fd) { return handleRoutingThings(&http, fd, "GET", ""); });
        assert(things.find("To " + escaped) != std::string::npos);
        const auto volumes = request([&](int fd) { return handleAudioVolumes(&http, fd, "GET", ""); });
        assert(volumes.find("To " + escaped) != std::string::npos);
        char devices[4096];
        assert(audio->buildDevicesJson(devices, sizeof(devices)) == RET_OK);
        assert(std::string(devices).find(escaped) != std::string::npos);
        assert(audio->buildDevicesJson(devices, 8) == RET_ERR);
        assert(audiox::json::escape("\b\f\r") == "\\u0008\\u000c\\u000d");
        assert(audiox::json::escape("caf\xc3\xa9") == "caf\xc3\xa9");
        const auto systemInfo = request([&](int fd) {
            return handleSystemInfo(&http, fd, "GET", "");
        });
        assert(systemInfo.find("\"temperature_c\":") != std::string::npos);
        assert(systemInfo.find("\"cpu_count\":") != std::string::npos);
        assert(systemInfo.find("\"cpu_times\":") != std::string::npos);
        assert(systemInfo.find("\"capacity_ticks\":") != std::string::npos);
        assert(systemInfo.find("\"audio_health\":{") != std::string::npos);
        assert(systemInfo.find("\"audio_buffer\":{\"base_block_frames\":") != std::string::npos);
        assert(systemInfo.find("\"largest_period_frames\":") != std::string::npos);
        assert(systemInfo.find("\"downshift_delay_ms\":") != std::string::npos);
        assert(systemInfo.find("\"downshift_failures\":") != std::string::npos);
        assert(systemInfo.find("\"runtime_id\":\"") != std::string::npos);
        audiox::DeviceHealthSnapshot streamHealth{};
        streamHealth.sampledAt = 456;
        streamHealth.count = 1;
        strcpy(streamHealth.streams[0].id, "alsa_\"test_dev0_out");
        streamHealth.streams[0].rate = 48000;
        streamHealth.streams[0].active = true;
        streamHealth.streams[0].mmap = true;
        streamHealth.streams[0].xruns = 3;
        audio->deviceHealth.publish(streamHealth);
        const auto health = request([&](int fd) { return handleAudioDeviceHealth(&http, fd, "GET"); });
        assert(health.find("\"sampled_at_ms\":456") != std::string::npos);
        assert(health.find("\"mode\":\"MMAP\",\"xruns\":3") != std::string::npos);
        assert(health.find("alsa_\\\"test") != std::string::npos);
        assert(request([&](int fd) { return handleAudioDeviceHealth(&http, fd, "POST"); }).find("405") != std::string::npos);
        const auto diagnostics = request([&](int fd) { return handleDiagnosticSummary(&http, fd, "GET"); });
        assert(diagnostics.find("\"format\":\"audiox-diagnostics-v1\"") != std::string::npos);
        assert(diagnostics.find("\"line_limit\":128") != std::string::npos);
        assert(diagnostics.find(escaped) == std::string::npos);
        assert(diagnostics.find("alsa_") == std::string::npos);
        assert(diagnostics.find("\"midi_timing\"") == std::string::npos);
        audio->midiTimingEnabled = true;
        const auto midiDiagnostics = [&] {
            return request([&](int fd) { return handleDiagnosticSummary(&http, fd, "GET"); });
        };
        assert(midiDiagnostics().find("\"midi_timing\":{\"note_on_events\":0,\"peak_queue_ms\":null}") != std::string::npos);
        audio->midiPeakQueueMs.store(23);
        audio->midiTimedNoteOns.store(2);
        assert(midiDiagnostics().find("\"midi_timing\":{\"note_on_events\":2,\"peak_queue_ms\":23}") != std::string::npos);
        app.mainLoopTimingEnabled = true;
        app.mainLoopPeakMs = 34;
        app.mainLoopStalls = 3;
        app.mainLoopPeakStep = "display";
        app.mainLoopPeakStepMs = 31;
        assert(midiDiagnostics().find("\"peak_queue_ms\":23,\"main_loop_peak_ms\":34,"
                                      "\"main_loop_stalls_over_20ms\":3,\"main_loop_peak_step\":\"display\","
                                      "\"main_loop_peak_step_ms\":31,\"slowest_http_request\":null,"
                                      "\"slowest_http_request_ms\":0}") != std::string::npos);
        http.recordSlowRequest("GET /api/system/info?x=1 HTTP/1.1\r\n", 40);
        http.recordSlowRequest("GET /api/sfx/My%20Song.wav HTTP/1.1\r\n", 30);
        assert(midiDiagnostics().find("\"slowest_http_request\":\"GET /api/system/info\","
                                      "\"slowest_http_request_ms\":40}") != std::string::npos);
        http.recordSlowRequest("DELETE /api/sfx/My%20Song.wav HTTP/1.1\r\n", 50);
        assert(midiDiagnostics().find("\"slowest_http_request\":\"DELETE /api/sfx/*\"") != std::string::npos);
        http.slowestRequestMs = 0;
        http.slowestRequest[0] = '\0';
        assert(midiDiagnostics().find("input_thread") == std::string::npos);
        {
            MidiContext midi(&app);
            const std::string withMidi = midiDiagnostics();
            assert(withMidi.find(std::string("\"slowest_http_request_ms\":0,\"input_thread\":") +
                                 (midi.inputThreadRunning() ? "true}" : "false}")) != std::string::npos);
        }
        app.midi = nullptr;
        app.mainLoopTimingEnabled = false;
        audio->midiTimingEnabled = false;
        if (strcmp(audioxDetectBoard(), "pi5") != 0) {
            const auto unavailableFan = request([&](int fd) {
                return handlePi5FanConfig(&http, fd, "GET", nullptr, 0);
            });
            assert(unavailableFan.find("409 Conflict") != std::string::npos);
        }
#if AUDIOX_ENABLE_STRESS_TEST
        assert(systemInfo.find("\"audio_stress_test\":{\"available\":true") != std::string::npos);
        const char audioStressBody[] = "mode=audio&duration_secs=10&work_ms=1";
        const auto audioStressStarted = request([&](int fd) {
            return handleSystemAudioStress(&http, fd, "POST", audioStressBody,
                                           sizeof(audioStressBody) - 1);
        });
        assert(audioStressStarted.find("200 OK") != std::string::npos);
        const char cpuStressBody[] = "mode=cpu&duration_secs=10";
        const auto concurrentStress = request([&](int fd) {
            return handleSystemAudioStress(&http, fd, "POST", cpuStressBody,
                                           sizeof(cpuStressBody) - 1);
        });
        assert(concurrentStress.find("409 Conflict") != std::string::npos);
        const char stopStressBody[] = "mode=stop";
        const auto audioStressStopped = request([&](int fd) {
            return handleSystemAudioStress(&http, fd, "POST", stopStressBody,
                                           sizeof(stopStressBody) - 1);
        });
        assert(audioStressStopped.find("200 OK") != std::string::npos);
        const auto cpuStressStarted = request([&](int fd) {
            return handleSystemAudioStress(&http, fd, "POST", cpuStressBody,
                                           sizeof(cpuStressBody) - 1);
        });
        assert(cpuStressStarted.find("200 OK") != std::string::npos);
        const auto cpuStressStopped = request([&](int fd) {
            return handleSystemAudioStress(&http, fd, "POST", stopStressBody,
                                           sizeof(stopStressBody) - 1);
        });
        assert(cpuStressStopped.find("200 OK") != std::string::npos);
#else
        assert(systemInfo.find("\"audio_stress_test\":{\"available\":false") != std::string::npos);
#endif

        assert(unlink("snd/pcmC98D0p") == 0);
        audio->nextHotplugScanMs = 0;
        audio->poll();
        assert(audio->devices.empty());
        assert(audio->routingGraph.generation > connected);
        assert(audio->routingGraph.edgeCount == 0);
        assert(readFile("config/routing.txt").find("alsa_card98_dev0_out") != std::string::npos);
        assert(rmdir("snd") == 0);
        const auto removed = audio->routingGraph.generation;
        audio->nextHotplugScanMs = 0;
        audio->poll();
        assert(audio->routingGraph.generation == removed);

        auto setVolume = [&](const std::string &body) {
            return request([&](int fd) { return handleAudioVolumeSet(&http, fd, "POST", "", body.data(), body.size()); });
        };
        assert(setVolume("id=soundboard_out&gain=0.5").find("200 OK") != std::string::npos);
        assert(audio->getThingGain("soundboard_out") == 0.5f);
        const auto saved = readFile("config/volumes.txt");
        for (const char *invalid : {"nan", "inf", "-inf", "0.5junk", "", "1e999"}) {
            assert(setVolume(std::string("id=soundboard_out&gain=") + invalid).find("400 Bad Request") != std::string::npos);
            assert(audio->getThingGain("soundboard_out") == 0.5f);
            assert(readFile("config/volumes.txt") == saved);
        }
        audio->setThingGain("soundboard_out", std::numeric_limits<float>::quiet_NaN());
        assert(audio->getThingGain("soundboard_out") == 0.5f);
        for (bool closeFailure : {false, true}) {
            failSync = !closeFailure;
            failClose = closeFailure;
            assert(setVolume("id=soundboard_out&gain=0.8").find("500 Internal Server Error") != std::string::npos);
            failSync = false;
            assert(readFile("config/volumes.txt") == saved);
            assert(audio->getThingGain("soundboard_out") == 0.5f);
        }
        assert(unlink("config/volumes.txt") == 0);
        assert(mkdir("config/volumes.txt", 0700) == 0);
        VolumeEntry entry{};
        strcpy(entry.thingId, "soundboard_out");
        entry.gain = 0.8f;
        assert(config.writeVolumesFile(&entry, 1) == RET_ERR); // rename failure
        assert(setVolume("id=soundboard_out&gain=0.8").find("500 Internal Server Error") != std::string::npos);
        assert(audio->getThingGain("soundboard_out") == 0.5f);
        assert(rmdir("config/volumes.txt") == 0);
        for (const char *invalid : {"nan", "inf", "0.5junk"}) {
            writeFile("config/volumes.txt", std::string("soundboard_out=") + invalid + "\n");
            VolumeEntry loaded[VOLUME_ENTRIES_MAX];
            uint32_t count = 0;
            assert(config.readVolumesFile(loaded, &count, VOLUME_ENTRIES_MAX) == RET_ERR);
        }
        entry.gain = std::numeric_limits<float>::infinity();
        const auto corrupt = readFile("config/volumes.txt");
        assert(config.writeVolumesFile(&entry, 1) == RET_ERR);
        assert(readFile("config/volumes.txt") == corrupt);
        std::string full;
        for (unsigned i = 0; i < VOLUME_ENTRIES_MAX; ++i) full += "device_" + std::to_string(i) + "=1\n";
        writeFile("config/volumes.txt", full);
        assert(setVolume("id=soundboard_out&gain=0.8").find("409 Conflict") != std::string::npos);
        assert(readFile("config/volumes.txt") == full);

        char effect[64];
        assert(audio->createEffect("gain", effect, sizeof(effect)) == RET_OK);
        for (const auto &entry : {
                 std::pair<const char *, const char *>{"gain", "Gain"},
                 {"distortion", "Distortion"}, {"pitch", "Pitch Shift"},
                 {"reverb", "Reverb"}, {"gate", "Noise Gate"}, {"cut", "Mute"}}) {
            assert(audio->setEffectType(effect, audiox::effects::effectTypeFromString(entry.first)) == RET_OK);
            const auto response = request([&](int fd) { return handleAudioVolumes(&http, fd, "GET", ""); });
            assert(response.find(std::string("\"id\":\"") + effect + "\",\"name\":\"" + entry.second + " " + (effect + 3) + "\"") != std::string::npos);
        }
        assert(audio->setEffectType(effect, audiox::effects::EFFECT_GAIN) == RET_OK);
        auto renameEffect = [&](const std::string &name, const char *id = nullptr) {
            std::string body = std::string("id=") + (id ? id : effect) + "&name_hex=" + scriptHexEncode(name.c_str());
            return request([&](int fd) { return handleEffectName(&http, fd, "POST", body.data(), body.size()); });
        };
        const std::string customName = "Mic \"Space\", caf\xc3\xa9 & +";
        assert(renameEffect(customName).find("200 OK") != std::string::npos);
        auto checkEffectName = [&](const std::string &expected) {
            const auto response = request([&](int fd) { return handleEffects(&http, fd, "GET", ""); });
            assert(response.find("\"name\":\"" + audiox::json::escape(expected.c_str()) + "\"") != std::string::npos);
            const auto routes = request([&](int fd) { return handleRoutingThings(&http, fd, "GET", ""); });
            assert(routes.find("\"name\":\"" + audiox::json::escape(expected.c_str()) + "\"") != std::string::npos);
            const auto volumes = request([&](int fd) { return handleAudioVolumes(&http, fd, "GET", ""); });
            assert(volumes.find("\"name\":\"" + audiox::json::escape(expected.c_str()) + "\"") != std::string::npos);
        };
        checkEffectName(customName);
        const auto parametersBeforeRename = readFile("config/fx_params.txt");
        assert(audio->setEffectParam(effect, "level", 0.42f) == RET_OK);
        std::string maximumName;
        for (unsigned i = 0; i < 31; ++i) maximumName += "\xc3\xa9";
        maximumName += 'a';
        assert(maximumName.size() == 63);
        assert(renameEffect(maximumName).find("200 OK") != std::string::npos);
        checkEffectName(maximumName);
        assert(renameEffect(customName).find("200 OK") != std::string::npos);
        assert(readFile("config/fx_params.txt") == parametersBeforeRename);
        audiox::effects::SlotParams renamedParams{};
        assert(audio->getEffectParams(effect, &renamedParams) == RET_OK);
        assert(fabs(renamedParams.values[0] - 0.42f) < 0.00001f);
        const auto namedMap = readFile("config/midi_map.txt");
        const auto routingBeforeRename = readFile("config/routing.txt");
        assert(namedMap.find("fx_name=") != std::string::npos);
        auto reloadedNames = config.readMidiMapFile();
        assert(!strcmp(reloadedNames.effectStates[0].name, customName.c_str()));
        for (const std::string &invalid : {std::string(64, 'x'), std::string("bad\nname"),
                                          std::string("\xc0\xaf"), std::string("\xed\xa0\x80")}) {
            assert(renameEffect(invalid).find("400 Bad Request") != std::string::npos);
            assert(readFile("config/midi_map.txt") == namedMap);
        }
        assert(renameEffect("missing", "fx_missing").find("404 Not Found") != std::string::npos);
        assert(rename("config/midi_map.txt", "config/midi_map.saved") == 0);
        assert(mkdir("config/midi_map.txt", 0700) == 0);
        assert(renameEffect("unsaved").find("500 Internal Server Error") != std::string::npos);
        assert(rmdir("config/midi_map.txt") == 0);
        assert(rename("config/midi_map.saved", "config/midi_map.txt") == 0);
        checkEffectName(customName);
        assert(readFile("config/routing.txt") == routingBeforeRename);
        // Parameter and bypass persistence must not overwrite the custom name.
        std::string update = std::string("id=") + effect + "&param=level&value=0.75";
        auto updated = request([&](int fd) { return handleEffectSet(&http, fd, "POST", "", update.data(), update.size()); });
        assert(updated.find("200 OK") != std::string::npos);
        assert(audio->setEffectEnabled(effect, 0) == RET_OK);
        assert(audio->persistEffectBypass(effect) == RET_OK);
        checkEffectName(customName);
        assert(renameEffect("").find("200 OK") != std::string::npos);
        checkEffectName(std::string("Gain ") + (effect + 3));
        assert(audio->setEffectEnabled(effect, 1) == RET_OK);
        for (const char *invalid : {"nan", "inf", "-inf", "1junk", ""}) {
            std::string body = std::string("id=") + effect + "&enabled=0&param=gain&value=" + invalid;
            auto response = request([&](int fd) { return handleEffectSet(&http, fd, "POST", "", body.data(), body.size()); });
            assert(response.find("400 Bad Request") != std::string::npos);
            audiox::effects::SlotParams params{};
            assert(audio->getEffectParams(effect, &params) == RET_OK);
            assert(params.enabled == 1);
        }
        assert(audio->setEffectParam(effect, "gain", std::numeric_limits<float>::quiet_NaN()) == RET_ERR);
        assert(audio->setEffectParamNormalized(effect, "gain", std::numeric_limits<float>::infinity()) == RET_ERR);
        writeFile("config/midi_map.txt", "fx_state=fx_1,gain,1,nan,1,1,1\nfx_state=fx_2,gain,1,1,1,1,1\n");
        writeFile("config/fx_params.txt", "fx_param=fx_2,gain,nan\nfx_param=fx_2,gain,1junk\nfx_param=fx_2,gain,0.5\n");
        auto map = config.readMidiMapFile();
        assert(map.effectStateCount == 1 && strcmp(map.effectStates[0].effectId, "fx_2") == 0);
        assert(map.effectParamCount == 1 && map.effectParams[0].value == 0.5f);
        const auto previousMap = readFile("config/midi_map.txt");
        const auto previousFx = readFile("config/fx_params.txt");
        map.effectParams[0].value = std::numeric_limits<float>::quiet_NaN();
        assert(config.writeMidiMapFile(&map) == RET_ERR);
        map.effectParams[0].value = 0.5f;
        map.effectStates[0].gain = std::numeric_limits<float>::infinity();
        assert(config.writeMidiMapFile(&map) == RET_ERR);
        assert(readFile("config/midi_map.txt") == previousMap && readFile("config/fx_params.txt") == previousFx);

        char sources[12][64]{};
        char sinks[16][64]{};
        for (auto &id : sources) assert(audio->createEffect("gain", id, sizeof(id)) == RET_OK);
        for (auto &id : sinks) assert(audio->createEffect("gain", id, sizeof(id)) == RET_OK);
        auto helperRoutes = [&](unsigned incoming, unsigned outgoing) {
            std::string routes = "node=routing_helper\n";
            for (unsigned i = 0; i < incoming; ++i)
                routes += std::string("edge=") + sources[i] + ",routing_helper,0,0\n";
            for (unsigned i = 0; i < outgoing; ++i)
                routes += std::string("edge=routing_helper,") + sinks[i] + ",0,0\n";
            return routes;
        };
        for (const auto shape : {std::pair<unsigned, unsigned>{12, 10}, {8, 16}, {12, 12}}) {
            const auto routes = helperRoutes(shape.first, shape.second);
            writeFile("config/routing.txt", routes);
            const unsigned paths = shape.first * shape.second;
            const unsigned dropped = paths > AUDIO_GRAPH_MAX_EDGES ? paths - AUDIO_GRAPH_MAX_EDGES : 0;
            assert(audio->reloadRoutingGraph() == (dropped ? RET_WARN : RET_OK));
            const auto &graph = audio->routingGraph;
            assert(graph.edgeCount == paths - dropped && graph.skippedEdgeCount == dropped);
            for (unsigned i = 0; i < graph.edgeCount; ++i) {
                assert(strcmp(graph.edges[i].src, sources[i / shape.second]) == 0);
                assert(strcmp(graph.edges[i].dst, sinks[i % shape.second]) == 0);
            }
            assert(readFile("config/routing.txt") == routes);
            AudioGraphState compiled{};
            assert(audio->routingGraphMailbox.consume(&compiled));
            assert(memcmp(&compiled, &graph, sizeof(compiled)) == 0);
        }
        std::string mixed = helperRoutes(12, 12) +
            "edge=soundboard_out," + sinks[0] + ",1,1\nedge=missing,missing,0,0\n";
        writeFile("config/routing.txt", mixed);
        auto response = request([&](int fd) { return handleRoutingReload(&http, fd, "POST", ""); });
        assert(response.find("200 OK") != std::string::npos);
        assert(response.find("\"edges\":128") != std::string::npos);
        assert(response.find("\"skippedEdges\":18") != std::string::npos);
        assert(response.find("17 skipped path(s)") != std::string::npos);
        assert(strcmp(audio->routingGraph.edges[0].src, "soundboard_out") == 0);
        assert(audio->routingGraph.edges[0].srcChannel == 1);
        assert(readFile("config/routing.txt") == mixed);
        std::string stereo = "node=routing_helper\n";
        for (unsigned i = 0; i < 12; ++i) {
            stereo += std::string("edge=") + sources[i] + ",routing_helper,0," + std::to_string(i % 2) + "\n";
            stereo += std::string("edge=routing_helper,") + sinks[i] + "," + std::to_string(i % 2) + ",0\n";
        }
        writeFile("config/routing.txt", stereo);
        assert(audio->reloadRoutingGraph() == RET_OK);
        assert(audio->routingGraph.edgeCount == 72 && audio->routingGraph.skippedEdgeCount == 0);
        for (unsigned i = 0; i < 72; ++i) {
            assert(strcmp(audio->routingGraph.edges[i].src, sources[i / 6]) == 0);
            assert(strcmp(audio->routingGraph.edges[i].dst, sinks[2 * (i % 6) + (i / 6) % 2]) == 0);
        }
        writeFile("config/routing.txt", helperRoutes(12, 0));
        assert(audio->reloadRoutingGraph() == RET_OK);
        assert(audio->routingGraph.edgeCount == 0 && audio->routingGraph.skippedEdgeCount == 0);

        writeFile("config/routing.txt", "# audiox routing v1\n");
        auto router = config.router();
        std::string firstMixer, secondMixer;
        assert(router.updateRoutingHelper(true, firstMixer) == RET_OK);
        assert(router.updateRoutingHelper(true, secondMixer) == RET_OK && firstMixer != secondMixer);
        const std::vector<std::string> multiRoutes = {
            std::string(sources[0]) + "," + firstMixer + ",0,0",
            firstMixer + "," + secondMixer + ",0,1",
            secondMixer + "," + sinks[0] + ",1,0",
            std::string(sources[1]) + "," + secondMixer + ",0,0",
            secondMixer + "," + sinks[1] + ",0,0",
        };
        assert(router.replaceSceneRoutes(multiRoutes, router.routingHelpers()) == RET_OK);
        assert(audio->reloadRoutingGraph() == RET_OK && audio->routingGraph.edgeCount == 2);
        assert(strcmp(audio->routingGraph.edges[0].src, sources[0]) == 0);
        assert(strcmp(audio->routingGraph.edges[0].dst, sinks[0]) == 0);
        assert(strcmp(audio->routingGraph.edges[1].src, sources[1]) == 0);
        assert(strcmp(audio->routingGraph.edges[1].dst, sinks[1]) == 0);
        const char *kept[] = {multiRoutes[0].c_str(), multiRoutes[1].c_str(), multiRoutes[2].c_str()};
        router.replaceAllRoutes(kept, 3);
        assert(router.routingHelpers().size() == 2);
        assert(router.updateRoutingHelper(false, firstMixer) == RET_OK);
        assert(router.routingHelpers() == std::vector<std::string>{secondMixer});
        assert(router.getRouteCount() == 1);
        assert(router.updateRoutingHelper(false, firstMixer) == RET_ERR);
        auto cycle = multiRoutes;
        cycle.push_back(secondMixer + "," + firstMixer + ",1,0");
        assert(router.replaceSceneRoutes(cycle, {firstMixer, secondMixer}) == RET_OK);
        assert(audio->reloadRoutingGraph() == RET_WARN);
        assert(audio->routingGraph.edgeCount == 2 && audio->routingGraph.skippedEdgeCount > 0);

        const std::string futureRouting = "# audiox routing v2\nedge=preserve,me,0,0\n";
        writeFile("config/routing.txt", futureRouting);
        assert(config.router().getRouteCount() == -1);
        const char *replacementRoutes[] = {"new,route,0,0"};
        config.router().replaceAllRoutes(replacementRoutes, 1);
        assert(readFile("config/routing.txt") == futureRouting);

        const std::string futureVolumes = "# audiox volumes v2\nsoundboard_out=1\n";
        writeFile("config/volumes.txt", futureVolumes);
        VolumeEntry guardedVolume{};
        strcpy(guardedVolume.thingId, "soundboard_out");
        guardedVolume.gain = 0.5f;
        uint32_t guardedCount = 0;
        assert(config.readVolumesFile(&guardedVolume, &guardedCount, VOLUME_ENTRIES_MAX) == RET_ERR);
        assert(config.writeVolumesFile(&guardedVolume, 1) == RET_ERR);
        assert(readFile("config/volumes.txt") == futureVolumes);

        auto midi = std::make_unique<MidiContext>(&app);
        BluetoothContext bluetooth(&app);
        const auto telemetryRequest = [&](const char *method, const char *path, const std::string &body = "") {
            return request([&](int fd) {
                return handleApiRequest(&http, fd, method, path, body.data(), body.size(), "");
            });
        };
        assert(telemetryRequest("GET", "/api/telemetry").find("\"consent\":\"unknown\"") != std::string::npos);
        audiox::telemetry::poll(app, 1000);
        assert(audiox::telemetry::store.size() == 0);
        assert(telemetryRequest("POST", "/api/telemetry", "enabled=yes").find("400 Bad Request") != std::string::npos);
        assert(telemetryRequest("POST", "/api/telemetry", "enabled=1").find("400 Bad Request") != std::string::npos);
        assert(telemetryRequest("POST", "/api/telemetry", "enabled=1&consent_version=2").find("400 Bad Request") != std::string::npos);
        assert(telemetryRequest("POST", "/api/telemetry", "enabled=1&consent_version=3").find("\"consent\":\"enabled\"") != std::string::npos);
        audiox::telemetry::poll(app, 2000);
        for (unsigned i = 0; i < 99; ++i) {
            audiox::telemetry::Point point;
            point.version = "test";
            assert(audiox::telemetry::store.append(std::move(point)));
        }
        assert(telemetryRequest("GET", "/api/telemetry/batch").find("\"points\":[") != std::string::npos);
        audio->devices.clear();
        AudioDeviceInfo usb{};
        usb.cardIndex = 42; usb.hasCapture = 1; usb.isUsb = 1;
        strcpy(usb.displayName, "PRIVATE123");
        strcpy(usb.stableCardId, "PRIVATE123");
        audio->devices[1] = usb;
        usb.hasPlayback = 1;
        audio->devices[2] = usb; // Same physical card, another PCM endpoint.
        AudioDeviceInfo gadget{};
        gadget.cardIndex = 43; gadget.isGadget = 1; gadget.hasPlayback = 1;
        audio->devices[3] = gadget;
        midi->connected = 1;
        midi->samplerModeActive = 1;
        midi->lastNoteSeq += 5;
        midi->lastCcSeq += 2;
        audio->sfxTriggerSeq.fetch_add(7);
        audio->sceneRecallSeq.fetch_add(3);
        audio->effectStates.clear();
        audiox::effects::SlotParams reverb{};
        reverb.type = audiox::effects::EFFECT_REVERB;
        reverb.enabled = 1;
        audio->effectStates["PRIVATE123"] = reverb;
        reverb.enabled = 0;
        audio->effectStates["PRIVATE456"] = reverb;
        audiox::telemetry::poll(app, 11999);
        assert(audiox::telemetry::store.size() == 99);
        audiox::telemetry::poll(app, 12000);
        assert(audiox::telemetry::store.size() == 100);
        const auto batch = telemetryRequest("GET", "/api/telemetry/batch");
        assert(batch.find("PRIVATE") == std::string::npos);
        assert(batch.find("\"usb_audio\":1,\"gadget_audio\":1") != std::string::npos);
        assert(batch.find("\"midi_connected\":1,\"input_devices\":1,\"output_devices\":2") != std::string::npos);
        assert(batch.find("\"soundboard_triggers\":7,\"midi_notes\":5,\"midi_cc\":2,\"scene_recalls\":3") != std::string::npos);
        assert(batch.find("\"effects\":[[0,0],[0,0],[0,0],[2,1]") != std::string::npos);
        const std::string batchToken = batch.substr(batch.find("\"batch\":\"") + 9, 65);
        assert(telemetryRequest("POST", "/api/telemetry/ack", batchToken).find("\"pending\":0") != std::string::npos);
        assert(telemetryRequest("POST", "/api/telemetry/ack", batchToken).find("409 Conflict") != std::string::npos);
        assert(telemetryRequest("PUT", "/api/telemetry").find("405 Method Not Allowed") != std::string::npos);
        audio->nodeChannelLevels[0][0].store(0.1f);
        audiox::telemetry::poll(app, 22000);
        assert(audiox::telemetry::store.size() == 1);
        audio->nodeChannelLevels[0][0].store(0);
        audio->nodeChannelLevels[AUDIO_GRAPH_MAX_THINGS - 1][0].store(0.5f); // Stale unused meter must not keep idle rows.
        audiox::telemetry::poll(app, 32000);
        assert(audiox::telemetry::store.size() == 1); // No activity; previous counter deltas don't keep idle points.
        audiox::telemetry::poll(app, 42000);
        assert(audiox::telemetry::store.size() == 1);
        audio->effectStatesSeq.fetch_add(1); // Parameter changes with identical inventory are retained.
        audiox::telemetry::poll(app, 52000);
        assert(audiox::telemetry::store.size() == 2);
        audiox::telemetry::poll(app, 302001); // Long gap: reset baseline, do not manufacture intervals.
        assert(audiox::telemetry::store.size() == 2);
        assert(telemetryRequest("POST", "/api/telemetry", "enabled=0").find("\"pending\":0") != std::string::npos);
        audiox::telemetry::poll(app, 362001);
        assert(audiox::telemetry::store.size() == 0);
    }
    for (const char *file : {"config/config.txt", "config/routing.txt", "config/volumes.txt", "config/midi_map.txt", "config/fx_params.txt",
                             "config/telemetry-consent-v3.txt", "config/telemetry-queue-v3.txt", "config/scripts.txt"}) assert(unlink(file) == 0);
    assert(rmdir("config") == 0);
    assert(chdir(original) == 0);
    assert(rmdir(directory) == 0);
    puts("Graph hotplug, audio JSON, volume persistence, numeric validation and usage telemetry tests passed");
}
