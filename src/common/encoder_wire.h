/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ONEKVM_SIM_ENCODER_WIRE_H
#define ONEKVM_SIM_ENCODER_WIRE_H
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define SIM_ENCODER_MAGIC "OKVAAPI1"
#define SIM_ENCODER_TOKEN_SIZE 32
#define SIM_ENCODER_INIT_SIZE 76
#define SIM_ENCODER_HEADER_SIZE 16
#define SIM_ENCODER_MAX_PACKET (32u * 1024u * 1024u)
#define SIM_ENCODER_ERROR 0x80000000u
#define SIM_ENCODER_KEYFRAME 1u
#define SIM_ENCODER_LZ4 2u /* Requests only: losslessly compressed raw pixels. */
#define SIM_ENCODER_SHARED 4u /* Requests only: pixels in the reserved shared slot. */
#define SIM_ENCODER_PIXEL_SHARED 0x80000000u /* Initialization pixel-format flag. */

static inline uint32_t sim_get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void sim_put32(uint8_t *p, uint32_t n)
{
    p[0] = n >> 24; p[1] = n >> 16; p[2] = n >> 8; p[3] = n;
}
static inline uint64_t sim_get64(const uint8_t *p)
{
    return (uint64_t)sim_get32(p) << 32 | sim_get32(p + 4);
}
static inline void sim_put64(uint8_t *p, uint64_t n)
{
    sim_put32(p, n >> 32); sim_put32(p + 4, n);
}
static inline bool sim_send(int fd, const void *data, size_t length)
{
    const uint8_t *p = data;
    while (length) {
        ssize_t n = send(fd, p, length, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n; length -= (size_t)n;
    }
    return true;
}
static inline bool sim_recv(int fd, void *data, size_t length)
{
    uint8_t *p = data;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n; length -= (size_t)n;
    }
    return true;
}
static inline uint32_t sim_frame_size(uint32_t width, uint32_t height)
{
    if (width < 16 || height < 16 || width > 4096 || height > 4096 || (width & 1) || (height & 1)) return 0;
    return width * height * 3 / 2;
}
#endif
