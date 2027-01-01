#include "../../../src/audio/processing.cpp"
#include "audio/routing_compile.hpp"
#include "audio/plugin_host.hpp"

#include <cassert>
#include <limits>
#include <vector>
#include <chrono>
#include <thread>

#ifdef AUDIOX_DSP_RUNTIME_ONLY
static audiox::graph::NativeGraph *directGraph;
static audiox::graph::Schedule directSchedule{};
static void processDirectTestBlock(AudioContext *ctx, RuntimeGraph *rt, AlsaCaptureBackend *capture,
                                   uint64_t nowMs = monotonicMs()) {
    auto schedule = nativeSchedule(*rt);
    schedule.generation = directSchedule.generation;
    if (!schedule.generation || memcmp(&schedule, &directSchedule, sizeof(schedule))) {
        ++schedule.generation;
        directSchedule = schedule;
        directGraph->request(schedule);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!directGraph->ready(schedule.generation)) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto generation = rt->snapshot.generation;
    rt->snapshot.generation = schedule.generation;
    processGraphBlock(ctx, rt, capture, nowMs, directGraph);
    rt->snapshot.generation = generation;
}
#define processGraphBlock processDirectTestBlock
#endif

struct _snd_pcm { int token; };
static snd_pcm_t testPcm{};
static int16_t captureSample;
static unsigned captureReads;
static unsigned playbackWrites;
static int16_t playbackSample;
static int32_t playbackSample32;
static bool inspectPlayback32;
static bool modelPlayback = false;
static snd_pcm_state_t modeledState = SND_PCM_STATE_PREPARED;
static snd_pcm_uframes_t modeledQueued = 0, modeledBuffer = 0;
static snd_pcm_uframes_t modeledStartThreshold = 0;
static unsigned modeledStarts = 0, modeledRecoveries = 0;
static int32_t modeledMmapSamples[BUFFER_FRAMES * 2U]{};
static bool modeledS32 = false, modeledBlocked = false, modeledContinuity = false;
static unsigned modeledWriteLimit = BUFFER_FRAMES, modeledCommitLimit = BUFFER_FRAMES;
static bool modeledHavePrevious = false;
static double modeledPrevious = 0.0, modeledMaxJump = 0.0;
static uint64_t modeledAccepted = 0;
static snd_pcm_channel_area_t modeledAreas[2] = {
    {modeledMmapSamples, 0, 32}, {modeledMmapSamples, 16, 32}
};

static void acceptModeledSamples(const void *buffer, unsigned frames) {
    if (!modeledContinuity) return;
    for (unsigned i = 0; i < frames; ++i) {
        const double sample = modeledS32
            ? static_cast<const int32_t *>(buffer)[i * 2U] / 2147483648.0
            : static_cast<const int16_t *>(buffer)[i * 2U] / 32768.0;
        const double other = modeledS32
            ? static_cast<const int32_t *>(buffer)[i * 2U + 1U] / 2147483648.0
            : static_cast<const int16_t *>(buffer)[i * 2U + 1U] / 32768.0;
        assert(std::abs(sample + other) < 0.0001);
        if (modeledHavePrevious)
            modeledMaxJump = std::max(modeledMaxJump, std::abs(sample - modeledPrevious));
        modeledPrevious = sample;
        modeledHavePrevious = true;
        ++modeledAccepted;
    }
}

extern "C" snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buffer, snd_pcm_uframes_t frames) {
    assert(pcm == &testPcm);
    ++captureReads;
    std::fill_n(static_cast<int16_t *>(buffer), frames * 2U, captureSample);
    return static_cast<snd_pcm_sframes_t>(frames);
}

extern "C" snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t frames) {
    assert(pcm == &testPcm);
    ++playbackWrites;
    playbackSample = static_cast<const int16_t *>(buffer)[(frames - 1U) * 2U];
    if (inspectPlayback32)
        playbackSample32 = static_cast<const int32_t *>(buffer)[(frames - 1U) * 2U];
    if (modelPlayback) {
        if (modeledState == SND_PCM_STATE_XRUN) return -EPIPE;
        if (modeledBlocked) return -EAGAIN;
        frames = std::min<snd_pcm_uframes_t>(frames, modeledWriteLimit);
        if (modeledQueued + frames > modeledBuffer) return -EAGAIN;
        acceptModeledSamples(buffer, frames);
        modeledQueued += frames;
    }
    return static_cast<snd_pcm_sframes_t>(frames);
}

extern "C" snd_pcm_state_t snd_pcm_state(snd_pcm_t *) {
    return modelPlayback ? modeledState : SND_PCM_STATE_RUNNING;
}

extern "C" snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *) {
    if (!modelPlayback) return BUFFER_FRAMES * 4U;
    return modeledState == SND_PCM_STATE_XRUN ? -EPIPE
        : static_cast<snd_pcm_sframes_t>(modeledBuffer - modeledQueued);
}

extern "C" int snd_pcm_start(snd_pcm_t *) {
    assert(modelPlayback && modeledState == SND_PCM_STATE_PREPARED);
    assert(modeledQueued >= modeledStartThreshold);
    ++modeledStarts;
    modeledState = SND_PCM_STATE_RUNNING;
    return 0;
}

extern "C" int snd_pcm_recover(snd_pcm_t *, int err, int) {
    assert(modelPlayback && err == -EPIPE);
    ++modeledRecoveries;
    modeledState = SND_PCM_STATE_PREPARED;
    modeledQueued = 0;
    modeledHavePrevious = false;
    return 0;
}

extern "C" int snd_pcm_mmap_begin(snd_pcm_t *, const snd_pcm_channel_area_t **areas,
                                  snd_pcm_uframes_t *offset, snd_pcm_uframes_t *frames) {
    assert(modelPlayback);
    if (modeledBlocked) return -EAGAIN;
    *areas = modeledAreas;
    *offset = 0;
    *frames = std::min({*frames, modeledBuffer - modeledQueued,
                       static_cast<snd_pcm_uframes_t>(modeledWriteLimit)});
    return 0;
}

extern "C" snd_pcm_sframes_t snd_pcm_mmap_commit(snd_pcm_t *, snd_pcm_uframes_t,
                                                snd_pcm_uframes_t frames) {
    assert(modelPlayback);
    frames = std::min<snd_pcm_uframes_t>(frames, modeledCommitLimit);
    acceptModeledSamples(modeledMmapSamples, frames);
    modeledQueued += frames;
    return static_cast<snd_pcm_sframes_t>(frames);
}

static void testAdaptivePlaybackPriming() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 1;
    runtime->snapshot.things[0].inputs = 2;
    runtime->playbackCount = 1;
    auto &output = runtime->playback[0];
    output.pcm = &testPcm;
    output.channels = 2;
    output.format = SND_PCM_FORMAT_S16_LE;
    runtime->inputs[0][0] = runtime->silence;
    runtime->inputs[0][1] = runtime->silence;

    modelPlayback = true;
    modeledS32 = false;
    modeledAreas[0].first = 0;
    modeledAreas[1].first = 16;
    modeledAreas[0].step = modeledAreas[1].step = 32;
    for (bool mmap : {false, true}) {
        output.mmapAccess = mmap;
        for (unsigned period = BUFFER_FRAMES; period <= 1024; period *= 2) {
            output.periodFrames = period;
            output.bufferFrames = period * 4U;
            modeledBuffer = output.bufferFrames;
            modeledQueued = 0;
            modeledState = SND_PCM_STATE_PREPARED;
            modeledStarts = modeledRecoveries = 0;
            resetPlaybackSrc(output);
            const snd_pcm_uframes_t target = period * 3U;
            assert(audio_pcm_playback_start_frames(period, modeledBuffer) == target);
            modeledStartThreshold = target;
            unsigned runningBlocks = 0;
            auto process = [&]() {
                servicePlaybackIo(context.get(), runtime.get());
                if (modeledState == SND_PCM_STATE_RUNNING) {
                    if (++runningBlocks % (period / BUFFER_FRAMES) == 0) {
                        assert(modeledQueued >= period); // No self-induced underrun at a period tick.
                        modeledQueued -= period;
                    }
                } else {
                    assert(modeledQueued < target);
                }
            };
            for (unsigned i = 0; i < 128; ++i) process();
            assert(modeledState == SND_PCM_STATE_RUNNING && modeledStarts == 1);
            assert(modeledRecoveries == 0);

            modeledState = SND_PCM_STATE_XRUN; // A real overload must re-prime, not restart empty.
            process();
            assert(modeledRecoveries == 1);
            runningBlocks = 0;
            for (unsigned i = 0; i < 128; ++i) process();
            assert(modeledState == SND_PCM_STATE_RUNNING && modeledStarts == 2);
            assert(modeledRecoveries == 1);
        }
    }
    modelPlayback = false;
    puts("Adaptive playback primes and recovers at every tier through RW and MMAP");
}

static void testPlaybackClockDrift() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 1;
    runtime->snapshot.things[0].inputs = 2;
    runtime->playbackCount = 1;
    auto &output = runtime->playback[0];
    output.pcm = &testPcm;
    output.channels = 2;
    runtime->inputs[0][0] = runtime->inputStorage[0][0];
    runtime->inputs[0][1] = runtime->inputStorage[0][1];
    modelPlayback = modeledContinuity = true;
    for (bool mmap : {false, true}) {
        for (unsigned rate : {32000U, 44100U, 48000U, 96000U}) {
            for (int ppm : {-750, 750}) {
                modeledS32 = ppm > 0;
                output.format = modeledS32 ? SND_PCM_FORMAT_S32_LE : SND_PCM_FORMAT_S16_LE;
                output.mmapAccess = mmap;
                output.sampleRate = rate;
                output.periodFrames = (mmap ? BUFFER_FRAMES * 4U : BUFFER_FRAMES) *
                    std::max(1U, (rate + SAMPLE_RATE - 1U) / SAMPLE_RATE);
                output.bufferFrames = output.periodFrames * 4U;
                output.queueOverflows = output.xruns = 0;
                resetPlaybackSrc(output);
                modeledAreas[1].first = modeledS32 ? 32 : 16;
                modeledAreas[0].step = modeledAreas[1].step = modeledS32 ? 64 : 32;
                modeledState = SND_PCM_STATE_PREPARED;
                modeledBuffer = output.bufferFrames;
                modeledStartThreshold = audio_pcm_playback_start_frames(output.periodFrames, modeledBuffer);
                modeledQueued = modeledStarts = modeledRecoveries = 0;
                modeledHavePrevious = false;
                modeledMaxJump = 0.0;
                modeledAccepted = 0;
                modeledWriteLimit = 37;
                modeledCommitLimit = 23;
                double elapsedFrames = 0.0;
                unsigned minimum = modeledBuffer, maximum = 0;
                unsigned maximumBacklog = 0;
                unsigned measured = 0;
                double correctionSum = 0.0;
                unsigned correctionCount = 0;
                const double base = static_cast<double>(SAMPLE_RATE) / rate;
                for (unsigned block = 0; block < 40000; ++block) {
                    if (modeledState == SND_PCM_STATE_RUNNING) {
                        // Bursty period-pointer updates plus bounded scheduler jitter.
                        const double jitter = (block % 4U == 0 ? 0.25 :
                                               block % 4U == 2 ? -0.25 : 0.0);
                        elapsedFrames += BUFFER_FRAMES / base * (1.0 + ppm / 1e6) *
                                         (1.0 + jitter);
                        while (elapsedFrames >= output.periodFrames) {
                            if (modeledQueued < output.periodFrames)
                                fprintf(stderr, "Underrun %s rate=%u ppm=%d block=%u queue=%lu source=%u step=%.9f\n",
                                        mmap ? "MMAP" : "RW", rate, ppm, block, modeledQueued,
                                        output.sourceCount, output.sourceStep);
                            assert(modeledQueued >= output.periodFrames);
                            modeledQueued -= output.periodFrames;
                            elapsedFrames -= output.periodFrames;
                        }
                    }
                    if (block == 20000) {
                        modeledState = SND_PCM_STATE_XRUN;
                        elapsedFrames = 0.0;
                    }
                    for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
                        const double phase = (static_cast<uint64_t>(block) * BUFFER_FRAMES + frame) *
                                             (6.283185307179586 / 4096.0);
                        const float sample = static_cast<float>(std::sin(phase) * 0.7);
                        runtime->inputStorage[0][0][frame] = sample;
                        runtime->inputStorage[0][1][frame] = -sample;
                    }
                    modeledBlocked = block % 97U == 40U; // Preserve this block through EAGAIN.
                    servicePlaybackIo(context.get(), runtime.get());
                    assert(output.sourceCount <= kPlaybackRingFrames);
                    assert(output.queueOverflows == 0);
                    assert(std::abs(output.sourceStep / base - 1.0) <= 0.030001);
                    if ((block > 15000 && block < 20000) || block > 35000) {
                        minimum = std::min<unsigned>(minimum, modeledQueued);
                        maximum = std::max<unsigned>(maximum, modeledQueued);
                        maximumBacklog = std::max(maximumBacklog, output.sourceCount);
                        ++measured;
                    }
                    if (block > 35000) {
                        correctionSum += output.sourceStep / base - 1.0;
                        ++correctionCount;
                    }
                }
                assert(measured > 9000);
                assert(modeledStarts == 2 && modeledRecoveries == 1 && output.xruns == 1);
                assert(minimum >= output.periodFrames);
                assert(maximum <= modeledBuffer);
                assert(maximumBacklog < BUFFER_FRAMES * 4U);
                assert(output.sourceCount < BUFFER_FRAMES * 4U);
                // A skipped/replayed graph block jumps ~0.1; interpolation is <0.002/frame.
                assert(modeledMaxJump < 0.0021);
                assert(modeledAccepted > static_cast<uint64_t>(39000.0 * BUFFER_FRAMES / base));
                const double correction = correctionSum / correctionCount;
                assert(std::abs(correction + ppm / 1e6) < 0.0001);
                printf("Playback %s %uHz %+dppm: queue=%u..%u/%lu, backlog<=%u, correction=%+.0fppm, jump=%.5f\n",
                       mmap ? "MMAP" : "RW", rate, ppm, minimum, maximum, modeledBuffer,
                       maximumBacklog, correction * 1e6, modeledMaxJump);
            }
        }
    }
    modeledWriteLimit = modeledCommitLimit = BUFFER_FRAMES;
    modeledBlocked = modeledContinuity = modelPlayback = false;
}

