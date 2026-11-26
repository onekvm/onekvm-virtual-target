/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "fb_source.h"
#include "internal.h"
#include "sim_encoder.h"

#include <stdlib.h>
#include <time.h>

static const struct onekvm_video_format_v1 kFormats[] = {
    {sizeof(struct onekvm_video_format_v1), 1280, 720, 30, ONEKVM_VIDEO_PIXEL_YUV420P, 0},
};

/* ONEKVM_SIM_TRACE=1 logs every ABI call to stderr (the service journal). */
static bool trace_enabled(void)
{
    static int state = -1;
    if (state < 0) {
        const char *value = getenv("ONEKVM_SIM_TRACE");
        state = value != NULL && value[0] == '1';
    }
    return state;
}

#define TRACE(...) do { if (trace_enabled()) { fprintf(stderr, "container-desktop: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int32_t t_source_create(const struct onekvm_video_source_config_v1 *config, void **source,
                               char *error, uint32_t capacity)
{
    int32_t r = sim_source_create(config, source, error, capacity);
    TRACE("source_create size=%u fps=%d -> %d", config ? config->struct_size : 0, config ? config->fps : 0, r);
    return r;
}

static int32_t t_source_reset(void *source, const struct onekvm_video_source_config_v1 *config,
                              char *error, uint32_t capacity)
{
    int32_t r = sim_source_reset(source, config, error, capacity);
    TRACE("source_reset -> %d", r);
    return r;
}

static int32_t t_source_read(void *source, struct onekvm_video_frame_v1 *frame, char *error,
                             uint32_t capacity)
{
    int32_t r = sim_source_read(source, frame, error, capacity);
    TRACE("source_read -> %d %dx%d bytes=%llu err=%s", r, r == 0 ? frame->width : 0,
          r == 0 ? frame->height : 0, r == 0 ? (unsigned long long)frame->data_size : 0ull,
          r == 0 ? "" : error);
    return r;
}

static int32_t t_encoder_create(const struct onekvm_video_encoder_config_v1 *config, void **encoder,
                                char *error, uint32_t capacity)
{
    int32_t r = sim_encoder_create(config, encoder, error, capacity);
    TRACE("encoder_create codec=%u -> %d %s", config ? config->codec : 0, r, r ? error : "");
    return r;
}

static int32_t t_encoder_encode(void *encoder, const struct onekvm_video_frame_v1 *frame,
                                struct onekvm_video_packet_v1 *packet, char *error,
                                uint32_t capacity)
{
    int32_t r = sim_encoder_encode(encoder, frame, packet, error, capacity);
    TRACE("encoder_encode -> %d bytes=%llu key=%u err=%s", r,
          r == 0 ? (unsigned long long)packet->data_size : 0ull, r == 0 ? packet->key_frame : 0u,
          r == 0 ? "" : error);
    return r;
}

static int32_t t_signal_present(void *source)
{
    int32_t r = sim_source_signal_present(source);
    TRACE("source_signal_present -> %d", r);
    return r;
}

static void t_interrupt(void *source)
{
    TRACE("source_interrupt");
    sim_source_interrupt(source);
}

static int32_t t_input_format(void *source, struct onekvm_video_format_v1 *format)
{
    int32_t r = sim_source_input_format(source, format);
    TRACE("source_input_format size=%u -> %d", format ? format->struct_size : 0, r);
    return r;
}

static int32_t t_encoder_reset(void *encoder, const struct onekvm_video_encoder_config_v1 *config,
                               char *error, uint32_t capacity)
{
    int32_t r = sim_encoder_reset(encoder, config, error, capacity);
    TRACE("encoder_reset -> %d", r);
    return r;
}

static int32_t t_keyframe(void *encoder, char *error, uint32_t capacity)
{
    int32_t r = sim_encoder_request_keyframe(encoder, error, capacity);
    TRACE("encoder_request_keyframe -> %d", r);
    return r;
}

static void t_encoder_destroy(void *encoder)
{
    TRACE("encoder_destroy");
    sim_encoder_destroy(encoder);
}

static void t_source_destroy(void *source)
{
    TRACE("source_destroy");
    sim_source_destroy(source);
}

static const struct onekvm_video_backend_v1 kBackend = {
    .struct_size = sizeof(struct onekvm_video_backend_v1),
    .abi_version = ONEKVM_VIDEO_BACKEND_ABI_V1,
    .driver_id = ONEKVM_SIM_DRIVER_ID,
    .codec_mask = ONEKVM_VIDEO_CODEC_MASK_AUTO | ONEKVM_VIDEO_CODEC_MASK_H264,
    .features = ONEKVM_VIDEO_FEATURE_SIGNAL_PRESENT | ONEKVM_VIDEO_FEATURE_KEYFRAME |
                ONEKVM_VIDEO_FEATURE_INTERRUPT_READ,
    .formats = kFormats,
    .format_count = (uint32_t)(sizeof(kFormats) / sizeof(kFormats[0])),
    .source_create = t_source_create,
    .source_reset = t_source_reset,
    .source_read = t_source_read,
    .source_release = sim_source_release,
    .source_signal_present = t_signal_present,
    .source_interrupt = t_interrupt,
    .source_destroy = t_source_destroy,
    .encoder_create = t_encoder_create,
    .encoder_reset = t_encoder_reset,
    .encoder_encode = t_encoder_encode,
    .encoder_set_quality = sim_encoder_set_quality,
    .encoder_request_keyframe = t_keyframe,
    .encoder_codec = sim_encoder_codec,
    .encoder_destroy = t_encoder_destroy,
    .source_input_format = t_input_format,
};

ONEKVM_VIDEO_EXPORT int32_t onekvm_video_backend_query(uint32_t requested_abi,
                                                       const void **backend_api)
{
    if (backend_api == NULL) {
        return -1;
    }
    *backend_api = NULL;
    if (requested_abi != ONEKVM_VIDEO_BACKEND_ABI_V1) {
        return -1;
    }
    *backend_api = &kBackend;
    return 0;
}
