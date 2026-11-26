/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "remote_encoder.h"
#include "encoder_wire.h"
#include "internal.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <lz4.h>
#include <math.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct remote_encoder {
    struct onekvm_video_encoder_config_v1 config;
    struct sockaddr_in address;
    char token_path[256];
    char shared_path[512];
    uint8_t *shared;
    size_t shared_capacity;
    int fd, width, height;
    uint32_t pixel;
    bool keyframe;
    uint64_t retry_at;
    uint8_t *packet;
    size_t capacity;
    uint8_t *compressed;
    size_t compressed_capacity;
};
static uint64_t now_ns(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void disconnect(struct remote_encoder *e)
{
    if (e->fd >= 0) close(e->fd);
    e->fd = -1; e->width = e->height = 0; e->keyframe = true;
}
static int failure(struct remote_encoder *e, char *error, uint32_t cap, const char *message)
{
    disconnect(e); e->retry_at = now_ns() + 1000000000ull;
    onekvm_set_error(error, cap, "%s", message); return -1;
}
static int response(struct remote_encoder *e, uint8_t *header, char *error, uint32_t cap)
{
    if (!sim_recv(e->fd, header, SIM_ENCODER_HEADER_SIZE))
        return failure(e, error, cap, "VA-API host reply unavailable");
    uint32_t size = sim_get32(header), flags = sim_get32(header + 4);
    if (flags == SIM_ENCODER_ERROR) {
        char message[256];
        if (size >= sizeof(message) || !sim_recv(e->fd, message, size))
            return failure(e, error, cap, "invalid VA-API host error reply");
        message[size] = '\0';
        return failure(e, error, cap, message);
    }
    if (size > SIM_ENCODER_MAX_PACKET || flags & ~SIM_ENCODER_KEYFRAME)
        return failure(e, error, cap, "invalid VA-API host packet header");
    return 0;
}
static int map_shared(struct remote_encoder *e, uint32_t size, char *error, uint32_t cap)
{
    struct stat st;
    if (!e->shared_path[0] || e->shared_capacity >= size) return 0;
    int fd = open(e->shared_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return failure(e, error, cap, "cannot open shared encoder frame resource");
    if (fstat(fd, &st) < 0 || st.st_size < (off_t)size) {
        close(fd); return failure(e, error, cap, "shared encoder frame resource is too small");
    }
    size_t capacity = st.st_size > SIM_ENCODER_MAX_PACKET ? SIM_ENCODER_MAX_PACKET : (size_t)st.st_size;
    void *mapped = mmap(NULL, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) return failure(e, error, cap, "map shared encoder frame resource failed");
    if (e->shared) munmap(e->shared, e->shared_capacity);
    e->shared = mapped; e->shared_capacity = capacity;
    return 0;
}
static int connect_host(struct remote_encoder *e, const struct onekvm_video_frame_v1 *frame,
                        char *error, uint32_t cap)
{
    uint8_t init[SIM_ENCODER_INIT_SIZE] = {0}, header[SIM_ENCODER_HEADER_SIZE];
    struct timeval timeout = {.tv_sec = 2};
    int fd, one = 1, result, socket_error = 0;
    socklen_t length = sizeof(socket_error);
    int fps = e->config.fps > 0 ? e->config.fps : 30;
    int qp = e->config.bitrate_kbps > 0 && e->config.initial_qp > 0
                 ? e->config.initial_qp : (int)lround(onekvm_quality_to_crf(e->config.quality_factor));
    int qmin = e->config.min_qp > 0 ? e->config.min_qp : 0;
    int qmax = e->config.max_qp > 0 ? e->config.max_qp : 51;
    FILE *f;

    if (now_ns() < e->retry_at) { onekvm_set_error(error, cap, "VA-API host reconnect backoff"); return -1; }
    memcpy(init, SIM_ENCODER_MAGIC, 8);
    f = fopen(e->token_path, "rb");
    if (!f) return failure(e, error, cap, "cannot read VA-API host token file");
    bool valid = fread(init + 8, 1, SIM_ENCODER_TOKEN_SIZE, f) == SIM_ENCODER_TOKEN_SIZE && fgetc(f) == EOF;
    fclose(f);
    if (!valid) return failure(e, error, cap, "VA-API token must contain exactly 32 bytes");
    if (qp < qmin) qp = qmin;
    if (qp > qmax) qp = qmax;
    sim_put32(init + 40, frame->width); sim_put32(init + 44, frame->height);
    sim_put32(init + 48, fps); sim_put32(init + 52, onekvm_auto_gop(e->config.gop, fps));
    sim_put32(init + 56, qp); sim_put32(init + 60, e->config.bitrate_kbps > 0 ? e->config.bitrate_kbps : 0);
    if (map_shared(e, sim_frame_size(frame->width, frame->height), error, cap) != 0) return -1;
    sim_put32(init + 64, frame->pixel_format | (e->shared ? SIM_ENCODER_PIXEL_SHARED : 0));
    sim_put32(init + 68, qmin); sim_put32(init + 72, qmax);
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return failure(e, error, cap, "create VA-API host socket failed");
    e->fd = fd;
    result = connect(fd, (struct sockaddr *)&e->address, sizeof(e->address));
    if (result < 0 && errno != EINPROGRESS) return failure(e, error, cap, "VA-API host connection failed");
    if (result < 0) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        do { result = poll(&p, 1, 500); } while (result < 0 && errno == EINTR);
        if (result <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &length) < 0 || socket_error)
            return failure(e, error, cap, "VA-API host connection timed out or refused");
    }
    if (fcntl(fd, F_SETFL, 0) < 0) return failure(e, error, cap, "configure VA-API host socket failed");
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (!sim_send(fd, init, sizeof(init))) return failure(e, error, cap, "VA-API host initialization write failed");
    memset(init, 0, sizeof(init));
    if (response(e, header, error, cap) != 0) return -1;
    if (sim_get32(header) || sim_get32(header + 4) || sim_get64(header + 8))
        return failure(e, error, cap, "invalid VA-API host initialization response");
    e->width = frame->width; e->height = frame->height; e->pixel = frame->pixel_format;
    e->retry_at = 0; e->keyframe = true;
    fprintf(stderr, "container-desktop: encoder=host-vaapi %dx%d fps=%d qp=%d transport=%s\n",
            e->width, e->height, fps, qp, e->shared ? "shared-memory" : "tcp-lz4");
    return 0;
}
static bool configure(struct remote_encoder *e, const struct onekvm_video_encoder_config_v1 *cfg,
                      char *error, uint32_t cap)
{
    if (!cfg || cfg->struct_size < sizeof(*cfg) || !onekvm_codec_supported(cfg->codec) ||
        !isfinite(cfg->quality_factor) || cfg->fps > 60 || cfg->gop > 10000 ||
        cfg->bitrate_kbps > 100000 || cfg->initial_qp > 51 || cfg->min_qp > 51 || cfg->max_qp > 51 ||
        (cfg->min_qp > 0 && cfg->max_qp > 0 && cfg->min_qp > cfg->max_qp)) {
        onekvm_set_error(error, cap, "invalid host VA-API encoder configuration"); return false;
    }
    e->config = *cfg; return true;
}
int32_t sim_remote_encoder_create(const struct onekvm_video_encoder_config_v1 *cfg,
                                  void **out, char *error, uint32_t cap)
{
    const char *endpoint = getenv("ONEKVM_SIM_ENCODER_ENDPOINT");
    const char *token_path = getenv("ONEKVM_SIM_ENCODER_TOKEN_FILE");
    const char *shared_path = getenv("ONEKVM_SIM_ENCODER_SHM_FILE");
    char ip[64], *colon, *end;
    struct remote_encoder *e;
    if (!out) { onekvm_set_error(error, cap, "invalid encoder output"); return -1; }
    *out = NULL;
    if (!endpoint || strlen(endpoint) >= sizeof(ip)) { onekvm_set_error(error, cap, "invalid VA-API host endpoint"); return -1; }
    strcpy(ip, endpoint); colon = strrchr(ip, ':');
    if (!colon) { onekvm_set_error(error, cap, "VA-API endpoint must be IPv4:port"); return -1; }
    *colon++ = '\0'; long port = strtol(colon, &end, 10);
    e = calloc(1, sizeof(*e));
    if (!e) { onekvm_set_error(error, cap, "allocate remote encoder: out of memory"); return -1; }
    e->fd = -1; e->address.sin_family = AF_INET; e->address.sin_port = htons((uint16_t)port);
    if (*end || end == colon || port < 1 || port > 65535 || inet_pton(AF_INET, ip, &e->address.sin_addr) != 1) {
        onekvm_set_error(error, cap, "invalid VA-API IPv4 endpoint"); free(e); return -1;
    }
    if (!token_path || !*token_path) token_path = "/etc/onekvm/sim-encoder.token";
    if (strlen(token_path) >= sizeof(e->token_path) || !configure(e, cfg, error, cap)) { free(e); return -1; }
    if (shared_path && *shared_path) {
        if (*shared_path != '/' || strlen(shared_path) >= sizeof(e->shared_path)) {
            onekvm_set_error(error, cap, "shared encoder resource must be an absolute path"); free(e); return -1;
        }
        strcpy(e->shared_path, shared_path);
    }
    strcpy(e->token_path, token_path); *out = e; return 0;
}
int32_t sim_remote_encoder_reset(void *opaque, const struct onekvm_video_encoder_config_v1 *cfg,
                                 char *error, uint32_t cap)
{
    struct remote_encoder *e = opaque;
    if (!e || !configure(e, cfg, error, cap)) return -1;
    disconnect(e); e->retry_at = 0; return 0;
}
int32_t sim_remote_encoder_encode(void *opaque, const struct onekvm_video_frame_v1 *frame,
                                  struct onekvm_video_packet_v1 *packet, char *error, uint32_t cap)
{
    struct remote_encoder *e = opaque;
    uint8_t header[SIM_ENCODER_HEADER_SIZE];
    uint32_t size, flags;
    const uint8_t *payload;
    if (!e || !frame || frame->struct_size < sizeof(*frame) || !packet || packet->struct_size < ONEKVM_VIDEO_PACKET_V1_BASE_SIZE) {
        onekvm_set_error(error, cap, "invalid remote encode arguments"); return -1;
    }
    packet->data = NULL; packet->data_size = 0; packet->key_frame = 0;
    packet->codec = ONEKVM_VIDEO_CODEC_H264; packet->pts_ns = frame->pts_ns;
    if (!frame->data && !frame->data_size) return 0;
    size = sim_frame_size((uint32_t)frame->width, (uint32_t)frame->height);
    if (!size || !frame->data || frame->data_size < size ||
        (frame->pixel_format != ONEKVM_VIDEO_PIXEL_YUV420P && frame->pixel_format != ONEKVM_VIDEO_PIXEL_NV12)) {
        onekvm_set_error(error, cap, "host VA-API requires packed even I420 or NV12 frames up to 4096x4096"); return -1;
    }
    if (e->fd >= 0 && (e->width != frame->width || e->height != frame->height || e->pixel != frame->pixel_format)) disconnect(e);
    if (e->fd < 0 && connect_host(e, frame, error, cap) != 0) return -1;
    flags = e->keyframe ? SIM_ENCODER_KEYFRAME : 0;
    if (e->shared) {
        /* Initialization ACK reserves the host slot until this session closes.
         * A full fence drains guest WC stores before the TCP notification. */
        memcpy(e->shared, frame->data, size);
        atomic_thread_fence(memory_order_seq_cst);
        payload = NULL; flags |= SIM_ENCODER_SHARED;
    } else {
      if (e->compressed_capacity < size) {
        uint8_t *p = realloc(e->compressed, size);
        if (!p) return failure(e, error, cap, "allocate compressed frame: out of memory");
        e->compressed = p; e->compressed_capacity = size;
    }
      payload = frame->data;
    /* Avoid transporting megabytes of repeated desktop pixels through slirp.
     * Incompressible content stays raw; decoded pixels are always identical. */
      int packed = LZ4_compress_default((const char *)frame->data, (char *)e->compressed,
                                     (int)size, (int)size - 1);
      if (packed > 0) { payload = e->compressed; size = (uint32_t)packed; flags |= SIM_ENCODER_LZ4; }
    }
    sim_put32(header, size); sim_put32(header + 4, flags); sim_put64(header + 8, frame->pts_ns);
    if (!sim_send(e->fd, header, sizeof(header)) || (payload && !sim_send(e->fd, payload, size)))
        return failure(e, error, cap, "VA-API host frame write failed");
    if (response(e, header, error, cap) != 0) return -1;
    size = sim_get32(header);
    if (!size || sim_get64(header + 8) != frame->pts_ns) return failure(e, error, cap, "VA-API frame timestamp or packet size mismatch");
    if (e->capacity < size) {
        uint8_t *p = realloc(e->packet, size);
        if (!p) return failure(e, error, cap, "allocate remote packet: out of memory");
        e->packet = p; e->capacity = size;
    }
    if (!sim_recv(e->fd, e->packet, size)) return failure(e, error, cap, "VA-API host packet read failed");
    packet->data = e->packet; packet->data_size = size; packet->key_frame = sim_get32(header + 4);
    if (packet->struct_size >= sizeof(*packet)) packet->duration_ns = 1000000000ull / (e->config.fps > 0 ? e->config.fps : 30);
    e->keyframe = false; return 0;
}
int32_t sim_remote_encoder_set_quality(void *opaque, double quality, char *error, uint32_t cap)
{
    struct remote_encoder *e = opaque;
    if (!e || !isfinite(quality)) { onekvm_set_error(error, cap, "invalid remote encoder quality"); return -1; }
    if (e->config.quality_factor != quality) { e->config.quality_factor = quality; disconnect(e); e->retry_at = 0; }
    return 0;
}
int32_t sim_remote_encoder_request_keyframe(void *opaque, char *error, uint32_t cap)
{
    struct remote_encoder *e = opaque;
    if (!e) { onekvm_set_error(error, cap, "remote encoder is closed"); return -1; }
    e->keyframe = true; return 0;
}
uint32_t sim_remote_encoder_codec(void *opaque)
{
    (void)opaque; return ONEKVM_VIDEO_CODEC_H264;
}
void sim_remote_encoder_destroy(void *opaque)
{
    struct remote_encoder *e = opaque;
    if (e) {
        disconnect(e); free(e->packet); free(e->compressed);
        if (e->shared) munmap(e->shared, e->shared_capacity);
        free(e);
    }
}
