/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "x264_encoder.h"
#include "internal.h"

#include <stdlib.h>
#include <string.h>
#include <x264.h>

struct x264_encoder {
    int kind;
    struct onekvm_video_encoder_config_v1 config;
    x264_t *handle;
    x264_param_t param;
    int width;
    int height;
    uint32_t pixel_format;
    bool force_keyframe;
    uint8_t *packet;
    size_t packet_capacity;
    int64_t pts;
};

static void close_session(struct x264_encoder *encoder)
{
    if (encoder->handle != NULL) {
        x264_encoder_close(encoder->handle);
        encoder->handle = NULL;
    }
    encoder->width = 0;
    encoder->height = 0;
    encoder->pixel_format = ONEKVM_VIDEO_PIXEL_UNKNOWN;
}

static int csp_for_pixel(uint32_t pixel_format)
{
    if (pixel_format == ONEKVM_VIDEO_PIXEL_NV12) {
        return X264_CSP_NV12;
    }
    if (pixel_format == ONEKVM_VIDEO_PIXEL_YUV420P) {
        return X264_CSP_I420;
    }
    return -1;
}

static bool copy_config(struct x264_encoder *encoder,
                        const struct onekvm_video_encoder_config_v1 *config,
                        char *error, uint32_t error_capacity)
{
    if (config == NULL || config->struct_size < sizeof(*config)) {
        onekvm_set_error(error, error_capacity, "invalid video encoder config");
        return false;
    }
    if (!onekvm_codec_supported(config->codec)) {
        onekvm_set_error(error, error_capacity, "container-desktop encoder supports AUTO and H264 only");
        return false;
    }
    encoder->config = *config;
    encoder->config.codec = onekvm_resolved_codec(config->codec);
    return true;
}

static int32_t ensure_packet(struct x264_encoder *encoder, size_t size, char *error,
                             uint32_t error_capacity)
{
    uint8_t *packet;
    if (encoder->packet_capacity >= size) {
        return 0;
    }
    packet = realloc(encoder->packet, size);
    if (packet == NULL) {
        onekvm_set_error(error, error_capacity, "allocate H.264 packet: out of memory");
        return -1;
    }
    encoder->packet = packet;
    encoder->packet_capacity = size;
    return 0;
}

static int32_t open_session(struct x264_encoder *encoder, int width, int height,
                            uint32_t pixel_format, char *error, uint32_t error_capacity)
{
    int csp = csp_for_pixel(pixel_format);
    int fps = encoder->config.fps > 0 ? encoder->config.fps : 30;
    int bitrate;

    if (csp < 0 || onekvm_yuv420_size(width, height) == 0) {
        onekvm_set_error(error, error_capacity,
                         "x264 requires even NV12 or YUV420P frames, got %dx%d fmt %u",
                         width, height, pixel_format);
        return -1;
    }

    close_session(encoder);
    if (x264_param_default_preset(&encoder->param, "ultrafast", "zerolatency") < 0) {
        onekvm_set_error(error, error_capacity, "x264_param_default_preset failed");
        return -1;
    }
    encoder->param.i_width = width;
    encoder->param.i_height = height;
    encoder->param.i_csp = csp;
    encoder->param.i_fps_num = fps;
    encoder->param.i_fps_den = 1;
    encoder->param.i_keyint_max = onekvm_auto_gop(encoder->config.gop, fps);
    encoder->param.i_bframe = 0;
    encoder->param.b_repeat_headers = 1;
    encoder->param.b_annexb = 1;
    encoder->param.b_vfr_input = 0;
    encoder->param.i_log_level = X264_LOG_ERROR;

    bitrate = encoder->config.bitrate_kbps > 0 ? encoder->config.bitrate_kbps : 0;
    if (bitrate > 0) {
        encoder->param.rc.i_rc_method = X264_RC_ABR;
        encoder->param.rc.i_bitrate = bitrate;
        encoder->param.rc.i_vbv_max_bitrate = bitrate;
    } else {
        encoder->param.rc.i_rc_method = X264_RC_CRF;
        encoder->param.rc.f_rf_constant = (float)onekvm_quality_to_crf(encoder->config.quality_factor);
        encoder->param.rc.i_vbv_max_bitrate = onekvm_bitrate_kbps(width, height,
                                                                 encoder->config.quality_factor);
    }

    if (x264_param_apply_profile(&encoder->param, "baseline") < 0) {
        onekvm_set_error(error, error_capacity, "x264_param_apply_profile failed");
        return -1;
    }
    encoder->handle = x264_encoder_open(&encoder->param);
    if (encoder->handle == NULL) {
        onekvm_set_error(error, error_capacity, "x264_encoder_open failed");
        return -1;
    }
    encoder->width = width;
    encoder->height = height;
    encoder->pixel_format = pixel_format;
    encoder->pts = 0;
    return 0;
}

