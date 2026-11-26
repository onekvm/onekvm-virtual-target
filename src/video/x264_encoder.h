#ifndef ONEKVM_SIM_X264_ENCODER_H
#define ONEKVM_SIM_X264_ENCODER_H

#include <onekvm/video_backend_v1.h>

int32_t onekvm_x264_encoder_create(const struct onekvm_video_encoder_config_v1 *config,
                            void **encoder, char *error, uint32_t error_capacity);
int32_t onekvm_x264_encoder_reset(void *encoder, const struct onekvm_video_encoder_config_v1 *config,
                           char *error, uint32_t error_capacity);
int32_t onekvm_x264_encoder_encode(void *encoder, const struct onekvm_video_frame_v1 *frame,
                            struct onekvm_video_packet_v1 *packet,
                            char *error, uint32_t error_capacity);
int32_t onekvm_x264_encoder_set_quality(void *encoder, double quality_factor,
                                 char *error, uint32_t error_capacity);
int32_t onekvm_x264_encoder_request_keyframe(void *encoder, char *error, uint32_t error_capacity);
uint32_t onekvm_x264_encoder_codec(void *encoder);
void onekvm_x264_encoder_destroy(void *encoder);

#endif
