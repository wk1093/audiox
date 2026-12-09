#include "audio/plugin_api.h"
#include <math.h>
#include <stdlib.h>

#define MAX_VOICES 8u
#define MAX_DELAY 2048u

typedef struct {
    int active;
    int released;
    uint8_t note;
    uint32_t delay_len;
    uint32_t pos;
    float prev;
    float line[MAX_DELAY];
} Voice;

typedef struct {
    uint32_t sample_rate;
    uint32_t max_frames;
    uint32_t rng;
    Voice voices[MAX_VOICES];
} Synth;

static float next_noise(uint32_t *rng) {
    uint32_t x = *rng ? *rng : 0x12345678u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *rng = x;
    return (float)(int32_t)x * (1.0f / 2147483648.0f);
}

static void *synth_create(uint32_t sample_rate, uint32_t max_frames) {
    if (!sample_rate || !max_frames) return NULL;
    Synth *s = (Synth *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->sample_rate = sample_rate;
    s->max_frames = max_frames;
    s->rng = 0x13579bdfu;
    return s;
}

static void synth_destroy(void *instance) { free(instance); }

static void synth_reset(void *instance) {
    Synth *s = (Synth *)instance;
    if (!s) return;
    for (uint32_t v = 0; v < MAX_VOICES; ++v) {
        s->voices[v].active = 0;
        s->voices[v].released = 0;
    }
}

static void synth_midi(void *instance, uint8_t status, uint8_t data0, uint8_t data1) {
    Synth *s = (Synth *)instance;
    if (!s) return;
    uint8_t kind = status & 0xf0u;
    if (kind == 0x90u && data1 > 0u) {
        Voice *slot = &s->voices[0];
        for (uint32_t v = 0; v < MAX_VOICES; ++v) {
            if (!s->voices[v].active) {
                slot = &s->voices[v];
                break;
            }
        }
        float note = (float)(data0 & 0x7fu);
        while (note < 24.0f) note += 12.0f;
        float freq = 440.0f * powf(2.0f, (note - 69.0f) / 12.0f);
        uint32_t len = (uint32_t)((float)s->sample_rate / freq);
        if (len < 4u) len = 4u;
        if (len >= MAX_DELAY) len = MAX_DELAY - 1u;

        float amp = ((float)data1 / 127.0f) * 0.6f;
        for (uint32_t i = 0; i < len; ++i) {
            slot->line[i] = next_noise(&s->rng) * amp;
        }
        slot->active = 1;
        slot->released = 0;
        slot->note = data0 & 0x7fu;
        slot->delay_len = len;
        slot->pos = 0;
        slot->prev = 0.0f;
    } else if (kind == 0x80u || (kind == 0x90u && data1 == 0u)) {
        uint8_t note = data0 & 0x7fu;
        for (uint32_t v = 0; v < MAX_VOICES; ++v) {
            if (s->voices[v].active && s->voices[v].note == note) s->voices[v].released = 1;
        }
    } else if (kind == 0xb0u && (data0 == 120u || data0 == 123u)) {
        for (uint32_t v = 0; v < MAX_VOICES; ++v) s->voices[v].released = 1;
    }
}

static void synth_process(void *instance, const float *input, float *output,
                          uint32_t frames, const float *params) {
    Synth *s = (Synth *)instance;
    if (!s || frames > s->max_frames) return;
    float gain = params[0];
    float decay = params[1];
    float bright = params[2];
    float blend = 0.5f * (1.0f - bright * 0.85f);

    for (uint32_t i = 0; i < frames; ++i) {
        float mix = 0.0f;
        for (uint32_t v = 0; v < MAX_VOICES; ++v) {
            Voice *voice = &s->voices[v];
            if (!voice->active || !voice->delay_len) continue;
            float raw = voice->line[voice->pos];
            float filtered = raw * (1.0f - blend) + voice->prev * blend;
            voice->prev = raw;
            float d = voice->released ? decay * 0.96f : decay;
            float next = filtered * d;
            if (fabsf(next) < 1.0e-7f) next = 0.0f;
            voice->line[voice->pos] = next;
            voice->pos = (voice->pos + 1u) % voice->delay_len;
            mix += raw;
        }
        float peak = 0.0f;
        (void)peak;
        output[i] = input[i] + tanhf(mix * gain);
    }

    for (uint32_t v = 0; v < MAX_VOICES; ++v) {
        Voice *voice = &s->voices[v];
        if (!voice->active) continue;
        int alive = 0;
        for (uint32_t j = 0; j < voice->delay_len; ++j) {
            if (fabsf(voice->line[j]) > 1.0e-6f) {
                alive = 1;
                break;
            }
        }
        if (!alive) voice->active = 0;
    }
}

static int synth_tail(void *instance, float threshold) {
    const Synth *s = (const Synth *)instance;
    (void)threshold;
    if (!s) return 0;
    for (uint32_t v = 0; v < MAX_VOICES; ++v) {
        if (s->voices[v].active) return 1;
    }
    return 0;
}

static const AudioxParameterV1 parameters[] = {
    {"gain", "Output Gain", 0.0f, 2.0f, 0.7f},
    {"decay", "Decay", 0.9f, 0.999f, 0.992f},
    {"brightness", "Brightness", 0.0f, 1.0f, 0.6f},
};

static const AudioxPluginMidiV1 descriptor = {
    {
        AUDIOX_PLUGIN_ABI_VERSION,
        sizeof(AudioxPluginMidiV1),
        "plugin_synth",
        3,
        parameters,
        synth_create,
        synth_destroy,
        synth_reset,
        synth_process,
        synth_tail,
    },
    synth_midi,
    AUDIOX_PLUGIN_FLAG_MIDI_HOOK | AUDIOX_PLUGIN_FLAG_MIDI_INSTRUMENT,
};

AUDIOX_PLUGIN_EXPORT const AudioxPluginV1 *audiox_plugin_v1(void) { return &descriptor.base; }