int32_t onekvm_x264_encoder_create(const struct onekvm_video_encoder_config_v1 *config,
                            void **encoder, char *error, uint32_t error_capacity)
{
    struct x264_encoder *impl;

    if (encoder != NULL) {
        *encoder = NULL;
    }
    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "invalid encoder output pointer");
        return -1;
    }
    impl = calloc(1, sizeof(*impl));
    if (impl == NULL) {
        onekvm_set_error(error, error_capacity, "allocate x264 encoder: out of memory");
        return -1;
    }
    impl->kind = ONEKVM_ENCODER_KIND_X264;
    if (!copy_config(impl, config, error, error_capacity)) {
        free(impl);
        return -1;
    }
    *encoder = impl;
    return 0;
}

int32_t onekvm_x264_encoder_reset(void *opaque, const struct onekvm_video_encoder_config_v1 *config,
                           char *error, uint32_t error_capacity)
{
    struct x264_encoder *encoder = opaque;
    int width;
    int height;
    uint32_t pixel_format;

    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (!copy_config(encoder, config, error, error_capacity)) {
        return -1;
    }
    width = encoder->width;
    height = encoder->height;
    pixel_format = encoder->pixel_format;
    close_session(encoder);
    if (width > 0 && height > 0 && pixel_format != ONEKVM_VIDEO_PIXEL_UNKNOWN) {
        return open_session(encoder, width, height, pixel_format, error, error_capacity);
    }
    return 0;
}

