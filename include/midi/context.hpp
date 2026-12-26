#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>

#include "../context.hpp"
#include "config/context.hpp"
#include "scripting/context.hpp"

struct MidiInput {
    int fd{-1};
    char path[256]{};
    char id[512]{};
    char name[128]{};
    bool keyboard{false};
    bool host{false};
    // Nonzero while the MIDI input thread reads this device; the main loop then only consumes its bytes.
    uint64_t laneSerial{0};
    uint8_t runningStatus{0};
    uint8_t dataBuf[2]{};
    int dataHave{0};
    int dataNeed{0};
    MidiStream stream;
    bool toggleDown[16][128]{};
    bool sustain[16]{};
    uint8_t hostNotes[16][128]{};
    uint8_t hostSustain[16]{};
};

class MidiInputLane;

struct MidiContext {
    Audiox *app;
    int fd;
    int connected;
    char devPath[256];
    uint64_t nextProbeMs;
    uint32_t lastNoteSeq;
    uint8_t lastNote;
    uint8_t lastVelocity;
    uint8_t lastChannel{0};
    uint32_t lastCcSeq;
    uint8_t lastCc;
    uint8_t lastCcValue;

    // Lighting state
    MidiMapData cachedMidiMap;
    uint64_t nextMidiMapReloadMs;
    uint32_t cachedPlayingSeq;
    uint32_t cachedPlayingCount;
    char cachedPlayingSfx[MIDI_MAPPINGS_MAX][MIDI_SFX_PATH_MAX];
    uint8_t ledStateByNote[128];
    bool lightsDimmed;
    uint8_t heldNote;
    int holdActive;
    uint8_t samplerModeActive;
    uint8_t sustainActive{0};
    uint8_t samplerSelectedValid;
    char samplerSelectedSfx[MIDI_SFX_PATH_MAX];
    char activeInstrumentId[64]{};
    uint64_t nextUsbConfigMs{0};
    uint8_t passthroughMode{0};
    bool passthroughOnly{false};
    bool keyboardEnabled{false};
    ScriptContext scripts{*this};
    std::vector<MidiInput> inputs;
    struct VirtualHold {
        VirtualControl control;
        std::string owner;
        uint64_t expires{};
        bool soundHeld{};
        uint64_t retryAfter{};
        uint64_t soundGeneration{};
    };
    std::vector<VirtualHold> virtualHolds;
    std::unordered_map<uint32_t, float> virtualValues;
    std::unordered_map<uint32_t, VirtualButtonStyle> virtualButtonStyles;
    struct VirtualButtonRefresh { uint32_t revision; uint64_t nextMs; };
    std::unordered_map<uint32_t, VirtualButtonRefresh> virtualButtonRefreshes;

    bool validateVirtualTarget(const VirtualControl &control, std::string &error) const;
    bool virtualEvent(uint32_t id, const std::string &owner, bool pressed, float value, std::string &error,
                      uint32_t revision = 0);
    bool releaseVirtualControl(uint32_t id, std::string &error);
    unsigned virtualScriptReleasesPending() const;
    void pollVirtualControls(uint64_t now);
    float virtualValue(const VirtualControl &control, bool &available) const;
    VirtualControlRange virtualRange(const VirtualControl &control) const;
    // Emulated LED velocity for script buttons (0 = off), or -1 when the control has no light.
    int virtualLight(const VirtualControl &control) const;
    const VirtualButtonStyle *virtualButtonStyle(const VirtualControl &control) const;
    bool hasVirtualScriptControl(uint32_t scriptId) const;
    bool dispatchVirtualControl(const VirtualControl &control, float value, bool released,
                                std::string &error);

    MidiContext(Audiox *context);
    ~MidiContext();

    // Reads device input on a dedicated real-time thread so main-loop work cannot delay keyboard notes.
    bool startInputThread();
    void stopInputThread();
    bool inputThreadRunning() const { return lane != nullptr; }
    void addInput(MidiInput input);

    void poll();
    void serviceInputWhileIdle(int idleMs);
    void disconnect();
    void pollInput(MidiInput &input, uint64_t now);
    void closeInput(MidiInput &input);
    void releaseKeyboardNotes(MidiInput &input);
    int setDeviceMode(const char *id, bool keyboard);

    // Send 3-byte raw MIDI message to the connected device.
    void sendRawMidi(uint8_t b0, uint8_t b1, uint8_t b2);

    // Send note-on (or note-off when velocity=0) for LED lighting.
    void sendLightNote(uint8_t note, uint8_t channel, uint8_t velocity);

    // Refresh all mapped buttons to their "mapped" (idle) lighting state.
    void refreshAllLighting();

    void setLightsDimmed(bool dimmed);
    void refreshLightingFromState();
    void toggleSamplerMode();
    void selectSamplerSound(const char *sfxPath);
    // instrument overrides activeInstrumentId for callers off the main thread.
    void dispatchKeyboardMidi(uint8_t status, uint8_t data0, uint8_t data1, const char *instrument = nullptr);
    void dispatchAlwaysMidi(uint8_t status, uint8_t data0, uint8_t data1, bool controllerOnly = false,
                            const char *instrument = nullptr);
    void setSustain(bool enabled);
    void toggleSustain();
    void setActiveInstrument(const char *effectId);
    void toggleInstrument(const char *effectId);
    bool isInstrumentHooked(const char *effectId) const;
    int setPassthroughOnly(bool enabled);
    int reloadSoundboardMappings();

private:
    friend class MidiInputLane;
    std::unique_ptr<MidiInputLane> lane;
    void processInput(MidiInput &input, uint64_t now, short revents);
    void consumeInput(MidiInput &input, const uint8_t *buf, size_t length, uint64_t now, bool synthDispatched);
};
