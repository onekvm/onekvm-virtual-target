/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sim_encoder.h"
#include "remote_encoder.h"
#include "x264_encoder.h"
#include "internal.h"
#include <stdlib.h>

struct operations {
    int32_t (*create)(const struct onekvm_video_encoder_config_v1 *, void **, char *, uint32_t);
    int32_t (*reset)(void *, const struct onekvm_video_encoder_config_v1 *, char *, uint32_t);
    int32_t (*encode)(void *, const struct onekvm_video_frame_v1 *, struct onekvm_video_packet_v1 *, char *, uint32_t);
    int32_t (*quality)(void *, double, char *, uint32_t);
    int32_t (*keyframe)(void *, char *, uint32_t);
    uint32_t (*codec)(void *);
    void (*destroy)(void *);
};
#define OPS(prefix) {prefix##_create,prefix##_reset,prefix##_encode,prefix##_set_quality,prefix##_request_keyframe,prefix##_codec,prefix##_destroy}
static const struct operations software = OPS(onekvm_x264_encoder);
static const struct operations hardware = OPS(sim_remote_encoder);
struct encoder { const struct operations *ops; void *inner; };
int32_t sim_encoder_create(const struct onekvm_video_encoder_config_v1 *cfg, void **out, char *error, uint32_t cap)
{
    const char *endpoint = getenv("ONEKVM_SIM_ENCODER_ENDPOINT");
    if (!out) { onekvm_set_error(error, cap, "invalid encoder output"); return -1; }
    *out = NULL;
    struct encoder *e = calloc(1, sizeof(*e));
    if (!e) { onekvm_set_error(error, cap, "allocate encoder: out of memory"); return -1; }
    e->ops = endpoint && *endpoint ? &hardware : &software;
    if (e->ops->create(cfg, &e->inner, error, cap) != 0) { free(e); return -1; }
    *out = e; return 0;
}
int32_t sim_encoder_reset(void *e, const struct onekvm_video_encoder_config_v1 *c, char *error, uint32_t cap)
{ return e ? ((struct encoder *)e)->ops->reset(((struct encoder *)e)->inner,c,error,cap) : -1; }
int32_t sim_encoder_encode(void *e, const struct onekvm_video_frame_v1 *f, struct onekvm_video_packet_v1 *p, char *error, uint32_t cap)
{ return e ? ((struct encoder *)e)->ops->encode(((struct encoder *)e)->inner,f,p,error,cap) : -1; }
int32_t sim_encoder_set_quality(void *e, double q, char *error, uint32_t cap)
{ return e ? ((struct encoder *)e)->ops->quality(((struct encoder *)e)->inner,q,error,cap) : -1; }
int32_t sim_encoder_request_keyframe(void *e, char *error, uint32_t cap)
{ return e ? ((struct encoder *)e)->ops->keyframe(((struct encoder *)e)->inner,error,cap) : -1; }
uint32_t sim_encoder_codec(void *e)
{ return e ? ((struct encoder *)e)->ops->codec(((struct encoder *)e)->inner) : ONEKVM_VIDEO_CODEC_H264; }
void sim_encoder_destroy(void *opaque)
{ struct encoder *e=opaque; if(e){e->ops->destroy(e->inner);free(e);} }
