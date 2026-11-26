# Desktop of the simulated controlled host. Pulled and flattened by
# build-rootfs.sh; the resulting tree ships inside the x86 test image and runs
# under systemd-nspawn.
FROM alpine:3.22 AS capture-build
RUN apk add --no-cache build-base libx11-dev libxext-dev libxfixes-dev
COPY src/capture/main.c /src/capture.c
RUN cc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Werror \
        /src/capture.c -lX11 -lXext -lXfixes -o /sim-capture

FROM alpine:3.22

RUN apk add --no-cache \
        xvfb xkbcomp xkeyboard-config xsetroot \
        openbox xterm htop \
        font-dejavu \
        xorg-server mesa-dri-gallium mesa-gl mesa-egl mesa-utils xrandr \
    && mkdir -p /fb /tmp/.X11-unix

COPY --from=capture-build /sim-capture /usr/local/bin/sim-capture
COPY container/sim-session /usr/local/bin/sim-session
COPY container/xorg-virtio.conf /etc/X11/xorg-virtio.conf
ENTRYPOINT ["/usr/local/bin/sim-session"]
