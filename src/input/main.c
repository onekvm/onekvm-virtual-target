/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Keyboard and mouse bridge for the simulated controlled host.
 *
 * OneKVM Core writes HID reports to its USB gadget. On the x86 test machine the
 * Dummy HCD loops that gadget back into the same kernel, so the reports appear
 * as evdev devices. This daemon reads those devices and replays the events into
 * the container desktop through the X server's XTEST extension, speaking the
 * X11 wire protocol directly so no X client library is needed.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define DEFAULT_SOCKET "/run/onekvm-sim/x11/X0"
#define DEFAULT_PHYS_FILTER "dummy_hcd"
#define MAX_DEVICES 16
#define BITS_PER_LONG (sizeof(unsigned long) * 8)

/* ---- minimal X11 client -------------------------------------------------- */

struct xconn {
    int fd;
    uint8_t xtest_opcode;
    uint32_t root;
    int width;
    int height;
};

static bool xread_full(int fd, void *buf, size_t size)
{
    uint8_t *p = buf;
    while (size > 0) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool xwrite_full(int fd, const void *buf, size_t size)
{
    const uint8_t *p = buf;
    while (size > 0) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Reads one reply, skipping any events or errors queued before it. */
static bool xread_reply(struct xconn *x, uint8_t *head, uint8_t **extra)
{
    for (;;) {
        if (!xread_full(x->fd, head, 32)) {
            return false;
        }
        if (head[0] == 1) {
            uint32_t extra_words = get32(head + 4);
            *extra = NULL;
            if (extra_words > 0) {
                *extra = malloc((size_t)extra_words * 4);
                if (*extra == NULL || !xread_full(x->fd, *extra, (size_t)extra_words * 4)) {
                    free(*extra);
                    *extra = NULL;
                    return false;
                }
            }
            return true;
        }
        /* Error (0) or event (>= 2): 32 bytes, already consumed. */
        if (head[0] == 0) {
            return false;
        }
    }
}

static void xclose(struct xconn *x)
{
    if (x->fd >= 0) {
        close(x->fd);
    }
    x->fd = -1;
}

static bool xconnect(struct xconn *x, const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    uint8_t setup[12] = {'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t head[8];
    uint8_t *body = NULL;

    x->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (x->fd < 0) {
        return false;
    }
    {
        struct timeval timeout = {.tv_sec = 2};
        setsockopt(x->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(x->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        !xwrite_full(x->fd, setup, sizeof(setup)) || !xread_full(x->fd, head, 8) || head[0] != 1) {
        xclose(x);
        return false;
    }
    {
        size_t length = (size_t)get16(head + 6) * 4;
        uint32_t vendor_len, formats, screen_off;
        body = malloc(length);
        if (body == NULL || !xread_full(x->fd, body, length) || length < 32) {
            free(body);
            xclose(x);
            return false;
        }
        vendor_len = get16(body + 16);
        formats = body[21];
        screen_off = 32 + ((vendor_len + 3) & ~3u) + formats * 8;
        if (screen_off + 24 > length) {
            free(body);
            xclose(x);
            return false;
        }
        x->root = get32(body + screen_off);
        x->width = get16(body + screen_off + 20);
        x->height = get16(body + screen_off + 22);
    }
    free(body);

    {
        static const char name[] = "XTEST";
        uint8_t request[16] = {0};
        uint8_t reply[32];
        uint8_t *extra = NULL;

        request[0] = 98; /* QueryExtension */
        put16(request + 2, 4);
        put16(request + 4, sizeof(name) - 1);
        memcpy(request + 8, name, sizeof(name) - 1);
        if (!xwrite_full(x->fd, request, 16) || !xread_reply(x, reply, &extra) ||
            reply[8] == 0 || reply[9] == 0) {
            free(extra);
            xclose(x);
            return false;
        }
        free(extra);
        x->xtest_opcode = reply[9];
    }
    return true;
}

/* type: 2/3 key, 4/5 button, 6 motion; detail: keycode/button/relative flag. */
static bool xfake(struct xconn *x, uint8_t type, uint8_t detail, int px, int py)
{
    uint8_t request[36] = {0};

    request[0] = x->xtest_opcode;
    request[1] = 2; /* FakeInput */
    put16(request + 2, 9);
    request[4] = type;
    request[5] = detail;
    request[12] = (uint8_t)x->root;
    request[13] = (uint8_t)(x->root >> 8);
    request[14] = (uint8_t)(x->root >> 16);
    request[15] = (uint8_t)(x->root >> 24);
    put16(request + 24, (uint16_t)(int16_t)px);
    put16(request + 26, (uint16_t)(int16_t)py);
    return xwrite_full(x->fd, request, sizeof(request));
}

/* Drops queued X events and errors; we never wait for replies on input. */
static void xdrain(struct xconn *x)
{
    struct pollfd pfd = {.fd = x->fd, .events = POLLIN};
    uint8_t buf[512];

    while (x->fd >= 0 && poll(&pfd, 1, 0) > 0) {
        ssize_t n;
        if (!(pfd.revents & POLLIN)) {
            xclose(x);
            return;
        }
        n = read(x->fd, buf, sizeof(buf));
        if (n <= 0) {
            xclose(x);
            return;
        }
    }
}

/* ---- evdev devices ------------------------------------------------------- */

enum kind { KIND_KEYBOARD, KIND_RELATIVE, KIND_ABSOLUTE };

struct device {
    int fd;
    enum kind kind;
    char path[64];
    int abs_min_x, abs_max_x, abs_min_y, abs_max_y;
    int abs_x, abs_y;
    bool abs_dirty;
    int rel_x, rel_y;
};

static bool test_bit(const unsigned long *bits, unsigned bit)
{
    return (bits[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1ul;
}

static bool classify(int fd, struct device *dev, const char *phys_filter)
{
    unsigned long ev[(EV_MAX + BITS_PER_LONG) / BITS_PER_LONG] = {0};
    unsigned long key[(KEY_MAX + BITS_PER_LONG) / BITS_PER_LONG] = {0};
    unsigned long rel[(REL_MAX + BITS_PER_LONG) / BITS_PER_LONG] = {0};
    unsigned long abs_bits[(ABS_MAX + BITS_PER_LONG) / BITS_PER_LONG] = {0};
    char phys[128] = {0};
    struct input_absinfo info;

    if (ioctl(fd, EVIOCGPHYS(sizeof(phys)), phys) < 0 || strstr(phys, phys_filter) == NULL) {
        return false;
    }
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) < 0) {
        return false;
    }
    if (test_bit(ev, EV_KEY)) {
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
    }
    if (test_bit(ev, EV_REL)) {
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel);
    }
    if (test_bit(ev, EV_ABS)) {
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
    }
    if (test_bit(ev, EV_ABS) && test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y)) {
        dev->kind = KIND_ABSOLUTE;
        if (ioctl(fd, EVIOCGABS(ABS_X), &info) < 0) {
            return false;
        }
        dev->abs_min_x = info.minimum;
        dev->abs_max_x = info.maximum;
        if (ioctl(fd, EVIOCGABS(ABS_Y), &info) < 0) {
            return false;
        }
        dev->abs_min_y = info.minimum;
        dev->abs_max_y = info.maximum;
        return dev->abs_max_x > dev->abs_min_x && dev->abs_max_y > dev->abs_min_y;
    }
    if (test_bit(ev, EV_REL) && test_bit(rel, REL_X) && test_bit(rel, REL_Y)) {
        dev->kind = KIND_RELATIVE;
        return true;
    }
    if (test_bit(key, KEY_A) && test_bit(key, KEY_ENTER)) {
        dev->kind = KIND_KEYBOARD;
        return true;
    }
    return false;
}

static int g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static bool known(const struct device *devices, int count, const char *path)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(devices[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

static int scan(struct device *devices, int count, const char *phys_filter)
{
    DIR *dir = opendir("/dev/input");
    struct dirent *entry;

    if (dir == NULL) {
        return count;
    }
    while ((entry = readdir(dir)) != NULL && count < MAX_DEVICES) {
        struct device dev = {.fd = -1};
        char path[64];
        int fd;

        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        if (known(devices, count, path)) {
            continue;
        }
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (!classify(fd, &dev, phys_filter)) {
            close(fd);
            continue;
        }
        dev.fd = fd;
        snprintf(dev.path, sizeof(dev.path), "%s", path);
        devices[count++] = dev;
        fprintf(stderr, "bridging %s (%s)\n", path,
                dev.kind == KIND_KEYBOARD ? "keyboard"
                : dev.kind == KIND_RELATIVE ? "relative mouse" : "absolute mouse");
    }
    closedir(dir);
    return count;
}

/* ---- event translation --------------------------------------------------- */

static int button_for(int code)
{
    switch (code) {
    case BTN_LEFT:
        return 1;
    case BTN_MIDDLE:
        return 2;
    case BTN_RIGHT:
        return 3;
    case BTN_SIDE:
        return 8;
    case BTN_EXTRA:
        return 9;
    default:
        return 0;
    }
}

static bool send_wheel(struct xconn *x, int button, int steps)
{
    for (int i = 0; i < steps; i++) {
        if (!xfake(x, 4, (uint8_t)button, 0, 0) || !xfake(x, 5, (uint8_t)button, 0, 0)) {
            return false;
        }
    }
    return true;
}

static bool handle(struct xconn *x, struct device *dev, const struct input_event *event)
{
    if (event->type == EV_KEY) {
        int code = event->code;
        int button = button_for(code);
        /* Ignore auto-repeat; the X server generates its own. */
        if (event->value == 2) {
            return true;
        }
        if (button != 0) {
            return xfake(x, event->value ? 4 : 5, (uint8_t)button, 0, 0);
        }
        if (dev->kind == KIND_KEYBOARD && code < 248) {
            return xfake(x, event->value ? 2 : 3, (uint8_t)(code + 8), 0, 0);
        }
        return true;
    }
    if (event->type == EV_REL) {
        switch (event->code) {
        case REL_X:
            dev->rel_x += event->value;
            break;
        case REL_Y:
            dev->rel_y += event->value;
            break;
        case REL_WHEEL:
            return send_wheel(x, event->value > 0 ? 4 : 5, abs(event->value));
        case REL_HWHEEL:
            return send_wheel(x, event->value > 0 ? 7 : 6, abs(event->value));
        default:
            break;
        }
        return true;
    }
    if (event->type == EV_ABS) {
        if (event->code == ABS_X) {
            dev->abs_x = event->value;
            dev->abs_dirty = true;
        } else if (event->code == ABS_Y) {
            dev->abs_y = event->value;
            dev->abs_dirty = true;
        }
        return true;
    }
    if (event->type == EV_SYN && event->code == SYN_REPORT) {
        if (dev->rel_x != 0 || dev->rel_y != 0) {
            bool ok = xfake(x, 6, 1, dev->rel_x, dev->rel_y);
            dev->rel_x = dev->rel_y = 0;
            return ok;
        }
        if (dev->abs_dirty) {
            int span_x = dev->abs_max_x - dev->abs_min_x;
            int span_y = dev->abs_max_y - dev->abs_min_y;
            int px = (int)((int64_t)(dev->abs_x - dev->abs_min_x) * (x->width - 1) / span_x);
            int py = (int)((int64_t)(dev->abs_y - dev->abs_min_y) * (x->height - 1) / span_y);
            dev->abs_dirty = false;
            return xfake(x, 6, 0, px, py);
        }
    }
    return true;
}

int main(void)
{
    const char *socket_path = getenv("ONEKVM_SIM_X11");
    const char *phys_filter = getenv("ONEKVM_SIM_INPUT_PHYS");
    struct device devices[MAX_DEVICES];
    struct xconn x = {.fd = -1};
    int count = 0;

    if (socket_path == NULL || socket_path[0] == '\0') {
        socket_path = DEFAULT_SOCKET;
    }
    if (phys_filter == NULL || phys_filter[0] == '\0') {
        phys_filter = DEFAULT_PHYS_FILTER;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    while (!g_stop) {
        struct pollfd fds[MAX_DEVICES];

        count = scan(devices, count, phys_filter);
        if (x.fd < 0 && !xconnect(&x, socket_path)) {
            x.fd = -1;
        }
        for (int i = 0; i < count; i++) {
            fds[i].fd = devices[i].fd;
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }
        /* Rescan every second so devices created after the gadget binds are found. */
        if (poll(fds, (nfds_t)count, 1000) < 0 && errno != EINTR) {
            break;
        }
        for (int i = 0; i < count; i++) {
            struct input_event event;
            ssize_t n;

            if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(devices[i].fd);
                devices[i] = devices[--count];
                fds[i] = fds[count];
                i--;
                continue;
            }
            if (!(fds[i].revents & POLLIN)) {
                continue;
            }
            while ((n = read(devices[i].fd, &event, sizeof(event))) == (ssize_t)sizeof(event)) {
                /* Events arriving while the desktop is off are discarded. */
                if (x.fd >= 0 && !handle(&x, &devices[i], &event)) {
                    xclose(&x);
                }
            }
        }
        if (x.fd >= 0) {
            xdrain(&x);
        }
    }
    return 0;
}