int32_t onekvm_x264_encoder_encode(void *opaque, const struct onekvm_video_frame_v1 *frame,
                            struct onekvm_video_packet_v1 *packet,
                            char *error, uint32_t error_capacity)
{
    struct x264_encoder *encoder = opaque;
    x264_picture_t pic_in;
    x264_picture_t pic_out;
    x264_nal_t *nals = NULL;
    int nal_count = 0;
    int frame_size;
    int csp;
    size_t need;
    int y_size;
    int i;

    if (encoder == NULL || frame == NULL || packet == NULL ||
        frame->struct_size < sizeof(*frame) || packet->struct_size < sizeof(*packet)) {
        onekvm_set_error(error, error_capacity, "invalid x264 encode arguments");
        return -1;
    }
    if (frame->data == NULL || frame->data_size == 0) {
        packet->data = NULL;
        packet->data_size = 0;
        packet->codec = ONEKVM_VIDEO_CODEC_H264;
        packet->key_frame = 0;
        packet->pts_ns = frame->pts_ns;
        return 0;
    }
    csp = csp_for_pixel(frame->pixel_format);
    need = onekvm_yuv420_size(frame->width, frame->height);
    if (csp < 0 || need == 0 || frame->data_size < need) {
        onekvm_set_error(error, error_capacity,
                         "x264 frame must be packed NV12 or YUV420P (%dx%d, %llu bytes)",
                         frame->width, frame->height,
                         (unsigned long long)frame->data_size);
        return -1;
    }
    if (encoder->handle == NULL || encoder->width != frame->width ||
        encoder->height != frame->height || encoder->pixel_format != frame->pixel_format) {
        if (open_session(encoder, frame->width, frame->height, frame->pixel_format, error,
                         error_capacity) != 0) {
            return -1;
        }
    }

    x264_picture_init(&pic_in);
    pic_in.i_pts = encoder->pts++;
    pic_in.i_type = encoder->force_keyframe ? X264_TYPE_IDR : X264_TYPE_AUTO;
    encoder->force_keyframe = false;
    pic_in.img.i_csp = csp;
    y_size = frame->width * frame->height;
    if (frame->pixel_format == ONEKVM_VIDEO_PIXEL_NV12) {
        pic_in.img.i_plane = 2;
        pic_in.img.i_stride[0] = frame->width;
        pic_in.img.i_stride[1] = frame->width;
        pic_in.img.plane[0] = (uint8_t *)(uintptr_t)frame->data;
        pic_in.img.plane[1] = (uint8_t *)(uintptr_t)(frame->data + y_size);
    } else {
        pic_in.img.i_plane = 3;
        pic_in.img.i_stride[0] = frame->width;
        pic_in.img.i_stride[1] = frame->width / 2;
        pic_in.img.i_stride[2] = frame->width / 2;
        pic_in.img.plane[0] = (uint8_t *)(uintptr_t)frame->data;
        pic_in.img.plane[1] = (uint8_t *)(uintptr_t)(frame->data + y_size);
        pic_in.img.plane[2] = (uint8_t *)(uintptr_t)(frame->data + y_size + y_size / 4);
    }

    frame_size = x264_encoder_encode(encoder->handle, &nals, &nal_count, &pic_in, &pic_out);
    if (frame_size < 0) {
        onekvm_set_error(error, error_capacity, "x264_encoder_encode failed");
        return -1;
    }
    if (frame_size == 0 || nal_count <= 0 || nals == NULL) {
        packet->data = NULL;
        packet->data_size = 0;
        packet->codec = ONEKVM_VIDEO_CODEC_H264;
        packet->key_frame = 0;
        packet->pts_ns = frame->pts_ns;
        return 0;
    }
    if (ensure_packet(encoder, (size_t)frame_size, error, error_capacity) != 0) {
        return -1;
    }
    {
        size_t offset = 0;
        for (i = 0; i < nal_count; i++) {
            memcpy(encoder->packet + offset, nals[i].p_payload, (size_t)nals[i].i_payload);
            offset += (size_t)nals[i].i_payload;
        }
        packet->data_size = offset;
    }
    packet->data = encoder->packet;
    packet->codec = ONEKVM_VIDEO_CODEC_H264;
    packet->key_frame = pic_out.b_keyframe ? 1u : 0u;
    packet->pts_ns = frame->pts_ns;
    return 0;
}

int32_t onekvm_x264_encoder_set_quality(void *opaque, double quality_factor,
                                 char *error, uint32_t error_capacity)
{
    struct x264_encoder *encoder = opaque;

    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    encoder->config.quality_factor = quality_factor;
    if (encoder->handle == NULL) {
        return 0;
    }
    if (encoder->param.rc.i_rc_method == X264_RC_CRF) {
        encoder->param.rc.f_rf_constant = (float)onekvm_quality_to_crf(quality_factor);
        encoder->param.rc.i_vbv_max_bitrate =
            onekvm_bitrate_kbps(encoder->width, encoder->height, quality_factor);
    } else {
        int bitrate = onekvm_bitrate_kbps(encoder->width, encoder->height, quality_factor);
        encoder->param.rc.i_bitrate = bitrate;
        encoder->param.rc.i_vbv_max_bitrate = bitrate;
    }
    if (x264_encoder_reconfig(encoder->handle, &encoder->param) < 0) {
        onekvm_set_error(error, error_capacity, "x264_encoder_reconfig failed");
        return -1;
    }
    return 0;
}

int32_t onekvm_x264_encoder_request_keyframe(void *opaque, char *error, uint32_t error_capacity)
{
    struct x264_encoder *encoder = opaque;
    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    encoder->force_keyframe = true;
    return 0;
}

uint32_t onekvm_x264_encoder_codec(void *opaque)
{
    struct x264_encoder *encoder = opaque;
    return encoder ? encoder->config.codec : ONEKVM_VIDEO_CODEC_H264;
}

void onekvm_x264_encoder_destroy(void *opaque)
{
    struct x264_encoder *encoder = opaque;
    if (encoder == NULL) {
        return;
    }
    close_session(encoder);
    free(encoder->packet);
    free(encoder);
}