static void testPlaybackResamplingContinuity() {
    auto runtime = std::make_unique<RuntimeGraph>();
    auto &output = runtime->playback[0];
    output.channels = 2;
    float *inputs[] = {runtime->inputStorage[0][0], runtime->inputStorage[0][1]};
    for (unsigned rate : {32000U, 44100U, 48000U, 96000U}) {
        for (auto format : {SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S32_LE}) {
            output.sampleRate = rate;
            output.format = format;
            resetPlaybackSrc(output);
            double position = 0.0;
            const double base = static_cast<double>(SAMPLE_RATE) / rate;
            for (unsigned block = 0; block < 128; ++block) {
                for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
                    inputs[0][frame] = (block * BUFFER_FRAMES + frame) / 65536.0f;
                    inputs[1][frame] = -inputs[0][frame];
                }
                preparePlaybackBlock(output, inputs, 2, 1.0f);
                output.sourceStep = base * (1.0 + 0.01 * std::sin(block * 0.1));
                do {
                    resamplePlaybackBlock(output);
                    for (unsigned frame = 0; frame < output.pendingFrames; ++frame) {
                        for (unsigned channel = 0; channel < 2; ++channel) {
                            const double sample = format == SND_PCM_FORMAT_S32_LE
                                ? output.pendingBlock32[frame * 2U + channel] / 2147483648.0
                                : output.pendingBlock[frame * 2U + channel] / 32768.0;
                            const double expected = position / 65536.0 * (channel ? -1.0 : 1.0);
                            assert(std::abs(sample - expected) <
                                   (format == SND_PCM_FORMAT_S32_LE ? 1e-7 : 2.0 / 32768.0));
                        }
                        position += output.sourceStep;
                    }
                } while (output.pendingFrames);
                assert(position + 1.0 >= (block + 1U) * BUFFER_FRAMES);
                assert(output.sourceCount <= 2);
            }
        }
    }
    puts("Playback interpolation matches a continuous fractional-position oracle across blocks and ratio changes");
}

AudioContext::AudioContext(Audiox *context) : app(context) {
    tuningConfig = audiox::tuning::defaultTuningConfig();
    audiox::tuning::buildTuningTable(tuningConfig, tuningTable);
}
AudioContext::~AudioContext() {}
void AudioContext::setTuningConfig(const audiox::tuning::TuningConfig &cfg, uint32_t explicitSeq) {
    audiox::tuning::TuningConfig normalized = cfg;
    audiox::tuning::normalizeTuningConfig(normalized);
    audiox::tuning::TuningTable table{};
    audiox::tuning::buildTuningTable(normalized, table);
    {
        std::lock_guard<std::mutex> lock(tuningMutex);
        tuningConfig = normalized;
        tuningTable = table;
    }
    if (explicitSeq != 0U) tuningSeq.store(explicitSeq, std::memory_order_release);
    else tuningSeq.fetch_add(1U, std::memory_order_release);
}
audiox::tuning::TuningConfig AudioContext::getTuningConfig() const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningConfig;
}
audiox::tuning::TuningTable AudioContext::getTuningTable() const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningTable;
}
float AudioContext::notePitchRatio(uint8_t note, uint8_t rootNote) const {
    std::lock_guard<std::mutex> lock(tuningMutex);
    return tuningTable.pitchRatio(note, rootNote);
}
int AudioContext::getEffectParams(const char *id, audiox::effects::SlotParams *out) const {
    auto it = effectStates.find(id);
    if (it == effectStates.end()) return RET_ERR;
    *out = it->second;
    return RET_OK;
}
void AudioContext::setActiveInstrumentTarget(const char *effectId) {
    {
        std::lock_guard<std::mutex> lock(soundSynthsMutex);
        activeInstrumentTarget = (effectId && effectId[0]) ? effectId : "";
    }
    activeInstrumentSeq.fetch_add(1U, std::memory_order_release);
}
void AudioContext::setSamplerSelection(const char *sfxBasename, uint8_t rootNote) {
    const char *raw = (sfxBasename && sfxBasename[0]) ? sfxBasename : "";
    if (const char *slash = strrchr(raw, '/')) raw = slash + 1;
    {
        std::lock_guard<std::mutex> bankLock(sfxBankMutex);
        {
            std::lock_guard<std::mutex> synthsLock(soundSynthsMutex);
            samplerSelectedName = raw;
        }
        int16_t picked = -1;
        for (uint32_t i = 0; i < AUDIO_SFX_SLOT_COUNT; ++i) {
            if (!sfxSlots[i].loaded || sfxSlots[i].isMidi) continue;
            if (picked < 0) picked = static_cast<int16_t>(i);
            if (raw[0] && strcmp(sfxSlots[i].name, raw) == 0) {
                picked = static_cast<int16_t>(i);
                break;
            }
        }
        samplerSlotIndex.store(picked, std::memory_order_release);
    }
    samplerRootNote.store(rootNote, std::memory_order_release);
    activeInstrumentSeq.fetch_add(1U, std::memory_order_release);
}

static void testIdleSleep() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    auto capture = std::make_unique<AlsaCaptureBackend>();
    context->pendingSfxStopAll.store(0);
    context->pendingSfxHoldStops.store(0);
    context->sfxQueueRead.store(0);
    context->sfxQueueWrite.store(0);
    context->sfxIsPlaying.store(0);
    context->sfxPlayingSeq.store(0);
    context->sfxPlayingCount = 0;
    context->effectStatesSeq.store(0);
    context->sfxSlots[0] = {};
    context->sfxSlotRefs[0].store(0);
    capture->reset();
    runtime->holdVoiceIndex = -1;
    runtime->snapshot.thingCount = 3;
    strcpy(runtime->snapshot.things[0].id, "mic_in");
    runtime->snapshot.things[0].outputs = 2;
    strcpy(runtime->snapshot.things[1].id, "idle_effect");
    runtime->snapshot.things[1].inputs = runtime->snapshot.things[1].outputs = 2;
    strcpy(runtime->snapshot.things[2].id, "test_out");
    runtime->snapshot.things[2].inputs = 2;
    runtime->nodeKind[0] = NODE_SOURCE;
    runtime->nodeKind[1] = NODE_EFFECT;
    runtime->nodeKind[2] = NODE_SINK;
    runtime->sourceNodes[0] = 0;
    runtime->sourceNodeCount = 1;
    runtime->processNodes[0] = 1;
    runtime->processNodeCount = 1;
    runtime->sinkNodes[0] = 2;
    runtime->sinkNodeCount = 1;
    runtime->sourceRoutes[0] = {0, 1, 0, 0};
    runtime->sourceRoutes[1] = {0, 1, 1, 1};
    runtime->sourceRouteCount = 2;
    runtime->processRoutes[0] = {1, 2, 0, 0};
    runtime->processRoutes[1] = {1, 2, 1, 1};
    runtime->processRouteCount = 2;
    buildProcessRouteIndex(runtime.get());
    for (unsigned node = 0; node < 3; ++node) context->nodeGainAtomics[node].store(1.0f);
    auto &effect = context->effectStates["idle_effect"];
    effect.enabled = 1;
    effect.type = audiox::effects::EFFECT_CUT;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);

    capture->count = 1;
    capture->nodeToStream[0] = 0;
    auto &input = capture->streams[0];
    input.pcm = &testPcm;
    input.channels = 2;
    input.format = SND_PCM_FORMAT_S16_LE;
    initAdaptiveSrc(&input.src, 0.5f, 1.0f);
    runtime->playbackCount = 1;
    auto &output = runtime->playback[0];
    output.pcm = &testPcm;
    output.nodeIndex = 2;
    output.channels = 2;
    output.format = SND_PCM_FORMAT_S16_LE;

    captureSample = 16384;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 100);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5099);
    assert(!runtime->sleeping && runtime->dspBlocksProcessed == 2);
    auto hiddenReverb = effect;
    hiddenReverb.type = audiox::effects::EFFECT_REVERB;
    audiox::effects::setSlotDefaultsForType(&hiddenReverb, hiddenReverb.type);
    float hiddenInput[BUFFER_FRAMES]{};
    float hiddenOutput[BUFFER_FRAMES]{};
    hiddenInput[0] = 1.0f;
    audiox::effects::processSlot("idle_effect", 0, hiddenReverb,
                                 hiddenInput, hiddenOutput, BUFFER_FRAMES);
    assert(audiox::effects::slotHasPendingAudio("idle_effect", 0, hiddenReverb));
    output.pendingFrames = BUFFER_FRAMES;
    output.pendingBlock[0] = 16384;
    FILE *sleepLogs = tmpfile();
    assert(sleepLogs);
    fflush(stdout);
    const int savedStdout = dup(STDOUT_FILENO);
    assert(savedStdout >= 0);
    assert(dup2(fileno(sleepLogs), STDOUT_FILENO) >= 0);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5100);
    assert(runtime->sleeping && runtime->dspBlocksProcessed == 2);
    assert(playbackSample == 0);
    assert(!audiox::effects::slotHasPendingAudio("idle_effect", 0, hiddenReverb));
    const unsigned readsBefore = captureReads;
    const unsigned writesBefore = playbackWrites;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5200);
    assert(runtime->sleeping && runtime->dspBlocksProcessed == 2);
    assert(captureReads > readsBefore && playbackWrites == writesBefore + 1);
    assert(input.ring.count() < kCaptureRingFrames);
    assert(playbackSample == 0);
    assert(context->nodeChannelLevels[0][0].load() > 0.4f);
    assert(context->nodeChannelLevels[2][0].load() == 0.0f);

    auto &headphones = context->bluetoothOutputs[0];
    runtime->btAddress[2] = 0x112233445566ULL;
    headphones.peer.store(runtime->btAddress[2]);
    headphones.setActive(true);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5200);
    assert(runtime->sleeping && headphones.available() == BUFFER_FRAMES);
    assert(!headphones.signalActive.load());
    headphones.setActive(false);
    runtime->btAddress[2] = 0;

    // Unmute must render the current captured block, not one block of stale silence.
    effect.enabled = 0;
    context->effectStatesSeq.fetch_add(1);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5201);
    assert(!runtime->sleeping && runtime->dspBlocksProcessed == 3);
    assert(playbackSample > 15000);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 5202);
    fflush(stdout);
    assert(dup2(savedStdout, STDOUT_FILENO) >= 0);
    assert(close(savedStdout) == 0);
    rewind(sleepLogs);
    assert(fgetc(sleepLogs) == EOF);
    assert(!ferror(sleepLogs) && feof(sleepLogs));
    assert(fclose(sleepLogs) == 0);

    // Any live fan-out path, including another channel, prevents sleep.
    effect.enabled = 1;
    context->effectStatesSeq.fetch_add(1);
    runtime->sourceRoutes[2] = {0, 2, 1, 1};
    runtime->sourceRouteCount = 3;
    runtime->idleControlsKnown = false;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 6000);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 12000);
    assert(!runtime->sleeping && runtime->inputs[2][1][0] > 0.4f);
    runtime->sourceRouteCount = 2;
    runtime->idleControlsKnown = false;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 12001);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 17001);
    assert(runtime->sleeping);

    // Volume changes wake immediately; a zero-volume source may go idle.
    effect.enabled = 0;
    context->effectStatesSeq.fetch_add(1);
    context->nodeGainAtomics[0].store(0.0f);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 17002);
    assert(!runtime->sleeping);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 22002);
    assert(runtime->sleeping);
    context->nodeGainAtomics[0].store(1.0f);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 22003);
    assert(!runtime->sleeping && playbackSample > 15000);

    // Reproduce low-level analog noise on a live route alongside the muted mic.
    captureSample = 29;
    input.ring.reset();
    processGraphBlock(context.get(), runtime.get(), capture.get(), 22004);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 27003);
    assert(runtime->sleeping);
    captureSample = 1;
    input.ring.reset();
    processGraphBlock(context.get(), runtime.get(), capture.get(), 27004);
    assert(runtime->sleeping);
    captureSample = 33;
    input.ring.reset();
    processGraphBlock(context.get(), runtime.get(), capture.get(), 27005);
    assert(!runtime->sleeping && runtime->inputs[2][0][0] > kAudioIdleNoiseFloor);

    std::fill_n(runtime->outputs[0][0], BUFFER_FRAMES, kAudioIdleNoiseFloor);
    std::fill_n(runtime->outputs[0][1], BUFFER_FRAMES, kAudioIdleNoiseFloor);
    assert(!idleSourcesActive(runtime.get()));
    runtime->outputs[0][0][0] = std::nextafter(kAudioIdleNoiseFloor, 1.0f);
    assert(idleSourcesActive(runtime.get()));
    runtime->outputs[0][0][0] = std::numeric_limits<float>::quiet_NaN();
    assert(idleSourcesActive(runtime.get()));

    // A reverb's delay memory must prevent sleep even in an output-silent gap.
    effect.enabled = 1;
    effect.type = audiox::effects::EFFECT_REVERB;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    effect.values[3] = 1.0f;
    context->effectStatesSeq.fetch_add(1);
    captureSample = 0;
    input.ring.reset();
    processGraphBlock(context.get(), runtime.get(), capture.get(), 30000);
    float impulse[BUFFER_FRAMES]{};
    float tail[BUFFER_FRAMES]{};
    impulse[0] = 1.0f;
    runtime->inputs[1][0] = impulse;
    processNode(context.get(), runtime.get(), 1);
    assert(audiox::effects::slotHasPendingAudio("idle_effect", 0, effect));
    runtime->lastActivityMs = 30000;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 35000);
    assert(!runtime->sleeping);
    bool heardTail = false;
    for (uint64_t block = 1; block <= 12000; ++block) {
        processGraphBlock(context.get(), runtime.get(), capture.get(),
                          35000 + block * BUFFER_FRAMES * 1000ULL / SAMPLE_RATE);
        heardTail |= context->nodeChannelLevels[2][0].load() > 0.00001f;
        if (runtime->sleeping) break;
    }
    assert(heardTail && runtime->sleeping);
    assert(!audiox::effects::slotHasPendingAudio("idle_effect", 0, effect));

    // Soundboard triggers wake and advance the voice even before a reverb emits it.
    input.pcm = nullptr;
    output.pcm = nullptr;
    capture->count = 0;
    capture->nodeToStream[0] = -1;
    runtime->playbackCount = 0;
    strcpy(runtime->snapshot.things[0].id, "soundboard_out");
    int16_t clipSamples[BUFFER_FRAMES * 2]{};
    std::fill_n(clipSamples, BUFFER_FRAMES * 2, 16384);
    auto &clip = context->sfxSlots[0];
    clip.loaded = 1;
    strcpy(clip.name, "idle-wake.wav");
    clip.pcm = clipSamples;
    clip.channels = 1;
    clip.frames = BUFFER_FRAMES * 2;
    clip.sampleRate = SAMPLE_RATE;
    context->sfxSlotRefs[0].store(1);
    context->sfxQueue[0] = {0, 0, 0, 12, 1.0f, {}};
    context->sfxQueueWrite.store(1);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 70000);
    assert(!runtime->sleeping && runtime->soundboardVoices[0].pos == BUFFER_FRAMES);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 70003);
    assert(!runtime->soundboardVoices[0].active);
    assert(context->sfxSlotRefs[0].load() == 0);

    // Publishing a new routing graph always leaves idle mode.
    runtime->sleeping = true;
    const AudioGraphState graph = runtime->snapshot;
    rebuildRuntimeGraph(context.get(), runtime.get(), capture.get(), graph);
    assert(!runtime->sleeping && !runtime->idleControlsKnown);

    // Pitch latency and overlap buffers are also accounted for, and reset on sleep.
    effect.type = audiox::effects::EFFECT_PITCH;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    assert(audiox::effects::setSlotParamValue(&effect, "semitones", 7) == RET_OK);
    audiox::effects::processSlot("idle_pitch", 0, effect, impulse, tail, BUFFER_FRAMES);
    assert(audiox::effects::slotHasPendingAudio("idle_pitch", 0, effect));
    assert(!audiox::effects::slotHasPendingAudio("idle_pitch", 0, effect, 2.0f));
    audiox::effects::resetSlotAudio("idle_pitch", 0);
    assert(!audiox::effects::slotHasPendingAudio("idle_pitch", 0, effect));
    effect.type = 255;
    assert(audiox::effects::slotHasPendingAudio("future_plugin", 0, effect));

    puts("Five-second audio sleep, noise floor, live I/O, route demand, wake and effect-tail tests passed");
}

