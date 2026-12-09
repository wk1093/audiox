#include "audio/plugin_api.h"
#include <math.h>
#include <stdlib.h>

typedef struct {
    float *buffer;
    uint32_t capacity;
    uint32_t sample_rate;
    uint32_t max_frames;
    uint32_t write_index;
    float smoothed_samples;
    int initialized;
    uint32_t tail_countdown;
} Delay;

static void *delay_create(uint32_t sample_rate, uint32_t max_frames) {
    if (!sample_rate || !max_frames) return NULL;
    uint32_t capacity = sample_rate * 2u + 4u;
    Delay *d = (Delay *)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->buffer = (float *)calloc(capacity, sizeof(float));
    if (!d->buffer) {
        free(d);
        return NULL;
    }
    d->capacity = capacity;
    d->sample_rate = sample_rate;
    d->max_frames = max_frames;
    return d;
}

static void delay_destroy(void *instance) {
    Delay *d = (Delay *)instance;
    if (!d) return;
    free(d->buffer);
    free(d);
}

static void delay_reset(void *instance) {
    Delay *d = (Delay *)instance;
    if (!d) return;
    for (uint32_t i = 0; i < d->capacity; ++i) d->buffer[i] = 0.0f;
    d->write_index = 0;
    d->smoothed_samples = 0.0f;
    d->initialized = 0;
    d->tail_countdown = 0;
}

static void delay_process(void *instance, const float *input, float *output,
                          uint32_t frames, const float *params) {
    Delay *d = (Delay *)instance;
    if (!d || frames > d->max_frames) return;

    float ms = params[0];
    if (ms < 0.0f) ms = 0.0f;
    if (ms > 2000.0f) ms = 2000.0f;
    float fb = params[1];
    if (fb < 0.0f) fb = 0.0f;
    if (fb > 0.95f) fb = 0.95f;
    float mix = params[2];
    if (mix < 0.0f) mix = 0.0f;
    if (mix > 1.0f) mix = 1.0f;
    float out_gain = params[3];
    if (out_gain < 0.0f) out_gain = 0.0f;
    if (out_gain > 4.0f) out_gain = 4.0f;

    float target_samples = (ms * 0.001f) * (float)d->sample_rate;
    float max_samples = (float)(d->sample_rate * 2u);
    if (target_samples > max_samples) target_samples = max_samples;
    if (!d->initialized) {
        d->smoothed_samples = target_samples;
        d->initialized = 1;
    }

    const float capf = (float)d->capacity;
    for (uint32_t i = 0; i < frames; ++i) {
        float x = input[i];
        d->smoothed_samples += 0.0025f * (target_samples - d->smoothed_samples);
        if (fabsf(target_samples - d->smoothed_samples) < 1.0e-4f) {
            d->smoothed_samples = target_samples;
        }
        float delay_samples = d->smoothed_samples;
        float delayed = x;
        if (delay_samples >= 1.0e-4f) {
            float read_pos = (float)d->write_index - delay_samples;
            float wrapped = fmodf(read_pos, capf);
            if (wrapped < 0.0f) wrapped += capf;
            uint32_t idx0 = (uint32_t)wrapped % d->capacity;
            uint32_t idx1 = (idx0 + 1u) % d->capacity;
            float frac = wrapped - floorf(wrapped);
            delayed = d->buffer[idx0] + (d->buffer[idx1] - d->buffer[idx0]) * frac;
        }

        float fb_sample = x + delayed * fb;
        if (fabsf(fb_sample) < 1.0e-20f) fb_sample = 0.0f;
        if (fb_sample > 8.0f) fb_sample = 8.0f;
        if (fb_sample < -8.0f) fb_sample = -8.0f;
        d->buffer[d->write_index] = fb_sample;
        d->write_index = (d->write_index + 1u) % d->capacity;

        uint32_t tail_needed = (uint32_t)ceilf(delay_samples) + 16u;
        if (fabsf(x) > 1.0e-12f || (fb > 0.0f && fabsf(delayed * fb) > 1.0e-12f)) {
            if (d->tail_countdown < tail_needed) d->tail_countdown = tail_needed;
        } else if (d->tail_countdown > 0u) {
            --d->tail_countdown;
        }

        output[i] = (x * (1.0f - mix) + delayed * mix) * out_gain;
    }
}

static int delay_tail(void *instance, float threshold) {
    const Delay *d = (const Delay *)instance;
    (void)threshold;
    return d && d->tail_countdown > 0u ? 1 : 0;
}

static const AudioxParameterV1 parameters[] = {
    {"delay_ms", "Delay ms", 0.0f, 2000.0f, 250.0f},
    {"feedback", "Feedback", 0.0f, 0.95f, 0.35f},
    {"mix", "Mix", 0.0f, 1.0f, 0.5f},
    {"output_gain", "Output Gain", 0.0f, 4.0f, 1.0f},
};

static const AudioxPluginV1 descriptor = {
    AUDIOX_PLUGIN_ABI_VERSION,
    sizeof(AudioxPluginV1),
    "plugin_delay",
    4,
    parameters,
    delay_create,
    delay_destroy,
    delay_reset,
    delay_process,
    delay_tail,
};

AUDIOX_PLUGIN_EXPORT const AudioxPluginV1 *audiox_plugin_v1(void) { return &descriptor; }
