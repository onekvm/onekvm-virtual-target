/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise source reads across desktop absence, removal and replacement. */
#include "fb_source.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void blocked(int sig)
{
    static const char message[] = "FAIL: source_read blocked while desktop is absent\n";
    (void)sig;
    (void)!write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

static void be32(unsigned char *p, unsigned value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static void framebuffer(const char *path, unsigned width, unsigned height, int red)
{
    unsigned char header[100] = {0};
    unsigned char pixel[4] = {red ? 0 : 255, 0, red ? 255 : 0, 0};
    FILE *f = fopen(path, "wb");
    check(f != NULL, "create framebuffer");
    be32(header, sizeof(header));
    be32(header + 4, 7); /* XWD file version */
    be32(header + 16, width);
    be32(header + 20, height);
    be32(header + 44, 32);
    be32(header + 48, width * 4);
    be32(header + 56, 0xff0000);
    be32(header + 60, 0x00ff00);
    be32(header + 64, 0x0000ff);
    check(fwrite(header, sizeof(header), 1, f) == 1, "write XWD header");
    for (unsigned i = 0; i < width * height; ++i)
        check(fwrite(pixel, sizeof(pixel), 1, f) == 1, "write framebuffer pixels");
    check(fclose(f) == 0, "close framebuffer");
}

static void missing_read(void *source, unsigned char y, unsigned char u, unsigned char v)
{
    char error[256] = {0};
    struct timespec before, after;
    struct onekvm_video_frame_v1 frame = {.struct_size = sizeof(frame)};
    clock_gettime(CLOCK_MONOTONIC, &before);
    alarm(1);
    int r = sim_source_read(source, &frame, error, sizeof(error));
    alarm(0);
    clock_gettime(CLOCK_MONOTONIC, &after);
    double elapsed = after.tv_sec - before.tv_sec + (after.tv_nsec - before.tv_nsec) / 1e9;
    check(r == 0, "missing framebuffer must produce a no-signal frame");
    check(elapsed < 0.25, "missing framebuffer must release the caller promptly");
    check(frame.width == 1280 && frame.height == 720, "no-signal frame dimensions");
    check(frame.data_size == 1280 * 720 * 3 / 2, "complete no-signal frame");
    check(frame.data[0] == y && frame.data[1280 * 720] == u &&
          frame.data[1280 * 720 * 5 / 4] == v, "no-signal artwork converted from NV21 to I420");
    check(sim_source_signal_present(source) == 0, "missing framebuffer must have no signal");
    sim_source_release(source, frame.token);
}

static void artwork(const char *path, unsigned char y, unsigned char u, unsigned char v)
{
    FILE *f = fopen(path, "wb");
    check(f != NULL, "create no-signal artwork");
    for (int i = 0; i < 1280 * 720; i++) check(fputc(y, f) != EOF, "write artwork Y");
    for (int i = 0; i < 1280 * 720 / 4; i++) {
        check(fputc(v, f) != EOF && fputc(u, f) != EOF, "write artwork VU");
    }
    check(fclose(f) == 0, "close artwork");
}

static void present_read(void *source, unsigned width, unsigned height, int red)
{
    char error[256] = {0};
    struct onekvm_video_frame_v1 frame = {.struct_size = sizeof(frame)};
    check(sim_source_signal_present(source) == 1, "new framebuffer must have signal");
    check(sim_source_read(source, &frame, error, sizeof(error)) == 0, "capture new framebuffer");
    check(frame.width == (int)width && frame.height == (int)height, "capture replacement dimensions");
    check(frame.data_size == (uint64_t)width * height * 3 / 2, "capture complete I420 frame");
    check(frame.data[0] == (red ? 82 : 41), "capture replacement pixels, not old mapping");
    sim_source_release(source, frame.token);
}

int main(void)
{
    char dir[] = "/tmp/onekvm-sim-source-XXXXXX";
    char path[256], cache[256], image[256], replacement[256], error[256] = {0};
    void *source = NULL;
    struct onekvm_video_source_config_v1 config = {
        .struct_size = sizeof(config), .device = "/dev/video0", .fps = 30,
    };
    check(mkdtemp(dir) != NULL, "create test directory");
    snprintf(path, sizeof(path), "%s/framebuffer", dir);
    snprintf(cache, sizeof(cache), "%s/current", dir);
    snprintf(image, sizeof(image), "%s/current/1280x720.nv21", dir);
    snprintf(replacement, sizeof(replacement), "%s/replacement.nv21", dir);
    check(mkdir(cache, 0700) == 0, "create artwork cache");
    artwork(image, 37, 166, 89);
    check(setenv("ONEKVM_NO_SIGNAL_CACHE", dir, 1) == 0, "select test artwork cache");
    check(setenv("ONEKVM_SIM_FB", path, 1) == 0, "select test framebuffer");
    signal(SIGALRM, blocked);
    check(sim_source_create(&config, &source, error, sizeof(error)) == 0, "create source while desktop is off");
    missing_read(source, 37, 166, 89);
    for (int cycle = 0; cycle < 10; ++cycle) {
        framebuffer(path, 64, 32, 0);
        present_read(source, 64, 32, 0);
        check(unlink(path) == 0, "remove desktop framebuffer");
        missing_read(source, 37, 166, 89); /* No preceding signal query may unblock this read. */
        framebuffer(path, 32, 16, 1);
        present_read(source, 32, 16, 1);
        check(unlink(path) == 0, "remove replacement framebuffer");
        missing_read(source, 37, 166, 89);
    }
    artwork(replacement, 72, 91, 173);
    check(rename(replacement, image) == 0, "publish replacement artwork");
    missing_read(source, 72, 91, 173);
    check(unlink(image) == 0, "remove artwork cache");
    missing_read(source, 16, 128, 128);
    sim_source_destroy(source);
    check(rmdir(cache) == 0, "remove artwork directory");
    check(rmdir(dir) == 0, "remove test directory");
    puts("PASS: absent desktop and 10 framebuffer removal/replacement cycles");
    return 0;
}