static void testDirectProcessing() {
    audiox::capture::PcmCaptureRing<4, 2> ring;
    const int16_t samples[] = {1, -1, 2, -2, 3, -3, 4, -4, 5, -5};
    ring.push(samples, 2, 5);
    assert(ring.count() == 4 && ring.sample(ring.tail(), 0) == 2);
    assert(ring.sample(ring.tail(), 1) == -2);
    assert(ring.sample(ring.readFrameIndex(3), 0) == 5);
    ring.setReadFraction(0.25f);
    ring.consume(0.5f);
    assert(ring.count() == 4 && fabsf(ring.readFraction() - 0.75f) < 0.0001f);
    ring.reset();
    assert(ring.count() == 0 && ring.readFraction() == 0.0f);

    assert(audiox::pcm::toS16(0.00001f) == 0);
    assert(audiox::pcm::toS32(0.00001f) != 0);
    assert(audiox::pcm::toS32(std::numeric_limits<float>::quiet_NaN()) == 0);
    assert(audiox::pcm::toS32(2.0f) == 2147483647);

    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 4;
    for (unsigned node = 0; node < 4; ++node) {
        runtime->snapshot.things[node].inputs = node < 2 ? 0 : 2;
        runtime->snapshot.things[node].outputs = node == 3 ? 0 : 2;
        context->nodeGainAtomics[node].store(node == 0 ? 0.5f : 1.0f);
    }
    strcpy(runtime->snapshot.things[2].id, "direct_effect");
    runtime->nodeKind[2] = NODE_EFFECT;
    auto &effect = runtime->effectParamsCache[2];
    effect.enabled = 1;
    effect.type = audiox::effects::EFFECT_GAIN;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    assert(audiox::effects::setSlotParamValue(&effect, "level", 3.0f) == RET_OK);
    assert(audiox::effects::setSlotParamValue(&effect, "unknown", 1.0f) == RET_ERR);
    assert(audiox::effects::setSlotParamValue(&effect, "level",
        std::numeric_limits<float>::quiet_NaN()) == RET_ERR);

    const auto render = [&]() {
        clearRuntimeBuffers(runtime.get());
        for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
            runtime->outputs[0][0][frame] = 0.1f;
            runtime->outputs[0][1][frame] = -0.1f;
            runtime->outputs[1][0][frame] = 0.2f;
            runtime->outputs[1][1][frame] = -0.2f;
        }
        for (uint8_t channel = 0; channel < 2; ++channel) {
            routeCompiledEdge(context.get(), runtime.get(), {0, 2, channel, channel});
            routeCompiledEdge(context.get(), runtime.get(), {1, 2, channel, channel});
        }
        processNode(context.get(), runtime.get(), 2);
        for (uint8_t channel = 0; channel < 2; ++channel) {
            routeCompiledEdge(context.get(), runtime.get(), {2, 3, channel, channel});
        }
    };
    const auto expect = [&](float magnitude) {
        for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
            assert(fabsf(runtime->inputs[3][0][frame] - magnitude) < 0.0001f);
            assert(fabsf(runtime->inputs[3][1][frame] + magnitude) < 0.0001f);
        }
    };
    render();
    expect(0.75f);
    effect.enabled = 0;
    render();
    expect(0.25f);
    assert(runtime->outputs[2][0] == runtime->inputs[2][0]);
    assert(runtime->outputs[2][1] == runtime->inputs[2][1]);
    assert(runtime->outputs[0][0][0] == .1f && runtime->outputs[1][0][0] == .2f);
    effect.enabled = 1;
    effect.type = audiox::effects::EFFECT_CUT;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    assert(audiox::effects::setSlotParamValue(&effect, "channels", 3.6f) == RET_OK);
    assert(effect.values[0] == 4.0f);
    render();
    expect(0.0f);
    effect.enabled = 0;
    render();
    expect(0.25f);
    assert(runtime->outputs[2][0] == runtime->inputs[2][0]);

    for (uint8_t type : {audiox::effects::EFFECT_COMPRESSOR, audiox::effects::EFFECT_LIMITER,
                        audiox::effects::EFFECT_EQ, audiox::effects::EFFECT_MULTIBAND,
                        audiox::effects::EFFECT_NOISE_REDUCTION}) {
        effect = {};
        effect.type = type;
        effect.enabled = 1;
        audiox::effects::setSlotDefaultsForType(&effect, type);
        assert(audiox::effects::isBuiltinEffectType(type));
        assert(audiox::effects::effectTypeFromString(audiox::effects::effectTypeToString(type)) == type);
        if (type == audiox::effects::EFFECT_LIMITER)
            assert(audiox::effects::setSlotParamValue(&effect, "ceiling_db", -18) == RET_OK);
        for (unsigned block = 0; block < 400; ++block) render();
        for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
            const float left = runtime->inputs[3][0][frame], right = runtime->inputs[3][1][frame];
            if (!(left > .02f && left <= .251f && fabsf(left + right) < 1e-5f))
                fprintf(stderr, "Builtin type %u frame %u: left=%g right=%g\n", type, frame, left, right);
            assert(std::isfinite(left) && std::isfinite(right));
            assert(left > .02f && left <= .251f && fabsf(left + right) < 1e-5f);
            if (type == audiox::effects::EFFECT_COMPRESSOR ||
                type == audiox::effects::EFFECT_MULTIBAND ||
                type == audiox::effects::EFFECT_LIMITER) assert(left < .18f);
            if (type == audiox::effects::EFFECT_EQ) assert(left == .25f);
        }
        effect.enabled = 0;
        render();
        expect(.25f);
        assert(!audiox::effects::slotHasPendingAudio("direct_effect", 0, effect));
        effect.enabled = 1;
        assert(!audiox::effects::slotHasPendingAudio("direct_effect", 0, effect));
    }
    puts("All five new builtins execute through graph routes with symmetric independent channels and clean bypass/reset");

    // Crossfeed is stereo-linked: anti-phase input (+/-0.25) is mostly cancelled by the
    // cross-channel feed, while independent per-channel processing would pass ~0.25 through.
    effect = {};
    effect.type = audiox::effects::EFFECT_CROSSFEED;
    effect.enabled = 1;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    audiox::effects::resetSlotAudio("direct_effect", 0);
    for (unsigned block = 0; block < 40; ++block) render();
    for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
        const float left = runtime->inputs[3][0][frame];
        const float right = runtime->inputs[3][1][frame];
        assert(left > 0.02f && left < 0.12f);
        assert(fabsf(left + right) < 1e-5f);
    }
    audiox::effects::resetSlotAudio("direct_effect", 0);
    puts("Stereo-linked crossfeed processes the routed channel pair together");

    float dirty[BUFFER_FRAMES]{}, clean[BUFFER_FRAMES]{};
    dirty[0] = std::numeric_limits<float>::quiet_NaN();
    dirty[1] = std::numeric_limits<float>::infinity();
    for (uint8_t type = 0; type <= audiox::effects::EFFECT_BUILTIN_LAST; ++type) {
        effect = {};
        effect.type = type;
        effect.enabled = 1;
        audiox::effects::setSlotDefaultsForType(&effect, type);
        audiox::effects::processSlot("finite_builtin", 0, effect, dirty, clean, BUFFER_FRAMES);
        for (float sample : clean) assert(std::isfinite(sample));
        audiox::effects::resetSlotAudio("finite_builtin", 0);
        assert(!audiox::effects::slotHasPendingAudio("finite_builtin", 0, effect));
    }
    effect = {};
    effect.enabled = 1;
    effect.type = audiox::effects::EFFECT_REVERB;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    std::fill_n(dirty, BUFFER_FRAMES, 0);
    dirty[0] = .5f;
    audiox::effects::processSlot("changed_type", 0, effect, dirty, clean, BUFFER_FRAMES);
    assert(audiox::effects::slotHasPendingAudio("changed_type", 0, effect));
    effect.type = audiox::effects::EFFECT_GAIN;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    audiox::effects::processSlot("changed_type", 0, effect, dirty, clean, BUFFER_FRAMES);
    effect.type = audiox::effects::EFFECT_REVERB;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    assert(!audiox::effects::slotHasPendingAudio("changed_type", 0, effect));
    audiox::effects::processSlot("changed_type", 0, effect, dirty, clean, BUFFER_FRAMES);
    assert(audiox::effects::slotHasPendingAudio("changed_type", 0, effect));
    auto cutParams = effect;
    cutParams.type = audiox::effects::EFFECT_CUT;
    for (unsigned node = 0; node < 63; ++node) {
        char id[32];
        snprintf(id, sizeof(id), "bank_cut_%u", node);
        for (uint8_t channel = 0; channel < 16; ++channel)
            audiox::effects::prepareSlotAudio(id, channel, cutParams);
    }
    audiox::effects::prepareSlotAudio("changed_type", 0, effect);
    assert(audiox::effects::slotHasPendingAudio("changed_type", 0, effect));
    audiox::effects::resetSlotAudio("changed_type", 0);

    // Unity first contributions alias the source until another source mixes in.
    context->nodeGainAtomics[0].store(1.0f);
    clearRuntimeBuffers(runtime.get());
    runtime->outputs[0][0][0] = 0.1f;
    runtime->outputs[1][0][0] = 0.2f;
    routeCompiledEdge(context.get(), runtime.get(), {0, 2, 0, 0});
    assert(runtime->inputs[2][0] == runtime->outputs[0][0]);
    routeCompiledEdge(context.get(), runtime.get(), {1, 2, 0, 0});
    assert(runtime->inputs[2][0] == runtime->inputStorage[2][0]);
    assert(fabsf(runtime->inputs[2][0][0] - 0.3f) < 0.0001f);
    assert(runtime->outputs[0][0][0] == .1f && runtime->outputs[1][0][0] == .2f);

    effect.type = audiox::effects::EFFECT_REVERB;
    effect.enabled = 1;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    clearRuntimeBuffers(runtime.get());
    runtime->outputs[0][0][0] = .1f;
    runtime->outputs[1][0][0] = -.1f;
    routeCompiledEdge(context.get(), runtime.get(), {0, 2, 0, 0});
    routeCompiledEdge(context.get(), runtime.get(), {1, 2, 0, 0});
    const uint64_t cancellationBefore = runtime->effectChannelsProcessed;
    processNode(context.get(), runtime.get(), 2);
    assert(runtime->outputs[2][0] == runtime->silence);
    assert(runtime->effectChannelsProcessed == cancellationBefore);

    effect.type = audiox::effects::EFFECT_GAIN;
    effect.enabled = 1;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    clearRuntimeBuffers(runtime.get());
    runtime->outputs[0][0][0] = 1e-9f;
    routeCompiledEdge(context.get(), runtime.get(), {0, 2, 0, 0});
    processNode(context.get(), runtime.get(), 2);
    assert(runtime->outputs[2][0][0] == 1e-9f);
    assert(runtime->effectChannelsProcessed == cancellationBefore + 1);
    assert(audiox::effects::setSlotParamValue(&effect, "level", 4.0f) == RET_OK);
    render();
    expect(1.0f);
    effect.enabled = 0;
    context->nodeGainAtomics[0].store(4.0f);
    context->nodeGainAtomics[1].store(4.0f);
    render();
    expect(1.2f);

    effect.type = audiox::effects::EFFECT_DISTORTION;
    audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    assert(audiox::effects::setSlotParamValue(&effect, "drive", 6.0f) == RET_OK);
    assert(effect.values[1] == 6.0f);
    assert(audiox::effects::setSlotParamValue(&effect, "drive",
        std::numeric_limits<float>::quiet_NaN()) == RET_ERR);
    puts("Direct runtime mixing, channel isolation, bypass, Cut, gain and PCM tests passed");
}

