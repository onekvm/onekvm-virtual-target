/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Frame source that reads the desktop of the simulated controlled host.
 * The container runs Xvfb with -fbdir; the server keeps an XWD-formatted file
 * mapped to its screen. Mapping the same file here captures the desktop without
 * any X client library, and the file disappears with the container.
 */

#include "fb_source.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SIM_FB_DEFAULT_PATH "/run/onekvm-sim/fb/Xvfb_screen0"
#define SIM_FB_RING 3
#define XWD_HEADER_FIELDS 25
#define XWD_COLORMAP_ENTRY_SIZE 12
#define NO_SIGNAL_WIDTH 1280
#define NO_SIGNAL_HEIGHT 720

struct sim_source {
    pthread_mutex_t mutex;
    char path[256];
    int32_t fps;
    int interrupt_fd;

    int fd;
    ino_t inode;
    const uint8_t *map;
    size_t map_size;
    int width;
    int height;
    size_t stride;
    size_t pixel_offset;

    uint8_t *ring[SIM_FB_RING];
    size_t ring_size;
    unsigned ring_next;
    int ring_width;
    int ring_height;

    uint8_t *no_signal;
    ino_t no_signal_inode;
    struct timespec no_signal_mtime;

    uint64_t next_deadline_ns;
};

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void close_fb(struct sim_source *s)
{
    if (s->map != NULL) {
        munmap((void *)s->map, s->map_size);
        s->map = NULL;
    }
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    s->inode = 0;
    s->width = s->height = 0;
}

