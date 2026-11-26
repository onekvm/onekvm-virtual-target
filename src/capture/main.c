/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Mirror an accelerated X server into the existing bounded XWD source ABI. */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static int xerror;
static const char *output = "/fb/Xvfb_screen0";
struct capture {
    Display *display;
    Window root;
    XImage *image;
    XShmSegmentInfo shm;
    bool attached, use_shm, cursor;
    uint8_t *map;
    size_t map_size;
    int width, height;
};

static void stop(int sig) { (void)sig; stopping = 1; }
static void timeout(int sig) { (void)sig; unlink(output); _exit(124); }
static int x_error(Display *d, XErrorEvent *e)
{ (void)d; xerror = e->error_code; return 0; }
static int x_io_error(Display *d)
{ (void)d; unlink(output); _exit(2); }

static void close_image(struct capture *c)
{
    if (c->attached) {
        XShmDetach(c->display, &c->shm); XSync(c->display, False);
        c->image->data = NULL;
        shmdt(c->shm.shmaddr); c->attached = false;
    }
    if (c->image) { XDestroyImage(c->image); c->image = NULL; }
    if (c->map) { munmap(c->map, c->map_size); c->map = NULL; }
    c->width = c->height = 0;
}

static bool shared_image(struct capture *c, int width, int height)
{
    c->image = XShmCreateImage(c->display, DefaultVisual(c->display, 0),
                              (unsigned)DefaultDepth(c->display, 0), ZPixmap,
                              NULL, &c->shm, (unsigned)width, (unsigned)height);
    if (!c->image) return false;
    size_t size = (size_t)c->image->bytes_per_line * height;
    c->shm.shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
    if (c->shm.shmid < 0) goto fail;
    c->shm.shmaddr = shmat(c->shm.shmid, NULL, 0);
    if (c->shm.shmaddr == (char *)-1) { shmctl(c->shm.shmid, IPC_RMID, NULL); goto fail; }
    c->image->data = c->shm.shmaddr; c->shm.readOnly = False;
    xerror = 0;
    Status attached = XShmAttach(c->display, &c->shm);
    XSync(c->display, False);
    /* Mark only after the server has attached; both processes release on exit. */
    shmctl(c->shm.shmid, IPC_RMID, NULL);
    if (!attached || xerror) {
        c->image->data = NULL; shmdt(c->shm.shmaddr); goto fail;
    }
    c->attached = true; return true;
fail:
    XDestroyImage(c->image); c->image = NULL; return false;
}

static bool open_image(struct capture *c, int width, int height)
{
    char temporary[1024];
    uint32_t header[26] = {0};
    int fd;
    close_image(c);
    if (width < 16 || height < 16 || width > 4096 || height > 4096) return false;
    if (!c->use_shm || !shared_image(c, width, height)) {
        xerror = 0;
        c->image = XGetImage(c->display, c->root, 0, 0, (unsigned)width,
                             (unsigned)height, AllPlanes, ZPixmap);
    }
    if (!c->image || c->image->bits_per_pixel != 32 || c->image->byte_order != LSBFirst ||
        c->image->red_mask != 0xff0000 || c->image->green_mask != 0xff00 ||
        c->image->blue_mask != 0xff) return false;
    if (c->attached && (!XShmGetImage(c->display, c->root, c->image, 0, 0, AllPlanes) || xerror)) return false;
    c->width = width; c->height = height;
    c->map_size = sizeof(header) + (size_t)c->image->bytes_per_line * height;
    if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", output) >= (int)sizeof(temporary)) return false;
    fd = mkstemp(temporary);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)c->map_size) < 0) { close(fd); unlink(temporary); return false; }
    c->map = mmap(NULL, c->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (c->map == MAP_FAILED) { c->map = NULL; unlink(temporary); return false; }
    header[0] = htonl(sizeof(header)); header[1] = htonl(7); header[2] = htonl(ZPixmap);
    header[3] = htonl(c->image->depth); header[4] = htonl(width); header[5] = htonl(height);
    header[7] = htonl(LSBFirst); header[8] = htonl(32); header[9] = htonl(LSBFirst);
    header[10] = htonl(32); header[11] = htonl(32); header[12] = htonl(c->image->bytes_per_line);
    header[13] = htonl(TrueColor); header[14] = htonl(0xff0000); header[15] = htonl(0xff00);
    header[16] = htonl(0xff); header[17] = htonl(8); header[18] = htonl(256);
    header[20] = htonl(width); header[21] = htonl(height);
    memcpy(header + 25, "sim", 4); memcpy(c->map, header, sizeof(header));
    memcpy(c->map + sizeof(header), c->image->data, c->map_size - sizeof(header));
    if (rename(temporary, output) < 0) { unlink(temporary); return false; }
    fprintf(stderr, "sim-capture: %dx%d via %s\n", width, height, c->attached ? "MIT-SHM" : "XGetImage");
    return true;
}