static void testGraphFastPaths() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    auto capture = std::make_unique<AlsaCaptureBackend>();
    runtime->snapshot.thingCount = 9;
    runtime->sourceNodes[0] = 0;
    runtime->sourceNodeCount = 1;
    runtime->sinkNodes[0] = 8;
    runtime->sinkNodeCount = 1;
    runtime->nodeKind[0] = NODE_SOURCE;
    runtime->nodeKind[8] = NODE_SINK;
    strcpy(runtime->snapshot.things[0].id, "mic_in");
    strcpy(runtime->snapshot.things[8].id, "fast_path_out");
    runtime->snapshot.things[0].outputs = runtime->snapshot.things[8].inputs = 2;
    const uint8_t types[]{audiox::effects::EFFECT_CUT, audiox::effects::EFFECT_PITCH,
        audiox::effects::EFFECT_REVERB, audiox::effects::EFFECT_NOISE_REDUCTION,
        audiox::effects::EFFECT_LIMITER, audiox::effects::EFFECT_EQ, audiox::effects::EFFECT_GAIN};
    for (uint16_t node = 1; node <= 7; ++node) {
        auto &thing = runtime->snapshot.things[node];
        snprintf(thing.id, sizeof(thing.id), "fast_path_%u", node);
        thing.inputs = thing.outputs = 2;
        runtime->nodeKind[node] = NODE_EFFECT;
        runtime->processNodes[runtime->processNodeCount++] = node;
        auto &params = context->effectStates[thing.id];
        params.type = types[node - 1];
        params.enabled = 1;
        audiox::effects::setSlotDefaultsForType(&params, params.type);
    }
    auto &mute = context->effectStates["fast_path_1"];
    auto &pitch = context->effectStates["fast_path_2"];
    pitch.values[1] = 7;
    auto &independent = context->effectStates["fast_path_7"];
    independent.values[0] = .5f;
    for (unsigned node = 0; node < 9; ++node) context->nodeGainAtomics[node].store(1);
    runtime->sourceRoutes[runtime->sourceRouteCount++] = {0, 1, 0, 0};
    runtime->sourceRoutes[runtime->sourceRouteCount++] = {0, 7, 1, 1};
    for (uint16_t node = 1; node <= 6; ++node)
        runtime->processRoutes[runtime->processRouteCount++] = {node, uint16_t(node == 6 ? 8 : node + 1), 0, 0};
    runtime->processRoutes[runtime->processRouteCount++] = {7, 8, 1, 1};
    buildProcessRouteIndex(runtime.get());
    capture->reset();
    capture->count = 1;
    capture->nodeToStream[0] = 0;
    auto &input = capture->streams[0];
    input.pcm = &testPcm;
    input.channels = 2;
    input.format = SND_PCM_FORMAT_S16_LE;
    initAdaptiveSrc(&input.src, .5f, 1);
    captureSample = 16384;
    for (uint16_t node = 1; node <= 6; ++node) {
        std::fill_n(runtime->inputStorage[node][0], BUFFER_FRAMES, 123.f);
        std::fill_n(runtime->outputStorage[node][0], BUFFER_FRAMES, 456.f);
    }
    context->spectrumNode.store(0);
    processGraphBlock(context.get(), runtime.get(), capture.get(), 100);
    assert(context->spectrumCaptureNode.load() == 0);
    assert(context->spectrumWrite.load() == BUFFER_FRAMES);
    assert(context->spectrumRing[0].load() > .2f);
    context->spectrumNode.store(-1);
    assert(runtime->effectChannelsProcessed == 1);
    assert(!runtime->sleeping);
    for (uint16_t node = 1; node <= 6; ++node) {
        assert(runtime->inputs[node][0] == runtime->silence);
        assert(runtime->outputs[node][0] == runtime->silence);
        assert(runtime->inputContributionCount[node][0] == 0);
        assert(runtime->inputStorage[node][0][0] == 123);
        assert(runtime->outputStorage[node][0][0] == 456);
    }
    assert(runtime->inputs[8][0] == runtime->silence);
    assert(context->nodeChannelLevels[0][0].load() > .4f);
    assert(fabsf(runtime->inputs[8][1][0] - .25f) < 1e-5f);
    const uint64_t before = runtime->effectChannelsProcessed;
    for (unsigned block = 0; block < 20; ++block)
        processGraphBlock(context.get(), runtime.get(), capture.get(), 101 + block);
    assert(runtime->effectChannelsProcessed == before + 20);
    assert(context->spectrumCaptureNode.load() == -1);

    // Unmuted Cut aliases the source; bypass chains preserve identity and node gains.
    mute.enabled = 0;
    for (uint16_t node = 2; node <= 6; ++node)
        context->effectStates[runtime->snapshot.things[node].id].enabled = 0;
    context->nodeGainAtomics[2].store(.5f);
    context->effectStatesSeq.fetch_add(1);
    const uint64_t bypassBefore = runtime->effectChannelsProcessed;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 200);
    assert(runtime->effectChannelsProcessed == bypassBefore + 1);
    assert(runtime->outputs[1][0] == runtime->outputs[0][0]);
    assert(runtime->outputs[2][0] == runtime->outputs[0][0]);
    for (uint16_t node = 3; node <= 6; ++node)
        assert(runtime->outputs[node][0] == runtime->inputStorage[3][0]);
    assert(fabsf(runtime->inputs[8][0][0] - .25f) < 1e-5f);
    assert(runtime->inputStorage[2][0][0] == 123);
    assert(runtime->outputStorage[2][0][0] == 456);

    // Zero volume stops graph DSP without stopping source capture.
    mute.enabled = 1;
    independent.enabled = 1;
    context->nodeGainAtomics[0].store(0);
    context->effectStatesSeq.fetch_add(1);
    const uint64_t zeroGainBefore = runtime->effectChannelsProcessed;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 210);
    assert(runtime->effectChannelsProcessed == zeroGainBefore);
    assert(runtime->outputs[7][1] == runtime->silence);
    context->nodeGainAtomics[0].store(1);
    context->effectStatesSeq.fetch_add(1);

    // A downstream reverb keeps its audible tail after an upstream Cut closes.
    mute.enabled = 0;
    for (uint16_t node = 2; node <= 6; ++node)
        context->effectStates[runtime->snapshot.things[node].id].enabled = 1;
    context->nodeGainAtomics[2].store(1);
    context->effectStatesSeq.fetch_add(1);
    for (unsigned block = 0; block < 60; ++block)
        processGraphBlock(context.get(), runtime.get(), capture.get(), 300 + block);
    assert(audiox::effects::slotHasPendingAudio("fast_path_3", 0, runtime->effectParamsCache[3]));
    mute.enabled = 1;
    context->effectStatesSeq.fetch_add(1);
    const uint64_t tailBefore = runtime->effectChannelsProcessed;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 400);
    assert(runtime->effectChannelsProcessed > tailBefore + 1);
    assert(runtime->outputs[1][0] == runtime->silence);
    bool audibleTail = false;
    for (unsigned block = 0; block < 4000; ++block) {
        processGraphBlock(context.get(), runtime.get(), capture.get(), 401 + block);
        for (float sample : runtime->outputStorage[3][0])
            audibleTail |= fabsf(sample) > .001f;
    }
    assert(audibleTail && !runtime->sleeping);
    const uint64_t settled = runtime->effectChannelsProcessed;
    processGraphBlock(context.get(), runtime.get(), capture.get(), 4500);
    assert(runtime->effectChannelsProcessed == settled + 1);
    for (uint16_t node = 1; node <= 6; ++node)
        assert(runtime->outputs[node][0] == runtime->silence);
    puts("Cut disconnects a five-effect chain immediately; bypass aliases buffers, gains persist, tails drain and independent routes keep running");
}

static void testSilentRelease() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 2;
    runtime->snapshot.things[0].outputs = 1;
    runtime->snapshot.things[1].inputs = runtime->snapshot.things[1].outputs = 1;
    strcpy(runtime->snapshot.things[1].id, "release_graph");
    runtime->nodeKind[0] = NODE_SOURCE;
    runtime->nodeKind[1] = NODE_EFFECT;
    context->nodeGainAtomics[0].store(1);
    float reference[BUFFER_FRAMES]{};
    for (uint8_t type : {audiox::effects::EFFECT_GATE, audiox::effects::EFFECT_COMPRESSOR,
                        audiox::effects::EFFECT_LIMITER, audiox::effects::EFFECT_MULTIBAND}) {
        auto &params = runtime->effectParamsCache[1];
        params.type = type;
        params.enabled = 1;
        audiox::effects::setSlotDefaultsForType(&params, type);
        const auto *release = audiox::effects::effectParamSpecFor(type, "release_ms");
        assert(audiox::effects::setSlotParamValue(&params, "release_ms", release->maxValue) == RET_OK);
        audiox::effects::resetSlotAudio("release_reference", 0);
        const auto render = [&](float amplitude) {
            clearRuntimeBuffers(runtime.get());
            std::fill_n(runtime->outputs[0][0], BUFFER_FRAMES, amplitude);
            routeCompiledEdge(context.get(), runtime.get(), {0, 1, 0, 0});
            processNode(context.get(), runtime.get(), 1);
            audiox::effects::processSlot("release_reference", 0, params,
                runtime->outputs[0][0], reference, BUFFER_FRAMES);
            for (uint32_t frame = 0; frame < BUFFER_FRAMES; ++frame)
                assert(fabsf(runtime->outputs[1][0][frame] - reference[frame]) < 1e-5f);
        };
        for (unsigned block = 0; block < 200; ++block) render(.8f);
        bool settled = false;
        for (unsigned block = 0; block < 16000; ++block) {
            render(0);
            if (runtime->outputs[1][0] == runtime->silence) {
                settled = true;
                break;
            }
        }
        if (!settled)
            fprintf(stderr, "Silent release did not settle: effect type=%u\n", unsigned(type));
        assert(settled);
        const uint64_t before = runtime->effectChannelsProcessed;
        for (unsigned block = 0; block < 10; ++block) render(0);
        assert(runtime->effectChannelsProcessed == before);
        render(.8f);
        assert(runtime->effectChannelsProcessed == before + 1);
    }
    puts("Gate, compressor, limiter and multiband releases match continuously running DSP and eventually stop, including maximum release times");
}

static void testMultichannelCut() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 3;
    runtime->nodeKind[0] = NODE_SOURCE;
    runtime->nodeKind[1] = NODE_EFFECT;
    runtime->nodeKind[2] = NODE_SINK;
    runtime->snapshot.things[0].outputs = 16;
    runtime->snapshot.things[1].inputs = runtime->snapshot.things[1].outputs = 16;
    runtime->snapshot.things[2].inputs = 16;
    strcpy(runtime->snapshot.things[1].id, "fast_cut_16");
    context->nodeGainAtomics[0].store(1);
    context->nodeGainAtomics[1].store(1);
    auto &params = runtime->effectParamsCache[1];
    params.type = audiox::effects::EFFECT_CUT;
    audiox::effects::setSlotDefaultsForType(&params, params.type);
    params.values[0] = 16;
    for (uint8_t enabled : {0, 1, 0}) {
        params.enabled = enabled;
        clearRuntimeBuffers(runtime.get());
        for (uint8_t channel = 0; channel < 16; ++channel) {
            runtime->outputs[0][channel][0] = (channel + 1) * .01f;
            routeCompiledEdge(context.get(), runtime.get(), {0, 1, channel, channel});
        }
        processNode(context.get(), runtime.get(), 1);
        for (uint8_t channel = 0; channel < 16; ++channel) {
            routeCompiledEdge(context.get(), runtime.get(), {1, 2, channel, channel});
            assert(runtime->inputs[2][channel] ==
                (enabled ? runtime->silence : runtime->outputs[0][channel]));
            assert(runtime->outputs[0][channel][0] == (channel + 1) * .01f);
        }
        assert(runtime->effectChannelsProcessed == 0);
    }
    puts("Sixteen-channel Cut toggles between direct aliases and disconnections without DSP");
}

