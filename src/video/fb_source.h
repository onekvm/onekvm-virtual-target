#ifndef ONEKVM_SIM_FB_SOURCE_H
#define ONEKVM_SIM_FB_SOURCE_H

#include <onekvm/video_backend_v1.h>

int32_t sim_source_create(const struct onekvm_video_source_config_v1 *config, void **source,
                          char *error, uint32_t error_capacity);
int32_t sim_source_reset(void *source, const struct onekvm_video_source_config_v1 *config,
                         char *error, uint32_t error_capacity);
int32_t sim_source_read(void *source, struct onekvm_video_frame_v1 *frame, char *error,
                        uint32_t error_capacity);
void sim_source_release(void *source, uint64_t token);
int32_t sim_source_signal_present(void *source);
void sim_source_interrupt(void *source);
void sim_source_destroy(void *source);
int32_t sim_source_input_format(void *source, struct onekvm_video_format_v1 *format);

#endif
