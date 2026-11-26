/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Loads the backend, captures a few frames from a running desktop and encodes them. */
#include <onekvm/video_backend_v1.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    char err[256] = {0};
    void *lib = dlopen(argc > 1 ? argv[1] : "./container-desktop.so", RTLD_NOW);
    onekvm_video_backend_query_fn query;
    const struct onekvm_video_backend_v1 *api = NULL;
    struct onekvm_video_source_config_v1 sc = {sizeof(sc), "/dev/video0", 0, 30};
    struct onekvm_video_encoder_config_v1 ec = {.struct_size = sizeof(ec), .codec = ONEKVM_VIDEO_CODEC_AUTO,
                                                .quality_factor = 0.5, .gop = 15, .fps = 30};
    void *src = NULL, *enc = NULL;
    size_t total = 0;
    int keyframes = 0;

    if (lib == NULL) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    query = (onekvm_video_backend_query_fn)dlsym(lib, ONEKVM_VIDEO_BACKEND_QUERY_SYMBOL);
    if (query == NULL || query(ONEKVM_VIDEO_BACKEND_ABI_V1, (const void **)&api) != 0) return 1;
    printf("driver=%s signal=", api->driver_id);
    if (api->source_create(&sc, &src, err, sizeof(err)) != 0) { printf("\nsource_create: %s\n", err); return 1; }
    printf("%d\n", api->source_signal_present(src));
    if (api->encoder_create(&ec, &enc, err, sizeof(err)) != 0) { printf("encoder_create: %s\n", err); return 1; }
    for (int i = 0; i < 10; i++) {
        struct onekvm_video_frame_v1 frame = {.struct_size = sizeof(frame)};
        struct onekvm_video_packet_v1 packet = {.struct_size = sizeof(packet)};

        if (api->source_read(src, &frame, err, sizeof(err)) != 0) { printf("source_read: %s\n", err); return 1; }
        if (api->encoder_encode(enc, &frame, &packet, err, sizeof(err)) != 0) { printf("encode: %s\n", err); return 1; }
        if (frame.token != 0) api->source_release(src, frame.token);
        total += packet.data_size;
        keyframes += packet.key_frame ? 1 : 0;
        printf("frame %d %dx%d -> %llu bytes key=%u\n", i, frame.width, frame.height,
               (unsigned long long)packet.data_size, packet.key_frame);
    }
    printf("ok total=%zu keyframes=%d\n", total, keyframes);
    api->encoder_destroy(enc);
    api->source_destroy(src);
    return 0;
}
