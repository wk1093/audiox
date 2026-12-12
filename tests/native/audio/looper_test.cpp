#include "audio/effects/looper.hpp"
#include <cassert>
#include <cmath>

using namespace audiox::effects;
static float params[] = {0, 0, 0, 60, 61, 62, 1, 1};
static void press(LooperState *loop, uint8_t note) {
    looperMidiEvent(loop, 0x95, note, 100);
    looperMidiEvent(loop, 0x85, note, 0);
}
static void process(LooperState *loop, float a, float b, float expectedA, float expectedB) {
    float input[] = {a, b}, right[] = {-a, -b}, output[2]{}, outputRight[2]{};
    processLooper(StereoIo{{input, right}, {output, outputRight}}, 2, params, loop);
    assert(std::fabs(output[0] - expectedA) < 0.00001f);
    assert(std::fabs(output[1] - expectedB) < 0.00001f);
    assert(std::fabs(outputRight[0] + expectedA) < 0.00001f);
    assert(std::fabs(outputRight[1] + expectedB) < 0.00001f);
}
int main() {
    std::string error;
    auto owner = createLooper(1, error), other = createLooper(1, error);
    assert(owner && other);
    auto *loop = owner.get();
    press(loop, 60);
    process(loop, 0.25f, 0.5f, 0.25f, 0.5f);
    press(loop, 60);
    process(loop, 0, 0, 0.25f, 0.5f);
    process(other.get(), 0, 0, 0, 0);
    looperMidiEvent(loop, 0x95, 60, 100);
    looperMidiEvent(loop, 0x95, 60, 100);
    looperMidiEvent(loop, 0x95, 60, 0);
    process(loop, 0.25f, 0.25f, 0.5f, 0.75f);
    assert(loop->mode == LooperState::Overdubbing);
    press(loop, 60);
    process(loop, 0, 0, 0.5f, 0.75f);
    press(loop, 61);
    process(loop, 0.1f, 0.2f, 0.1f, 0.2f);
    assert(!looperHasPendingAudio(*loop));
    press(loop, 60);
    process(loop, 0, 0, 0.5f, 0.75f);
    press(loop, 62);
    process(loop, 0, 0, 0, 0);
    params[0] = 1;
    process(loop, 0.1f, 0.2f, 0.1f, 0.2f);
    process(loop, 0.3f, 0.4f, 0.3f, 0.4f);
    assert(loop->mode == LooperState::Recording && loop->length == 4);
    params[0] = 0;
    process(loop, 0, 0, 0, 0);
    params[0] = 1;
    process(loop, 0, 0, 0.1f, 0.2f);
    params[0] = 0;
    params[3] = 72;
    resetLooper(loop);
    press(loop, 60);
    press(loop, 72);
    for (unsigned i = 0; i < 30; ++i) process(loop, 0.25f, 0.5f, 0.25f, 0.5f);
    assert(loop->mode == LooperState::Playing && loop->length == 60 && looperHasPendingAudio(*loop));
    process(loop, 0, 0, 0.25f, 0.5f);
    resetLooper(loop);
    assert(!looperHasPendingAudio(*loop));
    process(loop, 0, 0, 0, 0);
    assert(!createLooper(0, error) && !error.empty());
}