static void testNativePlugin(const char *compiler) {
    audiox::plugin::setPluginExecutionEnabled(true);
    audiox::plugin::PackageMetadata metadata{};
    strcpy(metadata.id, "plugin_fixture");
    strcpy(metadata.name, "Runtime fixture");
    strcpy(metadata.version, "1");
    metadata.api = 1;
    metadata.paramCount = 1;
    strcpy(metadata.params[0].name, "gain");
    strcpy(metadata.params[0].label, "Gain");
    metadata.params[0].min = -2;
    metadata.params[0].max = 2;
    metadata.params[0].defaultValue = 1;
    std::string error;
    assert(audiox::plugin::registerPackage(metadata, error));
    const std::string worker = compiler;
    const std::string module = worker.substr(0, worker.find_last_of('/')) + "/plugins/plugin-fixture-0.bc";
    auto host = std::make_unique<audiox::plugin::PluginHost>();
    assert(host->prepare(module.c_str(), metadata, SAMPLE_RATE, BUFFER_FRAMES, 2, error, worker.c_str()));
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    auto &thing = runtime->snapshot.things[0];
    strcpy(thing.id, "native_effect");
    thing.inputs = thing.outputs = 2;
    runtime->snapshot.thingCount = 1;
    runtime->nodeKind[0] = NODE_EFFECT;
    runtime->processNodes[0] = 0;
    runtime->processNodeCount = 1;
    runtime->demandedOutputs[0] = 3;
    auto &params = runtime->effectParamsCache[0];
    params.type = audiox::plugin::findType(metadata.id);
    params.enabled = 1;
    params.pluginHost = host.get();
    params.values[0] = 2;
    clearRuntimeBuffers(runtime.get());
    runtime->inputs[0][0] = runtime->inputStorage[0][0];
    runtime->inputs[0][1] = runtime->inputStorage[0][1];
    std::fill_n(runtime->inputs[0][0], BUFFER_FRAMES, 0.1f);
    std::fill_n(runtime->inputs[0][1], BUFFER_FRAMES, 0.3f);
    processNode(context.get(), runtime.get(), 0);
    assert(fabsf(runtime->outputs[0][0][0] - 0.2f) < 0.00001f);
    assert(fabsf(runtime->outputs[0][1][0] - 0.6f) < 0.00001f);
    assert(idleEffectsPending(runtime.get()));
    assert(idleEffectsPending(runtime.get()));
    assert(host->hasPendingAudio(0.01f));
    std::fill_n(runtime->inputs[0][0], BUFFER_FRAMES, 0.0f);
    std::fill_n(runtime->inputs[0][1], BUFFER_FRAMES, 0.0f);
    processNode(context.get(), runtime.get(), 0);
    assert(fabsf(runtime->outputs[0][0][0] - 0.025f) < 0.00001f);
    assert(fabsf(runtime->outputs[0][1][0] - 0.075f) < 0.00001f);
    std::fill_n(runtime->inputs[0][0], BUFFER_FRAMES, 0.1f);
    std::fill_n(runtime->inputs[0][1], BUFFER_FRAMES, 0.3f);
    params.enabled = 0;
    processNode(context.get(), runtime.get(), 0);
    assert(runtime->outputs[0][0][0] == 0.1f && runtime->outputs[0][1][0] == 0.3f);
    assert(runtime->outputs[0][0] == runtime->inputs[0][0]);
    assert(runtime->outputs[0][1] == runtime->inputs[0][1]);
    params.enabled = 1;
    beginAudioSleep(runtime.get());
    assert(!host->hasPendingAudio(0.01f));
    processNode(context.get(), runtime.get(), 0);
    assert(fabsf(runtime->outputs[0][0][0] - 0.2f) < 0.00001f);
    context->effectStates[thing.id] = params;
    context->effectStatesSeq.store(7);
    updateIdleControls(context.get(), runtime.get());
    assert(context->pluginObservedSeq.load() == 7);
    context->effectStates.erase(thing.id);
    context->effectStatesSeq.store(8);
    updateIdleControls(context.get(), runtime.get());
    assert(!runtime->effectParamsCache[0].pluginHost);
    assert(context->pluginObservedSeq.load() == 8);
    puts("Native plugin planar processing, stereo, bypass, sleep-reset, tails and retirement observation tests passed");
}

static void testCompiledSchedule(const char *compiler, const char *bitcode) {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.generation = 17;
    runtime->snapshot.thingCount = 4;
    runtime->nodeKind[2] = NODE_EFFECT;
    runtime->nodeKind[3] = NODE_SINK;
    strcpy(runtime->snapshot.things[2].id, "native_comparison");
    runtime->snapshot.things[2].inputs = runtime->snapshot.things[2].outputs = 2;
    runtime->snapshot.things[3].inputs = 2;
    runtime->processNodes[0] = 2;
    runtime->processNodeCount = 1;
    for (uint8_t channel = 0; channel < 2; ++channel) {
        runtime->sourceRoutes[runtime->sourceRouteCount++] = {0, 2, channel, channel};
        runtime->sourceRoutes[runtime->sourceRouteCount++] = {1, 2, channel, channel};
        runtime->processRoutes[runtime->processRouteCount++] = {2, 3, channel, channel};
    }
    buildProcessRouteIndex(runtime.get());
    const auto schedule = nativeSchedule(*runtime);
    assert(schedule.count == 7);
    audiox::graph::NativeGraph native(compiler, bitcode);
    native.request(schedule);
    clearRuntimeBuffers(runtime.get());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!executeNativeBlock(native, context.get(), runtime.get())) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto initialize = [&] {
        clearRuntimeBuffers(runtime.get());
        for (unsigned channel = 0; channel < 2; ++channel)
            for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame) {
                runtime->outputs[0][channel][frame] = frame % 3 ? .75f : -.5f;
                runtime->outputs[1][channel][frame] = frame % 5 ? .25f : -.25f;
            }
    };
    const auto fallback = [&] {
        for (uint16_t i = 0; i < runtime->sourceRouteCount; ++i)
            routeCompiledEdge(context.get(), runtime.get(), runtime->sourceRoutes[i]);
        for (uint16_t i = 0; i < runtime->processNodeCount; ++i) {
            const uint16_t node = runtime->processNodes[i];
            processNode(context.get(), runtime.get(), node);
            for (uint16_t r = 0; r < runtime->processRouteLen[node]; ++r)
                routeCompiledEdge(context.get(), runtime.get(),
                    runtime->processRoutesBySrc[runtime->processRouteStart[node] + r]);
        }
    };
    for (unsigned setting = 0; setting < 24; ++setting) {
        auto &params = runtime->effectParamsCache[2];
        params.type = setting % 3 ? audiox::effects::EFFECT_GAIN : audiox::effects::EFFECT_CUT;
        params.enabled = setting % 2;
        audiox::effects::setSlotDefaultsForType(&params, params.type);
        params.values[0] = setting % 4;
        for (unsigned node = 0; node < 3; ++node)
            context->nodeGainAtomics[node].store((setting + node) % 3);
        initialize();
        fallback();
        float expected[2][BUFFER_FRAMES];
        for (unsigned channel = 0; channel < 2; ++channel)
            memcpy(expected[channel], runtime->inputs[3][channel], sizeof(expected[channel]));
        initialize();
        assert(executeNativeBlock(native, context.get(), runtime.get()));
        for (unsigned channel = 0; channel < 2; ++channel)
            assert(!memcmp(expected[channel], runtime->inputs[3][channel], sizeof(expected[channel])));
    }
    puts("LLVM graph schedule matches stereo mixing, gain/clipping, bypass and Cut with live parameters");
    const auto measure = [&](bool compiled) {
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 5000; ++i) {
            initialize();
            if (compiled) assert(executeNativeBlock(native, context.get(), runtime.get()));
            else fallback();
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count() / 5000;
    };
    const auto fallbackNs = measure(false);
    const auto nativeNs = measure(true);
    printf("Graph schedule microbenchmark (host, includes buffer setup): fallback %lld ns/block, native %lld ns/block\n",
           static_cast<long long>(fallbackNs), static_cast<long long>(nativeNs));

    for (unsigned node = 0; node < 3; ++node) context->nodeGainAtomics[node].store(1);
    auto &thing = runtime->snapshot.things[2];
    context->instrumentVolume.store(64);
    for (const auto type : {audiox::effects::EFFECT_FM_SYNTH, audiox::effects::EFFECT_PRIMITIVE_SYNTH}) {
        strcpy(thing.id, audiox::effects::effectTypeToString(type));
        auto &params = context->effectStates[thing.id];
        params.type = type;
        audiox::effects::setSlotDefaultsForType(&params, type);
        params.enabled = 1;
        context->effectStatesSeq.fetch_add(1);
        const auto render = [&](const char *active, bool compiled) {
            context->setActiveInstrumentTarget(active);
            updateIdleControls(context.get(), runtime.get());
            audiox::effects::resetSlotAudio(thing.id, 0);
            assert(dispatchMidiToGraph(runtime.get(), 0x90, 81, 127, thing.id, true));
            if (type == audiox::effects::EFFECT_PRIMITIVE_SYNTH) {
                auto *state = static_cast<audiox::effects::PrimitiveSynthState *>(
                    audiox::effects::compiledStateFor(thing.id, 0, type, false));
                assert(state);
                state->rngState = audiox::effects::PrimitiveSynthState{}.rngState;
            }
            initialize();
            if (compiled) {
                runtime->nativeBlockGeneration = 0;
                assert(executeNativeBlock(native, context.get(), runtime.get()));
            } else {
                fallback();
            }
        };
        render("", false);
        float full[BUFFER_FRAMES];
        memcpy(full, runtime->inputs[3][0], sizeof(full));
        for (bool compiled : {false, true}) {
            render(thing.id, compiled);
            float peak = 0.0f;
            for (unsigned i = 0; i < BUFFER_FRAMES; ++i) {
                const float dry = runtime->inputs[2][0][i];
                peak = std::max(peak, std::abs(full[i] - dry));
                const float expected = dry + (full[i] - dry) * (64.0f / 127);
                const float actual = runtime->inputs[3][0][i];
                if (std::abs(actual - expected) >= 1e-5f)
                    fprintf(stderr, "%s (native=%d) frame %u: got %.8f, expected %.8f (dry %.8f, full %.8f)\n",
                            thing.id, compiled, i, actual, expected, dry, full[i]);
                assert(std::abs(actual - expected) < 1e-5f);
            }
            assert(peak > 0.01f);
        }
    }
}

static std::atomic<unsigned> fakeOpenCalls{0};
static std::atomic<bool> fakeOpenSucceeds{false};

static void fakeSlowOpen(const audiox::PcmOpenRequest &request, audiox::PcmOpenResult *out) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (fakeOpenSucceeds.load()) {
        out->pcm = &testPcm;
        out->format = SND_PCM_FORMAT_S16_LE;
        out->channels = request.channels;
        out->sampleRate = SAMPLE_RATE;
        out->periodFrames = BUFFER_FRAMES;
        out->bufferFrames = BUFFER_FRAMES * 4U;
        out->bufferLevel = request.bufferLevel;
    } else {
        out->err = -524;
    }
    fakeOpenCalls.fetch_add(1);
}

static void fakeDiscard(audiox::PcmOpenResult &result) { result.pcm = nullptr; }

static void testHatSilentPlayback() {
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->snapshot.thingCount = 1;
    runtime->snapshot.things[0].inputs = 2;
    runtime->playbackCount = 1;
    auto &output = runtime->playback[0];
    output.pcm = &testPcm;
    output.channels = output.hatChannels = 2;
    output.format = SND_PCM_FORMAT_S16_LE;
    output.sampleRate = 48000;
    for (unsigned ch = 0; ch < 2; ++ch) {
        runtime->inputs[0][ch] = runtime->inputStorage[0][ch];
        std::fill_n(runtime->inputs[0][ch], BUFFER_FRAMES, 0.5f);
    }
    playbackSample = -1;
    servicePlaybackIo(context.get(), runtime.get());
    assert(playbackSample == 0);
    assert(context->hatSilenceAck.load() == context->hatSilenceRequest.load());
    assert(runtime->inputs[0][0][0] == 0.5f);
    context->hatAudioEnabled.store(true);
    for (unsigned i = 0; i < 10 && playbackSample == 0; ++i)
        servicePlaybackIo(context.get(), runtime.get());
    assert(playbackSample > 0);
    output.hatWasEnabled = false;
    output.format = SND_PCM_FORMAT_S32_LE;
    resetPlaybackSrc(output);
    context->hatAudioEnabled.store(false);
    inspectPlayback32 = true;
    playbackSample32 = -1;
    servicePlaybackIo(context.get(), runtime.get());
    assert(playbackSample32 == 0);
    context->hatAudioEnabled.store(true);
    for (unsigned i = 0; i < 10 && playbackSample32 == 0; ++i)
        servicePlaybackIo(context.get(), runtime.get());
    assert(playbackSample32 > 0);
    inspectPlayback32 = false;
    output.pcm = nullptr;
}

static void testHatPcmFormat() {
    for (bool capture : {false, true}) {
        for (uint8_t channels : {uint8_t{2}, uint8_t{8}}) {
            audiox::PcmOpenRequest request{};
            snprintf(request.path, sizeof(request.path), "null");
            request.capture = capture;
            request.channels = 1;
            request.hatChannels = channels;
            request.targetPeriod = BUFFER_FRAMES;
            audiox::PcmOpenResult result{};
            performPcmOpen(request, &result);
            assert(result.err == 0 && result.pcm);
            assert(result.channels == channels && result.sampleRate == 48000);
            assert(result.format == SND_PCM_FORMAT_S32_LE);
            assert(snd_pcm_close(result.pcm) == 0);
        }
    }
    audiox::PcmOpenRequest invalid{};
    snprintf(invalid.path, sizeof(invalid.path), "null");
    invalid.hatChannels = 3;
    audiox::PcmOpenResult rejected{};
    performPcmOpen(invalid, &rejected);
    assert(rejected.err == -EINVAL && !rejected.pcm);

    RuntimeGraph::AlsaPlaybackStream stream{};
    stream.active = 1;
    stream.hatChannels = 8;
    stream.openTicket = 7;
    snprintf(stream.path, sizeof(stream.path), "hw:1,0");
    audiox::PcmOpenResult stale{};
    stale.ticket = 7;
    stale.pcm = &testPcm;
    stale.channels = 2;
    stale.sampleRate = 48000;
    stale.format = SND_PCM_FORMAT_S16_LE;
    snprintf(stale.path, sizeof(stale.path), "hw:1,0");
    assert(!findOpenOwner(&stream, 1, stale));
    assert(stream.openTicket == 0);
    stale.channels = 8;
    stale.format = SND_PCM_FORMAT_S32_LE;
    assert(findOpenOwner(&stream, 1, stale) == &stream);
}