/* Returns true when a valid framebuffer file is mapped. */
static bool open_fb(struct sim_source *s)
{
    uint8_t header[XWD_HEADER_FIELDS * 4];
    struct stat st;
    uint32_t header_size, ncolors, bpp, bpl, width, height, red, green, blue;
    size_t offset;
    int fd;

    if (s->fd >= 0) {
        if (stat(s->path, &st) == 0 && st.st_ino == s->inode) {
            return true;
        }
        close_fb(s);
    }
    fd = open(s->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    if (fstat(fd, &st) < 0 || pread(fd, header, sizeof(header), 0) != (ssize_t)sizeof(header)) {
        close(fd);
        return false;
    }
    header_size = be32(header + 0);
    width = be32(header + 16);
    height = be32(header + 20);
    bpp = be32(header + 44);
    bpl = be32(header + 48);
    red = be32(header + 56);
    green = be32(header + 60);
    blue = be32(header + 64);
    ncolors = be32(header + 76);
    offset = (size_t)header_size + (size_t)ncolors * XWD_COLORMAP_ENTRY_SIZE;
    if (bpp != 32 || red != 0xff0000 || green != 0x00ff00 || blue != 0x0000ff ||
        width < 16 || height < 16 || width > 4096 || height > 4096 || bpl < width * 4 ||
        offset + (size_t)bpl * height > (size_t)st.st_size) {
        close(fd);
        return false;
    }
    s->map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (s->map == MAP_FAILED) {
        s->map = NULL;
        close(fd);
        return false;
    }
    s->fd = fd;
    s->inode = st.st_ino;
    s->map_size = (size_t)st.st_size;
    s->width = (int)(width & ~1u);
    s->height = (int)(height & ~1u);
    s->stride = bpl;
    s->pixel_offset = offset;
    return true;
}

static bool ensure_ring(struct sim_source *s)
{
    size_t size = onekvm_yuv420_size(s->width, s->height);
    if (size == 0) {
        return false;
    }
    if (s->ring[0] != NULL && s->ring_width == s->width && s->ring_height == s->height) {
        return true;
    }
    for (int i = 0; i < SIM_FB_RING; i++) {
        free(s->ring[i]);
        s->ring[i] = malloc(size);
        if (s->ring[i] == NULL) {
            return false;
        }
    }
    s->ring_size = size;
    s->ring_width = s->width;
    s->ring_height = s->height;
    return true;
}

/* Share the language/custom artwork produced by onekvm-no-signal-cache.
 * The cache is NV21, while the software encoder consumes planar I420. */
static bool render_no_signal(struct sim_source *s, uint8_t *buffer)
{
    const size_t y_size = (size_t)NO_SIGNAL_WIDTH * NO_SIGNAL_HEIGHT;
    const size_t size = y_size * 3 / 2;
    const char *root = getenv("ONEKVM_NO_SIGNAL_CACHE");
    char path[512];
    struct stat st;
    bool fresh = false;
    int fd;

    if (s->no_signal == NULL) {
        s->no_signal = malloc(size);
        if (s->no_signal == NULL) {
            return false;
        }
        fresh = true;
    }
    snprintf(path, sizeof(path), "%s/current/1280x720.nv21",
             root != NULL && root[0] != '\0' ? root : "/data/onekvm/cache/no-signal");
    fd = open(path, O_RDONLY | O_CLOEXEC);
    bool valid = fd >= 0 && fstat(fd, &st) == 0 && st.st_size == (off_t)size;
    bool changed = fresh || !valid || st.st_ino != s->no_signal_inode ||
                   st.st_mtim.tv_sec != s->no_signal_mtime.tv_sec ||
                   st.st_mtim.tv_nsec != s->no_signal_mtime.tv_nsec;
    if (changed) {
        memset(s->no_signal, 16, y_size);
        memset(s->no_signal + y_size, 128, size - y_size);
        s->no_signal_inode = 0;
        if (valid && pread(fd, buffer, size, 0) == (ssize_t)size) {
            memcpy(s->no_signal, buffer, y_size);
            for (size_t i = 0; i < y_size / 4; i++) {
                s->no_signal[y_size + i] = buffer[y_size + i * 2 + 1];
                s->no_signal[y_size + y_size / 4 + i] = buffer[y_size + i * 2];
            }
            s->no_signal_inode = st.st_ino;
            s->no_signal_mtime = st.st_mtim;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    memcpy(buffer, s->no_signal, size);
    return true;
}

static inline uint8_t clamp8(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)v);
}

/* BT.601 limited range, BGRX little-endian pixels to planar I420. */
static void bgrx_to_i420(const uint8_t *src, size_t stride, int width, int height, uint8_t *dst)
{
    uint8_t *y_plane = dst;
    uint8_t *u_plane = dst + (size_t)width * height;
    uint8_t *v_plane = u_plane + (size_t)(width / 2) * (height / 2);

    for (int y = 0; y < height; y += 2) {
        const uint8_t *row0 = src + (size_t)y * stride;
        const uint8_t *row1 = row0 + stride;
        uint8_t *y0 = y_plane + (size_t)y * width;
        uint8_t *y1 = y0 + width;
        for (int x = 0; x < width; x += 2) {
            int u_sum = 0, v_sum = 0;
            for (int dy = 0; dy < 2; dy++) {
                const uint8_t *p = (dy == 0 ? row0 : row1) + (size_t)x * 4;
                uint8_t *yo = (dy == 0 ? y0 : y1) + x;
                for (int dx = 0; dx < 2; dx++) {
                    int b = p[dx * 4], g = p[dx * 4 + 1], r = p[dx * 4 + 2];
                    yo[dx] = clamp8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
                    u_sum += ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                    v_sum += ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                }
            }
            u_plane[(size_t)(y / 2) * (width / 2) + x / 2] = clamp8((u_sum + 2) >> 2);
            v_plane[(size_t)(y / 2) * (width / 2) + x / 2] = clamp8((v_sum + 2) >> 2);
        }
    }
}

static void apply_config(struct sim_source *s, const struct onekvm_video_source_config_v1 *config)
{
    /* Core passes its configured capture node (/dev/video0 by default); the
     * desktop has none, so only the environment override selects another file. */
    const char *path = getenv("ONEKVM_SIM_FB");

    snprintf(s->path, sizeof(s->path), "%s",
             path != NULL && path[0] == '/' ? path : SIM_FB_DEFAULT_PATH);
    s->fps = config != NULL && config->fps > 0 && config->fps <= 60 ? config->fps : 30;
}

int32_t sim_source_create(const struct onekvm_video_source_config_v1 *config, void **out,
                          char *error, uint32_t error_capacity)
{
    struct sim_source *s;

    if (out == NULL) {
        onekvm_set_error(error, error_capacity, "invalid video source");
        return -1;
    }
    *out = NULL;
    if (config == NULL || config->struct_size < sizeof(*config)) {
        onekvm_set_error(error, error_capacity, "invalid video source config");
        return -1;
    }
    s = calloc(1, sizeof(*s));
    if (s == NULL) {
        onekvm_set_error(error, error_capacity, "allocate video source: out of memory");
        return -1;
    }
    pthread_mutex_init(&s->mutex, NULL);
    s->fd = -1;
    s->interrupt_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (s->interrupt_fd < 0) {
        onekvm_set_error(error, error_capacity, "eventfd: %s", strerror(errno));
        free(s);
        return -1;
    }
    apply_config(s, config);
    *out = s;
    return 0;
}

int32_t sim_source_reset(void *opaque, const struct onekvm_video_source_config_v1 *config,
                         char *error, uint32_t error_capacity)
{
    struct sim_source *s = opaque;

    if (s == NULL || config == NULL || config->struct_size < sizeof(*config)) {
        onekvm_set_error(error, error_capacity, "invalid video source config");
        return -1;
    }
    pthread_mutex_lock(&s->mutex);
    apply_config(s, config);
    close_fb(s);
    pthread_mutex_unlock(&s->mutex);
    return 0;
}

int32_t sim_source_read(void *opaque, struct onekvm_video_frame_v1 *frame, char *error,
                        uint32_t error_capacity)
{
    struct sim_source *s = opaque;

    if (s == NULL || frame == NULL || frame->struct_size < sizeof(*frame)) {
        onekvm_set_error(error, error_capacity, "invalid video frame");
        return -1;
    }
    for (;;) {
        struct pollfd pfd = {.fd = s->interrupt_fd, .events = POLLIN};
        uint64_t now = monotonic_ns();
        uint64_t period = 1000000000ull / (uint64_t)s->fps;
        int timeout_ms;

        if (now >= s->next_deadline_ns) {
            uint8_t *buffer;

            pthread_mutex_lock(&s->mutex);
            bool present = open_fb(s);
            if (!present) {
                s->width = NO_SIGNAL_WIDTH;
                s->height = NO_SIGNAL_HEIGHT;
            }
            if (!ensure_ring(s)) {
                pthread_mutex_unlock(&s->mutex);
                onekvm_set_error(error, error_capacity, "allocate desktop frame: out of memory");
                return -1;
            }
            buffer = s->ring[s->ring_next];
            s->ring_next = (s->ring_next + 1) % SIM_FB_RING;
            if (present) {
                bgrx_to_i420(s->map + s->pixel_offset, s->stride, s->width, s->height, buffer);
            } else if (!render_no_signal(s, buffer)) {
                pthread_mutex_unlock(&s->mutex);
                onekvm_set_error(error, error_capacity, "allocate no-signal frame: out of memory");
                return -1;
            }
            frame->data = buffer;
            frame->data_size = s->ring_size;
            frame->width = s->width;
            frame->height = s->height;
            frame->pixel_format = ONEKVM_VIDEO_PIXEL_YUV420P;
            frame->pts_ns = now;
            frame->token = 0;
            pthread_mutex_unlock(&s->mutex);
            s->next_deadline_ns = now + period;
            return 0;
        }
        uint64_t wait = s->next_deadline_ns - now;
        timeout_ms = (int)((wait + 999999ull) / 1000000ull);
        if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
            uint64_t value;
            (void)!read(s->interrupt_fd, &value, sizeof(value));
            onekvm_set_error(error, error_capacity, "container desktop read interrupted");
            return -1;
        }
    }
}

