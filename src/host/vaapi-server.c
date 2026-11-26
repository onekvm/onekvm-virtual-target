/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Native host service: authenticated, bounded I420/NV12 -> VA-API H.264. */
#include "encoder_wire.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <lz4.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static uint8_t token[SIM_ENCODER_TOKEN_SIZE];
static const char *device = "/dev/dri/renderD128";
static volatile sig_atomic_t stopping;
static volatile sig_atomic_t listen_fd = -1;
static atomic_int clients;
static uint8_t *shared_input;
static size_t shared_capacity;
static pthread_mutex_t shared_mutex = PTHREAD_MUTEX_INITIALIZER;

struct encoder {
    AVCodecContext *codec;
    AVBufferRef *device;
    AVFrame *software;
    AVFrame *hardware;
    AVPacket *packet;
    uint8_t *input;
    uint8_t *compressed;
    uint32_t size, width, height, pixel;
    int64_t frame_number;
    bool shared, shared_locked;
};

static void stop(int sig)
{
    (void)sig;
    stopping = 1;
    if (listen_fd >= 0) { close(listen_fd); listen_fd = -1; }
}
static void destroy(struct encoder *e)
{
    av_packet_free(&e->packet);
    av_frame_free(&e->hardware);
    av_frame_free(&e->software);
    avcodec_free_context(&e->codec);
    av_buffer_unref(&e->device);
    if (!e->shared) free(e->input);
    free(e->compressed);
    if (e->shared_locked) pthread_mutex_unlock(&shared_mutex);
}
static bool reply(int fd, uint32_t flags, uint64_t pts, const void *data, uint32_t size)
{
    uint8_t head[SIM_ENCODER_HEADER_SIZE];
    sim_put32(head, size); sim_put32(head + 4, flags); sim_put64(head + 8, pts);
    return sim_send(fd, head, sizeof(head)) && sim_send(fd, data, size);
}
static void error_reply(int fd, const char *operation, int code)
{
    char detail[AV_ERROR_MAX_STRING_SIZE], message[256];
    av_strerror(code, detail, sizeof(detail));
    snprintf(message, sizeof(message), "%s: %s", operation, detail);
    (void)reply(fd, SIM_ENCODER_ERROR, 0, message, (uint32_t)strlen(message));
    fprintf(stderr, "vaapi: %s\n", message);
}
static int create(struct encoder *e, const uint8_t *config)
{
    uint32_t fps = sim_get32(config + 8), gop = sim_get32(config + 12);
    uint32_t qp = sim_get32(config + 16), bitrate = sim_get32(config + 20);
    uint32_t qmin = sim_get32(config + 28), qmax = sim_get32(config + 32);
    AVDictionary *options = NULL;
    AVHWFramesContext *frames;
    const AVCodec *codec;
    int r;

    e->width = sim_get32(config); e->height = sim_get32(config + 4);
    e->pixel = sim_get32(config + 24);
    e->shared = (e->pixel & SIM_ENCODER_PIXEL_SHARED) != 0;
    e->pixel &= ~SIM_ENCODER_PIXEL_SHARED;
    e->size = sim_frame_size(e->width, e->height);
    if (!e->size || !fps || fps > 60 || !gop || gop > 10000 || qp > 51 ||
        bitrate > 100000 || qmin > qmax || qmax > 51 || (e->pixel != 1 && e->pixel != 2))
        return AVERROR(EINVAL);
    if (e->shared) {
        if (!shared_input || shared_capacity < e->size) return AVERROR(ENOSPC);
        if (pthread_mutex_trylock(&shared_mutex) != 0) return AVERROR(EBUSY);
        e->shared_locked = true; e->input = shared_input;
    }
    codec = avcodec_find_encoder_by_name("h264_vaapi");
    if (!codec) return AVERROR_ENCODER_NOT_FOUND;
    if ((r = av_hwdevice_ctx_create(&e->device, AV_HWDEVICE_TYPE_VAAPI, device, NULL, 0)) < 0) return r;
    e->codec = avcodec_alloc_context3(codec);
    e->software = av_frame_alloc(); e->hardware = av_frame_alloc(); e->packet = av_packet_alloc();
    if (!e->shared) { e->input = malloc(e->size); e->compressed = malloc(e->size); }
    if (!e->codec || !e->software || !e->hardware || !e->packet || !e->input ||
        (!e->shared && !e->compressed)) return AVERROR(ENOMEM);
    e->codec->width = e->width; e->codec->height = e->height;
    e->codec->time_base = (AVRational){1, (int)fps};
    e->codec->framerate = (AVRational){(int)fps, 1};
    e->codec->pix_fmt = AV_PIX_FMT_VAAPI;
    e->codec->profile = AV_PROFILE_H264_CONSTRAINED_BASELINE;
    e->codec->gop_size = (int)gop;
    e->codec->max_b_frames = 0;
    e->codec->thread_count = 1;
    e->codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    e->codec->color_range = AVCOL_RANGE_MPEG;
    e->codec->qmin = (int)qmin; e->codec->qmax = (int)qmax;
    e->codec->hw_frames_ctx = av_hwframe_ctx_alloc(e->device);
    if (!e->codec->hw_frames_ctx) return AVERROR(ENOMEM);
    frames = (AVHWFramesContext *)e->codec->hw_frames_ctx->data;
    frames->format = AV_PIX_FMT_VAAPI; frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = e->width; frames->height = e->height; frames->initial_pool_size = 4;
    if ((r = av_hwframe_ctx_init(e->codec->hw_frames_ctx)) < 0) return r;
    av_dict_set(&options, "async_depth", "1", 0);
    av_dict_set(&options, "idr_interval", "0", 0);
    if (bitrate) {
        e->codec->bit_rate = (int64_t)bitrate * 1000;
        e->codec->rc_max_rate = e->codec->bit_rate;
        e->codec->rc_buffer_size = bitrate * 1000;
        av_dict_set(&options, "rc_mode", "VBR", 0);
    } else {
        char value[16]; snprintf(value, sizeof(value), "%u", qp);
        av_dict_set(&options, "rc_mode", "CQP", 0);
        av_dict_set(&options, "qp", value, 0);
    }
    r = avcodec_open2(e->codec, codec, &options);
    if (r >= 0 && av_dict_count(options)) r = AVERROR(EINVAL);
    av_dict_free(&options);
    if (r < 0) return r;
    e->software->format = AV_PIX_FMT_NV12;
    e->software->width = e->width; e->software->height = e->height;
    if ((r = av_frame_get_buffer(e->software, 32)) < 0) return r;
    fprintf(stderr, "vaapi: h264_vaapi %ux%u fps=%u gop=%u qp=%u bitrate_kbps=%u\n",
            e->width, e->height, fps, gop, qp, bitrate);
    return 0;
}
static int encode(struct encoder *e, uint32_t flags)
{
    const size_t y_size = (size_t)e->width * e->height;
    int r = av_frame_make_writable(e->software);
    if (r < 0) return r;
    for (uint32_t y = 0; y < e->height; y++)
        memcpy(e->software->data[0] + (size_t)y * e->software->linesize[0], e->input + (size_t)y * e->width, e->width);
    for (uint32_t y = 0; y < e->height / 2; y++) {
        uint8_t *out = e->software->data[1] + (size_t)y * e->software->linesize[1];
        if (e->pixel == 2) {
            memcpy(out, e->input + y_size + (size_t)y * e->width, e->width);
        } else {
            const uint8_t *u = e->input + y_size + (size_t)y * (e->width / 2);
            const uint8_t *v = u + y_size / 4;
            for (uint32_t x = 0; x < e->width / 2; x++) { out[x * 2] = u[x]; out[x * 2 + 1] = v[x]; }
        }
    }
    av_frame_unref(e->hardware);
    if ((r = av_hwframe_get_buffer(e->codec->hw_frames_ctx, e->hardware, 0)) < 0 ||
        (r = av_hwframe_transfer_data(e->hardware, e->software, 0)) < 0) return r;
    e->hardware->pts = e->frame_number++;
    e->hardware->pict_type = flags & SIM_ENCODER_KEYFRAME ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    e->hardware->color_range = AVCOL_RANGE_MPEG;
    if ((r = avcodec_send_frame(e->codec, e->hardware)) < 0) return r;
    av_packet_unref(e->packet);
    /* async_depth=1 and no B frames must produce the current AU immediately. */
    return avcodec_receive_packet(e->codec, e->packet);
}
static void *session(void *arg)
{
    int fd = (int)(intptr_t)arg, r;
    uint8_t init[SIM_ENCODER_INIT_SIZE], header[SIM_ENCODER_HEADER_SIZE];
    struct encoder e = {0};
    unsigned mismatch = 0, frames = 0;
    uint64_t wire_bytes = 0;
    if (!sim_recv(fd, init, sizeof(init)) || memcmp(init, SIM_ENCODER_MAGIC, 8)) goto done;
    for (unsigned i = 0; i < sizeof(token); i++) mismatch |= token[i] ^ init[8 + i];
    if (mismatch) goto done;
    r = create(&e, init + 40);
    if (r < 0) { error_reply(fd, "initialize hardware encoder", r); goto done; }
    if (!reply(fd, 0, 0, NULL, 0)) goto done;
    while (!stopping && sim_recv(fd, header, sizeof(header))) {
        uint32_t size = sim_get32(header), flags = sim_get32(header + 4);
        uint64_t pts = sim_get64(header + 8);
      if (e.shared) {
        if (size != e.size || !(flags & SIM_ENCODER_SHARED) ||
            flags & ~(SIM_ENCODER_KEYFRAME | SIM_ENCODER_SHARED)) {
            error_reply(fd, "invalid shared frame request", AVERROR(EINVAL)); break;
        }
        atomic_thread_fence(memory_order_acquire);
      } else {
        if (!size || size > e.size || (!(flags & SIM_ENCODER_LZ4) && size != e.size) ||
            flags & ~(SIM_ENCODER_KEYFRAME | SIM_ENCODER_LZ4)) {
            error_reply(fd, "invalid frame request", AVERROR(EINVAL)); break;
        }
        if (!sim_recv(fd, flags & SIM_ENCODER_LZ4 ? e.compressed : e.input, size)) break;
        if ((flags & SIM_ENCODER_LZ4) &&
            LZ4_decompress_safe((const char *)e.compressed, (char *)e.input, (int)size, (int)e.size) != (int)e.size) {
            error_reply(fd, "invalid LZ4 frame", AVERROR(EINVAL)); break;
        }
      }
        if ((r = encode(&e, flags)) < 0) { error_reply(fd, "encode hardware frame", r); break; }
        if (e.packet->size <= 0 || e.packet->size > (int)SIM_ENCODER_MAX_PACKET ||
            !reply(fd, e.packet->flags & AV_PKT_FLAG_KEY ? SIM_ENCODER_KEYFRAME : 0,
                   pts, e.packet->data, (uint32_t)e.packet->size)) break;
        frames++;
        wire_bytes += e.shared ? 0 : size;
    }
done:
    if (frames) fprintf(stderr, "vaapi: session encoded %u frames wire_bytes=%llu raw_bytes=%llu\n",
                        frames, (unsigned long long)wire_bytes, (unsigned long long)frames * e.size);
    destroy(&e); close(fd); atomic_fetch_sub(&clients, 1);
    return NULL;
}
int main(int argc, char **argv)
{
    const char *token_path = NULL, *shared_path = NULL;
    int port = 17997, one = 1, fd;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--device") && i + 1 < argc) device = argv[++i];
        else if (!strcmp(argv[i], "--token-file") && i + 1 < argc) token_path = argv[++i];
        else if (!strcmp(argv[i], "--shm-file") && i + 1 < argc) shared_path = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) { char *end; long n = strtol(argv[++i], &end, 10); if (*end || n < 1 || n > 65535) return 2; port = (int)n; }
        else { fprintf(stderr, "usage: %s --token-file FILE [--device NODE] [--port PORT] [--shm-file FILE]\n", argv[0]); return 2; }
    }
    if (!token_path) { fputs("--token-file is required\n", stderr); return 2; }
    FILE *f = fopen(token_path, "rb");
    if (!f || fread(token, 1, sizeof(token), f) != sizeof(token) || fgetc(f) != EOF) {
        fputs("token file must contain exactly 32 bytes\n", stderr); if (f) fclose(f); return 2;
    }
    fclose(f);
    if (shared_path) {
        struct stat st;
        int memory = open(shared_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (memory < 0 || fstat(memory, &st) < 0 || st.st_size < 384) {
            fputs("cannot open a valid shared frame file\n", stderr); if (memory >= 0) close(memory); return 2;
        }
        shared_capacity = st.st_size > SIM_ENCODER_MAX_PACKET ? SIM_ENCODER_MAX_PACKET : (size_t)st.st_size;
        void *mapped = mmap(NULL, shared_capacity, PROT_READ, MAP_SHARED, memory, 0); close(memory);
        if (mapped == MAP_FAILED) { perror("map shared frames"); return 2; }
        shared_input = mapped;
    }
    av_log_set_level(AV_LOG_ERROR);
    signal(SIGINT, stop); signal(SIGTERM, stop); signal(SIGPIPE, SIG_IGN);
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    address.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(fd, 8) < 0) { perror("listen"); close(fd); return 1; }
    listen_fd = fd;
    fprintf(stderr, "vaapi: listening on 127.0.0.1:%d device=%s\n", port, device);
    while (!stopping) {
        pthread_t thread;
        struct timeval timeout = {.tv_sec = 5};
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) { if (errno == EINTR) continue; break; }
        if (atomic_fetch_add(&clients, 1) >= 4) { atomic_fetch_sub(&clients, 1); close(client); continue; }
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (pthread_create(&thread, NULL, session, (void *)(intptr_t)client) != 0) { close(client); atomic_fetch_sub(&clients, 1); }
        else pthread_detach(thread);
    }
    return stopping ? 0 : 1;
}