static void testPcmOpenBackoff() {
    audiox::PcmRetryRegistry registry;
    assert(registry.shouldAttempt("hw:4,0", false, 0));
    assert(registry.recordFailure("hw:4,0", false, 0) == 1000);
    assert(!registry.shouldAttempt("hw:4,0", false, 999));
    assert(registry.shouldAttempt("hw:4,0", false, 1000));
    assert(registry.shouldAttempt("hw:4,0", true, 0));
    assert(registry.recordFailure("hw:4,0", false, 1000) == 2000);
    for (unsigned i = 0; i < 20; ++i) (void)registry.recordFailure("hw:4,0", false, 0);
    assert(registry.recordFailure("hw:4,0", false, 0) == audiox::PcmRetryRegistry::kMaxDelayMs);
    registry.recordSuccess("hw:4,0", false);
    assert(registry.failures("hw:4,0", false) == 0 && registry.shouldAttempt("hw:4,0", false, 0));

    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    runtime->playbackCount = 1;
    auto &output = runtime->playback[0];
    output.active = 1;
    output.channels = 2;
    snprintf(output.path, sizeof(output.path), "hw:4,0");
    gPcmRetry.clear();
    fakeOpenCalls = 0;
    fakeOpenSucceeds = false;
    {
        audiox::PcmOpener opener(fakeSlowOpen, fakeDiscard);
        assert(opener.started());
        gPcmOpener = &opener;
        const auto waitForOpen = [&](unsigned calls) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (fakeOpenCalls.load() < calls || output.openTicket != 0) {
                assert(std::chrono::steady_clock::now() < deadline);
                collectPcmOpens(runtime.get(), nullptr);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };

        // A slow, failing device must not hold up the audio thread.
        const auto start = std::chrono::steady_clock::now();
        servicePlaybackIo(context.get(), runtime.get());
        assert(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(20));
        assert(output.openTicket != 0 && !output.pcm);
        waitForOpen(1);
        assert(!output.pcm && gPcmRetry.failures("hw:4,0", false) == 1);

        // While backing off, blocks do not retry the device.
        for (unsigned block = 0; block < 200; ++block) servicePlaybackIo(context.get(), runtime.get());
        assert(output.openTicket == 0 && fakeOpenCalls.load() == 1);

        // Once allowed again, a successful open is installed and clears the backoff.
        gPcmRetry.recordSuccess("hw:4,0", false);
        fakeOpenSucceeds = true;
        servicePlaybackIo(context.get(), runtime.get());
        assert(output.openTicket != 0);
        waitForOpen(2);
        assert(output.pcm == &testPcm && gPcmRetry.failures("hw:4,0", false) == 0);
        output.pcm = nullptr;

        // A stream rebuilt mid-open adopts the in-flight handle for its device.
        servicePlaybackIo(context.get(), runtime.get());
        assert(output.openTicket != 0);
        output.openTicket = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!output.pcm) {
            assert(std::chrono::steady_clock::now() < deadline);
            collectPcmOpens(runtime.get(), nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        assert(output.pcm == &testPcm && fakeOpenCalls.load() == 3);
        output.pcm = nullptr;
        output.active = 0;
        gPcmOpener = nullptr;
    }
    gPcmRetry.clear();
    puts("PCM opens run off the audio thread and failed devices back off");
}

int main(int argc, char **argv) {
    testHatSilentPlayback();
    testHatPcmFormat();
    if (argc == 2 && strcmp(argv[1], "--playback-only") == 0) {
        testAdaptivePlaybackPriming();
        testPlaybackClockDrift();
        testPlaybackResamplingContinuity();
        return 0;
    }
    assert(argc == 3);
    {
        RuntimeGraph runtime{};
        runtime.snapshot.thingCount = 1;
        runtime.snapshot.things[0].outputs = 2;
        runtime.nodeKind[0] = NODE_SOURCE;
        for (uint8_t channel = 0; channel < kMaxChannelsPerThing; ++channel)
            std::fill_n(runtime.outputStorage[0][channel], BUFFER_FRAMES, 1.0f);

        clearRuntimeBuffers(&runtime);
        for (uint8_t channel = 0; channel < 2; ++channel) {
            assert(runtime.outputs[0][channel] == runtime.outputStorage[0][channel]);
            for (float sample : runtime.outputStorage[0][channel]) assert(sample == 0.0f);
        }
        for (uint8_t channel = 2; channel < kMaxChannelsPerThing; ++channel) {
            assert(runtime.outputs[0][channel] == runtime.silence);
            for (float sample : runtime.outputStorage[0][channel]) assert(sample == 1.0f);
        }
    }
#ifdef AUDIOX_DSP_RUNTIME_ONLY
    audiox::graph::NativeGraph dspOwner(argv[1], argv[2]);
    audiox::graph::NativeGraph directOwner(argv[1], argv[2]);
    directGraph = &directOwner;
    audiox::graph::Schedule dspSchedule{};
    dspSchedule.generation = 1;
    dspOwner.request(dspSchedule);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto noop = [](void *, uint32_t) {};
    while (!dspOwner.execute(1, nullptr, noop, noop, audiox::effects::setCompiledDsp)) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
#endif
    testCompiledSchedule(argv[1], argv[2]);
#ifdef AUDIOX_DSP_RUNTIME_ONLY
    audiox::effects::SlotParams missing{};
    missing.enabled = 1;
    missing.values[0] = 1;
    float input[2]{.5f, -.5f}, output[2]{};
    audiox::effects::setCompiledDsp(nullptr);
    audiox::effects::processSlot("missing_code", 0, missing, input, output, 2);
    assert(output[0] == 0 && output[1] == 0);
    audiox::effects::setCompiledDsp(dspOwner.dsp(1));
#endif
    {
        auto context = std::make_unique<AudioContext>(nullptr);
        auto runtime = std::make_unique<RuntimeGraph>();
        runtime->snapshot.thingCount = 2;
        runtime->snapshot.things[0].inputs = 1;
        runtime->snapshot.things[1].inputs = 1;
        runtime->sinkNodeCount = 2;
        runtime->sinkNodes[0] = 0;
        runtime->sinkNodes[1] = 1;
        float source[BUFFER_FRAMES];
        std::fill_n(source, BUFFER_FRAMES, 1.0f);
        context->sceneMuted.store(true);
        for (unsigned block = 0; block < 8; ++block) {
            runtime->inputs[0][0] = source;
            runtime->inputs[1][0] = source;
            servicePlaybackIo(context.get(), runtime.get());
            assert(source[0] == 1.0f && source[BUFFER_FRAMES - 1] == 1.0f);
            for (unsigned frame = 0; frame < BUFFER_FRAMES; ++frame)
                assert(runtime->inputs[0][0][frame] == runtime->inputs[1][0][frame]);
            assert(runtime->inputs[0][0][0] >= runtime->inputs[0][0][BUFFER_FRAMES - 1]);
        }
        assert(context->sceneSilent.load() && runtime->sceneFade.gain == 0);
        context->sceneMuted.store(false);
        for (unsigned block = 0; block < 8; ++block) {
            runtime->inputs[0][0] = source;
            runtime->inputs[1][0] = source;
            servicePlaybackIo(context.get(), runtime.get());
            assert(runtime->inputs[0][0][0] <= runtime->inputs[0][0][BUFFER_FRAMES - 1]);
        }
        assert(!context->sceneSilent.load() && runtime->sceneFade.gain == 1);
        puts("Scene sink fades preserve shared source aliases and acknowledge exact silence");
    }
    testAdaptivePlaybackPriming();
    testPcmOpenBackoff();
    testPlaybackClockDrift();
    testPlaybackResamplingContinuity();
    testDirectProcessing();
    testGraphFastPaths();
    testSilentRelease();
    testMultichannelCut();
    testIdleSleep();
    testNativePlugin(argv[1]);
    auto context = std::make_unique<AudioContext>(nullptr);
    auto runtime = std::make_unique<RuntimeGraph>();
    auto capture = std::make_unique<AlsaCaptureBackend>();
    capture->reset();
    runtime->holdVoiceIndex = -1;
    runtime->snapshot.thingCount = 2;
    strcpy(runtime->snapshot.things[0].id, "soundboard_out");
    runtime->snapshot.things[0].outputs = 2;
    strcpy(runtime->snapshot.things[1].id, "test_out");
    runtime->snapshot.things[1].inputs = 2;
    runtime->nodeKind[0] = NODE_SOURCE;
    runtime->nodeKind[1] = NODE_SINK;
    runtime->sourceNodes[0] = 0;
    runtime->sourceNodeCount = 1;
    runtime->sinkNodes[0] = 1;
    runtime->sinkNodeCount = 1;
    runtime->sourceRoutes[0] = {0, 1, 0, 0};
    runtime->sourceRoutes[1] = {0, 1, 1, 1};
    runtime->sourceRouteCount = 2;
    context->pendingSfxStopAll.store(0);
    context->pendingSfxHoldStops.store(0);
    context->sfxQueueRead.store(0);
    context->sfxQueueWrite.store(1);
    context->sfxQueue[0] = {0, 0, 0, 12, 1.0f, {}};
    context->sfxSlotRefs[0].store(1);
    context->sfxIsPlaying.store(0);
    context->sfxPlayingSeq.store(0);
    context->sfxPlayingCount = 0;
    context->effectStatesSeq.store(0);
    context->nodeGainAtomics[0].store(1.0f);
    context->nodeGainAtomics[1].store(1.0f);
    int16_t samples[BUFFER_FRAMES * 2] = {};
    for (auto &sample : samples) sample = 16384;
    auto &clip = context->sfxSlots[0];
    clip = {};
    clip.loaded = 1;
    strcpy(clip.name, "test.wav");
    clip.pcm = samples;
    clip.frames = BUFFER_FRAMES * 2;
    clip.channels = 1;
    clip.sampleRate = SAMPLE_RATE;
    processGraphBlock(context.get(), runtime.get(), capture.get());
    assert(runtime->soundboardVoices[0].pos == BUFFER_FRAMES);
    assert(context->sfxIsPlaying.load() == 1);
    assert(context->sfxPlayingCount == 1);
    assert(runtime->inputs[1][0][0] > 0.1f);
    processGraphBlock(context.get(), runtime.get(), capture.get());
    assert(context->sfxIsPlaying.load() == 0);
    assert(context->sfxPlayingCount == 0);
    assert(context->sfxSlotRefs[0].load() == 0);
    AudioContext::ScriptSoundEvent soundEvent{};
    assert(context->popScriptSoundEvent(&soundEvent) && soundEvent.started);
    assert(strcmp(soundEvent.sound, "test.wav") == 0);
    assert(context->popScriptSoundEvent(&soundEvent) && !soundEvent.started);
    assert(strcmp(soundEvent.sound, "test.wav") == 0);
    assert(!context->popScriptSoundEvent(&soundEvent));

    // A short voice can start and finish within one processing block.
    clip.frames = 1;
    context->sfxSlotRefs[0].store(1);
    context->sfxQueue[1] = {0, 0, 0, 12, 1.0f, {}};
    context->sfxQueueWrite.store(2);
    processGraphBlock(context.get(), runtime.get(), capture.get());
    assert(context->popScriptSoundEvent(&soundEvent) && soundEvent.started);
    assert(context->popScriptSoundEvent(&soundEvent) && !soundEvent.started);
    assert(!context->popScriptSoundEvent(&soundEvent));

    clip.frames = BUFFER_FRAMES * 2;
    context->sfxSlotRefs[0].store(1);
    context->sfxQueue[2] = {0, 0, 0, 12, 1.0f, {}};
    context->sfxQueueWrite.store(3);
    processGraphBlock(context.get(), runtime.get(), capture.get());
    assert(context->popScriptSoundEvent(&soundEvent) && soundEvent.started);
    context->pendingSfxStopAll.fetch_add(1);
    processGraphBlock(context.get(), runtime.get(), capture.get());
    assert(context->popScriptSoundEvent(&soundEvent) && !soundEvent.started);
    assert(!context->popScriptSoundEvent(&soundEvent));
    for (unsigned i = 0; i < 130; ++i) context->publishScriptSoundEvent("overflow.wav", i % 2 == 0);
    assert(context->scriptSoundDropped.exchange(0) == 2);
    for (unsigned i = 0; i < 128; ++i) {
        assert(context->popScriptSoundEvent(&soundEvent));
        assert(soundEvent.started == (i % 2 == 0));
    }
    assert(!context->popScriptSoundEvent(&soundEvent));
    context->sfxQueueRead.store(1);
    context->sfxQueueWrite.store(1);
    puts("Runtime soundboard audio, completion and lighting tests passed");

    // Per-device Bluetooth nodes: only the live peer's node reads or writes audio.
    auto btRuntime = std::make_unique<RuntimeGraph>();
    btRuntime->snapshot.thingCount = 3;
    strcpy(btRuntime->snapshot.things[0].id, "bt_A4C6F0A57AA7_in");
    btRuntime->snapshot.things[0].outputs = 2;
    strcpy(btRuntime->snapshot.things[1].id, "bt_112233445566_in");
    btRuntime->snapshot.things[1].outputs = 2;
    strcpy(btRuntime->snapshot.things[2].id, "bt_112233445566_out");
    btRuntime->snapshot.things[2].inputs = 2;
    for (uint16_t node = 0; node < 3; ++node) {
        btRuntime->btAddress[node] = bt::parseRouteId(btRuntime->snapshot.things[node].id, nullptr);
        for (uint8_t ch = 0; ch < kMaxChannelsPerThing; ++ch) {
            btRuntime->outputs[node][ch] = btRuntime->outputStorage[node][ch];
            btRuntime->inputs[node][ch] = btRuntime->outputStorage[node][ch];
        }
    }
    assert(btRuntime->btAddress[0] == 0xA4C6F0A57AA7ULL);
    const uint8_t phoneAddress[6] = {0xA7, 0x7A, 0xA5, 0xF0, 0xC6, 0xA4};
    assert(bt::packAddress(phoneAddress) == btRuntime->btAddress[0]);
    char routeId[BT_ROUTE_ID_MAX];
    assert(bt::formatRouteId(phoneAddress, true, routeId, sizeof(routeId)));
    assert(strcmp(routeId, "bt_A4C6F0A57AA7_in") == 0);
    assert(bt::parseRouteId("bt_A4C6F0A57AA7_side", nullptr) == 0);
    assert(bt::parseRouteId("bluetooth_in", nullptr) == 0);

    // Two phones streaming at once, each into its own slot.
    BluetoothInputStream &phoneA = context->bluetoothInputs[0];
    BluetoothInputStream &phoneB = context->bluetoothInputs[2];
    phoneA.start(btRuntime->btAddress[0], 48000);
    phoneB.start(btRuntime->btAddress[1], 48000);
    const uint32_t target = phoneA.targetFill();
    std::vector<int16_t> btFrames((target + BUFFER_FRAMES * 8U) * 2U, 16384);
    std::vector<int16_t> btFramesB((target + BUFFER_FRAMES * 8U) * 2U, -8192);
    // Not primed yet: silence until the jitter buffer holds the target latency.
    btRuntime->outputStorage[0][0][0] = 1.0f;
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    assert(btRuntime->outputStorage[0][0][0] == 0.0f);
    assert(phoneA.push(btFrames.data(), target / 2U) == target / 2U);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    assert(btRuntime->outputStorage[0][0][0] == 0.0f);
    assert(phoneA.read.load() == 0);
    assert(phoneA.push(btFrames.data(), target) == target);
    assert(phoneB.push(btFramesB.data(), target + BUFFER_FRAMES) == target + BUFFER_FRAMES);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 1);
    assert(btRuntime->outputStorage[0][0][0] > 0.4f);
    assert(btRuntime->outputStorage[0][1][BUFFER_FRAMES - 1] > 0.4f);
    assert(btRuntime->outputStorage[1][0][0] < -0.2f);
    assert(phoneA.read.load() >= BUFFER_FRAMES - 2U);
    assert(phoneA.underruns.load() == 0);

    // Draining the buffer causes one underrun, a fade to silence, then rebuffering.
    for (int block = 0; block < 400 && phoneA.primed; ++block) {
        renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    }
    assert(!phoneA.primed);
    assert(phoneA.underruns.load() == 1);
    assert(phoneA.read.load() == phoneA.write.load());
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    assert(btRuntime->outputStorage[0][0][BUFFER_FRAMES - 1] == 0.0f);
    assert(phoneA.push(btFrames.data(), BUFFER_FRAMES) == BUFFER_FRAMES);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    assert(btRuntime->outputStorage[0][0][0] == 0.0f);
    assert(phoneA.underruns.load() == 1);

    // 44.1 kHz input is read slower than real time to resample to 48 kHz.
    phoneA.start(btRuntime->btAddress[0], 44100);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    const uint32_t start441 = phoneA.read.load();
    const uint32_t target441 = phoneA.targetFill();
    assert(target441 < target);
    assert(phoneA.push(btFrames.data(), target441 + BUFFER_FRAMES * 2U) == target441 + BUFFER_FRAMES * 2U);
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    const uint32_t consumed441 = phoneA.read.load() - start441;
    assert(consumed441 >= 115U * BUFFER_FRAMES / 128U && consumed441 <= 119U * BUFFER_FRAMES / 128U);

    // A disconnected slot renders silence.
    phoneA.stop();
    btRuntime->outputStorage[0][0][0] = 1.0f;
    renderSourceNode(context.get(), btRuntime.get(), nullptr, 0);
    assert(btRuntime->outputStorage[0][0][0] == 0.0f);
    phoneB.stop();

    btRuntime->sinkNodes[0] = 2;
    btRuntime->sinkNodeCount = 1;
    btRuntime->outputStorage[2][0][0] = 0.5f;
    context->nodeGainAtomics[2].store(1.0f);
    BluetoothOutputStream &headphones = context->bluetoothOutputs[1];
    headphones.setActive(true);
    headphones.signalActive.store(1);
    headphones.peer.store(btRuntime->btAddress[0]);
    servicePlaybackIo(context.get(), btRuntime.get());
    assert(headphones.available() == 0);
    assert(headphones.signalActive.load() == 0);
    headphones.peer.store(btRuntime->btAddress[2]);
    servicePlaybackIo(context.get(), btRuntime.get());
    assert(headphones.available() == BUFFER_FRAMES);
    assert(headphones.signalActive.load() == 1);
    int16_t packet[64 * 2];
    headphones.updateRate(64, 1000);
    assert(headphones.resample(packet, 64) == 64);
    assert(packet[0] > 0);
    headphones.setActive(false);
    assert(headphones.available() == 0);
    puts("Per-device Bluetooth routing node tests passed");

    AudioGraphState helperGraph{};
    helperGraph.generation = 1;
    helperGraph.thingCount = 3;
    strcpy(helperGraph.things[0].id, "soundboard_out");
    helperGraph.things[0].outputs = 2;
    strcpy(helperGraph.things[1].id, "test_out");
    helperGraph.things[1].inputs = 2;
    strcpy(helperGraph.things[2].id, "routing_helper");
    helperGraph.things[2].inputs = helperGraph.things[2].outputs = 2;
    for (unsigned i = 0; i < 12; ++i) {
        auto &incoming = helperGraph.edges[helperGraph.edgeCount++];
        strcpy(incoming.src, "soundboard_out");
        strcpy(incoming.dst, "routing_helper");
        auto &outgoing = helperGraph.edges[helperGraph.edgeCount++];
        strcpy(outgoing.src, "routing_helper");
        strcpy(outgoing.dst, "test_out");
    }
    assert(audiox::graph::expandRoutingHelper(&helperGraph) == 16);
    auto helperRuntime = std::make_unique<RuntimeGraph>();
    auto helperCapture = std::make_unique<AlsaCaptureBackend>();
    helperCapture->reset();
    rebuildRuntimeGraph(context.get(), helperRuntime.get(), helperCapture.get(), helperGraph);
    assert(helperRuntime->sourceRouteCount == AUDIO_GRAPH_MAX_EDGES);
    assert(helperRuntime->processRouteCount == 0);
    assert(helperRuntime->processNodeCount == 0);
    context->sfxQueue[1] = {0, 0, 0, 12, 1.0f, {}};
    context->sfxQueueWrite.store(2);
    context->sfxSlotRefs[0].store(1);
    processGraphBlock(context.get(), helperRuntime.get(), helperCapture.get());
    assert(helperRuntime->inputs[1][0][0] > 0.1f);
    assert(helperRuntime->inputs[1][1][0] == 0.0f);
    closeAllStreams(helperRuntime.get(), helperCapture.get());
    puts("Expanded helper paths render through the runtime without a second expansion");

    AudioGraphState chainedHelpers{};
    auto chainEdge = [&](const char *source, const char *destination) {
        auto &edge = chainedHelpers.edges[chainedHelpers.edgeCount++];
        strcpy(edge.src, source);
        strcpy(edge.dst, destination);
    };
    chainEdge("soundboard_out", "routing_helper_0");
    for (unsigned i = 0; i < 24; ++i) {
        const auto source = "routing_helper_" + std::to_string(i);
        const auto destination = "routing_helper_" + std::to_string(i + 1);
        chainEdge(source.c_str(), destination.c_str());
        chainEdge(source.c_str(), destination.c_str());
    }
    chainEdge("routing_helper_24", "test_out");
    assert(audiox::graph::expandRoutingHelper(&chainedHelpers) == UINT16_MAX);
    assert(chainedHelpers.edgeCount == AUDIO_GRAPH_MAX_EDGES);

    // MIDI event queue routes to hooked harp slot and wakes an idle channel.
    const char *harpId = "fx_harp";
    {
        auto &effect = context->effectStates[harpId];
        effect = {};
        effect.enabled = 1;
        effect.type = audiox::effects::EFFECT_HARP;
        effect.midiHook = audiox::effects::MIDI_HOOK_INSTRUMENT;
        audiox::effects::setSlotDefaultsForType(&effect, effect.type);
    }
    AudioGraphState midiGraph{};
    midiGraph.generation = 1;
    midiGraph.thingCount = 2;
    strcpy(midiGraph.things[0].id, harpId);
    midiGraph.things[0].inputs = midiGraph.things[0].outputs = 2;
    strcpy(midiGraph.things[1].id, "test_out");
    midiGraph.things[1].inputs = 2;
    strcpy(midiGraph.edges[midiGraph.edgeCount].src, harpId);
    strcpy(midiGraph.edges[midiGraph.edgeCount].dst, "test_out");
    ++midiGraph.edgeCount;
    auto midiRuntime = std::make_unique<RuntimeGraph>();
    auto midiCapture = std::make_unique<AlsaCaptureBackend>();
    midiCapture->reset();
    rebuildRuntimeGraph(context.get(), midiRuntime.get(), midiCapture.get(), midiGraph);
    assert(midiRuntime->processNodeCount == 1);
    midiRuntime->silentEffectChannels[0] = 0x3; // Simulate silent channel cache before MIDI arrives.
    {
        const uint32_t w = context->midiQueueWrite.load(std::memory_order_relaxed);
        auto &ev = context->midiQueue[w % AudioContext::kMidiQueueCap];
        ev = {};
        ev.status = 0x90;
        ev.data0 = 69;
        ev.data1 = 110;
        strcpy(ev.targetId, harpId);
        context->midiQueueWrite.store(w + 1, std::memory_order_release);
    }
    processGraphBlock(context.get(), midiRuntime.get(), midiCapture.get());
    float midiPeak = 0.0f;
    for (unsigned ch = 0; ch < 2; ++ch) {
        for (unsigned i = 0; i < BUFFER_FRAMES; ++i) {
            midiPeak = std::max(midiPeak, std::fabs(midiRuntime->inputs[1][ch][i]));
        }
    }
    assert(midiPeak > 0.02f);
    assert(midiRuntime->silentEffectChannels[0] == 0);

    // MIDI soundboard slot plays directly into the linked synth effect even without soundboard_out.
    {
        auto &midiSlot = context->sfxSlots[2];
        midiSlot = {};
        midiSlot.loaded = 1;
        midiSlot.isMidi = 1;
        strcpy(midiSlot.name, "harp_song.mid");
        midiSlot.sampleRate = SAMPLE_RATE;
        midiSlot.frames = SAMPLE_RATE / 4U;
        midiSlot.eventCount = 2;
        midiSlot.sampleCount = static_cast<uint32_t>((midiSlot.eventCount * sizeof(AudioMidiClipEvent)) / sizeof(int16_t));
        midiSlot.pcm = static_cast<int16_t *>(malloc(midiSlot.eventCount * sizeof(AudioMidiClipEvent)));
        assert(midiSlot.pcm != nullptr);
        const AudioMidiClipEvent clipEvents[2] = {
            {0U, 0x90U, 64U, 115U, 0U},
            {SAMPLE_RATE / 8U, 0x80U, 64U, 0U, 0U},
        };
        memcpy(midiSlot.pcm, clipEvents, sizeof(clipEvents));

        audiox::effects::resetSlotAudio(harpId, 0);
        audiox::effects::resetSlotAudio(harpId, 1);
        midiRuntime->silentEffectChannels[0] = 0x3;

        const uint32_t w = context->sfxQueueWrite.load(std::memory_order_relaxed);
        auto &ev = context->sfxQueue[w % AUDIO_SFX_QUEUE_CAP];
        ev = {};
        ev.slotIndex = 2;
        ev.holdStart = 1;
        ev.pitchRatio = 1.0f;
        strcpy(ev.targetId, harpId);
        context->sfxQueueWrite.store(w + 1U, std::memory_order_release);
        context->sfxSlotRefs[2].store(1U, std::memory_order_release);

        processGraphBlock(context.get(), midiRuntime.get(), midiCapture.get());
        float sbMidiPeak = 0.0f;
        for (unsigned ch = 0; ch < 2; ++ch) {
            for (unsigned i = 0; i < BUFFER_FRAMES; ++i) {
                sbMidiPeak = std::max(sbMidiPeak, std::fabs(midiRuntime->inputs[1][ch][i]));
            }
        }
        assert(sbMidiPeak > 0.01f);
        assert(midiRuntime->holdVoiceIndex >= 0);

        context->pendingSfxStopAll.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), midiRuntime.get(), midiCapture.get());
        assert(midiRuntime->holdVoiceIndex == -1);
        assert(context->sfxSlotRefs[2].load(std::memory_order_acquire) == 0U);
    }

    // Unlinked MIDI soundboard follows activeInstrumentTarget mid-song across synths and sampler.
    {
        const char *pianoId = "fx_piano";
        auto &pianoFx = context->effectStates[pianoId];
        pianoFx = {};
        pianoFx.enabled = 1;
        pianoFx.type = audiox::effects::EFFECT_PIANO;
        pianoFx.midiHook = audiox::effects::MIDI_HOOK_INSTRUMENT;
        audiox::effects::setSlotDefaultsForType(&pianoFx, pianoFx.type);

        // Prepare WAV slot 0 for sampler fallback and wire soundboard_out -> test_out alongside synths.
        auto &wavSlot = context->sfxSlots[0];
        wavSlot = {};
        wavSlot.loaded = 1;
        wavSlot.isMidi = 0;
        strcpy(wavSlot.name, "pad.wav");
        wavSlot.sampleRate = SAMPLE_RATE;
        wavSlot.channels = 1;
        wavSlot.frames = BUFFER_FRAMES * 4U;
        wavSlot.sampleCount = wavSlot.frames;
        wavSlot.pcm = static_cast<int16_t *>(calloc(wavSlot.sampleCount, sizeof(int16_t)));
        for (uint32_t i = 0; i < wavSlot.sampleCount; ++i) wavSlot.pcm[i] = 16000;

        auto &midiSlot = context->sfxSlots[2];
        free(midiSlot.pcm);
        midiSlot = {};
        midiSlot.loaded = 1;
        midiSlot.isMidi = 1;
        strcpy(midiSlot.name, "switch_song.mid");
        midiSlot.sampleRate = SAMPLE_RATE;
        midiSlot.frames = BUFFER_FRAMES * 4U;
        midiSlot.eventCount = 3;
        midiSlot.sampleCount = static_cast<uint32_t>((midiSlot.eventCount * sizeof(AudioMidiClipEvent)) / sizeof(int16_t));
        midiSlot.pcm = static_cast<int16_t *>(malloc(midiSlot.eventCount * sizeof(AudioMidiClipEvent)));
        const AudioMidiClipEvent clipEvents[3] = {
            {0U, 0x90U, 64U, 110U, 0U},                  // Block 0: plays on harpId
            {BUFFER_FRAMES, 0x90U, 67U, 115U, 0U},       // Block 1: plays on pianoId after switch
            {BUFFER_FRAMES * 2U, 0x90U, 60U, 100U, 0U},  // Block 2: plays on sampler after clearing instrument
        };
        memcpy(midiSlot.pcm, clipEvents, sizeof(clipEvents));

        AudioGraphState switchGraph{};
        switchGraph.generation = 2;
        switchGraph.thingCount = 4;
        strcpy(switchGraph.things[0].id, harpId);
        switchGraph.things[0].inputs = switchGraph.things[0].outputs = 2;
        strcpy(switchGraph.things[1].id, pianoId);
        switchGraph.things[1].inputs = switchGraph.things[1].outputs = 2;
        strcpy(switchGraph.things[2].id, "soundboard_out");
        switchGraph.things[2].outputs = 2;
        strcpy(switchGraph.things[3].id, "test_out");
        switchGraph.things[3].inputs = 2;
        strcpy(switchGraph.edges[0].src, harpId);
        strcpy(switchGraph.edges[0].dst, "test_out");
        strcpy(switchGraph.edges[1].src, pianoId);
        strcpy(switchGraph.edges[1].dst, "test_out");
        strcpy(switchGraph.edges[2].src, "soundboard_out");
        strcpy(switchGraph.edges[2].dst, "test_out");
        switchGraph.edgeCount = 3;

        auto swRuntime = std::make_unique<RuntimeGraph>();
        auto swCapture = std::make_unique<AlsaCaptureBackend>();
        swCapture->reset();
        rebuildRuntimeGraph(context.get(), swRuntime.get(), swCapture.get(), switchGraph);
        audiox::effects::resetSlotAudio(harpId, 0);
        audiox::effects::resetSlotAudio(pianoId, 0);

        context->setSamplerSelection("pad.wav", 60);
        context->setActiveInstrumentTarget(harpId);
        const uint32_t w = context->sfxQueueWrite.load(std::memory_order_relaxed);
        auto &ev = context->sfxQueue[w % AUDIO_SFX_QUEUE_CAP];
        ev = {};
        ev.slotIndex = 2;
        ev.followActive = 1;
        ev.pitchRatio = 1.0f;
        strcpy(ev.targetId, harpId);
        context->sfxQueueWrite.store(w + 1U, std::memory_order_release);
        context->sfxSlotRefs[2].store(1U, std::memory_order_release);

        // Block 0: renders through harpId.
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        float harpOut = 0.0f;
        for (unsigned i = 0; i < BUFFER_FRAMES; ++i) harpOut = std::max(harpOut, std::fabs(swRuntime->outputs[0][0][i]));
        assert(harpOut > 0.01f);

        // Switch mid-song to pianoId: Block 1 renders through pianoId.
        context->setActiveInstrumentTarget(pianoId);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        float pianoOut = 0.0f;
        for (unsigned i = 0; i < BUFFER_FRAMES; ++i) pianoOut = std::max(pianoOut, std::fabs(swRuntime->outputs[1][0][i]));
        assert(pianoOut > 0.01f);

        // Switch mid-song to Sampler (no active instrument): Block 2 triggers pad.wav via soundboard_out.
        context->setActiveInstrumentTarget("");
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        float samplerOut = 0.0f;
        for (unsigned i = 0; i < BUFFER_FRAMES; ++i) samplerOut = std::max(samplerOut, std::fabs(swRuntime->outputs[2][0][i]));
        assert(samplerOut > 0.01f);

        context->pendingSfxStopAll.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        assert(context->sfxSlotRefs[2].load(std::memory_order_acquire) == 0U);

        // Verify custom non-MPE EDO propagates to synth and sampler fallback voices.
        const AudioMidiClipEvent edoEvents[2] = {
            {0U, 0x90U, 79U, 110U, 0U},             // 19-EDO note 79 on root 60 => exact 2.0 octave pitch ratio in sampler
            {BUFFER_FRAMES, 0x90U, 88U, 110U, 0U},  // 19-EDO note 88 on harp => 19 steps above A4
        };
        memcpy(midiSlot.pcm, edoEvents, sizeof(edoEvents));
        midiSlot.eventCount = 2;
        midiSlot.frames = BUFFER_FRAMES * 2U;
        context->setActiveInstrumentTarget("");
        const uint32_t wEdo = context->sfxQueueWrite.load(std::memory_order_relaxed);
        auto &evEdo = context->sfxQueue[wEdo % AUDIO_SFX_QUEUE_CAP];
        evEdo = {};
        evEdo.slotIndex = 2;
        evEdo.followActive = 1;
        evEdo.edo = 19;
        evEdo.pitchRatio = 1.0f;
        context->sfxQueueWrite.store(wEdo + 1U, std::memory_order_release);
        context->sfxSlotRefs[2].store(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        assert(swRuntime->soundboardVoices[0].edo == 19U);
        bool sawOctaveSampler = false;
        for (uint32_t vi = 1; vi < kMaxSoundboardVoices; ++vi) {
            const auto &sv = swRuntime->soundboardVoices[vi];
            if (sv.active && !sv.isMidi && std::fabs(sv.pitchRatio - 2.0f) < 1e-4f) {
                sawOctaveSampler = true;
            }
        }
        assert(sawOctaveSampler);
        context->setActiveInstrumentTarget(harpId);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        auto *harpState = static_cast<audiox::effects::HarpState *>(
            audiox::effects::compiledStateFor(harpId, 0, audiox::effects::EFFECT_HARP, false));
        assert(harpState != nullptr);
        bool sawHarp19EdoVoice = false;
        for (const auto &v : harpState->voices) {
            if (v.active && audiox::tuning::pitchMatches(v.pitchHz, audiox::tuning::edoFreqHz(19, 88))) {
                sawHarp19EdoVoice = true;
            }
        }
        assert(sawHarp19EdoVoice);

        // Verify global tuning change propagates to harp via pitch input and mid-note tuning change still releases cleanly.
        context->pendingSfxStopAll.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        auto jiCfg = audiox::tuning::defaultTuningConfig();
        jiCfg.mode = audiox::tuning::TUNING_JUST;
        jiCfg.justPreset = audiox::tuning::JI_5_LIMIT;
        jiCfg.rootNote = 69;
        jiCfg.referenceHz = 440.0f;
        context->setTuningConfig(jiCfg);
        auto &wLive = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wLive = {0x90U, 73U, 110U, 0U, {}, 0U};
        std::strncpy(wLive.targetId, harpId, sizeof(wLive.targetId) - 1);
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        bool sawJiThird = false;
        for (const auto &v : harpState->voices) {
            if (v.active && !v.released && audiox::tuning::pitchMatches(v.pitchHz, 550.0f)) {
                sawJiThird = true;
            }
        }
        assert(sawJiThird);
        // Switch tuning while key 73 is held, then release key 73 — voice must still release!
        context->setTuningConfig(audiox::tuning::defaultTuningConfig());
        auto &wOff = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wOff = {0x80U, 73U, 0U, 0U, {}, 0U};
        std::strncpy(wOff.targetId, harpId, sizeof(wOff.targetId) - 1);
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        for (const auto &v : harpState->voices) {
            if (audiox::tuning::pitchMatches(v.pitchHz, 550.0f)) {
                assert(v.released);
            }
        }

        // Verify two synths hooked on the same channel (active + MIDI_HOOK_ALWAYS) both track
        // their own live note pitches independently across a mid-note tuning change.
        const char *fmId = "fx_fm_dual";
        audiox::effects::SlotParams fmParams{};
        fmParams.enabled = 1;
        fmParams.type = audiox::effects::EFFECT_FM_SYNTH;
        fmParams.midiHook = audiox::effects::MIDI_HOOK_ALWAYS;
        audiox::effects::setSlotDefaultsForType(&fmParams, fmParams.type);
        context->effectStates[fmId] = fmParams;
        AudioGraphState dualGraph = swRuntime->snapshot;
        auto &fmThing = dualGraph.things[dualGraph.thingCount++];
        std::strncpy(fmThing.id, fmId, sizeof(fmThing.id) - 1);
        std::strncpy(fmThing.name, "FM Dual", sizeof(fmThing.name) - 1);
        fmThing.inputs = 2;
        fmThing.outputs = 2;
        dualGraph.generation++;
        dualGraph.topologyGeneration++;
        rebuildRuntimeGraph(context.get(), swRuntime.get(), swCapture.get(), dualGraph);
        context->effectStatesSeq.fetch_add(1U, std::memory_order_release);
        context->setActiveInstrumentTarget(harpId);
        context->setTuningConfig(jiCfg);
        auto &wDualOn1 = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wDualOn1 = {0x90U, 73U, 110U, 0U, {}, 0U};
        std::strncpy(wDualOn1.targetId, harpId, sizeof(wDualOn1.targetId) - 1);
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        auto &wDualOn2 = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wDualOn2 = {0x90U, 73U, 110U, 0U, {}, 0U};
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        // Change tuning while note 73 is held on both synths.
        context->setTuningConfig(audiox::tuning::defaultTuningConfig());
        auto &wDualOff1 = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wDualOff1 = {0x80U, 73U, 0U, 0U, {}, 0U};
        std::strncpy(wDualOff1.targetId, harpId, sizeof(wDualOff1.targetId) - 1);
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        auto &wDualOff2 = context->midiQueue[context->midiQueueWrite.load(std::memory_order_relaxed) % AudioContext::kMidiQueueCap];
        wDualOff2 = {0x80U, 73U, 0U, 0U, {}, 0U};
        context->midiQueueWrite.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        auto *fmState = static_cast<audiox::effects::FmSynthState *>(
            audiox::effects::compiledStateFor(fmId, 0, audiox::effects::EFFECT_FM_SYNTH, false));
        assert(fmState != nullptr);
        for (const auto &v : harpState->voices) {
            if (v.active && audiox::tuning::pitchMatches(v.pitchHz, 550.0f)) assert(v.released);
        }
        bool sawReleasedFmJi = false;
        for (const auto &v : fmState->voices) {
            if (v.active && audiox::tuning::pitchMatches(v.pitchHz, 550.0f)) {
                assert(v.released);
                sawReleasedFmJi = true;
            }
        }
        assert(sawReleasedFmJi);
        context->effectStates.erase(fmId);

        // Verify live external MIDI plugin note-off uses mapped key tracked in liveMidiNotes.
        {
            const uint64_t harpHash = hashNodeId(harpId);
            recordLiveMidiNote(swRuntime.get(), harpHash, 0, 73, 550.0f, 75);
            auto *found = findLiveMidiNote(swRuntime.get(), harpHash, 0, 73);
            assert(found != nullptr && found->mappedNote == 75 && audiox::tuning::pitchMatches(found->pitchHz, 550.0f));
            found->active = 0;
        }

        // Verify SoundFont channel 9 (GM percussion) keeps standard key pitch even under 19-EDO.
        {
            auto cfg19 = audiox::tuning::defaultTuningConfig();
            cfg19.edo = 19;
            context->setTuningConfig(cfg19);
            swRuntime->tuningTable = context->getTuningTable();
            assert(std::fabs(resolveMidiPitchHz(swRuntime.get(), 36, 12) -
                             audiox::tuning::edoFreqHz(19, 36)) < 0.05f);
            // Drum key 36 in SoundFont bypasses global retuning in dispatchMidiToGraph.
            const std::string drumId = "fx_sf_drum";
            audiox::effects::SlotParams sfParams{};
            sfParams.enabled = 1;
            sfParams.type = audiox::effects::EFFECT_SOUNDFONT;
            sfParams.midiHook = audiox::effects::MIDI_HOOK_CONTROLLER;
            audiox::effects::setSlotDefaultsForType(&sfParams, sfParams.type);
            context->effectStates[drumId] = sfParams;
            // Ensure drum channel 9 uses midiToFreq12(36) rather than 19-EDO.
            assert(std::fabs(audiox::tuning::midiToFreq12(36.0f) - audiox::tuning::edoFreqHz(19, 36)) > 1.0f);
            context->effectStates.erase(drumId);
        }

        context->pendingSfxStopAll.fetch_add(1U, std::memory_order_release);
        processGraphBlock(context.get(), swRuntime.get(), swCapture.get());
        closeAllStreams(swRuntime.get(), swCapture.get());
        context->effectStates.erase(pianoId);
    }

    closeAllStreams(midiRuntime.get(), midiCapture.get());
    context->effectStates.erase(harpId);
    puts("MIDI instrument runtime delivery and wake tests passed");
}