void sim_source_release(void *opaque, uint64_t token)
{
    (void)opaque;
    (void)token;
}

int32_t sim_source_signal_present(void *opaque)
{
    struct sim_source *s = opaque;
    bool present;

    if (s == NULL) {
        return 0;
    }
    pthread_mutex_lock(&s->mutex);
    present = open_fb(s);
    pthread_mutex_unlock(&s->mutex);
    return present ? 1 : 0;
}

void sim_source_interrupt(void *opaque)
{
    struct sim_source *s = opaque;
    uint64_t one = 1;

    if (s != NULL) {
        (void)!write(s->interrupt_fd, &one, sizeof(one));
    }
}

void sim_source_destroy(void *opaque)
{
    struct sim_source *s = opaque;

    if (s == NULL) {
        return;
    }
    close_fb(s);
    for (int i = 0; i < SIM_FB_RING; i++) {
        free(s->ring[i]);
    }
    free(s->no_signal);
    close(s->interrupt_fd);
    pthread_mutex_destroy(&s->mutex);
    free(s);
}

int32_t sim_source_input_format(void *opaque, struct onekvm_video_format_v1 *format)
{
    struct sim_source *s = opaque;

    if (s == NULL || format == NULL || format->struct_size < ONEKVM_VIDEO_FORMAT_V1_BASE_SIZE) {
        return -1;
    }
    pthread_mutex_lock(&s->mutex);
    bool present = open_fb(s);
    format->width = present ? s->width : 0;
    format->height = present ? s->height : 0;
    format->fps = s->fps;
    format->pixel_format = ONEKVM_VIDEO_PIXEL_YUV420P;
    if (format->struct_size >= sizeof(*format)) {
        format->flags = 0;
    }
    pthread_mutex_unlock(&s->mutex);
    return present ? 0 : -1;
}