static bool retry_resize(struct capture *c, unsigned *retries)
{
    /* RandR can shrink the root between its geometry reply and GetImage.
     * Recreate the image on that transient mismatch instead of powering off
     * the supervised desktop. Persistent X errors remain bounded. */
    if ((xerror != BadMatch && xerror != BadValue) || ++*retries > 5) return false;
    fprintf(stderr, "sim-capture: image geometry changed during capture; retrying\n");
    close_image(c);
    struct timespec pause = {.tv_nsec = 10000000L};
    nanosleep(&pause, NULL);
    return true;
}

static void draw_cursor(struct capture *c)
{
    if (!c->cursor) return;
    XFixesCursorImage *cursor = XFixesGetCursorImage(c->display);
    if (!cursor) return;
    int left = cursor->x - cursor->xhot, top = cursor->y - cursor->yhot;
    for (unsigned y = 0; y < cursor->height; y++) {
        int dy = top + (int)y;
        if (dy < 0 || dy >= c->height) continue;
        for (unsigned x = 0; x < cursor->width; x++) {
            int dx = left + (int)x;
            if (dx < 0 || dx >= c->width) continue;
            uint32_t pixel = (uint32_t)cursor->pixels[y * cursor->width + x];
            unsigned alpha = pixel >> 24;
            uint8_t *p = c->map + 104 + (size_t)dy * c->image->bytes_per_line + dx * 4;
            /* XFixes returns premultiplied ARGB. */
            for (int component = 0; component < 3; component++)
                p[component] = (uint8_t)(((pixel >> (component * 8)) & 255) + (p[component] * (255 - alpha) + 127) / 255);
        }
    }
    XFree(cursor);
}

int main(int argc, char **argv)
{
    struct capture c = {.use_shm = true};
    int fps = 60, event, error, status = 0;
    unsigned retries = 0;
    const char *display = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--output") && i + 1 < argc) output = argv[++i];
        else if (!strcmp(argv[i], "--display") && i + 1 < argc) display = argv[++i];
        else if (!strcmp(argv[i], "--no-shm")) c.use_shm = false;
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) {
            char *end; long n = strtol(argv[++i], &end, 10);
            if (*end || n < 1 || n > 60) return 2;
            fps = (int)n;
        } else { fprintf(stderr, "usage: %s [--display DISPLAY] [--output XWD] [--fps 1..60] [--no-shm]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, stop); signal(SIGINT, stop); signal(SIGALRM, timeout);
    XSetErrorHandler(x_error); XSetIOErrorHandler(x_io_error);
    alarm(5); c.display = XOpenDisplay(display);
    if (!c.display) { fputs("sim-capture: cannot open X display\n", stderr); return 1; }
    c.root = DefaultRootWindow(c.display);
    c.use_shm = c.use_shm && XShmQueryExtension(c.display);
    c.cursor = XFixesQueryExtension(c.display, &event, &error);
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    while (!stopping) {
        XWindowAttributes attributes;
        alarm(5); xerror = 0;
        if (!XGetWindowAttributes(c.display, c.root, &attributes)) { status = 1; break; }
        if (!c.image || attributes.width != c.width || attributes.height != c.height) {
            if (!open_image(&c, attributes.width, attributes.height)) {
                if (retry_resize(&c, &retries)) continue;
                status = 1; break;
            }
        }
        xerror = 0;
        if (c.attached) {
            if (!XShmGetImage(c.display, c.root, c.image, 0, 0, AllPlanes) || xerror) {
                if (retry_resize(&c, &retries)) continue;
                status = 1; break;
            }
        } else {
            XDestroyImage(c.image);
            c.image = XGetImage(c.display, c.root, 0, 0, (unsigned)c.width, (unsigned)c.height, AllPlanes, ZPixmap);
            if (!c.image || xerror) {
                if (retry_resize(&c, &retries)) continue;
                status = 1; break;
            }
        }
        retries = 0;
        memcpy(c.map + 104, c.image->data, c.map_size - 104);
        draw_cursor(&c); alarm(0);
        deadline.tv_nsec += 1000000000L / fps;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec || (now.tv_sec == deadline.tv_sec && now.tv_nsec > deadline.tv_nsec)) deadline = now;
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL) == EINTR && !stopping) {}
    }
    if (status) fprintf(stderr, "sim-capture: image capture failed (X11 error=%d)\n", xerror);
    alarm(5); unlink(output); close_image(&c); XCloseDisplay(c.display); alarm(0);
    return status;
}
